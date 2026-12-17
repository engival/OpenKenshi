#include "knav/navmesh.hpp"
#include "knav/nav_image.hpp"
#include "knav/tile_codec.hpp"
#include "knav/query_filter.hpp"

#include "kworld/error.hpp"
#include "kworld/heightmap.hpp"

#include <DetourAlloc.h>
#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>
#include <DetourNode.h>

#include <algorithm>
#include <cfloat>
#include <deque>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>
#if defined(KSIM_PROFILE) && KSIM_PROFILE
#include "knav/route_measure.hpp"
#endif

namespace knav {

namespace
{
std::atomic<bool> gSlicedComponents{ false };
std::atomic<int> gSlicePolys{ 1024 };
}

void setSlicedComponents(bool sliced, int slicePolys) noexcept
{
	gSlicePolys.store(slicePolys, std::memory_order_relaxed);
	gSlicedComponents.store(sliced, std::memory_order_relaxed);
}

namespace {

static_assert(std::endian::native == std::endian::little, "cache files are little-endian");

constexpr char kMagic[4] = { 'K', 'N', 'A', 'V' };
constexpr std::uint32_t kCacheVersion = 6; // 6: the ground-at-W bit and the heightmap name after the window (NavConfig::groundAtW, kenshi-ffmi.144); 5: compact tile records (tile_codec.hpp); 4: raw Detour blobs with door polygons; 3 (no doors) is still read
constexpr float kCodecCellHeight = 0.125f; // the y quantum of the generated tiles (native_tiles.cpp kCellY)
constexpr int kMaxPathPolys = 4096;

template <class T>
void put(std::ofstream& out, const T& value)
{
	out.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <class T>
T get(std::ifstream& in)
{
	T value;
	in.read(reinterpret_cast<char*>(&value), sizeof(T));
	if (!in)
		throw kworld::Error("navmesh cache is truncated");
	return value;
}

float distance(const Point& a, const Point& b)
{
	return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1])
		+ (a[2] - b[2]) * (a[2] - b[2]));
}

// ---- world heights (NavMesh::setGround, kenshi-ffmi.144) ----
// A ground polygon's own y is a plane over its corners (the contour ground is flat across a 256 u tile), the world's is the terrain's. Every
// height that leaves the query is the world's; Detour's own calls take a polygon ref and work in x z, so a world y may go into them as it is.

// The box a world point looks for ground polygons in is this much taller (knav::kGroundDrift, held by test knav_ground_drift).
constexpr float kMeshDrift = static_cast<float>(kGroundDrift);
// How far up or down a point looks for the ground of its column when no level is within reach (nearestPoly, the IN rule): the whole world.
constexpr float kColumnReach = 100000.0f;

bool groundPoly(const dtPoly& poly) noexcept
{
	return poly.getType() == DT_POLYTYPE_GROUND && NavMesh::groundFlags(poly.flags);
}

// The world height of a point (x, meshY, z) of polygon `ref`.
float worldY(const dtNavMeshQuery& query, const GroundHeights* ground, dtPolyRef ref, float x, float z, float meshY)
{
	if (ground == nullptr)
		return meshY;
	const dtMeshTile* tile = nullptr;
	const dtPoly* poly = nullptr;
	if (dtStatusFailed(query.getAttachedNavMesh()->getTileAndPolyByRef(ref, &tile, &poly)) || !groundPoly(*poly))
		return meshY;
	return static_cast<float>(ground->groundHeight(x, z));
}

// getPolyHeight in world y.
bool polyHeight(const dtNavMeshQuery& query, const GroundHeights* ground, dtPolyRef ref, const float* at, float* height)
{
	if (dtStatusFailed(query.getPolyHeight(ref, at, height)))
		return false;
	*height = worldY(query, ground, ref, at[0], at[2], *height);
	return true;
}

// closestPointOnPoly in world y.
bool closestOn(const dtNavMeshQuery& query, const GroundHeights* ground, dtPolyRef ref, const float* at, float* out, bool* over)
{
	if (dtStatusFailed(query.closestPointOnPoly(ref, at, out, over)))
		return false;
	out[1] = worldY(query, ground, ref, out[0], out[2], out[1]);
	return true;
}

// Whether a polygon from the kMeshDrift-taller box meets the asked box in world y: a ground polygon when its world height at its point nearest `at`
// (x z) lies within the asked half height, any other when its own vertex y range meets the asked box (Detour's test). `closest` gets that nearest
// point, in world y.
bool meetsWorld(const dtNavMeshQuery& query, const GroundHeights& ground, const dtMeshTile* tile, const dtPoly& poly, dtPolyRef ref, const float* at,
	const float* half, float* closest, bool* over)
{
	const bool onGround = groundPoly(poly);
	if (!onGround)
	{
		float lo = FLT_MAX, hi = -FLT_MAX;
		for (int k = 0; k < poly.vertCount; ++k)
		{
			lo = std::min(lo, tile->verts[poly.verts[k] * 3 + 1]);
			hi = std::max(hi, tile->verts[poly.verts[k] * 3 + 1]);
		}
		if (hi < at[1] - half[1] || lo > at[1] + half[1])
			return false;
	}
	if (dtStatusFailed(query.closestPointOnPoly(ref, at, closest, over)))
		return false;
	if (!onGround)
		return true;
	closest[1] = static_cast<float>(ground.groundHeight(closest[0], closest[2]));
	return std::fabs(closest[1] - at[1]) <= half[1];
}

// findNearestPoly in world y: Detour's choice (over a polygon: the height difference less the climb; else the 3D distance) with each polygon's world
// height. A ground polygon is looked for in a box kMeshDrift taller and counts when its world point is in the asked box; any other when its own box
// meets the asked one (Detour's test).
//
// The IN rule (docs/ARCHITECTURE.md "Positions" rule 10): on the ground x z decides and y only chooses between stacked levels. A point with no level
// within reach in y (a spawn, a save or a template copy with a stale y) finds the ground polygon of its column whose world point is nearest; `column`
// says so. Without a height source (a hand mesh) Detour's test alone.
bool nearestPoly(const dtNavMeshQuery& query, const GroundHeights* ground, const float* at, const float* halfExtents, const dtQueryFilter& filter,
	dtPolyRef& ref, float* out, bool* column = nullptr)
{
	if (column != nullptr)
		*column = false;
	ref = 0;
	if (ground == nullptr)
		return !dtStatusFailed(query.findNearestPoly(at, halfExtents, &filter, &ref, out)) && ref != 0;
	struct Nearest : dtPolyQuery
	{
		const dtNavMeshQuery& query;
		const GroundHeights& ground;
		const float* at;
		const float* half;
		float best = FLT_MAX;
		dtPolyRef ref = 0;
		float point[3] = {};
		Nearest(const dtNavMeshQuery& q, const GroundHeights& g, const float* p, const float* h) : query(q), ground(g), at(p), half(h) {}
		void process(const dtMeshTile* tile, dtPoly** polys, dtPolyRef* refs, int count) override
		{
			for (int i = 0; i < count; ++i)
			{
				float closest[3];
				bool over = false;
				if (!meetsWorld(query, ground, tile, *polys[i], refs[i], at, half, closest, &over))
					continue;
				float d;
				if (over)
				{
					const float dy = std::fabs(at[1] - closest[1]) - tile->header->walkableClimb;
					d = dy > 0.0f ? dy * dy : 0.0f;
				} else {
					d = dtVdistSqr(at, closest);
				}
				if (d < best)
				{
					best = d;
					ref = refs[i];
					dtVcopy(point, closest);
				}
			}
		}
	};
	Nearest nearest(query, *ground, at, halfExtents);
	const float wide[3] = { halfExtents[0], halfExtents[1] + kMeshDrift, halfExtents[2] };
	if (dtStatusFailed(query.queryPolygons(at, wide, &filter, &nearest)))
		return false;
	if (nearest.ref != 0)
	{
		ref = nearest.ref;
		dtVcopy(out, nearest.point);
		return true;
	}
	struct Column : dtPolyQuery
	{
		const dtNavMeshQuery& query;
		const GroundHeights& ground;
		const float* at;
		float best = FLT_MAX;
		dtPolyRef ref = 0;
		float point[3] = {};
		Column(const dtNavMeshQuery& q, const GroundHeights& g, const float* p) : query(q), ground(g), at(p) {}
		void process(const dtMeshTile*, dtPoly** polys, dtPolyRef* refs, int count) override
		{
			for (int i = 0; i < count; ++i)
			{
				float closest[3];
				if (!groundPoly(*polys[i]) || dtStatusFailed(query.closestPointOnPoly(refs[i], at, closest, nullptr)))
					continue;
				closest[1] = static_cast<float>(ground.groundHeight(closest[0], closest[2]));
				const float d = dtVdistSqr(at, closest);
				if (d < best)
				{
					best = d;
					ref = refs[i];
					dtVcopy(point, closest);
				}
			}
		}
	};
	Column under(query, *ground, at);
	const float tall[3] = { halfExtents[0], kColumnReach, halfExtents[2] };
	if (dtStatusFailed(query.queryPolygons(at, tall, &filter, &under)) || under.ref == 0)
		return false;
	ref = under.ref;
	dtVcopy(out, under.point);
	if (column != nullptr)
		*column = true;
	return true;
}

// queryPolygons around a world point, in world y: looked for in a box kMeshDrift taller, kept by meetsWorld (a polygon of another level, which the
// taller box also finds, is not one of them).
dtStatus polysAround(const dtNavMeshQuery& query, const GroundHeights* ground, const float* at, const float* halfExtents, const dtQueryFilter& filter,
	dtPolyRef* refs, int* count, int max)
{
	if (ground == nullptr)
		return query.queryPolygons(at, halfExtents, &filter, refs, count, max);
	struct Collect : dtPolyQuery
	{
		const dtNavMeshQuery& query;
		const GroundHeights& ground;
		const float* at;
		const float* half;
		dtPolyRef* refs;
		int count = 0;
		int max;
		bool full = false;
		Collect(const dtNavMeshQuery& q, const GroundHeights& g, const float* p, const float* h, dtPolyRef* r, int m) : query(q), ground(g), at(p), half(h), refs(r), max(m) {}
		void process(const dtMeshTile* tile, dtPoly** polys, dtPolyRef* found, int n) override
		{
			for (int i = 0; i < n; ++i)
			{
				float closest[3];
				bool over = false;
				if (!meetsWorld(query, ground, tile, *polys[i], found[i], at, half, closest, &over))
					continue;
				if (count >= max)
				{
					full = true;
					return;
				}
				refs[count++] = found[i];
			}
		}
	};
	Collect collect(query, *ground, at, halfExtents, refs, max);
	const float wide[3] = { halfExtents[0], halfExtents[1] + kMeshDrift, halfExtents[2] };
	const dtStatus status = query.queryPolygons(at, wide, &filter, &collect);
	*count = collect.count;
	return dtStatusFailed(status) ? status : (collect.full ? (DT_SUCCESS | DT_BUFFER_TOO_SMALL) : DT_SUCCESS);
}

// findNearestPoly returns the closest point of any polygon whose bounding box
// meets the query box, which can lie well outside it; keep only hits inside. World y (nearestPoly); a column hit (the IN rule) at any y.
bool snapToMesh(const dtNavMeshQuery& query, const GroundHeights* ground, const Point& point, const Point& halfExtents,
	dtPolyRef& ref, Point& out, const dtQueryFilter& filter = dtQueryFilter())
{
	bool column = false;
	if (!nearestPoly(query, ground, point.data(), halfExtents.data(), filter, ref, out.data(), &column))
		return false;
	return ref != 0 && std::fabs(out[0] - point[0]) <= halfExtents[0]
		&& (column || std::fabs(out[1] - point[1]) <= halfExtents[1]) && std::fabs(out[2] - point[2]) <= halfExtents[2];
}

// A tile polygon whose detail triangles flag no edge as a polygon boundary crashes
// dtNavMesh::closestPointOnPoly (it picks the nearest boundary edge and dereferences a null edge when
// there is none; found at (-33812, -105859), region 6,2, 2026-10-31). Recast flags an edge only when
// both ends lie within 0.001 of a polygon edge in 3D, and a sliver triangle whose detail vertices were
// sampled at another height than the straight edge has none. Such a polygon gets its flags redone in
// the xz plane. Works on the Detour copy, so the cache bytes do not change and older bakes are covered.
void repairDetailEdges(unsigned char* data, std::size_t size)
{
	const auto* header = reinterpret_cast<const dtMeshHeader*>(data);
	std::size_t at = dtAlign4(sizeof(dtMeshHeader));
	const auto* verts = reinterpret_cast<const float*>(data + at);
	at += dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(header->vertCount));
	const auto* polys = reinterpret_cast<const dtPoly*>(data + at);
	at += dtAlign4(sizeof(dtPoly) * static_cast<std::size_t>(header->polyCount));
	at += dtAlign4(sizeof(dtLink) * static_cast<std::size_t>(header->maxLinkCount));
	const auto* details = reinterpret_cast<const dtPolyDetail*>(data + at);
	at += dtAlign4(sizeof(dtPolyDetail) * static_cast<std::size_t>(header->detailMeshCount));
	const auto* detailVerts = reinterpret_cast<const float*>(data + at);
	at += dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(header->detailVertCount));
	auto* tris = data + at;
	at += dtAlign4(sizeof(unsigned char) * 4 * static_cast<std::size_t>(header->detailTriCount));
	if (at > size)
		throw kworld::Error("navmesh tile " + std::to_string(header->x) + " " + std::to_string(header->y) + ": its sections run past its "
			+ std::to_string(size) + " bytes (a tile baked with another Detour layout?)");

	for (int i = 0; i < header->polyCount; ++i)
		if (details[i].triBase + details[i].triCount > static_cast<unsigned>(header->detailTriCount))
			throw kworld::Error("navmesh tile " + std::to_string(header->x) + " " + std::to_string(header->y) + ": polygon " + std::to_string(i)
				+ " has detail triangles past the tile's " + std::to_string(header->detailTriCount) + " (a tile of another Detour layout?)");

	constexpr float kEdgeTolerance = 0.05f; // world units, xz
	for (int i = 0; i < header->polyCount; ++i)
	{
		const dtPoly& poly = polys[i];
		const dtPolyDetail& detail = details[i];
		if (poly.getType() != DT_POLYTYPE_GROUND)
			continue;
		bool flagged = false;
		for (int t = 0; t < detail.triCount; ++t)
			flagged = flagged || tris[(detail.triBase + t) * 4 + 3] != 0;
		if (flagged)
			continue;
		const auto corner = [&](int index)
		{
			return index < poly.vertCount ? verts + poly.verts[index] * 3
				: detailVerts + (detail.vertBase + index - poly.vertCount) * 3;
		};
		const auto onBoundary = [&](const float* a, const float* b)
		{
			for (int j = 0, k = poly.vertCount - 1; j < poly.vertCount; k = j++)
			{
				const float* p = verts + poly.verts[k] * 3;
				const float* q = verts + poly.verts[j] * 3;
				float dummy;
				if (dtDistancePtSegSqr2D(a, p, q, dummy) < kEdgeTolerance * kEdgeTolerance
					&& dtDistancePtSegSqr2D(b, p, q, dummy) < kEdgeTolerance * kEdgeTolerance)
					return true;
			}
			return false;
		};
		for (int t = 0; t < detail.triCount; ++t)
		{
			unsigned char* tri = &tris[(detail.triBase + t) * 4];
			unsigned int flags = 0;
			for (int e = 0; e < 3; ++e)
				if (onBoundary(corner(tri[e]), corner(tri[(e + 1) % 3])))
					flags |= 1u << (e * 2);
			tri[3] = static_cast<unsigned char>(flags);
		}
	}
}

// Tiles baked before Detour was built with DT_POLYREF64 (kenshi-k16.7.189 step a) carry 12-byte links (32-bit poly refs); the
// dtLink of this build is 16 bytes, so every section after the links sits 4 bytes per link further. Detour rebuilds the links
// on addTile and ignores what the section holds, so such a tile is the same data with a longer link section. Returns false for a
// tile that matches neither layout.
bool normalizeTileLayout(std::vector<unsigned char>& data)
{
	const auto* header = reinterpret_cast<const dtMeshHeader*>(data.data());
	const auto sizeWith = [&](std::size_t linkSize)
	{
		return static_cast<std::size_t>(dtAlign4(sizeof(dtMeshHeader)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(header->vertCount))
			+ dtAlign4(sizeof(dtPoly) * static_cast<std::size_t>(header->polyCount)) + dtAlign4(linkSize * static_cast<std::size_t>(header->maxLinkCount))
			+ dtAlign4(sizeof(dtPolyDetail) * static_cast<std::size_t>(header->detailMeshCount)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(header->detailVertCount))
			+ dtAlign4(4 * static_cast<std::size_t>(header->detailTriCount)) + dtAlign4(sizeof(dtBVNode) * static_cast<std::size_t>(header->bvNodeCount))
			+ dtAlign4(sizeof(dtOffMeshConnection) * static_cast<std::size_t>(header->offMeshConCount)));
	};
	if (data.size() == sizeWith(sizeof(dtLink)))
		return true;
	constexpr std::size_t kOldLink = 12;
	if (sizeof(dtLink) == kOldLink || data.size() != sizeWith(kOldLink))
		return false;
	const auto linksAt = static_cast<std::size_t>(dtAlign4(sizeof(dtMeshHeader)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(header->vertCount))
		+ dtAlign4(sizeof(dtPoly) * static_cast<std::size_t>(header->polyCount)));
	const auto oldLinks = static_cast<std::size_t>(dtAlign4(kOldLink * static_cast<std::size_t>(header->maxLinkCount)));
	const auto newLinks = static_cast<std::size_t>(dtAlign4(sizeof(dtLink) * static_cast<std::size_t>(header->maxLinkCount)));
	std::vector<unsigned char> out(data.size() - oldLinks + newLinks, 0);
	std::memcpy(out.data(), data.data(), linksAt);
	std::memcpy(out.data() + linksAt + newLinks, data.data() + linksAt + oldLinks, data.size() - linksAt - oldLinks);
	data = std::move(out);
	return true;
}


// Resident trim (kenshi-k16.7.377): the tile's blob loses its BV tree (queryPolygonsInTile scans the polygons linearly when a tile has none; a tile holds
// about 12 polygons) and its link pool shrinks to what addTile will make: one slot per internal edge, a few per tile-border edge, four per off-mesh
// connection, and a spare. A pool that proves too small (NavMesh::regrowLinks) goes back to `fullLinks`. The detail section stays: Detour's
// getPolyHeight and closestPointOnPoly read detailMeshes unconditionally. The cache files are not touched, only this copy of the bytes.
constexpr int kBorderLinkSlots = 2;

void layoutOf(const dtMeshHeader* h, std::size_t& polys, std::size_t& links, std::size_t& detail, std::size_t& bv, std::size_t& off)
{
	polys = dtAlign4(sizeof(dtMeshHeader)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(h->vertCount));
	links = polys + dtAlign4(sizeof(dtPoly) * static_cast<std::size_t>(h->polyCount));
	detail = links + dtAlign4(sizeof(dtLink) * static_cast<std::size_t>(h->maxLinkCount));
	bv = detail + dtAlign4(sizeof(dtPolyDetail) * static_cast<std::size_t>(h->detailMeshCount)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(h->detailVertCount))
		+ dtAlign4(4 * static_cast<std::size_t>(h->detailTriCount));
	off = bv + dtAlign4(sizeof(dtBVNode) * static_cast<std::size_t>(h->bvNodeCount));
}

// Rewrites `data` with `newLinks` link slots and no BV tree.
void resizeLinks(std::vector<std::uint8_t>& data, int newLinks)
{
	auto* h = reinterpret_cast<dtMeshHeader*>(data.data());
	std::size_t polys, links, detail, bv, off;
	layoutOf(h, polys, links, detail, bv, off);
	const std::size_t newDetail = links + dtAlign4(sizeof(dtLink) * static_cast<std::size_t>(newLinks));
	const std::size_t detailBytes = bv - detail;
	const std::size_t offBytes = data.size() - off;
	if (newDetail > detail)
		data.resize(newDetail + detailBytes + offBytes);
	std::memmove(data.data() + newDetail, data.data() + detail, detailBytes);
	std::memmove(data.data() + newDetail + detailBytes, data.data() + off, offBytes);
	data.resize(newDetail + detailBytes + offBytes);
	data.shrink_to_fit();
	h = reinterpret_cast<dtMeshHeader*>(data.data());
	h->maxLinkCount = newLinks;
	h->bvNodeCount = 0;
}

void trimResidentTile(BakedTile& tile)
{
	const auto* h = reinterpret_cast<const dtMeshHeader*>(tile.data.data());
	if (tile.fullLinks != 0 || h->maxLinkCount <= 1)
		return;
	std::size_t polysAt, links, detail, bv, off;
	layoutOf(h, polysAt, links, detail, bv, off);
	const auto* polys = reinterpret_cast<const dtPoly*>(tile.data.data() + polysAt);
	int need = 1 + 4 * h->offMeshConCount;
	for (int i = 0; i < h->polyCount; ++i)
	{
		if (polys[i].getType() != DT_POLYTYPE_GROUND)
			continue;
		for (int j = 0; j < polys[i].vertCount; ++j)
		{
			if (polys[i].neis[j] & DT_EXT_LINK)
				need += kBorderLinkSlots;
			else if (polys[i].neis[j] != 0)
				++need;
		}
	}
	tile.fullLinks = h->maxLinkCount;
	resizeLinks(tile.data, std::min(need, h->maxLinkCount));
}

// A ground polygon with no detail triangle (a sliver the detail builder drops: a tile rebaked at run time had one) leaves Detour's
// closestPointOnPoly with no edge to answer from, and it dereferences a null point (kenshi-k16.6.898). Such a polygon gets its own corners as
// the detail: a fan of triangles, polygon edges flagged as boundary, appended to the triangle section (the sections after it move up).
bool hasEmptyDetail(const std::vector<std::uint8_t>& data)
{
	const auto* h = reinterpret_cast<const dtMeshHeader*>(data.data());
	std::size_t polysAt, links, detail, bv, off;
	layoutOf(h, polysAt, links, detail, bv, off);
	const auto* polys = reinterpret_cast<const dtPoly*>(data.data() + polysAt);
	const auto* details = reinterpret_cast<const dtPolyDetail*>(data.data() + detail);
	for (int i = 0; i < h->polyCount; ++i)
		if (polys[i].getType() == DT_POLYTYPE_GROUND && details[i].triCount == 0)
			return true;
	return false;
}

void fillEmptyDetail(std::vector<std::uint8_t>& data)
{
	auto* h = reinterpret_cast<dtMeshHeader*>(data.data());
	std::size_t polysAt, links, detail, bv, off;
	layoutOf(h, polysAt, links, detail, bv, off);
	const auto* polys = reinterpret_cast<const dtPoly*>(data.data() + polysAt);
	auto* details = reinterpret_cast<dtPolyDetail*>(data.data() + detail);
	std::vector<std::uint8_t> fans;
	for (int i = 0; i < h->polyCount; ++i)
	{
		if (polys[i].getType() != DT_POLYTYPE_GROUND || details[i].triCount != 0)
			continue;
		const int corners = polys[i].vertCount;
		details[i].triBase = static_cast<unsigned int>(h->detailTriCount) + static_cast<unsigned int>(fans.size() / 4);
		details[i].triCount = static_cast<unsigned char>(corners - 2);
		for (int k = 1; k + 1 < corners; ++k)
		{
			const unsigned int boundary = (k == 1 ? 1u : 0u) | 4u | (k + 2 == corners ? 16u : 0u); // edges 0->k, k->k+1, k+1->0
			fans.insert(fans.end(), { 0, static_cast<std::uint8_t>(k), static_cast<std::uint8_t>(k + 1), static_cast<std::uint8_t>(boundary) });
		}
	}
	if (fans.empty())
		return;
	const std::size_t oldSize = data.size();
	data.resize(oldSize + fans.size());
	std::memmove(data.data() + bv + fans.size(), data.data() + bv, oldSize - bv);
	std::memcpy(data.data() + bv, fans.data(), fans.size());
	h = reinterpret_cast<dtMeshHeader*>(data.data());
	h->detailTriCount += static_cast<int>(fans.size() / 4);
}

// Detour owns the copy (DT_TILE_FREE_DATA), or, with `share`, borrows the tile's own bytes (the tile outlives its Detour entry: replaceTiles removes
// it from Detour before it drops the BakedTile, and the vector's buffer does not move when the BakedTile does).
void addToDetour(dtNavMesh& mesh, BakedTile& tile, bool share)
{
	if (const auto* header = reinterpret_cast<const dtMeshHeader*>(tile.data.data()); header->polyCount > kMaxPolysPerTile)
		throw kworld::Error("navmesh tile " + std::to_string(header->x) + " " + std::to_string(header->y) + " has "
			+ std::to_string(header->polyCount) + " polygons, more than the poly id allows");
	if (share)
	{
		trimResidentTile(tile);
		capBvQuant(tile.data);
		fillEmptyDetail(tile.data);
		repairDetailEdges(tile.data.data(), tile.data.size());
		if (dtStatusFailed(mesh.addTile(tile.data.data(), static_cast<int>(tile.data.size()), 0, 0, nullptr)))
			throw kworld::Error("dtNavMesh::addTile failed");
		return;
	}
	capBvQuant(tile.data); // the tile itself, as the shared path does and as a cache read gives it (warm == cold, kenshi-k16.7.734)
	std::vector<std::uint8_t> filled;
	if (hasEmptyDetail(tile.data))
	{
		filled = tile.data;
		fillEmptyDetail(filled);
	}
	const std::vector<std::uint8_t>& bytes = filled.empty() ? tile.data : filled;
	auto* data = static_cast<unsigned char*>(dtAlloc(bytes.size(), DT_ALLOC_PERM));
	std::memcpy(data, bytes.data(), bytes.size());
	repairDetailEdges(data, bytes.size());
	if (dtStatusFailed(mesh.addTile(data, static_cast<int>(bytes.size()), DT_TILE_FREE_DATA, 0, nullptr)))
	{
		dtFree(data);
		throw kworld::Error("dtNavMesh::addTile failed");
	}
}

} // namespace

NavMesh::NavMesh(NavMesh&&) noexcept = default;
NavMesh& NavMesh::operator=(NavMesh&&) noexcept = default;
NavMesh::~NavMesh() = default;

double TerrainHeights::groundHeight(double x, double z) const
{
	return terrain_.groundHeight(x, z);
}

void NavMesh::setGround(const kworld::Heightmap* terrain)
{
	terrainHeights_ = terrain == nullptr ? nullptr : std::make_unique<TerrainHeights>(*terrain);
	ground_ = terrainHeights_.get();
}

const GroundHeights* NavMesh::groundForQuery() const
{
	if (ground_ == nullptr && config_.groundAtW)
		throw kworld::Error("navmesh: the ground stands at the terrain's height (groundAtW) and the mesh has no height source (heightmap '"
			+ config_.groundMap + "' not opened): NavMesh::setGround, or load with the data dir");
	return ground_;
}

NavMesh NavMesh::fromTiles(const NavConfig& config, std::vector<BakedTile> tiles)
{
	if (tiles.size() > static_cast<std::size_t>(kMaxResidentTiles))
		throw kworld::Error("navmesh has more resident tiles than the tile id allows");
	NavMesh nav;
	nav.config_ = config;
	nav.tiles_ = std::move(tiles);
	// tile() looks up by binary search: the tiles of several zone bakes joined by the caller arrive zone by zone
	std::sort(nav.tiles_.begin(), nav.tiles_.end(), [](const BakedTile& a, const BakedTile& b) { return TileCoord{ a.x, a.z } < TileCoord{ b.x, b.z }; });
	nav.mesh_ = { dtAllocNavMesh(), dtFreeNavMesh };

	dtNavMeshParams params{};
	params.orig[0] = static_cast<float>(config.originX);
	params.orig[2] = static_cast<float>(config.originZ);
	params.tileWidth = config.tileSize;
	params.tileHeight = config.tileSize;
	params.maxTiles = static_cast<int>(std::min<long long>(config.window.area(), kMaxResidentTiles));
	params.maxPolys = kMaxPolysPerTile;
	if (dtStatusFailed(nav.mesh_->init(&params)))
		throw kworld::Error("dtNavMesh::init failed");

	for (BakedTile& tile : nav.tiles_)
	{
		tile.version = 1;
		addToDetour(*nav.mesh_, tile, false);
	}
	nav.countPolys();
	nav.indexDoors();
	nav.openGroundMap();
	return nav;
}

// The heightmap the ground was baked on (config().groundMap), when this host has it; else a query refuses until the caller
// gives a source (groundForQuery). Meshes made from one config share the opened map: a region reload does not read it again.
void NavMesh::openGroundMap()
{
	if (!config_.groundAtW || config_.groundMap.empty() || !std::ifstream(config_.groundMap).good())
		return;
	static std::mutex lock;
	static std::unordered_map<std::string, std::weak_ptr<const kworld::Heightmap>> opened;
	{
		const std::lock_guard<std::mutex> hold(lock);
		std::weak_ptr<const kworld::Heightmap>& slot = opened[config_.groundMap];
		loadedMap_ = slot.lock();
		if (loadedMap_ == nullptr)
		{
			loadedMap_ = std::make_shared<const kworld::Heightmap>(kworld::Heightmap::open(config_.groundMap));
			slot = loadedMap_;
		}
	}
	setGround(loadedMap_.get());
}

NavMesh NavMesh::fromParams(const DetourParams& params, std::vector<BakedTile> tiles)
{
	if (params.version != DT_NAVMESH_VERSION)
		throw kworld::Error("navmesh params are for another Detour version");
	NavMesh nav;
	nav.config_.originX = params.origin[0];
	nav.config_.originZ = params.origin[2];
	nav.config_.tileSize = params.tileWidth;
	nav.tiles_ = std::move(tiles);
	std::sort(nav.tiles_.begin(), nav.tiles_.end(), [](const BakedTile& a, const BakedTile& b)
		{ return TileCoord{ a.x, a.z } < TileCoord{ b.x, b.z }; });
	TileRect window{ 1 << 20, 1 << 20, -(1 << 20), -(1 << 20) };
	for (const BakedTile& tile : nav.tiles_)
	{
		window.x0 = std::min(window.x0, tile.x);
		window.z0 = std::min(window.z0, tile.z);
		window.x1 = std::max(window.x1, tile.x);
		window.z1 = std::max(window.z1, tile.z);
	}
	nav.config_.window = window;
	nav.mesh_ = { dtAllocNavMesh(), dtFreeNavMesh };
	dtNavMeshParams p{};
	for (int i = 0; i < 3; ++i)
		p.orig[i] = params.origin[i];
	p.tileWidth = params.tileWidth;
	p.tileHeight = params.tileHeight;
	p.maxTiles = static_cast<int>(params.maxTiles);
	p.maxPolys = static_cast<int>(params.maxPolys);
	if (dtStatusFailed(nav.mesh_->init(&p)))
		throw kworld::Error("dtNavMesh::init failed");
	for (BakedTile& tile : nav.tiles_)
	{
		tile.version = 1;
		addToDetour(*nav.mesh_, tile, false);
	}
	nav.countPolys();
	nav.indexDoors();
	return nav;
}

NavMesh NavMesh::fromImage(std::shared_ptr<NavImage> image)
{
	if (image == nullptr)
		throw kworld::Error("navmesh image: none given");
	NavMesh nav;
	nav.config_ = image->config();
	nav.mesh_ = { dtAllocNavMesh(), dtFreeNavMesh };
	dtNavMeshParams params = image->params();
	if (dtStatusFailed(nav.mesh_->init(&params)))
		throw kworld::Error("dtNavMesh::init failed");
	nav.restoreImage(std::move(image));
	nav.openGroundMap();
	return nav;
}

void NavMesh::restoreImage(std::shared_ptr<NavImage> image)
{
	const auto refuse = [](const std::string& why) { throw kworld::Error("navmesh image: " + why); };
	if (image == nullptr)
		refuse("none given");
	if (image_ != nullptr || !tiles_.empty() || bulkDirty_ || polyCount_ != 0)
		refuse("the mesh is not empty");
	if (image->blocks() == nullptr)
		refuse("the image was opened read-only");
	const dtNavMeshParams& have = *std::as_const(*mesh_).getParams();
	const dtNavMeshParams& want = image->params();
	if (std::memcmp(have.orig, want.orig, sizeof have.orig) != 0 || have.tileWidth != want.tileWidth || have.tileHeight != want.tileHeight
		|| have.maxTiles != want.maxTiles || have.maxPolys != want.maxPolys)
		refuse("the mesh's Detour parameters (origin, tile size, maxTiles, maxPolys) are not the image's");
	if (!(config_ == image->config()))
		refuse("the mesh's config is not the image's");
	const std::uint32_t slots = image->slotCount();
	if (slots > static_cast<std::uint32_t>(have.maxTiles))
		refuse("more tiles than the mesh has slots");

	// Check every tile before Detour sees one: the block lies inside DATA, its header is Detour's, its sections add up to its size, and the
	// polygon offsets of SETS follow from the polygon counts (a damaged file fails here, not in a query).
	std::vector<dtTileRestore> restore(slots);
	std::uint64_t polySum = 0;
	const std::span<const std::uint32_t> setOffsets = image->setOffsets();
	for (std::uint32_t slot = 0; slot < slots; ++slot)
	{
		const NavImageTile& rec = image->tiles()[slot];
		const std::string at = "tile slot " + std::to_string(slot) + " (" + std::to_string(rec.x) + ", " + std::to_string(rec.z) + "): ";
		const std::uint64_t offset = static_cast<std::uint64_t>(rec.dataOffset8) * 8;
		if (rec.dataSize < sizeof(dtMeshHeader) || offset + rec.dataSize > image->blocksSize())
			refuse(at + "its block lies outside DATA");
		unsigned char* data = image->block(slot);
		const auto* header = reinterpret_cast<const dtMeshHeader*>(data);
		if (header->magic != DT_NAVMESH_MAGIC)
			refuse(at + "bad tile magic (a zeroed or damaged header)");
		if (header->version != DT_NAVMESH_VERSION)
			refuse(at + "tile version " + std::to_string(header->version));
		if (header->x != rec.x || header->y != rec.z || header->layer != 0)
			refuse(at + "the header's coordinates differ from the record");
		constexpr int kMaxCount = 1 << 24;
		for (const int count : { header->vertCount, header->polyCount, header->maxLinkCount, header->detailMeshCount, header->detailVertCount,
			header->detailTriCount, header->bvNodeCount, header->offMeshConCount })
			if (count < 0 || count > kMaxCount)
				refuse(at + "a section count is out of range");
		if (header->polyCount > kMaxPolysPerTile)
			refuse(at + "more polygons than the poly id allows");
		std::size_t polysAt, links, detail, bv, off;
		layoutOf(header, polysAt, links, detail, bv, off);
		if (off + dtAlign4(sizeof(dtOffMeshConnection) * static_cast<std::size_t>(header->offMeshConCount)) != rec.dataSize)
			refuse(at + "its sections do not add up to its " + std::to_string(rec.dataSize) + " bytes");
		if (setOffsets[slot] != polySum)
			refuse(at + "SETS offset differs from the polygon count so far");
		polySum += static_cast<std::uint64_t>(header->polyCount);
		restore[slot] = { data, static_cast<int>(rec.dataSize), 0, slot, rec.salt, rec.linksFreeList };
	}
	if (polySum != image->polyTotal())
		refuse("the polygon total in STMP is not the tiles'");
	for (const NavImageDoorTile& doorTile : image->doorTiles())
	{
		if (doorTile.slot >= slots || static_cast<std::uint64_t>(doorTile.first) + doorTile.count > image->doorTotal())
			refuse("DOOR names a tile or a run that is not there");
		const auto* header = reinterpret_cast<const dtMeshHeader*>(image->block(doorTile.slot));
		for (const DoorPoly& door : image->doorPolys().subspan(doorTile.first, doorTile.count))
			if (door.poly >= header->polyCount)
				refuse("DOOR names a polygon past its tile's");
	}
	if (const dtStatus status = mesh_->restoreTiles(restore.data(), static_cast<int>(slots)); dtStatusFailed(status))
		refuse("Detour refused the tiles (status " + std::to_string(status) + ")");

	image_ = std::move(image);
	imageLive_ = slots;
	polyCount_ = static_cast<std::size_t>(polySum);
	doorRefs_.clear();
	doorOfRef_.clear();
	std::set<DoorKey> doorsSeen;
	const dtNavMesh& nav = *mesh_;
	for (const NavImageDoorTile& doorTile : image_->doorTiles())
	{
		const dtPolyRef base = nav.getPolyRefBase(nav.getTile(static_cast<int>(doorTile.slot)));
		for (const DoorPoly& door : image_->doorPolys().subspan(doorTile.first, doorTile.count))
		{
			const dtPolyRef ref = base | door.poly;
			doorRefs_[door.door].push_back(ref);
			doorOfRef_[ref] = door.door;
			doorsSeen.insert(door.door);
		}
	}
	orderDoors(doorsSeen);
	paintDoors(); // the image carries the default paint: compares and finds nothing to write
	revision_ = nextRevision();
	geometryRevision_ = revision_;
	imageRevision_ = geometryRevision_;
}

bool NavMesh::setPolyFlags(int tileX, int tileZ, int layer, int poly, std::uint16_t flags, std::uint8_t area)
{
	const dtMeshTile* tile = std::as_const(*mesh_).getTileAt(tileX, tileZ, layer);
	if (tile == nullptr || poly < 0 || poly >= tile->header->polyCount)
		return false;
	const dtPolyRef ref = mesh_->getPolyRefBase(tile) | static_cast<dtPolyRef>(poly);
	mesh_->setPolyFlags(ref, flags);
	mesh_->setPolyArea(ref, area);
	return true;
}

NavMesh::MemoryStats NavMesh::memoryStats() const
{
	MemoryStats out;
	out.tiles = tiles_.size() + imageLive_;
	const int maxTiles = mesh_->getMaxTiles();
	out.detourTileTable = static_cast<std::size_t>(maxTiles) * sizeof(dtMeshTile) + static_cast<std::size_t>(maxTiles) * sizeof(dtMeshTile*);
	for (const BakedTile& tile : tiles_)
	{
		out.bakedBytes += tile.data.capacity();
		out.doorBytes += tile.doors.capacity() * sizeof(DoorPoly);
		const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(tile.x, tile.z, 0);
		if (loaded != nullptr)
			out.detourBytes += static_cast<std::size_t>(loaded->dataSize);
	}
	if (image_ != nullptr)
		for (std::uint32_t slot = 0; slot < image_->slotCount(); ++slot)
			if (imageSlotOf(std::as_const(*mesh_).getTile(static_cast<int>(slot))) >= 0)
				out.detourBytes += image_->tiles()[slot].dataSize;
	out.tileLogs = tileLogs_.size() * (sizeof(std::pair<const std::pair<int, int>, TileLog>) + 32);
	out.doorPolys = doorOfRef_.size();
	out.doorBytes += doorOfRef_.size() * (sizeof(dtPolyRef) + sizeof(DoorKey) + 32) + doorRefs_.size() * 64 + doorOfRef_.size() * sizeof(dtPolyRef);
	return out;
}

void NavMesh::indexDoors()
{
	doorRefs_.clear();
	doorOfRef_.clear();
	for (const BakedTile& tile : tiles_)
	{
		const dtMeshTile* loaded = mesh_->getTileAt(tile.x, tile.z, 0);
		for (const DoorPoly& door : tile.doors)
		{
			const dtPolyRef ref = mesh_->getPolyRefBase(loaded) | door.poly;
			doorRefs_[door.door].push_back(ref);
			doorOfRef_[ref] = door.door;
		}
	}
	paintDoors();
}

std::map<std::pair<int, int>, std::vector<NavMesh::PolyPaint>> NavMesh::paintDoors(const std::vector<dtPolyRef>* only)
{
	std::map<std::pair<int, int>, std::vector<PolyPaint>> changed;
	const auto paintRef = [&](DoorKey door, dtPolyRef ref)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		std::as_const(*mesh_).getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		const DoorPaint paint = doorPaint(book_.get(door));
		const std::uint16_t flags = static_cast<std::uint16_t>(paint.flags | (poly->flags & kFloorMask)); // the floor label stays
		if (poly->flags == flags && poly->getArea() == paint.area)
			return; // compare before writing: a paint that changes nothing dirties no page
		setPolyFlags(tile->header->x, tile->header->y, 0, static_cast<int>(poly - tile->polys), flags, paint.area);
		changed[{ tile->header->x, tile->header->y }].push_back(
			{ static_cast<std::uint16_t>(poly - tile->polys), poly->flags, poly->getArea() });
	};
	if (only != nullptr)
	{
		for (const dtPolyRef ref : *only)
			if (const auto found = doorOfRef_.find(ref); found != doorOfRef_.end()) // a ref a regrow renewed is gone
				paintRef(found->second, ref);
	} else {
		for (const auto& [door, refs] : doorRefs_)
			for (const dtPolyRef ref : refs)
				paintRef(door, ref);
	}
	for (auto& [at, polys] : changed)
		std::sort(polys.begin(), polys.end(), [](const PolyPaint& a, const PolyPaint& b) { return a.poly < b.poly; });
	return changed;
}

void NavMesh::dropTileDoors(int x, int z, std::span<const DoorPoly> doors, std::set<DoorKey>& touchedDoors)
{
	const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(x, z, 0);
	for (const DoorPoly& door : doors)
	{
		const dtPolyRef ref = mesh_->getPolyRefBase(loaded) | door.poly;
		const auto found = doorRefs_.find(door.door);
		if (found != doorRefs_.end())
		{
			std::erase(found->second, ref);
			if (found->second.empty())
				doorRefs_.erase(found);
		}
		doorOfRef_.erase(ref);
		touchedDoors.insert(door.door);
	}
}

void NavMesh::addTileDoors(int x, int z, std::span<const DoorPoly> doors, std::vector<dtPolyRef>& fresh, std::set<DoorKey>& touchedDoors)
{
	const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(x, z, 0);
	for (const DoorPoly& door : doors)
	{
		const dtPolyRef ref = mesh_->getPolyRefBase(loaded) | door.poly;
		doorRefs_[door.door].push_back(ref);
		doorOfRef_[ref] = door.door;
		fresh.push_back(ref);
		touchedDoors.insert(door.door);
	}
}

void NavMesh::orderDoors(const std::set<DoorKey>& touchedDoors)
{
	const auto key = [&](dtPolyRef ref)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		std::as_const(*mesh_).getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		return std::tuple(tile->header->y, tile->header->x, static_cast<int>(poly - tile->polys));
	};
	for (const DoorKey door : touchedDoors)
		if (const auto found = doorRefs_.find(door); found != doorRefs_.end())
			std::sort(found->second.begin(), found->second.end(), [&](dtPolyRef a, dtPolyRef b) { return key(a) < key(b); });
}

std::uint64_t NavMesh::nextRevision() noexcept
{
	static std::atomic<std::uint64_t> counter{0};
	return ++counter;
}

void NavMesh::applyDoors(const DoorBook& book)
{
	book_ = book;
	for (auto& [at, polys] : paintDoors())
	{
		revision_ = nextRevision();
		noteChange({ at.first, at.second });
		TileLog& log = tileLogs_[at];
		log.patches.push_back({ ++log.version, std::move(polys) });
		if (log.patches.size() > kMaxTilePatches)
			log.patches.erase(log.patches.begin());
	}
}

void NavMesh::noteChange(TileCoord at)
{
	constexpr std::size_t kKept = 1u << 16;
	if (changeLog_.size() >= 2 * kKept)
	{
		changeLog_.erase(changeLog_.begin(), changeLog_.begin() + static_cast<std::ptrdiff_t>(kKept));
		changeBase_ += kKept;
	}
	changeLog_.push_back(at);
}

bool NavMesh::changesSince(std::uint64_t from, std::vector<TileCoord>& out) const
{
	if (from < changeBase_ || from > changeCount())
		return false;
	out.insert(out.end(), changeLog_.begin() + static_cast<std::ptrdiff_t>(from - changeBase_), changeLog_.end());
	return true;
}

std::uint32_t NavMesh::tileVersion(int x, int z) const noexcept
{
	settleIfBulk();
	return versionOf(x, z, false);
}

std::uint32_t NavMesh::versionOf(int x, int z, bool ownedScan) const noexcept
{
	if (const auto found = tileLogs_.find({ x, z }); found != tileLogs_.end())
		return found->second.version;
	const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(x, z, 0);
	if (loaded == nullptr)
		return 1u;
	if (const long slot = imageSlotOf(loaded); slot >= 0)
		return image_->tiles()[static_cast<std::size_t>(slot)].version;
	if (ownedScan)
	{
		const auto found = std::find_if(tiles_.begin(), tiles_.end(), [&](const BakedTile& t) { return t.x == x && t.z == z; });
		return found == tiles_.end() ? 1u : found->version;
	}
	const BakedTile* owned = tile(x, z);
	return owned != nullptr ? owned->version : 1u;
}

const std::vector<NavMesh::TilePatch>& NavMesh::tilePatches(int x, int z) const noexcept
{
	static const std::vector<TilePatch> none;
	const auto found = tileLogs_.find({ x, z });
	return found == tileLogs_.end() ? none : found->second.patches;
}

std::vector<std::uint8_t> NavMesh::tileBlob(int x, int z) const
{
	const std::optional<TileView> baked = tileView(x, z);
	if (!baked)
		return {};
	std::vector<std::uint8_t> blob(baked->data.begin(), baked->data.end());
	const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(x, z, 0);
	const std::ptrdiff_t polys = reinterpret_cast<const unsigned char*>(loaded->polys) - loaded->data;
	for (const DoorPoly& door : baked->doors)
	{
		const dtPoly& live = loaded->polys[door.poly];
		unsigned char* at = blob.data() + polys + static_cast<std::ptrdiff_t>(door.poly) * static_cast<std::ptrdiff_t>(sizeof(dtPoly));
		std::memcpy(at + offsetof(dtPoly, flags), &live.flags, sizeof(live.flags));
		std::memcpy(at + offsetof(dtPoly, areaAndtype), &live.areaAndtype, sizeof(live.areaAndtype));
	}
	return blob;
}

std::vector<DoorKey> NavMesh::doorKeys() const
{
	std::vector<DoorKey> keys;
	for (const auto& [door, refs] : doorRefs_)
		keys.push_back(door);
	return keys;
}

std::vector<PolyLoc> NavMesh::doorPolys(DoorKey door) const
{
	std::vector<PolyLoc> polys;
	const auto found = doorRefs_.find(door);
	if (found == doorRefs_.end())
		return polys;
	for (const dtPolyRef ref : found->second)
	{
		unsigned int salt;
		unsigned int tileIndex;
		unsigned int poly;
		mesh_->decodePolyId(ref, salt, tileIndex, poly);
		const dtMeshHeader* header = std::as_const(*mesh_).getTile(static_cast<int>(tileIndex))->header;
		polys.push_back({ header->x, header->y, static_cast<int>(poly), {} });
	}
	std::sort(polys.begin(), polys.end(), [](const PolyLoc& a, const PolyLoc& b)
		{ return std::tie(a.tileZ, a.tileX, a.poly) < std::tie(b.tileZ, b.tileX, b.poly); });
	return polys;
}

NavMesh::DetourParams NavMesh::detourParams() const
{
	const dtNavMeshParams* p = mesh_->getParams();
	DetourParams out;
	for (int i = 0; i < 3; ++i)
		out.origin[i] = p->orig[i];
	out.tileWidth = p->tileWidth;
	out.tileHeight = p->tileHeight;
	out.maxTiles = static_cast<std::uint32_t>(p->maxTiles);
	out.maxPolys = static_cast<std::uint32_t>(p->maxPolys);
	out.version = DT_NAVMESH_VERSION;
	return out;
}

bool NavMesh::doorCentre(DoorKey door, Point& out, DoorFootprint* footprint) const
{
	const auto found = doorRefs_.find(door);
	if (found == doorRefs_.end())
		return false;
	double sum[3] = {};
	std::size_t count = 0;
	for (const dtPolyRef ref : found->second)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		if (dtStatusFailed(std::as_const(*mesh_).getTileAndPolyByRef(ref, &tile, &poly)))
			continue;
		for (int i = 0; i < poly->vertCount; ++i)
		{
			const float* v = tile->verts + poly->verts[i] * 3;
			sum[0] += v[0];
			sum[1] += v[1];
			sum[2] += v[2];
			++count;
		}
	}
	if (count == 0)
		return false;
	// The mean of the vertices only fixes the principal axis and the height: a tile-line split repeats the corners it
	// shares, which would bias a mean centre. The centre and the extents come from the min/max along and across the axis.
	const double meanX = sum[0] / static_cast<double>(count), meanZ = sum[2] / static_cast<double>(count);
	double xx = 0.0, zz = 0.0, xz = 0.0;
	for (const dtPolyRef ref : found->second)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		if (dtStatusFailed(std::as_const(*mesh_).getTileAndPolyByRef(ref, &tile, &poly)))
			continue;
		for (int i = 0; i < poly->vertCount; ++i)
		{
			const float* v = tile->verts + poly->verts[i] * 3;
			const double dx = v[0] - meanX, dz = v[2] - meanZ;
			xx += dx * dx;
			zz += dz * dz;
			xz += dx * dz;
		}
	}
	const double angle = 0.5 * std::atan2(2.0 * xz, xx - zz);
	const double ax = std::cos(angle), az = std::sin(angle);
	double loA = 1e300, hiA = -1e300, loC = 1e300, hiC = -1e300;
	for (const dtPolyRef ref : found->second)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		if (dtStatusFailed(std::as_const(*mesh_).getTileAndPolyByRef(ref, &tile, &poly)))
			continue;
		for (int i = 0; i < poly->vertCount; ++i)
		{
			const float* v = tile->verts + poly->verts[i] * 3;
			const double a = v[0] * ax + v[2] * az, c = -v[0] * az + v[2] * ax;
			loA = std::min(loA, a);
			hiA = std::max(hiA, a);
			loC = std::min(loC, c);
			hiC = std::max(hiC, c);
		}
	}
	const double midA = 0.5 * (loA + hiA), midC = 0.5 * (loC + hiC);
	out[0] = static_cast<float>(midA * ax - midC * az);
	out[1] = static_cast<float>(sum[1] / static_cast<double>(count));
	out[2] = static_cast<float>(midA * az + midC * ax);
	if (footprint != nullptr)
	{
		footprint->axisX = static_cast<float>(ax);
		footprint->axisZ = static_cast<float>(az);
		footprint->halfLong = static_cast<float>(0.5 * (hiA - loA));
		footprint->halfDeep = static_cast<float>(0.5 * (hiC - loC));
	}
	return true;
}

const BakedTile* NavMesh::tile(int x, int z) const noexcept
{
	if (bulkDirty_)
		const_cast<NavMesh*>(this)->settleBulk(); // a lookup inside a bulk load: the load is one thread, and this puts the order back
	const auto found = std::lower_bound(tiles_.begin(), tiles_.end(), TileCoord{ x, z },
		[](const BakedTile& t, const TileCoord& at) { return TileCoord{ t.x, t.z } < at; });
	return found != tiles_.end() && found->x == x && found->z == z ? &*found : nullptr;
}

const std::vector<BakedTile>& NavMesh::tiles() const
{
	if (image_ != nullptr)
		throw kworld::Error("NavMesh::tiles() on a mesh with an image: use tileView / forEachTile");
	return tiles_;
}

TileView NavMesh::viewOf(const BakedTile& t) const noexcept
{
	const auto log = tileLogs_.find({ t.x, t.z });
	return { t.x, t.z, t.data, t.doors, t.fullLinks, log == tileLogs_.end() ? t.version : log->second.version };
}

long NavMesh::imageSlotOf(const dtMeshTile* tile) const noexcept
{
	if (image_ == nullptr || tile == nullptr || tile->header == nullptr)
		return -1;
	const std::ptrdiff_t slot = tile - std::as_const(*mesh_).getTile(0);
	if (slot < 0 || slot >= static_cast<std::ptrdiff_t>(image_->slotCount()))
		return -1;
	return tile->data == image_->block(static_cast<std::uint32_t>(slot)) ? static_cast<long>(slot) : -1;
}

std::optional<TileView> NavMesh::tileView(int x, int z) const noexcept
{
	if (const BakedTile* found = tile(x, z))
		return viewOf(*found);
	if (image_ == nullptr)
		return std::nullopt;
	const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(x, z, 0);
	const long slot = imageSlotOf(loaded);
	if (slot < 0)
		return std::nullopt;
	const NavImageTile& rec = image_->tiles()[static_cast<std::size_t>(slot)];
	return TileView{ x, z, std::span<const std::uint8_t>(loaded->data, static_cast<std::size_t>(loaded->dataSize)),
		image_->doorsOf(static_cast<std::uint32_t>(slot)), static_cast<int>(rec.fullLinks), versionOf(x, z, false) };
}

void NavMesh::forEachTileMerged(const std::function<void(const TileView&)>& fn) const
{
	// The image's live tiles in (z, x) order (ORDR) against the owned ones (tiles_, sorted): a merge.
	const std::span<const std::uint32_t> order = image_->order();
	std::size_t o = 0;
	const auto liveSlot = [&](std::size_t at) -> long
	{
		return imageSlotOf(std::as_const(*mesh_).getTile(static_cast<int>(order[at])));
	};
	const auto skipDead = [&]() { while (o < order.size() && liveSlot(o) < 0) ++o; };
	skipDead();
	std::size_t t = 0;
	while (o < order.size() || t < tiles_.size())
	{
		bool image = o < order.size();
		if (image && t < tiles_.size())
		{
			const NavImageTile& rec = image_->tiles()[order[o]];
			image = TileCoord{ rec.x, rec.z } < TileCoord{ tiles_[t].x, tiles_[t].z };
		}
		if (!image)
		{
			fn(viewOf(tiles_[t++]));
			continue;
		}
		const std::uint32_t slot = order[o++];
		const NavImageTile& rec = image_->tiles()[slot];
		const dtMeshTile* loaded = std::as_const(*mesh_).getTile(static_cast<int>(slot));
		fn(TileView{ rec.x, rec.z, std::span<const std::uint8_t>(loaded->data, static_cast<std::size_t>(loaded->dataSize)), image_->doorsOf(slot),
			static_cast<int>(rec.fullLinks), versionOf(rec.x, rec.z, false) });
		skipDead();
	}
}

BakedTile& NavMesh::promoteImageTile(const dtMeshTile* loaded, long slot)
{
	const NavImageTile& rec = image_->tiles()[static_cast<std::size_t>(slot)];
	const std::span<const DoorPoly> doors = image_->doorsOf(static_cast<std::uint32_t>(slot));
	BakedTile owned{ rec.x, rec.z, std::vector<std::uint8_t>(loaded->data, loaded->data + loaded->dataSize),
		std::vector<DoorPoly>(doors.begin(), doors.end()), static_cast<int>(rec.fullLinks), rec.version };
	const auto at = std::lower_bound(tiles_.begin(), tiles_.end(), TileCoord{ rec.x, rec.z },
		[](const BakedTile& t, const TileCoord& c) { return TileCoord{ t.x, t.z } < c; });
	--imageLive_;
	return *tiles_.insert(at, std::move(owned));
}

void NavMesh::settleBulk()
{
	bulkDirty_ = false;
	std::sort(tiles_.begin(), tiles_.end(), [](const BakedTile& a, const BakedTile& b)
		{ return TileCoord{ a.x, a.z } < TileCoord{ b.x, b.z }; });
	std::vector<TileCoord> touched;
	if (shareTileData_)
	{
		// regrowLinks widens each seed to its 3 x 3 block; the seeds are the dry pools, not every tile the load added.
		touched.clear();
		for (const BakedTile& tile : tiles_)
			if (tile.fullLinks != 0)
				if (const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(tile.x, tile.z, 0); loaded != nullptr && loaded->linksFreeList == DT_NULL_LINK)
					touched.push_back({ tile.x, tile.z });
		regrowLinks(touched);
	}
	countPolys();
	indexDoors();
}

void NavMesh::endBulk()
{
	bulk_ = false;
	if (bulkDirty_)
		settleBulk();
}

void NavMesh::countPolys()
{
	polyCount_ = 0;
	for (const BakedTile& tile : tiles_)
		polyCount_ += mesh_->getTileAt(tile.x, tile.z, 0)->header->polyCount;
}

void NavMesh::replaceTiles(const std::vector<TileCoord>& removed, std::vector<BakedTile> added)
{
	// A bulk load only adds and settles once at endBulk: the incremental bookkeeping is for the edits outside it. A mesh with an image has no
	// whole-mesh settle to wait for (its tiles are not in tiles_), so it always keeps its books per call.
	const bool deferred = bulk_ && image_ == nullptr;
	const bool incremental = !deferred;
	std::set<TileCoord> leaving;
	std::set<DoorKey> touchedDoors;
	std::vector<dtPolyRef> fresh;
	// The version a coordinate had before this call, for the log's first step (a tile with no log has its own version: 2 from a bulk load, the image's).
	std::map<TileCoord, std::uint32_t> before;
	std::set<TileCoord> implicit; // bulk-loaded tiles on a coordinate nothing has used: version 2 by itself, no log node
	const auto noteBefore = [&](TileCoord at)
	{
		if (!before.contains(at))
			before[at] = versionOf(at.x, at.z, bulk_ && bulkDirty_);
	};
	const auto drop = [&](TileCoord at)
	{
		const dtTileRef ref = mesh_->getTileRefAt(at.x, at.z, 0);
		if (ref == 0)
			return;
		const dtMeshTile* loaded = std::as_const(*mesh_).getTileByRef(ref);
		if (incremental)
		{
			polyCount_ -= loaded->header->polyCount;
			if (const std::optional<TileView> old = tileView(at.x, at.z))
				dropTileDoors(at.x, at.z, old->doors, touchedDoors);
		}
		if (imageSlotOf(loaded) >= 0)
			--imageLive_;
		mesh_->removeTile(ref, nullptr, nullptr);
		leaving.insert(at);
	};
	// Only a tile that was there or comes in is a change (a removal of nothing is not).
	std::vector<TileCoord> touched;
	for (const TileCoord& at : removed)
	{
		noteBefore(at);
		drop(at);
		if (leaving.count(at) != 0)
			touched.push_back(at);
	}
	for (const BakedTile& tile : added)
	{
		const TileCoord at{ tile.x, tile.z };
		touched.push_back(at);
		if (bulk_ && mesh_->getTileRefAt(at.x, at.z, 0) == 0 && !before.contains(at) && !tileLogs_.contains({ at.x, at.z }))
			implicit.insert(at);
		else
			noteBefore(at);
		drop(at);
	}
	if (!leaving.empty())
	{
		// One pass for every tile that leaves (the whole world is some 1.3 M tiles: a search per tile is quadratic).
		tiles_.erase(std::remove_if(tiles_.begin(), tiles_.end(),
			[&](const BakedTile& t) { return leaving.count({ t.x, t.z }) != 0; }), tiles_.end());
	}
	const auto byCoord = [](const BakedTile& a, const BakedTile& b) { return TileCoord{ a.x, a.z } < TileCoord{ b.x, b.z }; };
	const std::size_t keptCount = tiles_.size();
	std::vector<TileCoord> addedAt;
	for (BakedTile& tile : added)
	{
		addedAt.push_back({ tile.x, tile.z });
		addToDetour(*mesh_, tile, shareTileData_);
		tile.version = implicit.contains({ tile.x, tile.z }) ? 2u : 1u;
		tiles_.push_back(std::move(tile));
	}
	if (deferred)
	{
		// A bulk load (beginBulk) adds region after region: the sort, the link regrow, the polygon count and the door index each walk
		// the whole mesh, so they wait for endBulk (once, not once per region).
		bulkDirty_ = true;
	} else {
		// tiles_ was sorted: sort the new ones and merge, no sort of the whole mesh.
		const auto mid = tiles_.begin() + static_cast<std::ptrdiff_t>(keptCount);
		std::sort(mid, tiles_.end(), byCoord);
		std::inplace_merge(tiles_.begin(), mid, tiles_.end(), byCoord);
		for (const TileCoord& at : addedAt)
		{
			const BakedTile* now = tile(at.x, at.z);
			polyCount_ += std::as_const(*mesh_).getTileAt(at.x, at.z, 0)->header->polyCount;
			addTileDoors(now->x, now->z, now->doors, fresh, touchedDoors);
		}
		if (shareTileData_)
			regrowLinks(touched, &fresh);
		orderDoors(touchedDoors);
		paintDoors(&fresh);
	}
	// A rebuilt tile is a whole new tile: one version step, and no patch chain across it.
	revision_ = nextRevision();
	geometryRevision_ = revision_;
	for (const TileCoord& at : touched)
	{
		noteChange(at);
		if (implicit.contains(at))
			continue; // a bulk load's fresh tile: version 2 without a node (only tiles changed since the load keep a log)
		const auto [node, isNew] = tileLogs_.try_emplace({ at.x, at.z });
		if (isNew)
			node->second.version = before.at(at);
		++node->second.version;
		node->second.patches.clear();
	}
}

// A trimmed tile whose link pool ran dry (Detour drops a link silently when allocLink fails) goes back to its full pool and is added again; adding it
// again rebuilds the links of its neighbours, so they are checked in turn. A pool not dry now never failed: slots are only ever taken from the free list.
void NavMesh::regrowLinks(const std::vector<TileCoord>& touched, std::vector<dtPolyRef>* repainted)
{
	std::vector<TileCoord> work;
	std::set<DoorKey> regrown;
	for (const TileCoord& at : touched)
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				work.push_back({ at.x + dx, at.z + dz });
	while (!work.empty())
	{
		const TileCoord at = work.back();
		work.pop_back();
		const dtMeshTile* loaded = std::as_const(*mesh_).getTileAt(at.x, at.z, 0);
		if (loaded == nullptr || loaded->linksFreeList != DT_NULL_LINK)
			continue;
		auto found = std::lower_bound(tiles_.begin(), tiles_.end(), at,
			[](const BakedTile& t, const TileCoord& c) { return TileCoord{ t.x, t.z } < c; });
		if (found != tiles_.end() && found->x == at.x && found->z == at.z)
		{
			if (found->fullLinks == 0)
				continue;
		} else {
			// Not owned: a tile of the image with a dry pool becomes an owned one first (a copy of its bytes, the record's full pool size).
			const long slot = imageSlotOf(loaded);
			if (slot < 0 || image_->tiles()[static_cast<std::size_t>(slot)].fullLinks == 0)
				continue;
			found = tiles_.begin() + (&promoteImageTile(loaded, slot) - tiles_.data());
		}
		std::set<DoorKey> doors; // a re-added tile has a new salt: its door refs are renewed (an incremental caller passes `repainted`)
		if (repainted != nullptr)
			dropTileDoors(found->x, found->z, found->doors, doors);
		mesh_->removeTile(mesh_->getTileRefAt(at.x, at.z, 0), nullptr, nullptr);
		resizeLinks(found->data, found->fullLinks);
		found->fullLinks = 0;
		if (dtStatusFailed(mesh_->addTile(found->data.data(), static_cast<int>(found->data.size()), 0, 0, nullptr)))
			throw kworld::Error("dtNavMesh::addTile failed");
		if (repainted != nullptr)
		{
			addTileDoors(found->x, found->z, found->doors, *repainted, doors);
			regrown.insert(doors.begin(), doors.end());
		}
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				work.push_back({ at.x + dx, at.z + dz });
	}
	if (repainted != nullptr)
		orderDoors(regrown);
}

NavMesh NavMesh::loadRegion(const std::string& dir, int rx, int rz, int margin)
{
	constexpr int kRegionTiles = kRegionZones * kTilesPerZone;
	constexpr int kRegions = kworld::kZoneCellsPerAxis / kRegionZones;
	std::vector<std::string> paths;
	for (int z = std::max(rz - 1, 0); z <= std::min(rz + 1, kRegions - 1); ++z)
		for (int x = std::max(rx - 1, 0); x <= std::min(rx + 1, kRegions - 1); ++x)
			if (std::string path = dir + "/" + regionFileName(x, z); std::ifstream(path).good())
				paths.push_back(std::move(path));
	return load(paths, { rx * kRegionTiles - margin, rz * kRegionTiles - margin, (rx + 1) * kRegionTiles + margin - 1,
		(rz + 1) * kRegionTiles + margin - 1 });
}

std::size_t NavMesh::prune(const std::vector<Point>& seeds, const Point& reach, bool keepWindowEdge)
{
	if (image_ != nullptr)
		throw kworld::Error("NavMesh::prune on a mesh with an image");
	const dtNavMesh& nav = *mesh_;
	const auto refOf = [&](const dtMeshTile* tile, int poly) { return nav.getPolyRefBase(tile) | static_cast<dtPolyRef>(poly); };
	for (const BakedTile& baked : tiles_)
	{
		const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
		for (int p = 0; p < tile->header->polyCount; ++p)
			if (tile->polys[p].flags == 0)
				mesh_->setPolyFlags(refOf(tile, p), areaFlag(static_cast<Area>(tile->polys[p].getArea())));
	}

	std::unique_ptr<dtNavMeshQuery, void (*)(dtNavMeshQuery*)> query(dtAllocNavMeshQuery(), dtFreeNavMeshQuery);
	if (dtStatusFailed(query->init(&nav, 64)))
		throw kworld::Error("dtNavMeshQuery::init failed");
	std::vector<dtPolyRef> roots;
	for (const Point& seed : seeds)
	{
		dtPolyRef ref;
		Point on;
		if (snapToMesh(*query, groundForQuery(), seed, reach, ref, on))
			roots.push_back(ref);
	}
	return cutUnreached(std::move(roots), keepWindowEdge);
}

std::size_t NavMesh::pruneFrom(const std::function<bool(int, int, int)>& root, bool keepWindowEdge)
{
	if (image_ != nullptr)
		throw kworld::Error("NavMesh::pruneFrom on a mesh with an image");
	std::vector<dtPolyRef> roots;
	for (const BakedTile& baked : tiles_)
	{
		const dtMeshTile* tile = mesh_->getTileAt(baked.x, baked.z, 0);
		for (int p = 0; p < tile->header->polyCount; ++p)
			if (root(baked.x, baked.z, p))
				roots.push_back(mesh_->getPolyRefBase(tile) | static_cast<dtPolyRef>(p));
	}
	return cutUnreached(std::move(roots), keepWindowEdge);
}

std::size_t NavMesh::cutUnreached(std::vector<dtPolyRef> roots, bool keepWindowEdge)
{
	const dtNavMesh& nav = *mesh_;
	const auto refOf = [&](const dtMeshTile* tile, int poly) { return nav.getPolyRefBase(tile) | static_cast<dtPolyRef>(poly); };
	std::set<dtPolyRef> reached;
	std::vector<dtPolyRef> stack;
	if (keepWindowEdge)
	{
		// Detour portal sides: 0 = x+, 2 = z+, 4 = x-, 6 = z-.
		static constexpr int kSideX[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
		static constexpr int kSideZ[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
		for (const BakedTile& baked : tiles_)
		{
			const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
			for (int p = 0; p < tile->header->polyCount; ++p)
				for (int e = 0; e < tile->polys[p].vertCount; ++e)
				{
					const unsigned short neighbour = tile->polys[p].neis[e];
					if ((neighbour & DT_EXT_LINK) == 0)
						continue;
					const int side = neighbour & 7;
					const int nx = baked.x + kSideX[side];
					const int nz = baked.z + kSideZ[side];
					if (nx < config_.window.x0 || nx > config_.window.x1 || nz < config_.window.z0 || nz > config_.window.z1)
						roots.push_back(refOf(tile, p));
				}
		}
	}
	for (const dtPolyRef ref : roots)
	{
		if (!reached.insert(ref).second)
			continue;
		stack.push_back(ref);
		while (!stack.empty())
		{
			const dtMeshTile* here = nullptr;
			const dtPoly* poly = nullptr;
			nav.getTileAndPolyByRefUnsafe(stack.back(), &here, &poly);
			stack.pop_back();
			for (unsigned int link = poly->firstLink; link != DT_NULL_LINK; link = here->links[link].next)
				if (reached.insert(here->links[link].ref).second)
					stack.push_back(here->links[link].ref);
		}
	}

	std::size_t cut = 0;
	for (BakedTile& baked : tiles_)
	{
		const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
		const std::ptrdiff_t polys = reinterpret_cast<const unsigned char*>(tile->polys) - tile->data;
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPolyRef ref = refOf(tile, p);
			if (doorOfRef_.contains(ref))
				continue;
			if (!reached.contains(ref))
			{
				mesh_->setPolyFlags(ref, 0);
				++cut;
			}
			unsigned char* at = baked.data.data() + polys + static_cast<std::ptrdiff_t>(p) * static_cast<std::ptrdiff_t>(sizeof(dtPoly));
			std::memcpy(at + offsetof(dtPoly, flags), &tile->polys[p].flags, sizeof(tile->polys[p].flags));
		}
	}
	return cut;
}

void NavMesh::save(const std::string& path) const
{
	if (image_ == nullptr)
	{
		writeTiles(path, config_, tiles_);
		return;
	}
	std::vector<BakedTile> all;
	all.reserve(tileCount());
	forEachTile([&](const TileView& view) { all.push_back(view.copy()); });
	writeTiles(path, config_, all);
}

void NavMesh::writeTiles(const std::string& path, const NavConfig& config, const std::vector<BakedTile>& tiles)
{
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(kMagic, sizeof(kMagic));
	put<std::uint32_t>(out, kCacheVersion);
	put<std::uint32_t>(out, DT_NAVMESH_VERSION);
	put(out, config.cellSize);
	put(out, config.cellHeight);
	put(out, config.agentHeight);
	put(out, config.agentRadius);
	put(out, config.agentClimb);
	put(out, config.agentMaxSlope);
	put(out, config.tileSize);
	put(out, config.waterLevel);
	put(out, config.wadeDepth);
	put(out, config.swimDepth);
	put(out, config.originX);
	put(out, config.originZ);
	put<std::int32_t>(out, config.tilesX);
	put<std::int32_t>(out, config.tilesZ);
	put<std::int32_t>(out, config.window.x0);
	put<std::int32_t>(out, config.window.z0);
	put<std::int32_t>(out, config.window.x1);
	put<std::int32_t>(out, config.window.z1);
	put<std::uint8_t>(out, config.groundAtW ? 1 : 0);
	put<std::uint32_t>(out, static_cast<std::uint32_t>(config.groundMap.size()));
	out.write(config.groundMap.data(), static_cast<std::streamsize>(config.groundMap.size()));
	put<std::uint32_t>(out, static_cast<std::uint32_t>(tiles.size()));
	const TileTemplate tmpl = tiles.empty() ? TileTemplate{} : tileTemplateOf(tiles.front().data, kCodecCellHeight);
	put(out, tmpl.walkableHeight);
	put(out, tmpl.walkableRadius);
	put(out, tmpl.walkableClimb);
	put(out, tmpl.bvQuantFactor);
	put(out, tmpl.cellHeight);
	std::vector<std::uint8_t> packed;
	for (const BakedTile& tile : tiles)
	{
		put<std::int32_t>(out, tile.x);
		put<std::int32_t>(out, tile.z);
		packed.clear();
		encodeTile(tile.data, tmpl, packed);
		put<std::uint32_t>(out, static_cast<std::uint32_t>(packed.size()));
		out.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
		put<std::uint32_t>(out, static_cast<std::uint32_t>(tile.doors.size()));
		for (const DoorPoly& door : tile.doors)
		{
			put(out, door.poly);
			put(out, door.door);
		}
	}
	if (!out)
		throw kworld::Error("cannot write " + path);
}

NavMesh NavMesh::load(const std::string& path)
{
	return load(std::vector<std::string>{ path }, { 0, 0, std::numeric_limits<int>::max(), std::numeric_limits<int>::max() });
}

NavMesh NavMesh::load(const std::vector<std::string>& paths, const TileRect& keep)
{
	NavConfig merged;
	std::vector<BakedTile> kept = readTiles(paths, keep, merged);
	return fromTiles(merged, std::move(kept));
}

std::vector<BakedTile> NavMesh::readTiles(const std::vector<std::string>& paths, const TileRect& keep, NavConfig& merged)
{
	merged = NavConfig{};
	std::vector<BakedTile> kept;
	for (const std::string& path : paths)
	{
		std::ifstream in(path, std::ios::binary);
		if (!in)
			throw kworld::Error("cannot open " + path);
		char magic[4];
		in.read(magic, sizeof(magic));
		if (!in || std::memcmp(magic, kMagic, sizeof(kMagic)) != 0)
			throw kworld::Error("not a navmesh cache: " + path);
		const auto version = get<std::uint32_t>(in);
		if (version != kCacheVersion && version != 5 && version != 4 && version != 3)
			throw kworld::Error("unsupported navmesh cache version");
		if (get<std::uint32_t>(in) != DT_NAVMESH_VERSION)
			throw kworld::Error("navmesh cache was baked with another Detour tile version");

		NavConfig config;
		config.cellSize = get<float>(in);
		config.cellHeight = get<float>(in);
		config.agentHeight = get<float>(in);
		config.agentRadius = get<float>(in);
		config.agentClimb = get<float>(in);
		config.agentMaxSlope = get<float>(in);
		config.tileSize = get<float>(in);
		config.waterLevel = get<float>(in);
		config.wadeDepth = get<float>(in);
		config.swimDepth = get<float>(in);
		config.originX = get<double>(in);
		config.originZ = get<double>(in);
		config.tilesX = get<std::int32_t>(in);
		config.tilesZ = get<std::int32_t>(in);
		config.window = { get<std::int32_t>(in), get<std::int32_t>(in), get<std::int32_t>(in), get<std::int32_t>(in) };
		if (version >= 6)
		{
			config.groundAtW = get<std::uint8_t>(in) != 0;
			const auto mapLength = get<std::uint32_t>(in);
			if (mapLength > 4096)
				throw kworld::Error("navmesh cache has a bad heightmap name: " + path);
			config.groundMap.resize(mapLength);
			in.read(config.groundMap.data(), mapLength);
		}
		const auto count = get<std::uint32_t>(in);
		TileTemplate tmpl;
		if (version >= 5)
		{
			tmpl.walkableHeight = get<float>(in);
			tmpl.walkableRadius = get<float>(in);
			tmpl.walkableClimb = get<float>(in);
			tmpl.bvQuantFactor = get<float>(in);
			tmpl.cellHeight = get<float>(in);
		}
		if (config.tilesX <= 0 || config.tilesZ <= 0 || config.window.empty() || config.window.x0 < 0
			|| config.window.z0 < 0 || config.window.x1 >= config.tilesX || config.window.z1 >= config.tilesZ
			|| count > static_cast<std::uint64_t>(config.window.area()))
			throw kworld::Error("navmesh cache has an impossible tile grid");

		const TileRect window = config.window;
		if (&path == &paths.front())
			merged = config;
		else
		{
			config.window = merged.window;
			if (!(config == merged))
				throw kworld::Error("navmesh caches differ in grid or agent parameters");
			merged.window = { std::min(merged.window.x0, window.x0), std::min(merged.window.z0, window.z0),
				std::max(merged.window.x1, window.x1), std::max(merged.window.z1, window.z1) };
		}

		for (std::uint32_t i = 0; i < count; ++i)
		{
			BakedTile tile;
			tile.x = get<std::int32_t>(in);
			tile.z = get<std::int32_t>(in);
			const auto size = get<std::uint32_t>(in);
			if (!window.contains(tile.x, tile.z) || size < (version >= 5 ? 1u : sizeof(dtMeshHeader)) || size > (64u << 20))
				throw kworld::Error("navmesh cache has a bad tile record");
			const bool wanted = keep.contains(tile.x, tile.z);
			if (wanted)
			{
				tile.data.resize(size);
				in.read(reinterpret_cast<char*>(tile.data.data()), size);
				if (in && version >= 5)
				{
					std::vector<std::uint8_t> blob;
					if (!decodeTile(tile.data.data(), size, tmpl, blob))
						throw kworld::Error("navmesh cache tile " + std::to_string(tile.x) + " " + std::to_string(tile.z) + " does not decode: " + path);
					tile.data = std::move(blob);
				}
				if (in && !normalizeTileLayout(tile.data))
					throw kworld::Error("navmesh cache tile " + std::to_string(tile.x) + " " + std::to_string(tile.z) + " matches no Detour tile layout: " + path);
			} else {
				in.seekg(size, std::ios::cur);
			}
			if (version >= 4)
			{
				const auto doorCount = get<std::uint32_t>(in);
				if (doorCount > static_cast<std::uint32_t>(kMaxPolysPerTile))
					throw kworld::Error("navmesh cache has a bad door list");
				for (std::uint32_t d = 0; d < doorCount; ++d)
				{
					DoorPoly door;
					door.poly = get<std::uint16_t>(in);
					door.door = get<DoorKey>(in);
					tile.doors.push_back(door);
				}
			}
			if (wanted)
				kept.push_back(std::move(tile));
			if (!in)
				throw kworld::Error("navmesh cache is truncated");
		}
	}
	merged.window = { std::max(merged.window.x0, keep.x0), std::max(merged.window.z0, keep.z0),
		std::min(merged.window.x1, keep.x1), std::min(merged.window.z1, keep.z1) };
	std::sort(kept.begin(), kept.end(), [](const BakedTile& a, const BakedTile& b)
		{ return TileCoord{ a.x, a.z } < TileCoord{ b.x, b.z }; });
	return kept;
}

namespace {

// Query-time clearance (docs/formats/NAVMESH_CACHE.md "Clearance"; kinspect findings/navmesh_runtime_spec.md §3). The
// original bakes with no erosion and applies each traveller's radius r when it plans: a portal is crossed only where r
// fits, the start is pushed off the walls by r + 0.1 Havok, the goal by r + 0.05, the straight path's corners by r + 0.5.
constexpr float kStartPush = 1.0f;
constexpr float kGoalPush = 0.5f;
constexpr float kStraightGoal = 10.0f; // the shortcut's goal tolerance: 1.0 Havok (rwh.144 DAT_14167c308)
constexpr float kCornerPush = 5.0f;
constexpr float kShrinkShare = 0.5f; // shrunkFunnel moves a portal end inward by at most this share of the portal's width
constexpr float kBodyHop = 4.0f; // walkLeg's hop for a body
constexpr float kWallMargin = 0.5f; // walkLeg's ray: how far inside a border edge it must cross it
constexpr float kWallNear = 2.0f; // walkLeg's ray: a wall nearer than this to the start is left to the walk
constexpr int kProbeHops = 4; // walkLeg's probe: the hops before a ray's wall that the walk starts from
constexpr int kSeamResumes = 6; // straightWalk: how many seam stops its corridor ray resumes from
constexpr float kLevelTolerance = 6.0f; // walkLeg: how far a body's leg may end off its goal's height, and a side line run off the middle line's
constexpr float kDoorClutter = 20.0f; // route corners this near a door's middle are replaced by its run-in points
constexpr float kDoorRunIn = 8.0f; // the run-in point each side of a door's middle
constexpr float kDoorBesideRange = 4.5f; // a route with both ends on one side of the door's plane is through it only when an end is nearer its middle than this
constexpr float kDoorLocalRange = 12.0f; // ... and the other end is farther than this (a move within the door's own neighbourhood is not)
constexpr float kDoorMiddleSlack = 1.0f; // a route passing a door's centroid nearer than this is left as it is
// A portal fits when some point on it lies r from every wall; points are tried this far apart, the middle first.
constexpr float kClearanceStep = 0.5f;
constexpr int kClearanceSamples = 32;
constexpr float kHeuristicScale = 0.999f; // Detour's H_SCALE
// The fail-fast budget of a clearance search (NavQuery::findPath; NAVMESH_CACHE.md "Clearance"). A radius that fits
// nowhere explores the whole connected set before it proves so (385 ms on the Hub at radius 30); the budget stops it
// at about 40 ms (measured, 2,400 nodes on the Hub's shipped native mesh). Two things keep long routes from running into
// it. The search is skipped when the radius-0 probe's own corridor already lets the radius through (corridorFits). And
// the budget is also kClearanceProbeScale times the nodes the probe used, so a long way round a narrow gap gets room in
// proportion: the Hub to the low ground SW of the copper deposit ran out of 2,400 and answered no_route (client, task U).
// The cost: a hopeless long pair (8 km, the soak) takes up to ~160 ms instead of ~40 ms. A search that runs out says
// OutOfNodes, never a silent shorter walk.
constexpr int kClearanceNodes = 2400;
constexpr int kClearanceProbeScale = 4;
// A probe that reached the goal and the clearance components that join the two ends mean the search will arrive: only its length is open. Then the
// budget is this, not the fail-fast one (k16.8.56: the Great Desert south of Heft, a 4.4 km way round a canyon that the shipped mesh also walks, took
// ~4,800 of our polygons at radius 4 and was refused at 2,400; the shipped route's lengths match ours within 2 %).
constexpr int kClearanceReachableNodes = 16384;
// Routes with TravelFilter::straighten whose ends are closer than kRefineRange xz (k16.6.16): the clearance search places its nodes on the way
// (clearanceCorridor `onTheWay`), and a probe corridor that fits is also checked for a detour when its pulled-tight path is
// over kRefineRatio times the distance (the corner push adds more after). A long walk keeps Detour's node placement and the
// probe's speed (the soak's mean doubled with it).
constexpr float kRefineRange = 300.0f;
constexpr float kRefineRatio = 1.02f;
// A band start's route longer than this (times the xz distance, plus the slack) is planned again from the start's own polygon.
constexpr double kBandDetour = 1.3;
constexpr double kBandSlack = 1.0;
constexpr double kBandSaving = 0.9; // ... and replaces it only when it walks at most this share of it (a long way round a building is not a detour)
constexpr float kBandCut = 0.5f; // the own-polygon route may come this much nearer a wall than the body's own spot (or r)

// What one portal is known to let through: every radius up to `passes`, none from `fails` on.
struct PortalClearance
{
	float passes = 0.0f;
	float fails = std::numeric_limits<float>::infinity();
};

using ClearanceMap = std::unordered_map<std::uint64_t, PortalClearance>; // key: polygon ref << 32 | link index

// Walls are geometric: an edge with no neighbour, whatever the areas on either side.
dtQueryFilter wallFilter()
{
	dtQueryFilter walls;
	walls.setIncludeFlags(0xffff);
	walls.setExcludeFlags(0);
	return walls;
}

// The stretch of `poly`'s edge that `link` crosses (Detour's getPortalPoints, which is private).
void portalOf(const dtMeshTile& tile, const dtPoly& poly, const dtLink& link, float* left, float* right)
{
	const float* a = &tile.verts[poly.verts[link.edge] * 3];
	const float* b = &tile.verts[poly.verts[(link.edge + 1) % poly.vertCount] * 3];
	dtVcopy(left, a);
	dtVcopy(right, b);
	if (link.side != 0xff && (link.bmin != 0 || link.bmax != 255))
	{
		dtVlerp(left, a, b, link.bmin / 255.0f);
		dtVlerp(right, a, b, link.bmax / 255.0f);
	}
}

// Whether a body of `radius` fits the portal: some sample of it has no wall within the radius. A pure function of the geometry.
bool portalFits(const dtNavMeshQuery& query, dtPolyRef ref, const float* left, const float* right, float radius)
{
	const dtQueryFilter walls = wallFilter();
	const int samples = std::clamp(static_cast<int>(dtVdist2D(left, right) / kClearanceStep), 1, kClearanceSamples);
	for (int k = 0; k <= 2 * samples; ++k)
	{
		const int i = samples / 2 + ((k & 1) != 0 ? (k + 1) / 2 : -(k / 2));
		if (i < 0 || i >= samples)
			continue;
		float at[3];
		dtVlerp(at, left, right, (static_cast<float>(i) + 0.5f) / static_cast<float>(samples));
		float hit = 0.0f;
		float hitPos[3];
		float hitNormal[3];
		if (!dtStatusFailed(query.findDistanceToWall(ref, at, radius, &walls, &hit, hitPos, hitNormal)) && hit >= radius)
			return true;
	}
	return false;
}

bool fits(const dtNavMeshQuery& query, ClearanceMap& cache, dtPolyRef ref, unsigned link, const float* left,
	const float* right, float radius)
{
	PortalClearance& known = cache[static_cast<std::uint64_t>(ref) << 32 | link];
	if (radius <= known.passes)
		return true;
	if (radius >= known.fails)
		return false;
	if (portalFits(query, ref, left, right, radius))
	{
		known.passes = radius;
		return true;
	}
	known.fails = radius;
	return false;
}

// Whether every portal of the corridor `polys` (start to end) lets `radius` through. Two polygons can share more than one
// link (a tile border split), so a step passes when any link between them fits, as the clearance A* would take it.
bool corridorFits(const dtNavMeshQuery& query, ClearanceMap& cache, const std::vector<dtPolyRef>& polys, int count,
	float radius, dtPolyRef endRef, bool exemptFirst)
{
	const dtNavMesh& nav = *query.getAttachedNavMesh();
	for (int k = 0; k + 1 < count; ++k)
	{
		const dtPolyRef from = polys[static_cast<std::size_t>(k)];
		const dtPolyRef to = polys[static_cast<std::size_t>(k + 1)];
		if (to == endRef || (k == 0 && exemptFirst))
			continue; // the last hop into the goal is exempt, as in clearanceCorridor; so is the first out of a narrow start
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(from, &tile, &poly);
		bool crossed = false;
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK && !crossed; i = tile->links[i].next)
		{
			const dtLink& link = tile->links[i];
			if (link.ref != to)
				continue;
			float left[3];
			float right[3];
			portalOf(*tile, *poly, link, left, right);
			crossed = fits(query, cache, from, i, left, right, radius);
		}
		if (!crossed)
			return false;
	}
	return true;
}

// Takes the corridor straight over open ground (kenshi-ffmi.144). Detour scores its nodes at portal middles, so on a mesh with fine polygons along a
// wall the search keeps to the wall where a straight line over the open ground beside it is shorter (Hub, -50574,2712 -> -50767,2425: 429 u for
// 378, the corner at a building's end 70 u off the line). From each corner of the pulled path, a ray over the polygons to a later corner (the
// farthest first, at most kSpliceReach on) that reaches it replaces the corridor between them, when every polygon on the ray is plain ground
// (the cheapest area, no door: the costs can only fall) and every new portal lets the body through (corridorFits). Detour's
// dtPathCorridor::optimizePathVisibility does the same for a walker on the move. The corridor's ends stay.
constexpr int kSpliceReach = 12;
constexpr int kSpliceMax = 8;
void spliceVisible(const dtNavMeshQuery& query, ClearanceMap& cache, std::vector<dtPolyRef>& polys, int& count, const Point& start,
	const Point& end, const dtQueryFilter& filter, const TravelFilter& travel, dtPolyRef endRef, bool exemptFirst)
{
	const dtNavMesh& nav = *query.getAttachedNavMesh();
	const float plain = travel.cost[static_cast<std::size_t>(Area::Land)];
	std::vector<float> corners(3ull * kMaxPathPolys);
	std::vector<dtPolyRef> cornerRefs(kMaxPathPolys);
	std::vector<dtPolyRef> ray(kMaxPathPolys);
	std::vector<dtPolyRef> spliced;
	for (int spliceCount = 0; spliceCount < kSpliceMax;)
	{
		int cornerCount = 0;
		if (dtStatusFailed(query.findStraightPath(start.data(), end.data(), polys.data(), count, corners.data(), nullptr, cornerRefs.data(),
				&cornerCount, kMaxPathPolys)) || cornerCount < 3)
			return;
		// the corridor index of each corner's polygon (the end's is the last), -1 when it is not on the corridor
		const auto indexOf = [&](int corner, int from)
		{
			const dtPolyRef ref = corner == cornerCount - 1 ? polys[static_cast<std::size_t>(count - 1)] : cornerRefs[static_cast<std::size_t>(corner)];
			for (int k = from; k < count; ++k)
				if (polys[static_cast<std::size_t>(k)] == ref)
					return k;
			return -1;
		};
		bool changed = false;
		for (int i = 0; i + 2 < cornerCount && !changed; ++i)
		{
			const int a = i == 0 ? 0 : indexOf(i, 0);
			if (a < 0)
				continue;
			for (int j = std::min(cornerCount - 1, i + kSpliceReach); j >= i + 2 && !changed; --j)
			{
				dtRaycastHit hit{};
				hit.path = ray.data();
				hit.maxPath = static_cast<int>(ray.size());
				const dtStatus status = query.raycast(polys[static_cast<std::size_t>(a)], &corners[3ull * i], &corners[3ull * j], &filter, 0, &hit);
				if (dtStatusFailed(status) || (status & DT_BUFFER_TOO_SMALL) != 0 || hit.t != FLT_MAX || hit.pathCount < 1)
					continue;
				const int c = indexOf(j, a);
				if (c < 0 || hit.path[hit.pathCount - 1] != polys[static_cast<std::size_t>(c)])
					continue;
				bool plainGround = true;
				for (int k = 0; k < hit.pathCount && plainGround; ++k)
				{
					const dtMeshTile* tile = nullptr;
					const dtPoly* poly = nullptr;
					nav.getTileAndPolyByRefUnsafe(hit.path[k], &tile, &poly);
					plainGround = !isDoorArea(poly->getArea()) && travel.cost[poly->getArea()] <= plain
						&& std::find(polys.begin(), polys.begin() + a, hit.path[k]) == polys.begin() + a;
				}
				if (!plainGround)
					continue;
				// the new stretch with one polygon each side, so its joins are checked too
				const int from = std::max(0, a - 1);
				spliced.assign(polys.begin() + from, polys.begin() + a);
				spliced.insert(spliced.end(), hit.path, hit.path + hit.pathCount);
				if (c + 1 < count)
					spliced.push_back(polys[static_cast<std::size_t>(c + 1)]);
				if (!corridorFits(query, cache, spliced, static_cast<int>(spliced.size()), travel.radius, endRef, exemptFirst && from == 0))
					continue;
				spliced.assign(polys.begin(), polys.begin() + a);
				spliced.insert(spliced.end(), hit.path, hit.path + hit.pathCount);
				spliced.insert(spliced.end(), polys.begin() + c + 1, polys.begin() + count);
				if (spliced.size() > polys.size())
					polys.resize(spliced.size());
				std::copy(spliced.begin(), spliced.end(), polys.begin());
				count = static_cast<int>(spliced.size());
				changed = true;
			}
		}
		if (!changed)
			return;
		++spliceCount;
	}
}

// The point of the portal left..right on the shortest way from `from` through it to `to` (xz): where the straight line crosses it, or, with both
// on one side of its line, where the line to `to`'s mirror image crosses it; clamped to the portal. Detour places a node at the portal's middle,
// which on a polygon edge 140 u long sends a 47 u walk to the far side of it and back (k16.6.16); this keeps the node on the way. The plain
// crossing of the line was clamped to the wrong end when the line ran almost along the portal (a tile line beside the start, kenshi-ffmi.144: 22 u
// the wrong way, and the clearance search took the other way round a Hub building, 393 u for 320).
Point crossingOn(const float* left, const float* right, const Point& from, const Point& to)
{
	const float edgeX = right[0] - left[0];
	const float edgeZ = right[2] - left[2];
	const float length2 = edgeX * edgeX + edgeZ * edgeZ;
	float along = 0.5f;
	if (length2 > 1e-12f)
	{
		// the signed distances of the two ends from the portal's line (times its length)
		const float sideFrom = edgeX * (from[2] - left[2]) - edgeZ * (from[0] - left[0]);
		float toX = to[0];
		float toZ = to[2];
		float sideTo = edgeX * (toZ - left[2]) - edgeZ * (toX - left[0]);
		if ((sideFrom > 0.0f) == (sideTo > 0.0f))
		{
			toX += 2.0f * sideTo * edgeZ / length2;
			toZ -= 2.0f * sideTo * edgeX / length2;
			sideTo = -sideTo;
		}
		const float total = sideFrom - sideTo;
		if (std::fabs(total) > 1e-9f)
		{
			const float s = sideFrom / total;
			const float crossX = from[0] + s * (toX - from[0]);
			const float crossZ = from[2] + s * (toZ - from[2]);
			along = std::clamp(((crossX - left[0]) * edgeX + (crossZ - left[2]) * edgeZ) / length2, 0.0f, 1.0f);
		} else {
			along = std::clamp(((from[0] - left[0]) * edgeX + (from[2] - left[2]) * edgeZ) / length2, 0.0f, 1.0f);
		}
	}
	Point at;
	dtVlerp(at.data(), left, right, along);
	return at;
}

// A* over the Detour polygons in Detour's manner (one node per polygon, placed at the middle of the portal it was
// reached through, or with `onTheWay` where the route crosses it: slower on a long search, which expands more nodes),
// skipping the portals `radius` does not fit. `polys` runs from the start to the end, or to the
// node nearest the end when it is out of reach; empty when nothing was searched.
void clearanceCorridor(const dtNavMeshQuery& query, ClearanceMap& cache, dtPolyRef startRef, dtPolyRef endRef,
	const Point& start, const Point& end, const dtQueryFilter& filter, const TravelFilter& travel, int maxNodes,
	std::vector<dtPolyRef>& polys, bool& outOfNodes, bool onTheWay, int& expanded, bool exemptFirst, float squeezeReach)
{
	struct Node
	{
		dtPolyRef ref;
		int parent;
		float g;
		float total;
		Point pos;
		bool closed;
	};
	const dtNavMesh& nav = *query.getAttachedNavMesh();
	const float scale = kHeuristicScale * std::min(1.0f, travel.minCost());
	float dummyT = 0.0f;
	std::vector<Node> nodes{ { startRef, -1, 0.0f, distance(start, end) * scale, start, false } };
	std::unordered_map<dtPolyRef, int> seen{ { startRef, 0 } };
	using Entry = std::pair<float, int>;
	std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
	open.push({ nodes[0].total, 0 });
	int best = 0;
	float bestHeuristic = nodes[0].total;
	outOfNodes = false;
	expanded = 0;
	while (!open.empty())
	{
		const auto [total, at] = open.top();
		open.pop();
		if (nodes[static_cast<std::size_t>(at)].closed || total > nodes[static_cast<std::size_t>(at)].total)
			continue;
		nodes[static_cast<std::size_t>(at)].closed = true;
		++expanded;
		const Node current = nodes[static_cast<std::size_t>(at)];
		if (current.ref == endRef)
		{
			best = at;
			break;
		}
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(current.ref, &tile, &poly);
		const dtPolyRef parentRef = current.parent >= 0 ? nodes[static_cast<std::size_t>(current.parent)].ref : 0;
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
		{
			const dtLink& link = tile->links[i];
			if (link.ref == 0 || link.ref == parentRef)
				continue;
			const dtMeshTile* nextTile = nullptr;
			const dtPoly* nextPoly = nullptr;
			nav.getTileAndPolyByRefUnsafe(link.ref, &nextTile, &nextPoly);
			// dtQueryFilter::passFilter, which the shared library does not export.
			if ((nextPoly->flags & filter.getIncludeFlags()) == 0 || (nextPoly->flags & filter.getExcludeFlags()) != 0)
				continue;
			float left[3];
			float right[3];
			portalOf(*tile, *poly, link, left, right);
			// The last hop into the goal's polygon is exempt: a goal against a wall, on a lip or in a narrow doorway is reached by
			// clamping (the shrunk funnel keeps the corner off the wall), not refused after the whole budget (kenshi-k16.7.62).
			// squeezeReach > 0 (the retry of a refused goal, planPathFrom): the portals that close to the goal are exempt too, so a body
			// squeezes only its last step onto a spot a standing character already holds, never through a gap mid-route; only through wall-band (Area::Edge)
			// polygons, the strip the mesh already calls walkable floor too close to a wall for a body (a bare 7 u pinch between two walls stays shut).
			const bool nearGoal = squeezeReach > 0.0f && (poly->getArea() == static_cast<unsigned char>(Area::Edge) || nextPoly->getArea() == static_cast<unsigned char>(Area::Edge))
				&& dtDistancePtSegSqr2D(end.data(), left, right, dummyT) <= squeezeReach * squeezeReach;
			if (link.ref != endRef && !nearGoal && !(exemptFirst && at == 0) && !fits(query, cache, current.ref, i, left, right, travel.radius))
				continue;
			Point mid;
			if (onTheWay)
				mid = crossingOn(left, right, current.pos, end);
			else
				dtVlerp(mid.data(), left, right, 0.5f);
			float g = current.g + distance(current.pos, mid) * filter.getAreaCost(poly->getArea());
			float heuristic = 0.0f;
			if (link.ref == endRef)
				g += distance(mid, end) * filter.getAreaCost(nextPoly->getArea());
			else
				heuristic = distance(mid, end) * scale;
			int index = 0;
			if (const auto found = seen.find(link.ref); found != seen.end())
			{
				index = found->second;
				Node& node = nodes[static_cast<std::size_t>(index)];
				if (g + heuristic >= node.total)
					continue;
				node = { link.ref, at, g, g + heuristic, mid, false };
			} else {
				if (static_cast<int>(nodes.size()) >= maxNodes)
				{
					outOfNodes = true;
					continue;
				}
				index = static_cast<int>(nodes.size());
				nodes.push_back({ link.ref, at, g, g + heuristic, mid, false });
				seen.emplace(link.ref, index);
			}
			open.push({ g + heuristic, index });
			if (heuristic < bestHeuristic)
			{
				bestHeuristic = heuristic;
				best = index;
			}
		}
	}
	polys.clear();
	for (int at = best; at >= 0; at = nodes[static_cast<std::size_t>(at)].parent)
		polys.push_back(nodes[static_cast<std::size_t>(at)].ref);
	std::reverse(polys.begin(), polys.end());
}

// Moves `point` (on `ref`) over the surface until it is `distance` from every wall, or as far as a few steps get it.
void pushOffWalls(const dtNavMeshQuery& query, const GroundHeights* ground, dtPolyRef& ref, Point& point, float distance, const dtQueryFilter& filter)
{
	const dtQueryFilter walls = wallFilter();
	for (int round = 0; round < 4; ++round)
	{
		float hit = 0.0f;
		float hitPos[3];
		float hitNormal[3];
		if (dtStatusFailed(query.findDistanceToWall(ref, point.data(), distance, &walls, &hit, hitPos, hitNormal))
			|| hit >= distance)
			return;
		float away[2] = { point[0] - hitPos[0], point[2] - hitPos[2] };
		float length = std::hypot(away[0], away[1]);
		if (length < 1e-3f)
		{
			// On the wall itself: head for the middle of the polygon instead.
			const dtMeshTile* tile = nullptr;
			const dtPoly* poly = nullptr;
			query.getAttachedNavMesh()->getTileAndPolyByRefUnsafe(ref, &tile, &poly);
			float centre[3] = { 0.0f, 0.0f, 0.0f };
			for (int v = 0; v < poly->vertCount; ++v)
				dtVadd(centre, centre, &tile->verts[poly->verts[v] * 3]);
			away[0] = centre[0] / poly->vertCount - point[0];
			away[1] = centre[2] / poly->vertCount - point[2];
			length = std::hypot(away[0], away[1]);
			if (length < 1e-3f)
				return;
		}
		const float push = distance - hit;
		const Point target{ point[0] + away[0] / length * push, point[1], point[2] + away[1] / length * push };
		Point moved;
		std::array<dtPolyRef, 16> visited;
		int count = 0;
		if (dtStatusFailed(query.moveAlongSurface(ref, point.data(), target.data(), &filter, moved.data(), visited.data(),
				&count, static_cast<int>(visited.size()))) || count == 0)
			return;
		ref = visited[static_cast<std::size_t>(count - 1)];
		polyHeight(query, ground, ref, moved.data(), &moved[1]);
		if (std::hypot(moved[0] - point[0], moved[2] - point[2]) < 1e-3f)
			return;
		point = moved;
	}
}

// The corridor's portals with their wall-vertex ends moved inward, then pulled tight (the funnel) between them: shrink first,
// pull second (kenshi-k16.6.248; the original's corner offset max(0, r + 5 - clearance), rwh.144 3b, applied to the portal ends
// rather than to the corners after the pull). An end that is a wall vertex (clearance 0) moves r + kCornerPush along its portal, at
// most half the portal's width, so the pulled path rounds the vertex at that distance and a corner is only ever where a wall holds
// it; an end with room already (a tile border, an open neighbour) moves by the shortfall only. Returns the corners start..end.
std::vector<Point> shrunkFunnel(const dtNavMeshQuery& query, const std::vector<dtPolyRef>& polys, int count, const Point& start,
	const Point& end, float push)
{
	const dtNavMesh& nav = *query.getAttachedNavMesh();
	const dtQueryFilter walls = wallFilter();
	struct Portal { Point left; Point right; };
	std::vector<Portal> portals;
	portals.reserve(static_cast<std::size_t>(count));
	for (int k = 0; k + 1 < count; ++k)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(polys[static_cast<std::size_t>(k)], &tile, &poly);
		Portal portal{};
		bool found = false;
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK && !found; i = tile->links[i].next)
			if (tile->links[i].ref == polys[static_cast<std::size_t>(k + 1)])
			{
				portalOf(*tile, *poly, tile->links[i], portal.left.data(), portal.right.data());
				found = true;
			}
		if (!found)
			return {};
		const float width = dtVdist2D(portal.left.data(), portal.right.data());
		if (push > 0.0f && width > 1e-3f)
		{
			const auto shortfall = [&](const Point& at)
			{
				float hit = 0.0f;
				float hitPos[3];
				float hitNormal[3];
				if (dtStatusFailed(query.findDistanceToWall(polys[static_cast<std::size_t>(k)], at.data(), push, &walls, &hit,
						hitPos, hitNormal)))
					hit = 0.0f;
				return std::min(std::max(0.0f, push - hit), kShrinkShare * width) / width;
			};
			const float moveLeft = shortfall(portal.left);
			const float moveRight = shortfall(portal.right);
			const Portal whole = portal;
			dtVlerp(portal.left.data(), whole.left.data(), whole.right.data(), moveLeft);
			dtVlerp(portal.right.data(), whole.right.data(), whole.left.data(), moveRight);
		}
		portals.push_back(portal);
	}
	std::vector<Point> corners{ start };
	Point apex = start;
	Point left = start;
	Point right = start;
	int leftIndex = 0;
	int rightIndex = 0;
	const int n = count;
	for (int i = 0; i < n; ++i)
	{
		const Point& l = i + 1 < n ? portals[static_cast<std::size_t>(i)].left : end;
		const Point& r = i + 1 < n ? portals[static_cast<std::size_t>(i)].right : end;
		if (dtTriArea2D(apex.data(), right.data(), r.data()) <= 0.0f)
		{
			if (dtVequal(apex.data(), right.data()) || dtTriArea2D(apex.data(), left.data(), r.data()) > 0.0f)
			{
				right = r;
				rightIndex = i;
			} else {
				corners.push_back(left);
				apex = left;
				const int apexIndex = leftIndex;
				left = apex;
				right = apex;
				leftIndex = apexIndex;
				rightIndex = apexIndex;
				i = apexIndex;
				continue;
			}
		}
		if (dtTriArea2D(apex.data(), left.data(), l.data()) >= 0.0f)
		{
			if (dtVequal(apex.data(), left.data()) || dtTriArea2D(apex.data(), right.data(), l.data()) < 0.0f)
			{
				left = l;
				leftIndex = i;
			} else {
				corners.push_back(right);
				apex = right;
				const int apexIndex = rightIndex;
				left = apex;
				right = apex;
				leftIndex = apexIndex;
				rightIndex = apexIndex;
				i = apexIndex;
				continue;
			}
		}
	}
	if (!dtVequal(corners.back().data(), end.data()))
		corners.push_back(end);
	return corners;
}

} // namespace

struct NavQuery::ClearanceCache
{
	ClearanceMap known;
	std::uint64_t revision = 0; // the mesh revision `known` was computed on
	std::uint64_t changes = 0; // the mesh's changeCount() `known` is current to
	// Clearance components (refusedByComponents): per radius, a label per polygon, kept per Detour tile slot (labels[radius][slot][poly]; the ids
	// are opaque). A rebake that swaps a few tiles (replaceTiles) relabels only a window round them (updateLabels), not the whole mesh (kenshi-k16.7.203).
	struct RadiusLabels
	{
		std::vector<std::vector<std::uint32_t>> slot;
		std::uint32_t next = 0; // the next unused label id
	};
	std::uint64_t geometry = 0; // the mesh geometry revision they are for
	struct SlotInfo
	{
		unsigned salt = 0;
		bool valid = false;
		int x = 0, z = 0;
	};
	std::vector<SlotInfo> slots; // the tile slots the labels were computed on
	bool offMesh = false; // the mesh has off-mesh links, whose hops the labels do not model: no refusals
	std::map<float, RadiusLabels> labels;
	std::set<float> wanted; // sliced mode: the radii queried, rebuilt in order (advanceComponents) after every change that drops labels
	unsigned builds = 0, updates = 0, fallbacks = 0; // whole builds finished, window updates done, window updates that gave up (a radius rebuilt)
	// The label build in progress, run in slices (kenshi-k16.6.699): a whole-mesh build is 200 ms at r 4 and 800 ms at r 22 on a streamed
	// mesh, and every streamed-in region restarts it, so one call must not do it all. Until it is done the query answers "no refusal".
	struct Build
	{
		bool active = false;
		float radius = 0.0f;
		std::uint32_t total = 0;
		int tile = 0;
		int poly = 0;
		std::vector<std::uint32_t> tileBase; // dense index of a tile slot's first polygon, for this build
		std::vector<std::uint32_t> parent;
		std::uint64_t ns = 0; // wall time over all slices
		bool linked = false; // every polygon's links are joined; the labels are being written out (k16.24.28: sliced too)
		int finTile = 0;
		int finPoly = 0;
		RadiusLabels label;
	} build;
};

NavQuery::NavQuery(const NavMesh& mesh, int maxNodes)
	: mesh_(mesh), query_(dtAllocNavMeshQuery()), wallQuery_(dtAllocNavMeshQuery()), maxNodes_(maxNodes), clearance_(std::make_unique<ClearanceCache>())
{
	// findDistanceToWall explores only the polygons within the radius of a point (a few dozen), so a 2048-node pool never runs dry and
	// answers as the big one does; its clear() is a 512 B memset, not the 16 KB of a 32768-node pool (kenshi-k16.6.867).
	if (dtStatusFailed(query_->init(&mesh.detour(), maxNodes)) || dtStatusFailed(wallQuery_->init(&mesh.detour(), 2048)))
	{
		dtFreeNavMeshQuery(query_);
		dtFreeNavMeshQuery(wallQuery_);
		throw kworld::Error("dtNavMeshQuery::init failed");
	}
}

NavQuery::~NavQuery()
{
	dtFreeNavMeshQuery(query_);
	dtFreeNavMeshQuery(wallQuery_);
}

void PolyComponents::snapshot()
{
	const dtNavMesh& nav = mesh_->detour();
	slots_.assign(static_cast<std::size_t>(nav.getMaxTiles()), Slot{});
	for (int i = 0; i < nav.getMaxTiles(); ++i)
	{
		const dtMeshTile* tile = nav.getTile(i);
		Slot& slot = slots_[static_cast<std::size_t>(i)];
		slot.salt = tile->salt;
		if (tile->header == nullptr)
			continue;
		slot.valid = true;
		slot.x = static_cast<std::int16_t>(tile->header->x);
		slot.z = static_cast<std::int16_t>(tile->header->y);
		slot.polys = static_cast<std::uint16_t>(tile->header->polyCount);
		slot.offMesh = tile->header->offMeshConCount > 0;
	}
}

PolyComponents::PolyComponents(const NavMesh& mesh, std::uint16_t flags)
	: mesh_(&mesh), flags_(flags)
{
	const dtNavMesh& nav = mesh.detour();
	offset_.assign(static_cast<std::size_t>(nav.getMaxTiles()), kNone);
	std::uint32_t total = 0;
	for (int i = 0; i < nav.getMaxTiles(); ++i)
	{
		if (nav.getTile(i)->header == nullptr)
			continue;
		offset_[static_cast<std::size_t>(i)] = total;
		total += static_cast<std::uint32_t>(nav.getTile(i)->header->polyCount);
	}
	label_.assign(total, kNone);
	std::vector<std::pair<std::uint32_t, std::uint32_t>> stack; // Detour tile index, polygon
	for (int i = 0; i < nav.getMaxTiles(); ++i)
	{
		const dtMeshTile* tile = nav.getTile(i);
		if (tile->header == nullptr)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			std::uint32_t& start = label_[offset_[static_cast<std::size_t>(i)] + static_cast<std::uint32_t>(p)];
			if (start != kNone || (tile->polys[p].flags & flags) == 0)
				continue;
			start = count_;
			stack.push_back({ static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(p) });
			while (!stack.empty())
			{
				const auto [ti, pi] = stack.back();
				stack.pop_back();
				const dtMeshTile* here = nav.getTile(static_cast<int>(ti));
				for (unsigned int link = here->polys[pi].firstLink; link != DT_NULL_LINK; link = here->links[link].next)
				{
					unsigned int salt;
					unsigned int nti;
					unsigned int npi;
					nav.decodePolyId(here->links[link].ref, salt, nti, npi);
					const dtMeshTile* there = nav.getTile(static_cast<int>(nti));
					std::uint32_t& next = label_[offset_[nti] + npi];
					if (next != kNone || (there->polys[npi].flags & flags) == 0)
						continue;
					next = count_;
					stack.push_back({ nti, npi });
				}
			}
			++count_;
		}
	}
	snapshot();
}

bool PolyComponents::update(std::vector<std::uint32_t>& sizes)
{
	constexpr std::size_t kMaxIncrementalSlots = 1024; // a whole zone is 324 tiles, and its swap can touch the freed and the new slots (kenshi-k16.7.638)
	constexpr std::size_t kJoinBudget = 6000000; // outside polygons the join floods may visit in one update
	const dtNavMesh& nav = mesh_->detour();
	const std::size_t maxTiles = static_cast<std::size_t>(nav.getMaxTiles());
	if (slots_.size() != maxTiles || sizes.size() != count_)
		return false;
	std::vector<int> changed;
	for (std::size_t t = 0; t < maxTiles; ++t)
	{
		const dtMeshTile* tile = nav.getTile(static_cast<int>(t));
		if (slots_[t].salt == tile->salt && slots_[t].valid == (tile->header != nullptr))
			continue;
		if (changed.size() >= kMaxIncrementalSlots)
			return false;
		changed.push_back(static_cast<int>(t));
	}
	if (changed.empty())
		return true;
	const std::set<int> changedSet(changed.begin(), changed.end());
	std::set<std::pair<int, int>> window;
	for (const int t : changed)
	{
		const dtMeshTile* tile = nav.getTile(t);
		std::vector<std::pair<int, int>> around;
		if (slots_[static_cast<std::size_t>(t)].valid)
			around.push_back({ slots_[static_cast<std::size_t>(t)].x, slots_[static_cast<std::size_t>(t)].z });
		if (tile->header != nullptr)
			around.push_back({ tile->header->x, tile->header->y });
		for (const auto& [x, z] : around)
			for (int dz = -1; dz <= 1; ++dz)
				for (int dx = -1; dx <= 1; ++dx)
					window.insert({ x + dx, z + dz });
	}
	// The old labels of everything that gets relabelled leave their sets: the changed slots' (as they were) and the window's other tiles'.
	const auto drop = [&](std::size_t slot, std::uint32_t polys)
	{
		for (std::uint32_t p = 0; p < polys; ++p)
		{
			const std::uint32_t label = label_[offset_[slot] + p];
			if (label != kNone)
				--sizes[label];
		}
	};
	for (const int t : changed)
		if (slots_[static_cast<std::size_t>(t)].valid)
			drop(static_cast<std::size_t>(t), slots_[static_cast<std::size_t>(t)].polys);
	std::vector<dtPolyRef> inside;
	for (const auto& [x, z] : window)
	{
		const dtMeshTile* tile = nav.getTileAt(x, z, 0);
		if (tile == nullptr)
			continue;
		const std::size_t slot = static_cast<std::size_t>(tile - nav.getTile(0));
		if (changedSet.count(static_cast<int>(slot)) == 0)
			drop(slot, static_cast<std::uint32_t>(tile->header->polyCount));
		for (int p = 0; p < tile->header->polyCount; ++p)
			inside.push_back(nav.getPolyRefBase(tile) | static_cast<dtPolyRef>(p));
	}
	// The new layout: a changed slot may hold another polygon count; everything else is copied over.
	bool relayout = false;
	for (const int t : changed)
	{
		const dtMeshTile* tile = nav.getTile(t);
		const Slot& old = slots_[static_cast<std::size_t>(t)];
		if (old.valid != (tile->header != nullptr) || (old.valid && old.polys != tile->header->polyCount))
			relayout = true;
	}
	if (relayout)
	{
		std::vector<std::uint32_t> offset(maxTiles, kNone);
		std::uint32_t total = 0;
		for (std::size_t t = 0; t < maxTiles; ++t)
		{
			const dtMeshTile* tile = nav.getTile(static_cast<int>(t));
			if (tile->header == nullptr)
				continue;
			offset[t] = total;
			total += static_cast<std::uint32_t>(tile->header->polyCount);
		}
		std::vector<std::uint32_t> label(total, kNone);
		for (std::size_t t = 0; t < maxTiles; ++t)
			if (offset[t] != kNone && changedSet.count(static_cast<int>(t)) == 0)
				std::copy_n(label_.begin() + offset_[t], slots_[t].polys, label.begin() + offset[t]);
		offset_ = std::move(offset);
		label_ = std::move(label);
	}
	const auto labelRef = [&](dtPolyRef ref) -> std::uint32_t&
	{
		unsigned salt = 0;
		unsigned tile = 0;
		unsigned poly = 0;
		nav.decodePolyId(ref, salt, tile, poly);
		return label_[offset_[tile] + poly];
	};
	const auto inWindow = [&](const dtMeshTile* tile) { return window.count({ tile->header->x, tile->header->y }) != 0; };
	const auto allowed = [&](const dtMeshTile* tile, const dtPoly* poly) { (void)tile; return (poly->flags & flags_) != 0; };
	std::unordered_map<dtPolyRef, dtPolyRef> parent;
	const auto find = [&](dtPolyRef a)
	{
		parent.emplace(a, a);
		while (parent[a] != a)
		{
			parent[a] = parent[parent[a]];
			a = parent[a];
		}
		return a;
	};
	const auto unite = [&](dtPolyRef a, dtPolyRef b) { parent[find(a)] = find(b); };
	std::vector<dtPolyRef> outside; // allowed polygons outside the window that a window polygon links to
	std::set<dtPolyRef> outsideSeen;
	std::vector<dtPolyRef> members; // the allowed polygons of the window
	for (const dtPolyRef ref : inside)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		if (!allowed(tile, poly))
		{
			labelRef(ref) = kNone;
			continue;
		}
		members.push_back(ref);
		find(ref);
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
		{
			const dtPolyRef next = tile->links[i].ref;
			if (next == 0)
				continue;
			const dtMeshTile* there = nullptr;
			const dtPoly* thatPoly = nullptr;
			nav.getTileAndPolyByRefUnsafe(next, &there, &thatPoly);
			if (!allowed(there, thatPoly))
				continue;
			unite(ref, next);
			if (!inWindow(there) && outsideSeen.insert(next).second)
				outside.push_back(next);
		}
	}
	// The same links seen from the outside polygons (a link need not be listed on both sides).
	for (const dtPolyRef ref : outside)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
		{
			const dtPolyRef next = tile->links[i].ref;
			if (next == 0)
				continue;
			const dtMeshTile* there = nullptr;
			const dtPoly* thatPoly = nullptr;
			nav.getTileAndPolyByRefUnsafe(next, &there, &thatPoly);
			if (inWindow(there) && allowed(there, thatPoly))
				unite(ref, next);
		}
	}
	std::map<dtPolyRef, std::set<std::uint32_t>> classLabels; // class root -> the old labels of its portals
	std::map<std::uint32_t, std::set<dtPolyRef>> labelClasses; // old label -> the classes its portals are in
	// The window classes (union-find roots of the window's polygons) that the outside portals belong to, per old label.
	const auto classify = [&]() -> bool
	{
		std::set<dtPolyRef> windowRoots;
		for (const dtPolyRef ref : members)
			windowRoots.insert(find(ref));
		classLabels.clear();
		labelClasses.clear();
		for (const dtPolyRef ref : outside)
		{
			const dtPolyRef root = find(ref);
			if (windowRoots.count(root) == 0)
				continue;
			const std::uint32_t label = labelRef(ref);
			if (label == kNone)
				return false;
			classLabels[root].insert(label);
			labelClasses[label].insert(root);
		}
		return true;
	};
	if (!classify())
		return false;
	// An old set whose portals fall in several classes may have run through the window and been cut. The outside is unchanged, so the classes stay one
	// set when the outside joins them: flood outward from each class's portals in step (a ring round a zone joins within a few thousand polygons), under
	// a budget. Classes the floods join are united; a set the floods cannot join (split for real, or past the budget) builds whole.
	std::size_t budget = kJoinBudget;
	std::vector<std::uint16_t> reached; // per polygon index: 1 + the class whose flood reached it first (sets are disjoint, so one array serves every label)
	const auto indexOf = [&](dtPolyRef ref)
	{
		unsigned salt = 0;
		unsigned tile = 0;
		unsigned poly = 0;
		nav.decodePolyId(ref, salt, tile, poly);
		return static_cast<std::size_t>(offset_[tile] + poly);
	};
	for (const auto& [label, classes] : labelClasses)
	{
		if (classes.size() < 2)
			continue;
		if (classes.size() >= 0xffff)
			return false;
		if (reached.empty())
			reached.assign(label_.size(), 0);
		const std::vector<dtPolyRef> roots(classes.begin(), classes.end());
		std::vector<std::size_t> group(roots.size());
		for (std::size_t i = 0; i < group.size(); ++i)
			group[i] = i;
		const auto groupOf = [&](std::size_t i)
		{
			while (group[i] != i)
				i = group[i] = group[group[i]];
			return i;
		};
		std::size_t groups = roots.size();
		// Best-first towards the other classes: each flood expands the polygon whose tile is nearest the centre of the other classes' portals, so a detour
		// round an obstacle costs the path and its edge, not the whole area within its length.
		using Entry = std::pair<std::int64_t, dtPolyRef>;
		std::vector<std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>>> frontier(roots.size());
		std::vector<std::array<std::int64_t, 3>> sum(roots.size(), { 0, 0, 0 }); // per class: the portal tiles' x and z summed, and the count
		std::vector<std::pair<std::size_t, dtPolyRef>> portals;
		const auto tileHeader = [&](dtPolyRef ref)
		{
			unsigned salt = 0;
			unsigned tile = 0;
			unsigned poly = 0;
			nav.decodePolyId(ref, salt, tile, poly);
			return nav.getTile(static_cast<int>(tile))->header;
		};
		for (const dtPolyRef ref : outside)
		{
			const dtPolyRef root = find(ref);
			const auto at = std::lower_bound(roots.begin(), roots.end(), root);
			if (at == roots.end() || *at != root || labelRef(ref) != label || reached[indexOf(ref)] != 0)
				continue;
			const std::size_t c = static_cast<std::size_t>(at - roots.begin());
			reached[indexOf(ref)] = static_cast<std::uint16_t>(c + 1);
			portals.push_back({ c, ref });
			const dtMeshHeader* header = tileHeader(ref);
			sum[c][0] += header->x;
			sum[c][1] += header->y;
			++sum[c][2];
		}
		std::array<std::int64_t, 3> total{ 0, 0, 0 };
		for (const auto& entry : sum)
			for (std::size_t k = 0; k < 3; ++k)
				total[k] += entry[k];
		// the centre of everything but class c, in tile units times its count (compared as cross products, no division)
		const auto cost = [&](std::size_t c, dtPolyRef ref)
		{
			const std::int64_t others = total[2] - sum[c][2];
			if (others <= 0)
				return std::int64_t{ 0 };
			const dtMeshHeader* header = tileHeader(ref);
			const std::int64_t dx = (total[0] - sum[c][0]) - header->x * others;
			const std::int64_t dz = (total[1] - sum[c][1]) - header->y * others;
			return (dx * dx + dz * dz) / others;
		};
		for (const auto& [c, ref] : portals)
			frontier[c].push({ cost(c, ref), ref });
		bool active = true;
		while (groups > 1 && active)
		{
			active = false;
			for (std::size_t c = 0; c < frontier.size() && groups > 1; ++c)
			{
				// a slice of the queue per turn keeps the floods level without a per-polygon round robin
				for (int step = 0; step < 64 && !frontier[c].empty() && groups > 1; ++step)
				{
					active = true;
					if (budget == 0)
						return false;
					--budget;
					const dtPolyRef ref = frontier[c].top().second;
					frontier[c].pop();
					const dtMeshTile* tile = nullptr;
					const dtPoly* poly = nullptr;
					nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
					for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
					{
						const dtPolyRef next = tile->links[i].ref;
						if (next == 0)
							continue;
						const dtMeshTile* there = nullptr;
						const dtPoly* thatPoly = nullptr;
						nav.getTileAndPolyByRefUnsafe(next, &there, &thatPoly);
						if (inWindow(there) || !allowed(there, thatPoly))
							continue;
						std::uint16_t& seen = reached[indexOf(next)];
						if (seen == 0)
						{
							seen = static_cast<std::uint16_t>(c + 1);
							frontier[c].push({ cost(c, next), next });
						} else {
							const std::size_t a = groupOf(c);
							const std::size_t b = groupOf(static_cast<std::size_t>(seen) - 1);
							if (a != b)
							{
								group[a] = b;
								--groups;
							}
						}
					}
				}
			}
		}
		if (groups > 1)
			return false; // the floods ran dry: the outside does not join them
		for (std::size_t i = 1; i < roots.size(); ++i)
			unite(roots[0], roots[i]);
	}
	if (!classify())
		return false;
	for (const auto& entry : labelClasses)
		if (entry.second.size() > 1)
			return false;
	std::unordered_map<std::uint32_t, std::uint32_t> merge;
	std::map<dtPolyRef, std::uint32_t> assigned;
	for (const dtPolyRef ref : members)
	{
		const dtPolyRef root = find(ref);
		auto found = assigned.find(root);
		if (found == assigned.end())
		{
			const auto labels = classLabels.find(root);
			std::uint32_t label;
			if (labels == classLabels.end())
			{
				label = count_++;
				sizes.push_back(0);
			} else {
				label = *labels->second.begin();
				for (const std::uint32_t other : labels->second)
					if (other != label)
						merge[other] = label;
			}
			found = assigned.emplace(root, label).first;
		}
		labelRef(ref) = found->second;
		++sizes[found->second];
	}
	if (!merge.empty())
	{
		for (const auto& [from, to] : merge)
		{
			sizes[to] += sizes[from];
			sizes[from] = 0;
		}
		std::vector<bool> marked(count_, false);
		for (const auto& entry : merge)
			marked[entry.first] = true;
		for (std::uint32_t& label : label_)
			if (label != kNone && marked[label])
				label = merge.at(label);
	}
	for (const int t : changed)
	{
		const dtMeshTile* tile = nav.getTile(t);
		Slot& slot = slots_[static_cast<std::size_t>(t)];
		slot = Slot{};
		slot.salt = tile->salt;
		if (tile->header == nullptr)
			continue;
		slot.valid = true;
		slot.x = static_cast<std::int16_t>(tile->header->x);
		slot.z = static_cast<std::int16_t>(tile->header->y);
		slot.polys = static_cast<std::uint16_t>(tile->header->polyCount);
	}
	return true;
}

std::uint32_t PolyComponents::at(int tileX, int tileZ, int poly) const
{
	const dtNavMesh& nav = mesh_->detour();
	const dtMeshTile* tile = nav.getTileAt(tileX, tileZ, 0);
	if (tile == nullptr || poly < 0 || poly >= tile->header->polyCount)
		return kNone;
	return label_[offset_[static_cast<std::size_t>(tile - nav.getTile(0))] + static_cast<std::uint32_t>(poly)];
}

void PolyComponents::forEach(const std::function<void(int, int, int, std::uint32_t)>& visit) const
{
	const dtNavMesh& nav = mesh_->detour();
	for (int i = 0; i < nav.getMaxTiles(); ++i)
	{
		const dtMeshTile* tile = nav.getTile(i);
		if (tile->header == nullptr)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
			visit(tile->header->x, tile->header->y, p, label_[offset_[static_cast<std::size_t>(i)] + static_cast<std::uint32_t>(p)]);
	}
}

void PolyComponents::relabel(const std::vector<std::uint32_t>& table)
{
	for (std::uint32_t& label : label_)
		label = label == kNone ? kNone : table[label];
}

std::vector<std::uint32_t> PolyComponents::around(const std::vector<PolyLoc>& polys) const
{
	const dtNavMesh& nav = mesh_->detour();
	std::vector<std::uint32_t> labels;
	for (const PolyLoc& at : polys)
	{
		const dtMeshTile* tile = nav.getTileAt(at.tileX, at.tileZ, 0);
		if (tile == nullptr || at.poly < 0 || at.poly >= tile->header->polyCount)
			continue;
		for (unsigned int link = tile->polys[at.poly].firstLink; link != DT_NULL_LINK; link = tile->links[link].next)
		{
			unsigned int salt;
			unsigned int nti;
			unsigned int npi;
			nav.decodePolyId(tile->links[link].ref, salt, nti, npi);
			const std::uint32_t label = label_[offset_[nti] + npi];
			if (label != kNone)
				labels.push_back(label);
		}
	}
	std::sort(labels.begin(), labels.end());
	labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
	return labels;
}

bool NavQuery::nearestPoint(const Point& point, const Point& halfExtents, Point& out) const
{
	dtPolyRef ref;
	return snapToMesh(*query_, mesh_.groundForQuery(), point, halfExtents, ref, out);
}

namespace
{

// Ground: an open-air surface of the terrain layer, stood on at the terrain's height (docs/ARCHITECTURE.md "Positions"). Not an object top, an
// interior, a storey, a stair top or a door.
constexpr unsigned short kGroundAreas = areaFlag(Area::Land) | areaFlag(Area::Shallow) | areaFlag(Area::Swim) | areaFlag(Area::Edge);
constexpr unsigned short kNotGround = static_cast<unsigned short>(kTopFlag | kInteriorFlag | kFloorMask | kStairTopFlag | kDoorLockedFlag);

} // namespace

bool NavMesh::groundFlags(std::uint16_t flags) noexcept
{
	return (flags & kGroundAreas) != 0 && (flags & kNotGround) == 0;
}

bool NavQuery::nearestPointXZ(const Point& point, float reach, Point& out, const std::function<bool(const PolyLoc&)>& accept,
	PolyLoc* where) const
{
	const dtQueryFilter filter;
	std::array<dtPolyRef, 4096> refs;
	int count = 0;
	// Every height counts: the box spans the world vertically, so 0 is as good a centre as any.
	const Point centre{point[0], 0.0f, point[2]};
	const Point extents{reach, 1.0e5f, reach};
	if (dtStatusFailed(query_->queryPolygons(centre.data(), extents.data(), &filter, refs.data(), &count,
			static_cast<int>(refs.size()))))
		return false;
	bool found = false;
	float best = 0.0f;
	for (int i = 0; i < count; ++i)
	{
		// The point itself when it is over the polygon (its y from the height detail), else the nearest
		// point on its boundary, which is where a polygon that only meets the box at an edge lands.
		Point closest;
		bool over = false;
		if (!closestOn(*query_, mesh_.groundForQuery(), refs[static_cast<std::size_t>(i)], centre.data(), closest.data(), &over))
			continue;
		const float dx = closest[0] - centre[0];
		const float dz = closest[2] - centre[2];
		const float dist = std::sqrt(dx * dx + dz * dz);
		PolyLoc loc;
		if (accept || where != nullptr)
		{
			unsigned int salt;
			unsigned int tileIndex;
			unsigned int poly;
			mesh_.detour().decodePolyId(refs[static_cast<std::size_t>(i)], salt, tileIndex, poly);
			const dtMeshHeader* header = mesh_.detour().getTile(static_cast<int>(tileIndex))->header;
			loc = {header->x, header->y, static_cast<int>(poly), closest};
			if (accept && !accept(loc))
				continue;
		}
		// The query box is a square and the reach a radius: a polygon's box can meet the box with its
		// closest point outside the reach.
		if (dist > reach)
			continue;
		// The smallest distance wins; an exact tie is a floor stacked over another, and the lowest stays (the ground
		// under a deck, as the 3D snap from y = 0 chose).
		if (found && (dist > best || (dist == best && closest[1] >= out[1])))
			continue;
		found = true;
		best = dist;
		out = closest;
		if (where != nullptr)
			*where = loc;
	}
	return found;
}

bool NavQuery::locate(const Point& point, const Point& halfExtents, PolyLoc& out, const TravelFilter& travel) const
{
	dtPolyRef ref;
	TravelQueryFilter filter(travel);
	if (!snapToMesh(*query_, mesh_.groundForQuery(), point, halfExtents, ref, out.point, filter))
		return false;
	unsigned int salt;
	unsigned int tileIndex;
	unsigned int poly;
	mesh_.detour().decodePolyId(ref, salt, tileIndex, poly);
	const dtMeshHeader* header = mesh_.detour().getTile(static_cast<int>(tileIndex))->header;
	out.tileX = header->x;
	out.tileZ = header->y;
	out.poly = static_cast<int>(poly);
	return true;
}

bool NavQuery::locateWhere(const Point& point, const Point& halfExtents,
	const std::function<bool(PolyLoc&)>& accept, PolyLoc& out, const TravelFilter& travel) const
{
	TravelQueryFilter filter(travel);
	std::array<dtPolyRef, 2048> refs;
	int count = 0;
	if (dtStatusFailed(polysAround(*query_, mesh_.groundForQuery(), point.data(), halfExtents.data(), filter, refs.data(), &count,
			static_cast<int>(refs.size()))))
		return false;
	bool found = false;
	float best = 0.0f;
	for (int i = 0; i < count; ++i)
	{
		PolyLoc loc;
		bool over = false;
		if (!closestOn(*query_, mesh_.groundForQuery(), refs[static_cast<std::size_t>(i)], point.data(), loc.point.data(), &over))
			continue;
		if (std::fabs(loc.point[0] - point[0]) > halfExtents[0] || std::fabs(loc.point[1] - point[1]) > halfExtents[1]
			|| std::fabs(loc.point[2] - point[2]) > halfExtents[2])
			continue;
		unsigned int salt;
		unsigned int tileIndex;
		unsigned int poly;
		mesh_.detour().decodePolyId(refs[static_cast<std::size_t>(i)], salt, tileIndex, poly);
		const dtMeshHeader* header = mesh_.detour().getTile(static_cast<int>(tileIndex))->header;
		loc.tileX = header->x;
		loc.tileZ = header->y;
		loc.poly = static_cast<int>(poly);
		// The polygon's closest point is the least distance it can have; `accept` may move the point inside the polygon, so the distance is taken again.
		if ((found && distance(loc.point, point) >= best) || !accept(loc))
			continue;
		const float dist = distance(loc.point, point);
		if (found && dist >= best)
			continue;
		found = true;
		best = dist;
		out = loc;
	}
	return found;
}

bool NavQuery::onMesh(const Point& point, const Point& halfExtents) const
{
	Point nearest;
	return nearestPoint(point, halfExtents, nearest);
}

bool NavQuery::onPolygon(std::uint64_t ref, const Point& point, float reach) const
{
	float height = 0.0f;
	return polyHeight(*query_, mesh_.groundForQuery(), static_cast<dtPolyRef>(ref), point.data(), &height) && std::fabs(height - point[1]) <= reach;
}

bool NavQuery::floorAt(const Point& point, const Point& halfExtents, int& floor, bool& stairTop) const
{
	dtQueryFilter all;
	all.setIncludeFlags(0xffff);
	all.setExcludeFlags(0);
	dtPolyRef ref = 0;
	float nearest[3];
	if (!nearestPoly(*query_, mesh_.groundForQuery(), point.data(), halfExtents.data(), all, ref, nearest) || ref == 0)
		return false;
	unsigned short flags = 0;
	if (dtStatusFailed(mesh_.detour().getPolyFlags(ref, &flags)))
		return false;
	floor = floorOfFlags(flags);
	stairTop = (flags & kStairTopFlag) != 0;
	return true;
}


bool NavQuery::slide(const Point& from, const Point& to, const Point& halfExtents, Point& out, bool& blocked,
	const TravelFilter& travel, const std::vector<DoorKey>& crossing, const std::vector<dtPolyRef>& corridor) const
{
	if (!crossing.empty() && !travel.throughLocks)
	{
		// A route planned through an open door keeps its way when the door locks; another locked door still stops the walk.
		TravelFilter through = travel;
		through.throughLocks = true;
		Point walked;
		bool stopped = false;
		DoorKey beyond = 0;
		if (slide(from, to, halfExtents, walked, stopped, through, {}, corridor)
			&& (!standsOnLocked(walked, halfExtents, beyond) || std::find(crossing.begin(), crossing.end(), beyond) != crossing.end()))
		{
			out = walked;
			blocked = stopped;
			return true;
		}
	}
	DoorKey held = 0;
	if (!travel.throughLocks && standsOnLocked(from, halfExtents, held))
	{
		// The door shut on this body: it walks out of the leaf, and stops short of any other locked door.
		TravelFilter leave = travel;
		leave.throughLocks = true;
		Point walked;
		bool stopped = false;
		DoorKey beyond = 0;
		if (slide(from, to, halfExtents, walked, stopped, leave, {}, corridor) && (!standsOnLocked(walked, halfExtents, beyond) || beyond == held))
		{
			out = walked;
			blocked = stopped;
			return true;
		}
	}
	TravelQueryFilter filter(travel);
	dtPolyRef startRef = 0;
	Point start;
	if (!snapToMesh(*query_, mesh_.groundForQuery(), from, halfExtents, startRef, start, filter))
		return false;
	constexpr int kVisited = 16;
	std::array<dtPolyRef, kVisited> visited;
	int visitedCount = 0;
	// Floats near the world edge are 0.004 apart, so a hair is a few units in the last place.
	constexpr float kHair = 0.01f;
	constexpr float kVertexHair = 0.03f;
	constexpr float kOvershoot = 1.5f; // the start snaps to the mesh by up to kStand before the slide (Walker's kHopOvershoot)
	auto remaining = [&](const Point& at) { return std::hypot(at[0] - to[0], at[2] - to[2]); };
	bool moved = !dtStatusFailed(query_->moveAlongSurface(startRef, start.data(), to.data(), &filter, out.data(),
		visited.data(), &visitedCount, kVisited)) && visitedCount > 0;
	// A walk never ends farther from where it started than the aim: moveAlongSurface from a polygon corner has returned a point 9 u off a
	// 2 u hop (R73 leg 28 of ksim_route_walk, k16.8.37). That result is no move; the neighbours below get their turn.
	const float aim = std::hypot(to[0] - from[0], to[2] - from[2]);
	auto overshoots = [&](const Point& at) { return std::hypot(at[0] - start[0], at[2] - start[2]) > aim + kOvershoot; };
	const bool wild = moved && overshoots(out);
	if (wild)
		moved = false;
	if (!moved)
		out = start;
	// A walker standing on a polygon corner (a route corner is one) can be snapped to a polygon the segment
	// does not leave through: moveAlongSurface then goes nowhere (found at (-51940, 2688), the Hub's west
	// gate climb, 2026-11-02), or fails with no polygon visited at all (the same corner, a 0.1 u hop to the
	// route's next point, (-49192, 3004) 2026-11-05). Every other polygon touching the start gets its turn,
	// and the best result stands.
	if (!moved || (remaining(out) > kHair && std::hypot(out[0] - start[0], out[2] - start[2]) <= kHair))
	{
		constexpr float kCorner = 0.25f;
		const Point box{kCorner, halfExtents[1], kCorner};
		std::array<dtPolyRef, 16> around;
		int aroundCount = 0;
		if (!dtStatusFailed(polysAround(*query_, mesh_.groundForQuery(), start.data(), box.data(), filter, around.data(), &aroundCount,
				static_cast<int>(around.size()))))
		{
			for (int i = 0; i < aroundCount; ++i)
			{
				if (around[static_cast<std::size_t>(i)] == startRef)
					continue;
				Point from2;
				bool over = false;
				Point tryOut;
				std::array<dtPolyRef, kVisited> tryVisited;
				int tryCount = 0;
				if (!closestOn(*query_, mesh_.groundForQuery(), around[static_cast<std::size_t>(i)], start.data(), from2.data(), &over)
					|| dtStatusFailed(query_->moveAlongSurface(around[static_cast<std::size_t>(i)], from2.data(), to.data(),
						&filter, tryOut.data(), tryVisited.data(), &tryCount, kVisited)) || tryCount == 0)
					continue;
				if (overshoots(tryOut))
					continue;
				if (!moved || remaining(tryOut) < remaining(out))
				{
					out = tryOut;
					visited = tryVisited;
					visitedCount = tryCount;
					moved = true;
				}
			}
		}
	}
	// A hop that ENDS exactly on a polygon vertex or tile-border corner can fail outright (no polygon visited), not only stop short: a route
	// corner is such a point (R221 leg 39, R234 leg 42 of ksim_route_walk, k16.8.37). The same hop a hair short of it is tried before the
	// walker is called off the mesh.
	// A retry that gets to its shortened end has arrived (a hair from the target), not been blocked: ksim_caravan_idle's boss froze at
	// (69375.6, -71402.8) on a 0.372 u hop to the east that ends on an edge (k16.7.117).
	bool arrivedShort = false;
	if (!moved)
	{
		const float full = std::hypot(to[0] - start[0], to[2] - start[2]);
		if (full > kVertexHair * 4.0f)
		{
			const Point shorter{to[0] + (start[0] - to[0]) / full * kVertexHair, to[1], to[2] + (start[2] - to[2]) / full * kVertexHair};
			Point tryOut;
			std::array<dtPolyRef, kVisited> tryVisited;
			int tryCount = 0;
			if (!dtStatusFailed(query_->moveAlongSurface(startRef, start.data(), shorter.data(), &filter, tryOut.data(), tryVisited.data(),
					&tryCount, kVisited)) && tryCount > 0)
			{
				out = tryOut;
				visited = tryVisited;
				visitedCount = tryCount;
				moved = true;
				arrivedShort = std::hypot(tryOut[0] - shorter[0], tryOut[2] - shorter[2]) <= kHair;
			}
		}
	}
	if (!moved && wild)
	{
		out = start; // a wild result and no neighbour that walks: blocked where it stands, still on the mesh
		visited[0] = startRef;
		visitedCount = 1;
		moved = true;
	}
	if (!moved)
	{
		// The start snapped onto the mesh (above) but no polygon walks from it towards this target: a seam or corner pocket, not an off-mesh
		// start. It stands where it is, blocked: the caller's block handling (re-path, give up) runs, and it is never told it is off the mesh with
		// nothing to recover (a walker so told held for ever at one point, ksim_carry's town take-out, kenshi-k16.6.754).
		out = start;
		blocked = true;
		return true;
	}
	// The detail surface under the end point: the last polygon, else an earlier visited one, else the polygon's closest point (which
	// is detail-corrected). A point on a polygon seam can miss every detail triangle by a hair, and moveAlongSurface's own height is
	// the flat polygon plane, metres off on a steep stair polygon (seed 6 of ksim_fight_levels, Hub bar stair (-51139, 2620.7)).
	{
		float height = out[1];
		bool found = false;
		for (int i = visitedCount - 1; i >= 0 && !found; --i)
			found = polyHeight(*query_, mesh_.groundForQuery(), visited[static_cast<std::size_t>(i)], out.data(), &height);
		if (!found)
		{
			Point closest;
			bool over = false;
			found = closestOn(*query_, mesh_.groundForQuery(), visited[static_cast<std::size_t>(visitedCount - 1)], out.data(), closest.data(), &over);
			height = closest[1];
		}
		if (found)
			out[1] = height;
	}
	blocked = remaining(out) > kHair && !arrivedShort;
	// moveAlongSurface can also refuse a hop that ENDS exactly on a polygon vertex: it stops a step short on the
	// edge (the Hub's ramp top (-50802, 2756), where the walk stopped at (-50806, 2754), k16.8.6). The same hop to
	// a point a hair short of the vertex arrives, so that is tried once and stands only if it gets there; the
	// caller is then a hair from the target, not blocked. A real wall blocks the shortened hop too.
	const float length = std::hypot(to[0] - start[0], to[2] - start[2]);
	if (blocked && length > kVertexHair * 4.0f)
	{
		const Point shorter{to[0] + (start[0] - to[0]) / length * kVertexHair, to[1], to[2] + (start[2] - to[2]) / length * kVertexHair};
		Point reach;
		std::array<dtPolyRef, kVisited> reachVisited;
		int reachCount = 0;
		if (!dtStatusFailed(query_->moveAlongSurface(startRef, start.data(), shorter.data(), &filter, reach.data(),
				reachVisited.data(), &reachCount, kVisited)) && reachCount > 0
			&& std::hypot(reach[0] - shorter[0], reach[2] - shorter[2]) <= kHair)
		{
			out = reach;
			float reachHeight = out[1];
			if (polyHeight(*query_, mesh_.groundForQuery(), reachVisited[static_cast<std::size_t>(reachCount - 1)], out.data(), &reachHeight))
				out[1] = reachHeight;
			blocked = false;
		}
	}
	return true;
}

float NavQuery::wallDistance(const PolyLoc& loc, float limit) const
{
	const dtMeshTile* tile = mesh_.detour().getTileAt(loc.tileX, loc.tileZ, 0);
	if (tile == nullptr)
		return 0.0f;
	const dtQueryFilter walls = wallFilter();
	float hit = 0.0f;
	float hitPos[3];
	float hitNormal[3];
	if (dtStatusFailed(query_->findDistanceToWall(mesh_.detour().getPolyRefBase(tile) | static_cast<dtPolyRef>(loc.poly),
			loc.point.data(), limit, &walls, &hit, hitPos, hitNormal)))
		return 0.0f;
	return hit;
}

bool NavQuery::insetForBody(PolyLoc& loc, float radius) const
{
	const dtMeshTile* tile = mesh_.detour().getTileAt(loc.tileX, loc.tileZ, 0);
	if (tile == nullptr)
		return false;
	const dtPolyRef ref = mesh_.detour().getPolyRefBase(tile) | static_cast<dtPolyRef>(loc.poly);
	const dtQueryFilter walls = wallFilter();
	constexpr float kTolerance = 0.02f; // a point pushed to the radius reads a hair under it
	for (int pass = 0; pass < 8; ++pass)
	{
		float hit = 0.0f;
		float hitPos[3];
		float hitNormal[3];
		if (dtStatusFailed(query_->findDistanceToWall(ref, loc.point.data(), radius, &walls, &hit, hitPos, hitNormal)))
			return false;
		if (hit >= radius - kTolerance)
			return true;
		// Away from the nearest wall point by the missing room, back onto the polygon (closestOn keeps the detail height).
		float dx = loc.point[0] - hitPos[0];
		float dz = loc.point[2] - hitPos[2];
		float length = std::hypot(dx, dz);
		if (length < 1e-4f)
		{
			dx = -hitNormal[0];
			dz = -hitNormal[2];
			length = std::hypot(dx, dz);
			if (length < 1e-4f)
				return false;
		}
		const float push = radius - hit + 0.01f;
		const float want[3] = { loc.point[0] + dx / length * push, loc.point[1], loc.point[2] + dz / length * push };
		Point moved;
		bool over = false;
		if (!closestOn(*query_, mesh_.groundForQuery(), ref, want, moved.data(), &over))
			return false;
		if (std::hypot(moved[0] - loc.point[0], moved[2] - loc.point[2]) < 1e-3f)
			return false;
		loc.point = moved;
	}
	return false;
}

float NavQuery::clearanceAt(const Point& point, const Point& halfExtents, float limit) const
{
	PolyLoc loc;
	return locate(point, halfExtents, loc) ? wallDistance(loc, limit) : -1.0f;
}

void configureFilter(dtQueryFilter& out, const TravelFilter& travel)
{
	out.setIncludeFlags(travel.allowed);
	out.setExcludeFlags(travel.throughLocks ? 0u : kDoorLockedFlag);
	for (int i = 0; i < kAreaCount; ++i)
		out.setAreaCost(i, travel.cost[static_cast<std::size_t>(i)]);
}

// A straight leg the walker's own slide can walk, as a point (`radius` 0) or as a body: the slide also runs along the two lines
// `radius` to the left and right of the leg, so a wall nearer than the body's radius (or an edge of the mesh) closes it.
bool NavQuery::walkLeg(const Point& from, const Point& to, float radius, const TravelFilter& travel) const
{
	if (from == to)
		return true;
	// A walker's step (1 u) for a point; a body's legs hop 4 u: the offset lines already hold the wall room, and the shortcut pass tries many legs.
	const float hop = radius > 0.0f ? kBodyHop : 1.0f;
	// Walks a -> b; `level` (a body's leg) is the height the walk must keep at every hop, within kLevelTolerance; `heights` takes the walk's own.
	const auto open = [&](const Point& a, const Point& b, const std::vector<float>* level, std::vector<float>* heights)
	{
		const Point extents{ 1.0f, 12.0f, 1.0f }; // the walker's own snap (walk.cpp kStand)
		const int hops = std::max(1, static_cast<int>(std::ceil(distance(a, b) / hop)));
		Point at = a;
		for (int i = 1; i <= hops; ++i)
		{
			const Point target{ a[0] + (b[0] - a[0]) * i / hops, at[1], a[2] + (b[2] - a[2]) * i / hops };
			bool blocked = false;
			Point out;
			if (!slide(at, target, extents, out, blocked, travel) || blocked)
				return false;
			if (level != nullptr && std::fabs(out[1] - (*level)[static_cast<std::size_t>(i - 1)]) > kLevelTolerance)
				return false;
			if (heights != nullptr)
				heights->push_back(out[1]);
			at = out;
		}
		return true;
	};
	if (radius <= 0.0f)
		return open(from, to, nullptr, nullptr);
	// A body's leg stays on its own level: where floors stack (a stair's bend, a deck over ground) a slide may take the other one. The
	// middle line walks the surface from `from` and must arrive at `to`'s height; each side line keeps to the middle line's height hop for
	// hop. Not the straight line between the ends' heights: open ground rises and falls under a long leg (a 640 u leg over a 15 u rise
	// was refused as a change of floor, and the route kept Detour's corridor 4 % long: ksim_gate_heft_hole, kenshi-k16.7.306).
	std::vector<float> middle;
	// The middle line's walk is straight hops over the surface, so it stops at a wall a ray over the polygons ends on: a ray from `from`
	// ends on a border edge (no neighbour, or a tile-border edge no link crosses) short of `to`, clearly inside the edge and kWallNear off
	// `from`, refuses the leg with no walk. A ray that ends elsewhere short of `to` (a wall's corner, a filtered polygon) tells where the
	// walk likely stops: kProbeHops hops before that spot are walked first, the surface height from the ray's polygons; blocked there
	// is blocked (a long leg to a distant wall costs a few slides, not the whole way), anything else walks the whole line.
	float probeShare = -1.0f;
	Point probeAt{};
	{
		TravelQueryFilter filter(travel);
		const float extents[3] = { 1.0f, 12.0f, 1.0f };
		dtPolyRef start = 0;
		float on[3];
		std::array<dtPolyRef, 128> path;
		float t = 1.0f;
		float normal[3];
		int count = 0;
		dtStatus status = DT_FAILURE;
		if (nearestPoly(*query_, mesh_.groundForQuery(), from.data(), extents, filter, start, on) && start != 0)
			status = query_->raycast(start, on, to.data(), &filter, &t, normal, path.data(), &count, static_cast<int>(path.size()));
		if (!dtStatusFailed(status) && (status & DT_BUFFER_TOO_SMALL) == 0 && t < 1.0f && count > 0)
		{
			const dtMeshTile* tile = nullptr;
			const dtPoly* poly = nullptr;
			if (!dtStatusFailed(std::as_const(mesh_.detour()).getTileAndPolyByRef(path[static_cast<std::size_t>(count - 1)], &tile, &poly)))
			{
				const float rx = to[0] - on[0];
				const float rz = to[2] - on[2];
				const float reach = std::hypot(rx, rz);
				for (int j = 0; j < poly->vertCount; ++j)
				{
					bool linked = poly->neis[j] != 0 && (poly->neis[j] & 0x8000) == 0;
					for (unsigned int k = poly->firstLink; k != DT_NULL_LINK && !linked; k = tile->links[k].next)
						linked = tile->links[k].edge == j;
					if (linked)
						continue;
					const float* c = &tile->verts[poly->verts[j] * 3];
					const float* d = &tile->verts[poly->verts[(j + 1) % poly->vertCount] * 3];
					const float sx = d[0] - c[0];
					const float sz = d[2] - c[2];
					const float denom = rx * sz - rz * sx;
					if (std::fabs(denom) < 1e-9f)
						continue;
					const float along = ((c[0] - on[0]) * sz - (c[2] - on[2]) * sx) / denom;
					const float across = ((c[0] - on[0]) * rz - (c[2] - on[2]) * rx) / denom;
					const float edge = std::hypot(sx, sz);
					if (along > 0.0f && along < 1.0f && along * reach >= kWallNear && across * edge >= kWallMargin && (1.0f - across) * edge >= kWallMargin)
						return false;
				}
			}
			const int hops = std::max(1, static_cast<int>(std::ceil(distance(from, to) / kBodyHop)));
			const int first = static_cast<int>(t * hops) - kProbeHops;
			if (first > 0)
			{
				probeShare = static_cast<float>(first) / static_cast<float>(hops);
				probeAt = { from[0] + (to[0] - from[0]) * probeShare, from[1], from[2] + (to[2] - from[2]) * probeShare };
				bool found = false;
				for (int k = count - 1; k >= 0 && !found; --k)
					found = polyHeight(*query_, mesh_.groundForQuery(), path[static_cast<std::size_t>(k)], probeAt.data(), &probeAt[1]);
				if (!found)
					probeShare = -1.0f;
			}
		}
	}
	if (probeShare > 0.0f)
	{
		// The same hops as the whole walk (hops of the whole line), from the probe's point.
		const int hops = std::max(1, static_cast<int>(std::ceil(distance(from, to) / kBodyHop)));
		Point at = probeAt;
		for (int i = static_cast<int>(probeShare * hops + 0.5f) + 1; i <= hops; ++i)
		{
			const Point target{ from[0] + (to[0] - from[0]) * i / hops, at[1], from[2] + (to[2] - from[2]) * i / hops };
			bool blocked = false;
			Point out;
			if (!slide(at, target, { 1.0f, 12.0f, 1.0f }, out, blocked, travel) || blocked)
				return false;
			at = out;
		}
	}
	if (!open(from, to, nullptr, &middle) || std::fabs(middle.back() - to[1]) > kLevelTolerance)
		return false;
	const float length = distance(from, to);
	if (length < 1e-3f)
		return true;
	const float sideX = -(to[2] - from[2]) / length * radius;
	const float sideZ = (to[0] - from[0]) / length * radius;
	for (const float sign : { 1.0f, -1.0f })
	{
		const Point a{ from[0] + sign * sideX, from[1], from[2] + sign * sideZ };
		const Point b{ to[0] + sign * sideX, to[1], to[2] + sign * sideZ };
		if (!open(a, b, &middle, nullptr))
			return false;
	}
	return true;
}

// The body's width walk for the straight-walk shortcut: the goal is ground the body fits on (no wall or ledge within r: a chaser's exact goal on
// a ledge edge walked a fighter off the upper floor, ksim_fight_levels; such a click keeps the snap and push), and the leg walks clear for the
// whole body. One polygon-corridor ray with the same filter confirms the walk crosses no door polygon (water and closed doors are the filter's).
bool NavQuery::straightWalk(const Point& from, const Point& to, const TravelFilter& travel) const
{
	PolyLoc at;
	if (distance(from, to) < 1e-3f || !locate(to, { 1.0f, 12.0f, 1.0f }, at, travel) || wallDistance(at, travel.radius) < travel.radius
		|| !walkLeg(from, to, travel.radius, travel))
		return false;
	TravelQueryFilter filter(travel);
	const float extents[3] = { 1.0f, 12.0f, 1.0f };
	dtPolyRef a = 0;
	dtPolyRef b = 0;
	float nearA[3];
	float nearB[3];
	if (!nearestPoly(*query_, mesh_.groundForQuery(), from.data(), extents, filter, a, nearA) || a == 0
		|| !nearestPoly(*query_, mesh_.groundForQuery(), to.data(), extents, filter, b, nearB) || b == 0)
		return false;
	// The ray runs polygon to polygon over the links. Where it stops short on a seam (a tile line whose links do not cover the span: the Hub
	// tile line x -50688 stops 3 of 25 clicks, k16.15.120) and walkLeg's own walk (a locate at every hop) went clear across, the ray goes on
	// from the polygon found just past the stop, so the door check still sees every polygon the walk crosses.
	std::vector<dtPolyRef> hit(kMaxPathPolys);
	Point legFrom = { nearA[0], nearA[1], nearA[2] };
	const Point legTo = { nearB[0], nearB[1], nearB[2] };
	dtPolyRef ref = a;
	for (int resume = 0; resume < kSeamResumes; ++resume)
	{
		float t = 0.0f;
		float normal[3];
		int count = 0;
		if (dtStatusFailed(query_->raycast(ref, legFrom.data(), legTo.data(), &filter, &t, normal, hit.data(), &count, kMaxPathPolys)))
			return false;
		for (int i = 0; i < count; ++i)
			if (mesh_.doorOfRef_.count(hit[static_cast<std::size_t>(i)]) != 0)
				return false;
		const float left = distance(legFrom, legTo);
		if (t >= 1.0f || (1.0f - t) * left < 0.3f) // the ray may stop a hair short on a boundary click
			return true;
		// 0.05 u past the stop, along the leg: the polygon there, if the ground goes on
		const Point past = { legFrom[0] + (t + 0.05f / left) * (legTo[0] - legFrom[0]), legFrom[1] + (t + 0.05f / left) * (legTo[1] - legFrom[1]),
			legFrom[2] + (t + 0.05f / left) * (legTo[2] - legFrom[2]) };
		dtPolyRef beyond = 0;
		const float tight[3] = { 0.3f, 1.5f, 0.3f };
		if (!nearestPoly(*query_, mesh_.groundForQuery(), past.data(), tight, filter, beyond, legFrom.data()) || beyond == 0)
			return false;
		ref = beyond;
	}
	return false;
}

std::vector<CorridorPortal> NavQuery::corridor(const std::vector<Point>& points, float clearLimit, const TravelFilter& travel) const
{
	std::vector<CorridorPortal> out;
	if (points.size() < 2)
		return out;
	TravelQueryFilter filter(travel);
	const dtQueryFilter walls = wallFilter();
	const dtNavMesh& nav = *query_->getAttachedNavMesh();
	const float extents[3] = { 1.0f, 12.0f, 1.0f };
	const auto wallClear = [&](dtPolyRef ref, const Point& at)
	{
		float hit = 0.0f;
		float hitPos[3];
		float hitNormal[3];
		if (dtStatusFailed(query_->findDistanceToWall(ref, at.data(), clearLimit, &walls, &hit, hitPos, hitNormal)))
			return 0.0f;
		return hit;
	};
	const auto pointPortal = [&](const Point& at, dtPolyRef ref, int index)
	{
		CorridorPortal portal;
		portal.left = at;
		portal.right = at;
		portal.ref = ref;
		portal.point = index;
		// The wall clearance of the bend (0 at a wall's vertex): the walker pushes its aim off it by r + 5 - clearance (PATH_WALK.md, kenshi-e9s9.23).
		if (ref != 0)
			portal.clearLeft = portal.clearRight = wallClear(ref, at);
		out.push_back(portal);
	};
	std::vector<dtPolyRef> hit(kMaxPathPolys);
	dtPolyRef here = 0; // the polygon the walker is in at the end of the last leg (0 = unknown)
	for (std::size_t i = 1; i < points.size(); ++i)
	{
		const Point& a = points[i - 1];
		const Point& b = points[i];
		const int index = static_cast<int>(i);
		float nearA[3];
		float nearB[3];
		dtPolyRef startRef = here;
		dtPolyRef endRef = 0;
		const bool locatedEnd = nearestPoly(*query_, mesh_.groundForQuery(), b.data(), extents, filter, endRef, nearB) && endRef != 0;
		bool chained = startRef != 0;
		if (chained)
		{
			// The chained polygon holds the leg's start only if the point is over it (Detour's closest point lands on it).
			float closest[3];
			bool over = false;
			if (!closestOn(*query_, mesh_.groundForQuery(), startRef, a.data(), closest, &over) || !over)
				chained = false;
		}
		if (!chained)
		{
			if (!nearestPoly(*query_, mesh_.groundForQuery(), a.data(), extents, filter, startRef, nearA) || startRef == 0)
			{
				pointPortal(b, locatedEnd ? endRef : 0, index);
				here = locatedEnd ? endRef : 0;
				continue;
			}
			if (here != 0 && startRef != here && i > 1)
				pointPortal(a, here, index - 1); // a join that leaves the polygon: a point portal at the join
		} else {
			dtVcopy(nearA, a.data());
		}
		if (distance(a, b) < 1e-3f)
		{
			here = startRef;
			continue;
		}
		float t = 0.0f;
		float normal[3];
		int count = 0;
		bool walked = locatedEnd && !dtStatusFailed(query_->raycast(startRef, nearA, nearB, &filter, &t, normal, hit.data(), &count, kMaxPathPolys))
			&& t >= 1.0f - 0.3f / distance(a, b) && count > 0 && hit[static_cast<std::size_t>(count - 1)] == endRef;
		std::vector<CorridorPortal> leg;
		for (int k = 0; walked && k + 1 < count; ++k)
		{
			const dtMeshTile* tile = nullptr;
			const dtPoly* poly = nullptr;
			nav.getTileAndPolyByRefUnsafe(hit[static_cast<std::size_t>(k)], &tile, &poly);
			const dtMeshTile* nextTile = nullptr;
			const dtPoly* nextPoly = nullptr;
			nav.getTileAndPolyByRefUnsafe(hit[static_cast<std::size_t>(k + 1)], &nextTile, &nextPoly);
			if (poly->getType() != DT_POLYTYPE_GROUND || nextPoly->getType() != DT_POLYTYPE_GROUND)
			{
				walked = false;
				break;
			}
			bool found = false;
			CorridorPortal portal;
			for (unsigned l = poly->firstLink; l != DT_NULL_LINK && !found; l = tile->links[l].next)
				if (tile->links[l].ref == hit[static_cast<std::size_t>(k + 1)])
				{
					portalOf(*tile, *poly, tile->links[l], portal.left.data(), portal.right.data());
					found = true;
				}
			if (!found)
			{
				walked = false;
				break;
			}
			// Left / right as seen along the leg: the far side (towards b) is where (right - left) x (p - left) is positive.
			const auto side = [&](const Point& p)
			{
				return (portal.right[0] - portal.left[0]) * (p[2] - portal.left[2]) - (portal.right[2] - portal.left[2]) * (p[0] - portal.left[0]);
			};
			if (side(b) < side(a))
				std::swap(portal.left, portal.right);
			portal.ref = hit[static_cast<std::size_t>(k)];
			portal.point = index;
			portal.clearLeft = wallClear(portal.ref, portal.left);
			portal.clearRight = wallClear(portal.ref, portal.right);
			if (dtVdist2D(portal.left.data(), portal.right.data()) < 0.5f)
				portal.right = portal.left;
			leg.push_back(portal);
		}
		if (walked)
		{
			out.insert(out.end(), leg.begin(), leg.end());
			here = endRef;
			if (i + 1 == points.size())
				pointPortal(b, endRef, index);
		} else {
			// A leg the ray cannot walk is walked along its own points: the planner bent the route at `a` round something, and a funnel that skipped the
			// vertex would cut the corner into the wall (kenshi-e9s9.22: a hairpin's kink 9 u beside the turn, the walker clipped the wall and re-planned).
			const bool joined = !out.empty() && out.back().left == out.back().right && out.back().left == a;
			if (i > 1 && !joined)
				pointPortal(a, startRef, index - 1);
			pointPortal(b, locatedEnd ? endRef : 0, index);
			here = locatedEnd ? endRef : 0;
		}
	}
	return out;
}

NavQuery::ClearanceCache& NavQuery::clearanceFor() const
{
	// Keys are polygon refs and link indices: replaceTiles re-links neighbour tiles (an index can name another portal) and a
	// new wall across a seam changes widths, and a door patch repaints polygons (kenshi-k16.7.63). A portal's fit reads only
	// the walls within the radius (well under a tile, 256 u), so a revision step drops the entries of the tiles that changed and
	// of their eight neighbours and keeps the rest: a streamed-in region no longer starts every label build from nothing.
	if (clearance_->revision != mesh_.revision())
	{
		// The tiles that stepped since the cache was last made current come from the mesh's change log, not from comparing every tile
		// (a whole-world mesh is 1.3 M tiles: the comparison cost 500-650 ms on the first route after each door repaint, kenshi-k16.6.872).
		// A cache older than the log keeps is emptied: an entry is a pure function of the mesh, so dropping more only recomputes.
		std::vector<TileCoord> stepped;
		std::set<std::pair<int, int>> changed;
		if (!mesh_.changesSince(clearance_->changes, stepped))
			clearance_->known.clear();
		for (const TileCoord& at : stepped)
			if (!clearance_->known.empty())
				changed.insert({ at.x, at.z });
		const dtNavMesh& nav = mesh_.detour();
		for (auto it = clearance_->known.begin(); !changed.empty() && it != clearance_->known.end();)
		{
			const dtPolyRef ref = static_cast<dtPolyRef>(it->first >> 32);
			bool drop = !nav.isValidPolyRef(ref);
			if (!drop)
			{
				unsigned salt = 0;
				unsigned tile = 0;
				unsigned poly = 0;
				nav.decodePolyId(ref, salt, tile, poly);
				const dtMeshHeader* header = nav.getTile(static_cast<int>(tile))->header;
				for (int dz = -1; dz <= 1 && !drop; ++dz)
					for (int dx = -1; dx <= 1 && !drop; ++dx)
						drop = changed.count({ header->x + dx, header->y + dz }) != 0;
			}
			it = drop ? clearance_->known.erase(it) : std::next(it);
		}
		clearance_->changes = mesh_.changeCount();
		clearance_->revision = mesh_.revision();
	}
	return *clearance_;
}

std::size_t NavQuery::clearanceEntries() const
{
	return clearanceFor().known.size();
}

bool NavQuery::standsOnLocked(const Point& point, const Point& halfExtents, DoorKey& door) const
{
	TravelFilter any;
	any.throughLocks = true;
	PolyLoc loc;
	if (!locate(point, halfExtents, loc, any))
		return false;
	const dtMeshTile* tile = mesh_.detour().getTileAt(loc.tileX, loc.tileZ, 0);
	if (tile == nullptr)
		return false;
	const auto found = mesh_.doorOfRef_.find(mesh_.detour().getPolyRefBase(tile) | static_cast<dtPolyRef>(loc.poly));
	if (found == mesh_.doorOfRef_.end() || mesh_.appliedDoors().get(found->second).state != DoorState::Locked)
		return false;
	// Inside the leaf, not pressed against its edge: a walker the lock just stopped stands at the boundary (the slide ends exactly on it)
	// and the locate box (a unit) still finds the polygon, which must not read as an occupant leaving (rwh.231: the occupant is on the shut
	// band; a walker planned through the closing gate is the crossing set's, NavQuery::slide).
	const dtPoly& poly = tile->polys[loc.poly];
	double area = 0.0;
	for (int v = 0; v < poly.vertCount; ++v)
	{
		const float* a = &tile->verts[poly.verts[v] * 3];
		const float* b = &tile->verts[poly.verts[(v + 1) % poly.vertCount] * 3];
		area += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
	}
	constexpr double kInset = 0.5;
	for (int v = 0; v < poly.vertCount; ++v)
	{
		const float* a = &tile->verts[poly.verts[v] * 3];
		const float* b = &tile->verts[poly.verts[(v + 1) % poly.vertCount] * 3];
		const double length = std::hypot(static_cast<double>(b[0]) - a[0], static_cast<double>(b[2]) - a[2]);
		const double side = ((static_cast<double>(b[0]) - a[0]) * (point[2] - a[2]) - (static_cast<double>(b[2]) - a[2]) * (point[0] - a[0])) / std::max(length, 1.0e-9);
		if ((area > 0.0 ? side : -side) < kInset)
			return false;
	}
	door = found->second;
	return true;
}

bool NavQuery::passesOtherLocked(const std::vector<DoorKey>& doors, DoorKey held) const
{
	for (const DoorKey door : doors)
		if (door != held && mesh_.appliedDoors().get(door).state == DoorState::Locked)
			return true;
	return false;
}


// The clearance components after a few tile slots changed (kenshi-k16.7.203: a building's rebake swaps tiles; the labels of a whole-world mesh took
// seconds to build). Only the polygons of the changed tiles and the ring of tiles round them (the window) are relabelled, over a union-find of the
// window's own polygons and the polygons outside it that they touch (the portals). Everything outside the window is unchanged, so a label that
// reached it keeps its meaning, provided the portals of one old label are still joined inside the window; when they are not (the change may have
// cut the component) it returns false and the radius is rebuilt whole. Labels that the window joins are merged. The partition equals a whole build's.
template <class Cache, class Labels, class Slots>
bool updateLabels(const Cache& cc, Labels& r, float radius, const std::vector<int>& changed, const Slots& now, const dtNavMesh& nav,
	const dtNavMeshQuery& query, ClearanceMap& cache)
{
	std::set<std::pair<int, int>> window;
	for (const int t : changed)
	{
		for (const auto* info : { &cc.slots[static_cast<std::size_t>(t)], &now[static_cast<std::size_t>(t)] })
		{
			if (!info->valid)
				continue;
			for (int dz = -1; dz <= 1; ++dz)
				for (int dx = -1; dx <= 1; ++dx)
					window.insert({ info->x + dx, info->z + dz });
		}
		const dtMeshTile* tile = nav.getTile(t);
		r.slot[static_cast<std::size_t>(t)].assign(tile->header != nullptr ? static_cast<std::size_t>(tile->header->polyCount) : 0, 0u);
	}
	const auto inWindow = [&](dtPolyRef ref)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		return window.count({ tile->header->x, tile->header->y }) != 0;
	};
	std::vector<dtPolyRef> inside;
	for (const auto& [x, z] : window)
	{
		const dtMeshTile* tile = nav.getTileAt(x, z, 0);
		if (tile == nullptr)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
			inside.push_back(nav.getPolyRefBase(tile) | static_cast<dtPolyRef>(p));
	}
	std::unordered_map<dtPolyRef, dtPolyRef> parent;
	const auto find = [&](dtPolyRef a)
	{
		parent.emplace(a, a);
		while (parent[a] != a)
		{
			parent[a] = parent[parent[a]];
			a = parent[a];
		}
		return a;
	};
	const auto unite = [&](dtPolyRef a, dtPolyRef b) { parent[find(a)] = find(b); };
	std::vector<dtPolyRef> outside; // the polygons outside the window that a window polygon links to, in first-seen order
	std::set<dtPolyRef> outsideSeen;
	for (const dtPolyRef ref : inside)
	{
		find(ref);
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
		{
			const dtLink& link = tile->links[i];
			if (link.ref == 0)
				continue;
			float left[3];
			float right[3];
			portalOf(*tile, *poly, link, left, right);
			if (fits(query, cache, ref, i, left, right, radius))
				unite(ref, link.ref);
			if (!inWindow(link.ref) && outsideSeen.insert(link.ref).second)
				outside.push_back(link.ref);
		}
	}
	// The same links seen from the outside polygons (a portal is joined when either side fits).
	std::vector<dtPolyRef> portals;
	for (const dtPolyRef ref : outside)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
		{
			const dtLink& link = tile->links[i];
			if (link.ref == 0 || !inWindow(link.ref))
				continue;
			float left[3];
			float right[3];
			portalOf(*tile, *poly, link, left, right);
			if (fits(query, cache, ref, i, left, right, radius))
				unite(ref, link.ref);
		}
	}
	const auto labelAt = [&](dtPolyRef ref)
	{
		unsigned salt = 0;
		unsigned tile = 0;
		unsigned poly = 0;
		nav.decodePolyId(ref, salt, tile, poly);
		return r.slot[tile][poly];
	};
	// An outside polygon is a portal when the window's union-find joined it to a window polygon (it is a node with a parent other than itself,
	// or someone's parent): count it by whether its class holds a window polygon.
	std::map<dtPolyRef, std::set<std::uint32_t>> classLabels; // class root -> the old labels of its portals
	std::map<std::uint32_t, std::set<dtPolyRef>> labelClasses; // old label -> the classes its portals are in
	std::set<dtPolyRef> windowRoots;
	for (const dtPolyRef ref : inside)
		windowRoots.insert(find(ref));
	for (const dtPolyRef ref : outside)
	{
		const dtPolyRef root = find(ref);
		if (windowRoots.count(root) == 0)
			continue; // not joined to anything in the window
		const std::uint32_t label = labelAt(ref);
		classLabels[root].insert(label);
		labelClasses[label].insert(root);
	}
	for (const auto& entry : labelClasses)
	{
		if (entry.second.size() > 1)
			return false; // the old component may have run through the window: rebuild it whole
	}
	std::unordered_map<std::uint32_t, std::uint32_t> merge;
	std::map<dtPolyRef, std::uint32_t> assigned;
	for (const dtPolyRef ref : inside)
	{
		const dtPolyRef root = find(ref);
		auto found = assigned.find(root);
		if (found == assigned.end())
		{
			const auto labels = classLabels.find(root);
			std::uint32_t label = r.next;
			if (labels == classLabels.end())
				++r.next;
			else
			{
				label = *labels->second.begin();
				for (const std::uint32_t other : labels->second)
					if (other != label)
						merge[other] = label;
			}
			found = assigned.emplace(root, label).first;
		}
		unsigned salt = 0;
		unsigned tile = 0;
		unsigned poly = 0;
		nav.decodePolyId(ref, salt, tile, poly);
		r.slot[tile][poly] = found->second;
	}
	if (!merge.empty())
	{
		for (std::vector<std::uint32_t>& slot : r.slot)
			for (std::uint32_t& label : slot)
			{
				const auto to = merge.find(label);
				if (to != merge.end())
					label = to->second;
			}
	}
	return true;
}

// Brings the labels for `radius` up to date: follows a mesh change (a window update, or every label dropped) and runs `budget` polygons of a
// pending whole build. True when the labels for `radius` exist afterwards; an offMesh mesh never has any.
bool NavQuery::buildComponents(float radius, int budget) const
{
	constexpr std::size_t kMaxRadiusClasses = 32;
	ClearanceCache& cc = *clearance_;
	const dtNavMesh& nav = mesh_.detour();
	if (cc.geometry != mesh_.geometryRevision())
	{
		cc.geometry = mesh_.geometryRevision();
		std::vector<ClearanceCache::SlotInfo> now(static_cast<std::size_t>(nav.getMaxTiles()));
		std::vector<int> changed; // slots whose tile is not the one the labels were computed on
		cc.offMesh = false;
		for (int t = 0; t < nav.getMaxTiles(); ++t)
		{
			const dtMeshTile* tile = nav.getTile(t);
			ClearanceCache::SlotInfo& info = now[static_cast<std::size_t>(t)];
			info.salt = tile->salt;
			info.valid = tile->header != nullptr;
			if (info.valid)
			{
				info.x = tile->header->x;
				info.z = tile->header->y;
				cc.offMesh = cc.offMesh || tile->header->offMeshConCount > 0;
			}
			if (cc.slots.size() != now.size() || cc.slots[static_cast<std::size_t>(t)].salt != info.salt || cc.slots[static_cast<std::size_t>(t)].valid != info.valid)
				changed.push_back(t);
		}
		// A few swapped tiles (a building's rebake) relabel a window round them; a new mesh, a streamed region or a build in flight start over.
		constexpr std::size_t kMaxIncrementalSlots = 64;
		const bool incremental = cc.slots.size() == now.size() && !cc.build.active && changed.size() <= kMaxIncrementalSlots && !cc.offMesh;
#if KSIM_PROFILE
		if (!cc.labels.empty() || cc.build.active)
			std::fprintf(stderr, "COMPONENTS drop cache=%p rev=%llu incremental=%d changed=%zu slots=%zu->%zu building=%d labels=%zu\n", static_cast<const void*>(&cc), static_cast<unsigned long long>(cc.geometry), incremental ? 1 : 0, changed.size(), cc.slots.size(), now.size(), cc.build.active ? 1 : 0, cc.labels.size());
#endif
		cc.build = {};
		if (!incremental)
			cc.labels.clear();
		else
		{
			ClearanceMap& cache = clearanceFor().known;
			for (auto it = cc.labels.begin(); it != cc.labels.end();)
			{
				if (updateLabels(cc, it->second, it->first, changed, now, nav, *query_, cache))
				{
					++cc.updates;
					++it;
				} else {
					++cc.fallbacks;
#if KSIM_PROFILE
					if (std::getenv("KSIM_SLOWQ"))
						std::fprintf(stderr, "COMPONENTS fallback cache=%p r=%.2f changed=%zu (a swapped tile split a component: the radius is built again whole)\n", static_cast<const void*>(&cc), it->first, changed.size());
#endif
					it = cc.labels.erase(it);
				}
			}
		}
		cc.slots = std::move(now);
	}
	if (cc.offMesh)
		return false;
	if (cc.labels.count(radius) == 0)
	{
		if (budget <= 0)
			return false;
		if (cc.labels.size() >= kMaxRadiusClasses)
		{
			cc.labels.clear();
			cc.wanted.clear();
		}
		ClearanceCache::Build& build = cc.build;
		if (build.active && build.radius != radius)
			return false; // one build at a time: the other radius waits for it
		const auto began = std::chrono::steady_clock::now();
		if (!build.active)
		{
			build = {};
			build.active = true;
			build.radius = radius;
			build.tileBase.assign(static_cast<std::size_t>(nav.getMaxTiles()), 0);
			for (int t = 0; t < nav.getMaxTiles(); ++t)
			{
				const dtMeshTile* tile = nav.getTile(t);
				if (tile->header == nullptr)
					continue;
				build.tileBase[static_cast<std::size_t>(t)] = build.total;
				build.total += static_cast<std::uint32_t>(tile->header->polyCount);
			}
			build.parent.reserve(build.total); // filled in slices below: a 24 M polygon world is 96 MB, not one tick's work (k16.24.28)
		}
		if (build.parent.size() < build.total)
		{
			const std::size_t from = build.parent.size();
			const std::size_t to = std::min<std::size_t>(build.total, from + static_cast<std::size_t>(budget) * 16);
			for (std::size_t i = from; i < to; ++i)
				build.parent.push_back(static_cast<std::uint32_t>(i));
			build.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
			budget -= static_cast<int>((to - from) / 16); // the fill is this call's work too: a slice that only just finished it joins nothing more
			if (build.parent.size() < build.total) // a whole build (budget past the world) fills it in this call and goes on to join
				return false;
		}
		std::vector<std::uint32_t>& parent = build.parent;
		const auto root = [&](std::uint32_t i)
		{
			while (parent[i] != i)
				i = parent[i] = parent[parent[i]];
			return i;
		};
		const auto dense = [&](dtPolyRef ref)
		{
			unsigned salt = 0;
			unsigned tile = 0;
			unsigned poly = 0;
			nav.decodePolyId(ref, salt, tile, poly);
			return build.tileBase[tile] + poly;
		};
		bool paused = false;
		for (; !build.linked && build.tile < nav.getMaxTiles() && !paused; paused || (++build.tile, build.poly = 0, false)) // a pause keeps the tile and polygon it stopped at (a break would run the increment and skip the tile's rest)
		{
			const dtMeshTile* tile = nav.getTile(build.tile);
			if (tile->header == nullptr)
				continue;
			for (; build.poly < tile->header->polyCount; ++build.poly)
			{
				if (budget-- <= 0)
				{
					paused = true;
					break;
				}
				const int p = build.poly;
				const dtPoly& poly = tile->polys[p];
				const dtPolyRef ref = nav.getPolyRefBase(tile) | static_cast<dtPolyRef>(p);
				for (unsigned i = poly.firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
				{
					const dtLink& link = tile->links[i];
					if (link.ref == 0)
						continue;
					const std::uint32_t a = root(build.tileBase[static_cast<std::size_t>(build.tile)] + static_cast<std::uint32_t>(p));
					const std::uint32_t b = root(dense(link.ref));
					if (a == b)
						continue;
					float left[3];
					float right[3];
					portalOf(*tile, poly, link, left, right);
					if (portalFits(*wallQuery_, ref, left, right, radius)) // not through the shared `known` map: 24 M polygons' portals made it GBs and its rehashes stalled the tick 0.1-0.6 s (k16.24.28)
						parent[a] = b;
				}
			}
		}
		build.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
#if KSIM_PROFILE
		knav::measure::loadNs[knav::measure::kLoadComponents].fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count()), std::memory_order_relaxed);
		knav::measure::loadCount[knav::measure::kLoadComponents].fetch_add(1, std::memory_order_relaxed);
#endif
		if (paused)
			return false;
		build.linked = true;
		ClearanceCache::RadiusLabels& label = build.label;
		if (label.slot.empty())
		{
			label.next = build.total;
			label.slot.resize(static_cast<std::size_t>(nav.getMaxTiles()));
		}
		for (; build.finTile < nav.getMaxTiles(); ++build.finTile, build.finPoly = 0)
		{
			const dtMeshTile* tile = nav.getTile(build.finTile);
			if (tile->header == nullptr)
				continue;
			std::vector<std::uint32_t>& out = label.slot[static_cast<std::size_t>(build.finTile)];
			if (build.finPoly == 0)
				out.resize(static_cast<std::size_t>(tile->header->polyCount));
			for (; build.finPoly < tile->header->polyCount; ++build.finPoly)
			{
				if ((build.finPoly & 15) == 0 && budget-- <= 0) // writing a label is ~1/16 of the cost of joining a polygon
				{
					build.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
					return false;
				}
				out[static_cast<std::size_t>(build.finPoly)] = root(build.tileBase[static_cast<std::size_t>(build.finTile)] + static_cast<std::uint32_t>(build.finPoly));
			}
		}
#if KSIM_PROFILE
		if (std::getenv("KSIM_SLOWQ"))
			std::fprintf(stderr, "COMPONENTS cache=%p r=%.2f polys=%u ms=%.1f bytes=%llu\n", static_cast<const void*>(&cc), radius, build.total, static_cast<double>(build.ns) / 1.0e6,
				static_cast<unsigned long long>(2ull * sizeof(std::uint32_t) * build.total));
#endif
		ClearanceCache::RadiusLabels done = std::move(build.label);
		cc.build = {};
		++cc.builds;
		cc.labels.emplace(radius, std::move(done));
	}
	return true;
}

// One slice of the pending label build, called once per sim tick by the live server (sliced mode). A polygon count, never wall time.
void NavQuery::advanceComponents() const
{
	if (!gSlicedComponents.load(std::memory_order_relaxed))
		return;
	ClearanceCache& cc = *clearance_;
	buildComponents(0.0f, 0); // follow a mesh change: it drops the labels and keeps `wanted`
	float target = -1.0f;
	if (cc.build.active)
		target = cc.build.radius;
	else
		for (const float wanted : cc.wanted)
			if (cc.labels.count(wanted) == 0) { target = wanted; break; }
	if (target < 0.0f)
		return;
	int slice = gSlicePolys.load(std::memory_order_relaxed);
#if KSIM_PROFILE
	// Dev: KSIM_COMPONENTS_SLICE_POLYS=<n> sets the slice, 0 builds whole.
	static const int sliceEnv = std::getenv("KSIM_COMPONENTS_SLICE_POLYS") != nullptr ? std::atoi(std::getenv("KSIM_COMPONENTS_SLICE_POLYS")) : -1;
	if (sliceEnv == 0)
		slice = std::numeric_limits<int>::max();
	else if (sliceEnv > 0)
		slice = sliceEnv;
#endif
	buildComponents(target, slice);
}

bool NavQuery::refusedByComponents(dtPolyRef startRef, dtPolyRef endRef, const Point& end, float radius, bool exemptFirst) const
{
	ClearanceCache& cc = *clearance_;
	const dtNavMesh& nav = mesh_.detour();
	if (!buildComponents(radius, 0))
	{
		// Not labelled. Whole mode (tests, replays) builds at once. Sliced mode (live server, k16.24.5): a query never advances a build,
		// advanceComponents does, once per sim tick, so the answer depends on the ticks since the mesh changed and not on query history.
		// Until its labels are built the answer is "no refusal", a radius never seen included (k16.24.28: the whole build on first query stalled the tick 5-60 s).
		if (gSlicedComponents.load(std::memory_order_relaxed))
		{
			cc.wanted.insert(radius);
			return false; // a radius never seen joins `wanted` and is built by the ticks: a query never builds (k16.24.28)
		}
		if (!buildComponents(radius, std::numeric_limits<int>::max()))
			return false;
	}
	const auto labelOf = [&](const ClearanceCache::RadiusLabels& r, dtPolyRef ref)
	{
		unsigned salt = 0;
		unsigned tile = 0;
		unsigned poly = 0;
		nav.decodePolyId(ref, salt, tile, poly);
		return r.slot[tile][poly];
	};
	const auto found = cc.labels.find(radius);
	const ClearanceCache::RadiusLabels& label = found->second;
	// The comps a polygon's own is joined by an exempt hop: its neighbours' (the goal's last hop, the start's first).
	const auto reachable = [&](dtPolyRef ref, bool withNeighbours, std::vector<std::uint32_t>& out)
	{
		out.push_back(labelOf(label, ref));
		if (!withNeighbours)
			return;
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
			if (tile->links[i].ref != 0)
				out.push_back(labelOf(label, tile->links[i].ref));
	};
	std::vector<std::uint32_t> from;
	std::vector<std::uint32_t> to;
	reachable(startRef, exemptFirst, from);
	reachable(endRef, true, to);
	// The squeeze retry (clearanceCorridor squeezeReach 2r) exempts portals within 2r of the goal that touch a wall-band polygon: walk those
	// links out from the goal's polygon (a portal's test is the same from both sides) and take every component they reach.
	if (radius > 0.0f)
	{
		const float reach = 2.0f * radius;
		std::vector<dtPolyRef> todo{ endRef };
		std::vector<dtPolyRef> seen{ endRef };
		for (std::size_t n = 0; n < todo.size(); ++n)
		{
			const dtMeshTile* tile = nullptr;
			const dtPoly* poly = nullptr;
			nav.getTileAndPolyByRefUnsafe(todo[n], &tile, &poly);
			for (unsigned i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
			{
				const dtLink& link = tile->links[i];
				if (link.ref == 0 || std::find(seen.begin(), seen.end(), link.ref) != seen.end())
					continue;
				const dtMeshTile* nextTile = nullptr;
				const dtPoly* nextPoly = nullptr;
				nav.getTileAndPolyByRefUnsafe(link.ref, &nextTile, &nextPoly);
				float left[3];
				float right[3];
				portalOf(*tile, *poly, link, left, right);
				float t = 0.0f;
				if ((poly->getArea() == static_cast<unsigned char>(Area::Edge) || nextPoly->getArea() == static_cast<unsigned char>(Area::Edge))
					&& dtDistancePtSegSqr2D(end.data(), left, right, t) <= reach * reach)
				{
					seen.push_back(link.ref);
					todo.push_back(link.ref);
					to.push_back(labelOf(label, link.ref));
				}
			}
		}
	}
	for (const std::uint32_t a : from)
		if (std::find(to.begin(), to.end(), a) != to.end())
			return false;
	return true;
}

bool NavQuery::componentsRefuse(const Point& from, const Point& to, float radius) const
{
	PolyLoc a;
	PolyLoc b;
	const Point reach{ 40.0f, 400.0f, 40.0f };
	if (!locate(from, reach, a) || !locate(to, reach, b))
		return false;
	const auto refOf = [&](const PolyLoc& loc)
	{
		return mesh_.detour().getPolyRefBase(mesh_.detour().getTileAt(loc.tileX, loc.tileZ, 0)) | static_cast<dtPolyRef>(loc.poly);
	};
	return refusedByComponents(refOf(a), refOf(b), to, radius, false);
}

std::uint64_t NavQuery::componentsDigest(float radius) const
{
	const dtNavMesh& nav = mesh_.detour();
	for (int t = 0; t < nav.getMaxTiles(); ++t)
	{
		const dtMeshTile* tile = nav.getTile(t);
		if (tile->header == nullptr || tile->header->polyCount == 0)
			continue;
		buildComponents(radius, std::numeric_limits<int>::max());
		break;
	}
	const auto found = clearance_->labels.find(radius);
	if (found == clearance_->labels.end())
		return 0;
	// The partition, not the ids: each label by order of first appearance (tile slots differ between meshes, polygons within a tile do not).
	std::map<std::uint32_t, std::uint32_t> canon;
	std::vector<const dtMeshTile*> order;
	for (int t = 0; t < nav.getMaxTiles(); ++t)
		if (nav.getTile(t)->header != nullptr)
			order.push_back(nav.getTile(t));
	std::sort(order.begin(), order.end(), [](const dtMeshTile* a, const dtMeshTile* b) { return std::make_pair(a->header->y, a->header->x) < std::make_pair(b->header->y, b->header->x); });
	std::uint64_t hash = 1469598103934665603ull;
	for (const dtMeshTile* tile : order)
	{
		const std::vector<std::uint32_t>& slot = found->second.slot[static_cast<std::size_t>(tile - nav.getTile(0))];
		for (const std::uint32_t label : slot)
		{
			const std::uint32_t id = canon.emplace(label, static_cast<std::uint32_t>(canon.size())).first->second;
			hash = (hash ^ id) * 1099511628211ull;
		}
	}
	return hash;
}

unsigned NavQuery::componentStat(int which) const
{
	return which == 0 ? clearance_->builds : which == 1 ? clearance_->updates : clearance_->fallbacks;
}

PathResult NavQuery::findPath(const Point& from, const Point& to, const Point& halfExtents,
	const TravelFilter& travel) const
{
#if defined(KSIM_PROFILE) && KSIM_PROFILE
	++measure::call.findPaths;
#endif
	DoorKey held = 0;
	if (!travel.throughLocks && standsOnLocked(from, halfExtents, held))
	{
		TravelFilter leave = travel;
		leave.throughLocks = true;
		PathResult out = findPathFrom(from, to, halfExtents, leave);
		if (out.complete && !passesOtherLocked(out.doors, held))
		{
			// The leaf is a long thin strip of polygons and its search may run the body along it to an end rather than off its side (Heft's gate,
			// kenshi-m80i: a diagonal order walked the strip, was stopped at the edge and re-planned the long way round). A step off the side first,
			// when the way on from there is no longer, keeps the body's walk-off short.
			PathResult side;
			if (leaveSideways(from, to, halfExtents, travel, leave, held, side) && side.length < out.length)
				return side;
			return out;
		}
	}
	return findPathFrom(from, to, halfExtents, travel);
}

bool NavQuery::leaveSideways(const Point& from, const Point& to, const Point& halfExtents, const TravelFilter& travel, const TravelFilter& leave,
	DoorKey held, PathResult& best) const
{
	constexpr int kDirections = 8;
	constexpr float kStep = 4.0f; // past the leaf's half width and the locate box (a unit)
	constexpr int kTried = 3;
	struct Exit { Point point; float guess; };
	std::vector<Exit> exits;
	const Point extents{ 1.0f, 12.0f, 1.0f };
	for (int i = 0; i < kDirections; ++i)
	{
		const double angle = 2.0 * 3.14159265358979323846 * i / kDirections;
		Point p{ from[0] + kStep * static_cast<float>(std::sin(angle)), from[1], from[2] + kStep * static_cast<float>(std::cos(angle)) };
		PolyLoc loc;
		DoorKey on = 0;
		if (!locate(p, extents, loc, leave) || std::fabs(loc.point[1] - from[1]) > 12.0f)
			continue;
		p = loc.point;
		if ((standsOnLocked(p, extents, on) && on == held) || !walkLeg(from, p, 0.0f, leave))
			continue;
		exits.push_back({ p, kStep + distance(p, to) });
	}
	std::sort(exits.begin(), exits.end(), [](const Exit& a, const Exit& b) { return a.guess < b.guess; });
	bool found = false;
	for (std::size_t i = 0; i < exits.size() && i < static_cast<std::size_t>(kTried); ++i)
	{
		PathResult onward = findPathFrom(exits[i].point, to, halfExtents, travel);
		if (!onward.complete || onward.points.empty() || (found && kStep + onward.length >= best.length))
			continue;
		onward.points.insert(onward.points.begin(), from);
		onward.length += kStep;
		onward.cost += kStep;
		best = std::move(onward);
		found = true;
	}
	return found;
}

PathResult NavQuery::findPathFrom(const Point& from, const Point& to, const Point& halfExtents,
	const TravelFilter& travel) const
{
	Point snappedStart{};
	PathResult result = planPath(from, to, halfExtents, travel, &snappedStart);
	if (result.found && travel.radius > 0.0f && result.doors.size() == 1 && result.points.size() >= 2)
		throughDoorMiddle(result, from, to, halfExtents, travel, snappedStart);
	return result;
}

PathResult NavQuery::planPath(const Point& from, const Point& to, const Point& halfExtents,
	const TravelFilter& travel, Point* snappedStart) const
{
	// The refit route first (a start in a wall's band is planned from the nearest ground the body fits). When that route doubles back
	// (the refit can lie up to 4 r away, across the room), the start's own polygon is planned too, its way out exempt from the clearance
	// test, and the shorter complete route stays (kenshi-k16.6.357). Only the detoured routes change: a plain refit is kept as it was.
	bool banded = false;
	Point snapped{};
	PathResult refit = planPathFrom(from, to, halfExtents, travel, &snapped, false, &banded);
	if (snappedStart != nullptr)
		*snappedStart = snapped;
	const double direct = std::hypot(to[0] - from[0], to[2] - from[2]);
	// What the body walks: the route's own length plus the leg from where it stands to the route's first point (the refit's).
	const auto walked = [&](const PathResult& route)
	{
		return route.length + (route.points.empty() ? 0.0 : std::hypot(route.points[0][0] - from[0], route.points[0][2] - from[2]));
	};
	// A refit whose first point the walker cannot reach from where the body stands (a wall corner between: the Hub bar foyer, k16.8.54) is no
	// route at all: the body slides to a halt on it and the walk is abandoned unseen. The start's own polygon is planned instead, whatever it walks.
	const bool leadShut = banded && refit.found && !refit.points.empty() && !walkLeg(from, refit.points[0], 0.0f, travel);
	// A refit that ran out of nodes is a hopeless pair: a second search from the own polygon would spend a second budget on it.
	if (!banded || refit.failure == PathResult::Failure::OutOfNodes || !refit.found || (!leadShut && walked(refit) <= kBandDetour * direct + kBandSlack))
		return refit;
	PathResult own = planPathFrom(from, to, halfExtents, travel, nullptr, true, &banded);
	// Both searches' work is the call's work, whichever route stays (the deterministic cost count the route soak gates on).
	own.clearanceNodes += refit.clearanceNodes;
	refit.clearanceNodes = own.clearanceNodes;
	if (!own.found || !own.complete || (!leadShut && walked(own) >= kBandSaving * walked(refit)))
		return refit;
	// The exempt first hop may cut a corner: the walk keeps every sample at least as far from the walls as the body's own spot is (or r).
	const float r = travel.radius;
	const Point reach{ 1.0f, std::min(halfExtents[1], 4.0f * r), 1.0f };
	const auto wallAt = [&](const Point& at)
	{
		PolyLoc loc;
		return locate(at, reach, loc, travel) ? wallDistance(loc, r) : 0.0f;
	};
	// Never below kStartPush: a start standing on a wall (distance 0) must not license a route along it.
	const float floorDistance = std::max(std::min(wallAt(snapped), r) - kBandCut, kStartPush);
	for (std::size_t i = 1; i < own.points.size(); ++i)
	{
		const Point& a = own.points[i - 1];
		const Point& b = own.points[i];
		const int steps = std::max(1, static_cast<int>(distance(a, b) / kClearanceStep));
		for (int k = 1; k <= steps; ++k)
		{
			Point at;
			dtVlerp(at.data(), a.data(), b.data(), static_cast<float>(k) / static_cast<float>(steps));
			if (wallAt(at) < floorDistance)
				return refit;
		}
	}
	return own;
}

PathResult NavQuery::planPathFrom(const Point& from, const Point& to, const Point& halfExtents,
	const TravelFilter& travel, Point* snappedStart, bool ownStart, bool* exempted) const
{
	PathResult result;
	bool exemptFirst = false;
	ClearanceMap& clearance = clearanceFor().known;
	TravelQueryFilter filter(travel);
	dtPolyRef startRef = 0;
	dtPolyRef endRef = 0;
	Point start;
	Point end;
	if (!snapToMesh(*query_, mesh_.groundForQuery(), from, halfExtents, startRef, start, filter))
	{
		result.failure = PathResult::Failure::StartOffMesh;
		return result;
	}
	if (!snapToMesh(*query_, mesh_.groundForQuery(), to, halfExtents, endRef, end, filter))
	{
		result.failure = PathResult::Failure::EndOffMesh;
		return result;
	}
	// Straight-walk shortcut first (rwh.144 section 1d.2, exe 1403aaa90; PATHFINDING_STATIC section 1.8): a width-aware walk along the mesh from
	// the start to the raw goal, accepted when it ends within kStraightGoal of the goal; then no goal snap, no wall push and no search. The body
	// walks clear for the whole body and the goal is ground it fits on (straightWalk); a click inside r of a wall keeps the snap and push.
	// A walk through a door polygon is refused (the door's own routing, throughDoorMiddle, needs the corridor).
	if (travel.radius > 0.0f && distance(end, to) <= kStraightGoal && straightWalk(start, end, travel))
	{
		result.found = true;
		result.complete = true;
		result.points = { start, end };
		result.length = distance(start, end);
		result.cost = result.length;
		if (snappedStart != nullptr)
			*snappedStart = start;
		return result;
	}
	const dtPolyRef plainStart = startRef; // before a refit onto ground the body fits
	if (snappedStart != nullptr)
		*snappedStart = start; // on the mesh, before the refit and the wall push
	if (travel.radius > 0.0f)
	{
		// A start standing where its body does not fit (a roof edge, a stair lip, a doorway threshold: `wallDistance < r` on the
		// polygon the plain snap picked) is on a polygon the clearance search can never leave, so every route off it closes right
		// there (the Hub tower's roof, user play 2026-11-07: every order off a roof the character had walked onto was no_route,
		// while the same ends route at radius 0). The start then snaps on to the nearest polygon the body fits on - the
		// original's start snap r + 0.1 (kinspect navmesh_runtime_spec section 3) - and the route runs from there. The goal is
		// left to the caller's snap: a narrow goal polygon is reachable (the corridor arrives and the end is clamped onto it),
		// only a narrow start closes. The fitting ground is taken within 4 r in every direction, OURS (about the body's own
		// height, 18 u): a body walks to its own start snap, it does not teleport. The same bound down matters as much: the
		// caller's box is 340 high, and a roof edge over ground 50 u below must not turn the start into a drop through the roof
		// (a squad token on a hillside may still sit a few units off the mesh's own height, ksim_world_follow). With none in
		// reach the plain snap stands and the search refuses as before.
		const float r = travel.radius;
		const Point reach{ std::min(halfExtents[0], 4.0f * r), std::min(halfExtents[1], 4.0f * r),
			std::min(halfExtents[2], 4.0f * r) };
		PolyLoc at;
		PolyLoc fit;
		// A polygon fits when its closest point to the start has the body's clearance, or when the point moved away from the wall inside the
		// same polygon (to r + kStartPush) has it: a big polygon along a wall has a closest point within r of the wall and plenty of fitting
		// ground a unit further in (ksim_storm_door's refit landed 14 u off while ground 4 u away fit).
		const auto fits = [&](PolyLoc& loc)
		{
			if (wallDistance(loc, r) >= r)
				return true;
			const dtMeshTile* held = mesh_.detour().getTileAt(loc.tileX, loc.tileZ, 0);
			if (held == nullptr)
				return false;
			const dtPolyRef ref = mesh_.detour().getPolyRefBase(held) | static_cast<dtPolyRef>(loc.poly);
			const dtQueryFilter walls = wallFilter();
			Point moved = loc.point;
			for (int round = 0; round < 3; ++round)
			{
				float hit = 0.0f;
				float hitPos[3];
				float hitNormal[3];
				if (dtStatusFailed(query_->findDistanceToWall(ref, moved.data(), r + kStartPush, &walls, &hit, hitPos, hitNormal)))
					return false;
				if (hit >= r)
				{
					loc.point = moved;
					return true;
				}
				const float awayX = moved[0] - hitPos[0];
				const float awayZ = moved[2] - hitPos[2];
				const float length = std::hypot(awayX, awayZ);
				if (length < 1e-3f)
					return false;
				const float push = r + kStartPush - hit;
				const Point target{ moved[0] + awayX / length * push, moved[1], moved[2] + awayZ / length * push };
				Point inside;
				bool over = false;
				if (!closestOn(*query_, mesh_.groundForQuery(), ref, target.data(), inside.data(), &over))
					return false;
				moved = inside;
			}
			return false;
		};
		if (locate(start, reach, at, travel) && wallDistance(at, r) < r
			&& locateWhere(start, reach, fits, fit, travel))
		{
			const dtMeshTile* tile = mesh_.detour().getTileAt(fit.tileX, fit.tileZ, 0);
			// First try the start's own polygon, its way out exempt from the clearance test (the character stands there; a refit across
			// the room sent the route back and forth, kenshi-k16.6.357). A route that does not get out is planned again from the refit.
			*exempted = true;
			if (ownStart)
				exemptFirst = true;
			else if (tile != nullptr)
			{
				start = fit.point;
				startRef = mesh_.detour().getPolyRefBase(tile) | static_cast<dtPolyRef>(fit.poly);
			}
		}
	}

#if defined(KSIM_PROFILE) && KSIM_PROFILE
	++measure::call.searches;
#endif
	Scratch& sc = scratch_;
	std::vector<dtPolyRef>& polys = sc.polys;
	polys.assign(kMaxPathPolys, 0); // full size: Detour is handed polys.data() with a capacity of kMaxPathPolys
	int polyCount = 0;
	dtStatus searched = DT_SUCCESS;
	if (travel.radius > 0.0f)
	{
		// The route the same traveller takes with no clearance. When there is none at all there is none with
		// clearance either (clearance only refuses portals), so a hopeless pair costs this one search instead of the
		// whole budget. About 0.1 ms on the Hub.
		const dtStatus probe = query_->findPath(startRef, endRef, start.data(), end.data(), &filter, polys.data(),
			&polyCount, kMaxPathPolys);
		if (dtStatusFailed(probe) || polyCount == 0)
		{
			result.failure = PathResult::Failure::NoPath;
			result.plainFailed = startRef == plainStart;
			return result;
		}
		const int probed = query_->getNodePool() != nullptr ? query_->getNodePool()->getNodeCount() : 0;
#if defined(KSIM_PROFILE) && KSIM_PROFILE
		measure::call.probeNodes += static_cast<std::uint64_t>(probed);
#endif
		// A probe that closed short of the goal (the whole reachable set searched, no node limit hit) is the answer (kenshi-k16.6.262):
		// a clearance search only refuses portals, so it cannot get there either and used to run its whole budget (30-50 ms at Heft)
		// to say so. The original accepts only a goal-reached search and discards partials (rwh.144 section 2). Taken before the pushes,
		// which move the ends.
		const bool probeClosed = polys[static_cast<std::size_t>(polyCount - 1)] != endRef && (probe & DT_OUT_OF_NODES) == 0
			&& polyCount < kMaxPathPolys;
		result.plainFailed = probeClosed && startRef == plainStart;
		pushOffWalls(*query_, mesh_.groundForQuery(), startRef, start, travel.radius + kStartPush, filter);
		pushOffWalls(*query_, mesh_.groundForQuery(), endRef, end, travel.radius + kGoalPush, filter);
		// The probe's corridor is the plain search's best: when it is complete, still runs between the pushed ends, and
		// every portal on it fits, the clearance A* (the same costs, fewer portals) would find the same one, unless it is a
		// long way round open ground (Detour's nodes sit at portal middles, k16.6.16): a short route whose pulled-tight path
		// is much longer than the straight line gets the clearance search too, and the shorter path stays.
		const bool probeFits = polys[0] == startRef && polys[static_cast<std::size_t>(polyCount - 1)] == endRef
			&& corridorFits(*query_, clearance, polys, polyCount, travel.radius, endRef, exemptFirst);
		const auto pulledLength = [&](const std::vector<dtPolyRef>& corridor, int count)
		{
			std::vector<float>& corners = sc.corners;
			corners.resize(3ull * kMaxPathPolys);
			int cornerCount = 0;
			float length = 0.0f;
			if (!dtStatusFailed(query_->findStraightPath(start.data(), end.data(), corridor.data(), count, corners.data(), nullptr,
					nullptr, &cornerCount, kMaxPathPolys)))
				for (int i = 1; i < cornerCount; ++i)
					length += dtVdist(&corners[3ull * (i - 1)], &corners[3ull * i]);
			return length;
		};
		const float direct = distance(start, end);
		const bool shortWay = travel.straighten && direct < kRefineRange;
		const float probeLength = probeFits && shortWay ? pulledLength(polys, polyCount) : 0.0f; // once: used twice below
		const bool roundabout = probeFits && shortWay && probeLength > kRefineRatio * direct;
		if (!probeClosed && !probeFits && refusedByComponents(startRef, endRef, end, travel.radius, exemptFirst))
		{
			// The goal is in another clearance component of this radius: the search would close short of it after exploring the whole
			// component, so it is not run (a refusal is the same answer, Closed, in O(1); k16.6.382).
			result.failure = PathResult::Failure::Closed;
			result.plainFailed = false;
			return result;
		}
		if (!probeClosed && (!probeFits || roundabout))
		{
#if defined(KSIM_PROFILE) && KSIM_PROFILE
			const std::uint64_t clearBegan = measure::now();
			(roundabout ? measure::counters.probeFitsRoundabout : measure::counters.clearanceNoFit).fetch_add(1, std::memory_order_relaxed);
#endif
			// the probe's corridor reached the goal, so the goal is reachable at radius 0 and (the components check above) not walled off at this one
			const int budgetFloor = polys[0] == startRef && polys[static_cast<std::size_t>(polyCount - 1)] == endRef ? kClearanceReachableNodes : kClearanceNodes;
			bool outOfNodes = false;
			std::vector<dtPolyRef>& clear = sc.clear;
			clear.clear();
			clearanceCorridor(*query_, clearance, startRef, endRef, start, end, filter, travel,
				std::min(maxNodes_, std::max(budgetFloor, kClearanceProbeScale * probed)), clear, outOfNodes, shortWay,
				result.clearanceNodes, exemptFirst, 0.0f);
#if defined(KSIM_PROFILE) && KSIM_PROFILE
			++measure::call.clearRuns;
			measure::call.clearNodes += static_cast<std::uint64_t>(result.clearanceNodes);
#endif
			// The strict search refused a goal the plain search reaches (the Hub bar foyer: the last portals before the barman's spot are
			// furniture-ring gaps no body fits, so the search floods its budget, kenshi-k16.8.46). Run once more with the portals within
			// a body diameter of the goal exempt. Only after a refusal, so a successful search costs nothing extra.
			if (!roundabout && polys[0] == startRef && polys[static_cast<std::size_t>(polyCount - 1)] == endRef
				&& (outOfNodes || clear.empty() || clear.back() != endRef))
			{
				int again = 0;
				clearanceCorridor(*query_, clearance, startRef, endRef, start, end, filter, travel,
					std::min(maxNodes_, std::max(budgetFloor, kClearanceProbeScale * probed)), clear, outOfNodes, shortWay,
					again, exemptFirst, 2.0f * travel.radius);
				result.clearanceNodes += again;
#if defined(KSIM_PROFILE) && KSIM_PROFILE
				measure::call.againNodes += static_cast<std::uint64_t>(again);
#endif
			}
			// A copy, never a move: `polys` is also the buffer the probe above hands Detour with a capacity of kMaxPathPolys
			// (`polys.data()`), and a moved-from vector drops to the corridor's own size. A second search from a shrunk buffer was
			// a heap overflow (a retry-after-failure variant of the start refit, 2026-11-07: Detour wrote its whole path over the
			// heap and the abort surfaced in clearanceCorridor's own map; the shipped code searches once per call, so nothing
			// here was reachable, and the invariant keeps it that way).
			if (!roundabout || (!outOfNodes && !clear.empty() && clear.back() == endRef
					&& pulledLength(clear, static_cast<int>(clear.size())) < probeLength))
			{
#if defined(KSIM_PROFILE) && KSIM_PROFILE
				if (roundabout)
					measure::counters.clearanceWon.fetch_add(1, std::memory_order_relaxed);
#endif
				polys.assign(clear.begin(), clear.end());
				polyCount = static_cast<int>(polys.size());
			}
			if (outOfNodes && !roundabout)
				searched |= DT_OUT_OF_NODES;
#if defined(KSIM_PROFILE) && KSIM_PROFILE
			const std::uint64_t clearTook = measure::now() - clearBegan;
			measure::counters.clearanceNs.fetch_add(clearTook, std::memory_order_relaxed);
			if (roundabout)
				measure::counters.roundaboutNs.fetch_add(clearTook, std::memory_order_relaxed);
#endif
		}
	} else {
		searched = query_->findPath(startRef, endRef, start.data(), end.data(), &filter, polys.data(), &polyCount,
			kMaxPathPolys);
#if defined(KSIM_PROFILE) && KSIM_PROFILE
		measure::call.probeNodes += query_->getNodePool() != nullptr ? static_cast<std::uint64_t>(query_->getNodePool()->getNodeCount()) : 0;
#endif
	}
	if (dtStatusFailed(searched) || polyCount == 0)
	{
		result.failure = PathResult::Failure::NoPath;
		return result;
	}
	if (travel.radius > 0.0f && travel.straighten && polys[static_cast<std::size_t>(polyCount - 1)] == endRef)
		spliceVisible(*query_, clearance, polys, polyCount, start, end, filter, travel, endRef, exemptFirst);
	result.found = true;
	for (int i = 0; i < polyCount; ++i)
	{
		const auto door = mesh_.doorOfRef_.find(polys[static_cast<std::size_t>(i)]);
		if (door != mesh_.doorOfRef_.end() && (result.doors.empty() || result.doors.back() != door->second))
			result.doors.push_back(door->second);
	}
	result.complete = polys[static_cast<std::size_t>(polyCount - 1)] == endRef;
	if (!result.complete)
		result.failure = (searched & DT_OUT_OF_NODES) != 0 ? PathResult::Failure::OutOfNodes
			: PathResult::Failure::Closed;
	if (!result.complete)
		closestOn(*query_, mesh_.groundForQuery(), polys[static_cast<std::size_t>(polyCount - 1)], end.data(), end.data(), nullptr);

	std::vector<float>& straight = sc.straight;
	std::vector<dtPolyRef>& cornerRefs = sc.cornerRefs;
	straight.resize(3ull * kMaxPathPolys);
	cornerRefs.resize(kMaxPathPolys);
	int straightCount = 0;
	if (dtStatusFailed(query_->findStraightPath(start.data(), end.data(), polys.data(), polyCount,
			straight.data(), nullptr, cornerRefs.data(), &straightCount, kMaxPathPolys)))
	{
		result.found = false;
		return result;
	}
	for (int i = 0; i < straightCount; ++i)
		result.points.push_back({ straight[3ull * i], straight[3ull * i + 1], straight[3ull * i + 2] });
	// Shrink first, pull second: the corners above are the radius-0 pull, kept for the cost; a body with a radius takes the funnel
	// over the shrunken portals (nothing pushes or reverts a corner afterwards).
	if (travel.radius > 0.0f)
	{
		std::vector<Point> shrunk = shrunkFunnel(*query_, polys, polyCount, start, end, travel.radius + kCornerPush);
		if (shrunk.size() >= 2)
			result.points = std::move(shrunk);
		// A start in a wall's band can leave the shrunken portals' funnel a jog back past itself (Storm House pocket, -50584, -1214: 3 u
		// out and back, k16.7.103). A corner is no corner when the points on either side of it walk to each other for the whole body plus
		// its push: from each kept point, the farthest later point it walks to takes the string tight (Heft Longhouse, k16.6.460: the
		// corners 1 and 2 of a 10-point route lay inside a straight walk from point 0 to point 3, which no neighbour test sees).
		for (std::size_t i = 0; i + 2 < result.points.size(); ++i)
			for (std::size_t j = result.points.size() - 1; j >= i + 2; --j)
				if (walkLeg(result.points[i], result.points[j], travel.radius + kCornerPush, travel))
				{
					// A loop back onto its own start (the same point twice): the repeat goes with it, no zero-length leg is left.
					const std::size_t last = result.points[j] == result.points[i] ? j + 1 : j;
					result.points.erase(result.points.begin() + static_cast<std::ptrdiff_t>(i + 1), result.points.begin() + static_cast<std::ptrdiff_t>(last));
					break;
				}
		for (std::size_t i = 1; i + 1 < result.points.size();)
			if (walkLeg(result.points[i - 1], result.points[i + 1], travel.radius + kCornerPush, travel))
				result.points.erase(result.points.begin() + static_cast<std::ptrdiff_t>(i));
			else
				++i;
	}
	// A corner lies on a portal, and the portal's ends are interpolated along the polygon's edge: a long edge whose neighbour across the
	// tile border has more vertices on it (a T-junction on steep terrain: a 256 u edge facing 3 shorter ones) is straight where the surface
	// is not, so the corner can be 16 u off the floor (R15 leg 2, kenshi-k16.8.37). The corner stands on the corridor's own surface.
	for (std::size_t i = 1; i + 1 < result.points.size(); ++i)
	{
		float best = 0.0f;
		bool found = false;
		for (int k = 0; k < polyCount; ++k)
		{
			float h = 0.0f;
			if (!polyHeight(*query_, mesh_.groundForQuery(), polys[static_cast<std::size_t>(k)], result.points[i].data(), &h))
				continue;
			if (!found || std::fabs(h - result.points[i][1]) < std::fabs(best - result.points[i][1]))
				best = h;
			found = true;
		}
		// The height comes from the detail mesh of the corridor's own polygon that holds the corner, whatever the edge's interpolation
		// was off by (26 u on a 256 u seam edge over a slope, route 78 leg 12, kenshi-k16.7.129); of two stacked floors in the
		// corridor the one nearest the plane height wins, and no ground query outside the corridor is made.
		if (found)
			result.points[i][1] = best;
	}
	for (std::size_t i = 1; i < result.points.size(); ++i)
		result.length += distance(result.points[i - 1], result.points[i]);

	// The cost: a second straight path with a point on every edge crossing says which polygon each
	// stretch lies in.
	std::vector<dtPolyRef>& refs = sc.refs;
	refs.resize(kMaxPathPolys);
	int crossings = 0;
	if (dtStatusFailed(query_->findStraightPath(start.data(), end.data(), polys.data(), polyCount, straight.data(),
			nullptr, refs.data(), &crossings, kMaxPathPolys, DT_STRAIGHTPATH_ALL_CROSSINGS)))
	{
		result.cost = result.length;
		return result;
	}
	bool prevDoor = false;
	for (int i = 0; i + 1 < crossings; ++i)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		mesh_.detour().getTileAndPolyByRefUnsafe(refs[static_cast<std::size_t>(i)], &tile, &poly);
		const float* a = &straight[3ull * i];
		result.cost += distance({ a[0], a[1], a[2] }, { a[3], a[4], a[5] }) * travel.cost[poly->getArea()];
		if (isDoorArea(poly->getArea()) && !prevDoor)
			result.cost += travel.doorCrossing;
		prevDoor = isDoorArea(poly->getArea());
	}
	return result;
}

namespace {

std::size_t indexOfPoint(const std::vector<Point>& points, const Point& wanted)
{
	return static_cast<std::size_t>(std::find(points.begin(), points.end(), wanted) - points.begin());
}

} // namespace

// A door's middle (the mean of its polygons' vertices, which is the state::Door x, z) and its axis through the wall: the short principal
// axis of those vertices (a slab wide along the wall, thin through it), as a unit vector.
bool NavQuery::doorFrame(DoorKey door, Point& centre, double& axisX, double& axisZ) const
{
	const auto refs = mesh_.doorRefs_.find(door);
	if (refs == mesh_.doorRefs_.end())
		return false;
	std::vector<Point> verts;
	for (const dtPolyRef ref : refs->second)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		mesh_.detour().getTileAndPolyByRefUnsafe(ref, &tile, &poly);
		for (int v = 0; v < poly->vertCount; ++v)
			verts.push_back({ tile->verts[poly->verts[v] * 3], tile->verts[poly->verts[v] * 3 + 1], tile->verts[poly->verts[v] * 3 + 2] });
	}
	if (verts.empty())
		return false;
	centre = { 0.0f, 0.0f, 0.0f };
	for (const Point& vertex : verts)
		for (std::size_t axis = 0; axis < 3; ++axis)
			centre[axis] += vertex[axis] / static_cast<float>(verts.size());
	double sxx = 0.0;
	double szz = 0.0;
	double sxz = 0.0;
	for (const Point& vertex : verts)
	{
		const double dx = vertex[0] - centre[0];
		const double dz = vertex[2] - centre[2];
		sxx += dx * dx;
		szz += dz * dz;
		sxz += dx * dz;
	}
	const double angle = 0.5 * std::atan2(2.0 * sxz, sxx - szz); // the long axis
	axisX = -std::sin(angle);
	axisZ = std::cos(angle);
	return true;
}

// A door is passed through its middle (kenshi-k16.6.222). The pulled-tight path takes the straight line through the door's polygons, which can
// graze a jamb (the Hub bar's door, -50616, -1156.5: a leg 1 u off the east frame; the body hit it, backed off and tried again three times), and
// the corridor over a whole route can wander (a Z outside the door). So a route that passes the middle by more than kDoorMiddleSlack gets it as a
// corner, with a run-in point kDoorRunIn each side along the door's axis (when the neighbouring corner is farther), so the turn before the door does
// not carry the body wide into the frame. A start within a run-in of the door keeps its own spot (the r + 1 wall push walked it back into the room
// first). The corners within kDoorClutter of the middle are dropped when the walk between the new neighbours is open, and each side's run in the open
// is planned again on its own (the plain search, no door in it); the shorter whole is kept.
void NavQuery::throughDoorMiddle(PathResult& result, const Point& from, const Point& to, const Point& halfExtents,
	const TravelFilter& travel, const Point& snappedStart) const
{
	Point centre;
	double axisX = 0.0;
	double axisZ = 0.0;
	if (!doorFrame(result.doors.front(), centre, axisX, axisZ))
		return;
	std::vector<Point>& points = result.points;
	// Only a route that crosses the door's middle plane, or comes from afar (kDoorLocalRange) to end within kDoorBesideRange of its middle
	// (a goal in the doorway), passes through the door: one whose ends are on one side of the plane and neither (a start already past
	// the plane, standing in the frame or beside it; a sideways walk along the wall inside), takes its own pulled path, with no run-in point on the far side of the door (user 2026-11-17: a 11 u move beside the door wall went 8 u back
	// out of the door and returned, 45 u for 11; kenshi-k16.6.352).
	const auto sumLength = [](const std::vector<Point>& path)
	{
		float length = 0.0f;
		for (std::size_t i = 1; i < path.size(); ++i)
			length += distance(path[i - 1], path[i]);
		return length;
	};
	if (distance(snappedStart, centre) <= kDoorRunIn && distance(points[0], snappedStart) > 0.5f)
		points[0] = snappedStart;
	std::size_t nearest = 0;
	float gap = 1.0e9f;
	for (std::size_t i = 0; i + 1 < points.size(); ++i)
	{
		const float dx = points[i + 1][0] - points[i][0];
		const float dz = points[i + 1][2] - points[i][2];
		const float lengthSquared = dx * dx + dz * dz;
		const float t = lengthSquared < 1e-6f ? 0.0f : std::clamp(((centre[0] - points[i][0]) * dx + (centre[2] - points[i][2]) * dz) / lengthSquared, 0.0f, 1.0f);
		const float away = std::hypot(centre[0] - (points[i][0] + dx * t), centre[2] - (points[i][2] + dz * t));
		if (away < gap)
		{
			gap = away;
			nearest = i;
		}
	}
	const auto side = [&](const Point& at) { return axisX * (at[0] - centre[0]) + axisZ * (at[2] - centre[2]); };
	if (side(points.front()) * side(points.back()) > 0.0)
	{
		const float nearEnd = std::min(distance(points.front(), centre), distance(points.back(), centre));
		const float farEnd = std::max(distance(points.front(), centre), distance(points.back(), centre));
		if (nearEnd >= kDoorBesideRange || farEnd <= kDoorLocalRange)
			return;
	}
	const Point before = points[nearest];
	const Point after = points[nearest + 1];
	if (axisX * (after[0] - before[0]) + axisZ * (after[2] - before[2]) < 0.0)
	{
		axisX = -axisX;
		axisZ = -axisZ;
	}
	TravelQueryFilter filter(travel);
	const auto runIn = [&](double side) -> std::optional<Point>
	{
		const Point target{ static_cast<float>(centre[0] + axisX * side * kDoorRunIn), centre[1], static_cast<float>(centre[2] + axisZ * side * kDoorRunIn) };
		const float extents[3] = { 2.0f, 6.0f, 2.0f };
		dtPolyRef ref = 0;
		Point on;
		if (!nearestPoly(*query_, mesh_.groundForQuery(), target.data(), extents, filter, ref, on.data()) || ref == 0
			|| std::hypot(on[0] - target[0], on[2] - target[2]) > 1.5f)
			return std::nullopt;
		return on;
	};
	const std::optional<Point> pre = distance(before, centre) > kDoorRunIn + 2.0f ? runIn(-1.0) : std::nullopt;
	const std::optional<Point> post = distance(after, centre) > kDoorRunIn + 2.0f ? runIn(1.0) : std::nullopt;
	std::vector<Point> added;
	if (pre)
		added.push_back(*pre);
	if (gap > kDoorMiddleSlack)
		added.push_back(centre);
	if (post)
		added.push_back(*post);
	if (!added.empty())
	{
		std::vector<Point> rebuilt;
		for (std::size_t i = 0; i < points.size(); ++i)
		{
			if (i == 0 || i + 1 == points.size() || distance(points[i], centre) >= kDoorClutter)
				rebuilt.push_back(points[i]);
			if (i == nearest)
				rebuilt.insert(rebuilt.end(), added.begin(), added.end());
		}
		std::vector<Point> split = rebuilt;
		if (pre)
		{
			const PathResult in = planPath(from, *pre, halfExtents, travel, nullptr);
			const std::size_t at = indexOfPoint(split, *pre);
			if (in.found && in.complete && !in.points.empty() && at < split.size())
			{
				std::vector<Point> next = in.points;
				next.insert(next.end(), split.begin() + static_cast<std::ptrdiff_t>(at) + 1, split.end());
				split = std::move(next);
			}
		}
		if (post)
		{
			const PathResult out = planPath(*post, to, halfExtents, travel, nullptr);
			const std::size_t at = indexOfPoint(split, *post);
			if (out.found && out.complete && !out.points.empty() && at < split.size())
			{
				split.resize(at);
				split.insert(split.end(), out.points.begin(), out.points.end());
			}
		}
		const auto open = [&](const Point& a, const Point& b)
		{
			const float extents[3] = { 2.0f, 6.0f, 2.0f };
			dtPolyRef ref = 0;
			Point on;
			float t = 0.0f;
			float normal[3];
			std::array<dtPolyRef, 32> visited;
			int count = 0;
			return nearestPoly(*query_, mesh_.groundForQuery(), a.data(), extents, filter, ref, on.data()) && ref != 0
				&& !dtStatusFailed(query_->raycast(ref, on.data(), b.data(), &filter, &t, normal, visited.data(), &count, static_cast<int>(visited.size())))
				&& t > 1.0f;
		};
		bool rebuiltOpen = true;
		for (std::size_t i = 0; i + 1 < rebuilt.size() && rebuiltOpen; ++i)
			rebuiltOpen = open(rebuilt[i], rebuilt[i + 1]);
		if (sumLength(split) + 2.0f < sumLength(rebuilt))
			points = std::move(split);
		else if (rebuiltOpen)
			points = std::move(rebuilt);
		else
			points.insert(points.begin() + static_cast<std::ptrdiff_t>(nearest) + 1, added.begin(), added.end());
	}
	result.length = sumLength(points);
}

} // namespace knav
