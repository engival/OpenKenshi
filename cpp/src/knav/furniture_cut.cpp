#include "knav/furniture_cut.hpp"
#include "knav/tile_codec.hpp"

#include "knav/travel.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>

#include "clipper2/clipper.h"
#include "clipper2/clipper.triangulation.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <unordered_map>

namespace knav
{
namespace
{

using i64 = long long;
using Clock = std::chrono::steady_clock;

constexpr int kWall = -1;
constexpr int kMaxCorners = 6;
constexpr double kCellY = 0.125; // the converter's height quantum (native_tiles.cpp kCellY)
constexpr std::size_t kPolyCap = 8192; // kMaxPolysPerTile

int portalOf(int dir) { return -2 - dir; }
bool isPortal(int nei) { return nei <= -2; }
int dirOf(int nei) { return -2 - nei; }

std::size_t align4(std::size_t n) { return (n + 3) & ~static_cast<std::size_t>(3); }

struct Layout
{
	std::size_t verts, polys, links, detailMeshes, detailVerts, detailTris, bv, off, end;
};

Layout layoutOf(const dtMeshHeader& h)
{
	Layout l;
	l.verts = align4(sizeof(dtMeshHeader));
	l.polys = l.verts + align4(sizeof(float) * 3 * static_cast<std::size_t>(h.vertCount));
	l.links = l.polys + align4(sizeof(dtPoly) * static_cast<std::size_t>(h.polyCount));
	l.detailMeshes = l.links + align4(sizeof(dtLink) * static_cast<std::size_t>(h.maxLinkCount));
	l.detailVerts = l.detailMeshes + align4(sizeof(dtPolyDetail) * static_cast<std::size_t>(h.detailMeshCount));
	l.detailTris = l.detailVerts + align4(sizeof(float) * 3 * static_cast<std::size_t>(h.detailVertCount));
	l.bv = l.detailTris + align4(4 * static_cast<std::size_t>(h.detailTriCount));
	l.off = l.bv + align4(sizeof(dtBVNode) * static_cast<std::size_t>(h.bvNodeCount));
	l.end = l.off + align4(sizeof(dtOffMeshConnection) * static_cast<std::size_t>(h.offMeshConCount));
	return l;
}

struct IV
{
	int x = 0, y = 0, z = 0; // cells: x, z of `cs`, y of kCellY, from the tile's bmin
};

struct WPoly
{
	std::vector<int> v; // vertex ids, Detour's winding (negative xz area)
	std::vector<int> nei; // per edge (leaving corner i): kWall, a polygon, or portalOf(dir)
	std::vector<char> dirty; // per edge: its link is made again after the cut
	std::uint16_t flags = 0;
	std::uint8_t area = 0;
	DoorKey door = 0;
	std::vector<std::array<int, 3>> tris; // detail triangles on vertex ids
	bool removed = false;
	int source = -1; // a piece: the polygon it was cut from
};

struct Work
{
	dtMeshHeader hdr{};
	double cs = 0.0;
	double bx = 0.0, by = 0.0, bz = 0.0;
	std::vector<IV> verts;
	std::unordered_map<std::uint64_t, int> ids;
	std::size_t origVerts = 0, origPolys = 0;
	std::vector<WPoly> polys;
	std::vector<dtBVNode> bv;

	static std::uint64_t key(int x, int y, int z)
	{
		return static_cast<std::uint64_t>(x + (1 << 19)) << 42 | static_cast<std::uint64_t>(y + (1 << 19)) << 21 | static_cast<std::uint64_t>(z + (1 << 19));
	}
	int vertex(int x, int y, int z)
	{
		const auto [it, added] = ids.try_emplace(key(x, y, z), static_cast<int>(verts.size()));
		if (added)
			verts.push_back({ x, y, z });
		return it->second;
	}
	i64 cross(int a, int b, int c) const
	{
		const IV &va = verts[static_cast<std::size_t>(a)], &vb = verts[static_cast<std::size_t>(b)], &vc = verts[static_cast<std::size_t>(c)];
		return static_cast<i64>(vb.x - va.x) * (vc.z - va.z) - static_cast<i64>(vb.z - va.z) * (vc.x - va.x);
	}
	bool same(int a, int b) const { return verts[static_cast<std::size_t>(a)].x == verts[static_cast<std::size_t>(b)].x && verts[static_cast<std::size_t>(a)].z == verts[static_cast<std::size_t>(b)].z; }
	double worldArea(const WPoly& p) const
	{
		i64 sum = 0;
		for (std::size_t i = 1; i + 1 < p.v.size(); ++i)
			sum += cross(p.v[0], p.v[i], p.v[i + 1]);
		return -0.5 * static_cast<double>(sum) * cs * cs;
	}
};

bool decode(const BakedTile& tile, Work& w)
{
	const std::vector<std::uint8_t>& data = tile.data;
	if (data.size() < sizeof(dtMeshHeader))
		return false;
	std::memcpy(&w.hdr, data.data(), sizeof(dtMeshHeader));
	const dtMeshHeader& h = w.hdr;
	if (h.magic != DT_NAVMESH_MAGIC || h.version != DT_NAVMESH_VERSION || h.offMeshConCount != 0 || h.detailVertCount != 0 || h.bvQuantFactor <= 0.0f
		|| h.polyCount < 0 || static_cast<std::size_t>(h.polyCount) > kPolyCap)
		return false;
	const Layout l = layoutOf(h);
	if (l.end > data.size() || h.detailMeshCount != h.polyCount)
		return false;
	w.cs = 1.0 / static_cast<double>(baseBvQuant(h)); // the cell the vertices lie on (a tall tile's BV factor is lowered, tile_codec.hpp)
	w.bx = h.bmin[0];
	w.by = h.bmin[1];
	w.bz = h.bmin[2];
	const std::uint8_t* base = data.data();
	for (int i = 0; i < h.vertCount; ++i)
	{
		float f[3];
		std::memcpy(f, base + l.verts + sizeof(float) * 3 * static_cast<std::size_t>(i), sizeof f);
		const double qx = (f[0] - w.bx) / w.cs, qy = (f[1] - w.by) / kCellY, qz = (f[2] - w.bz) / w.cs;
		const IV v{ static_cast<int>(std::lround(qx)), static_cast<int>(std::lround(qy)), static_cast<int>(std::lround(qz)) };
		if (std::abs(qx - v.x) > 1e-3 || std::abs(qy - v.y) > 1e-3 || std::abs(qz - v.z) > 1e-3)
			return false;
		w.verts.push_back(v);
		w.ids.emplace(Work::key(v.x, v.y, v.z), i); // a repeated position keeps its first id
	}
	w.origVerts = w.verts.size();
	for (int i = 0; i < h.polyCount; ++i)
	{
		dtPoly p;
		std::memcpy(&p, base + l.polys + sizeof(dtPoly) * static_cast<std::size_t>(i), sizeof p);
		if (p.getType() != DT_POLYTYPE_GROUND || p.vertCount < 3 || p.vertCount > kMaxCorners)
			return false;
		WPoly out;
		out.flags = p.flags;
		out.area = p.getArea();
		for (int k = 0; k < p.vertCount; ++k)
		{
			out.v.push_back(p.verts[k]);
			const unsigned short n = p.neis[k];
			int nei = kWall;
			if (n & DT_EXT_LINK)
			{
				switch (n & 0xff)
				{
				case 4: nei = portalOf(0); break;
				case 2: nei = portalOf(1); break;
				case 0: nei = portalOf(2); break;
				case 6: nei = portalOf(3); break;
				default: return false;
				}
			} else if (n != 0) {
				nei = n - 1;
			}
			out.nei.push_back(nei);
		}
		out.dirty.assign(out.v.size(), 0);
		dtPolyDetail d;
		std::memcpy(&d, base + l.detailMeshes + sizeof(dtPolyDetail) * static_cast<std::size_t>(i), sizeof d);
		if (d.vertCount != 0)
			return false;
		for (unsigned k = 0; k < d.triCount; ++k)
		{
			const std::uint8_t* t = base + l.detailTris + 4 * (static_cast<std::size_t>(d.triBase) + k);
			if (t[0] >= p.vertCount || t[1] >= p.vertCount || t[2] >= p.vertCount)
				return false;
			out.tris.push_back({ out.v[t[0]], out.v[t[1]], out.v[t[2]] });
		}
		w.polys.push_back(std::move(out));
	}
	for (const DoorPoly& d : tile.doors)
		if (d.poly < w.polys.size())
			w.polys[d.poly].door = d.door;
	for (const WPoly& p : w.polys)
		for (const int n : p.nei)
			if (n >= h.polyCount)
				return false;
	w.origPolys = w.polys.size();
	for (int i = 0; i < h.bvNodeCount; ++i)
	{
		dtBVNode n;
		std::memcpy(&n, base + l.bv + sizeof(dtBVNode) * static_cast<std::size_t>(i), sizeof n);
		w.bv.push_back(n);
	}
	return true;
}

// The polygons of `w` whose BV box meets the xz cell box (x0, z0, x1, z1): dtNavMeshQuery::queryPolygonsInTile over the tile's tree.
void queryBox(const Work& w, int x0, int z0, int x1, int z1, std::vector<int>& out)
{
	std::size_t n = 0;
	while (n < w.bv.size())
	{
		const dtBVNode& node = w.bv[n];
		const bool overlap = node.bmin[0] <= x1 && node.bmax[0] >= x0 && node.bmin[2] <= z1 && node.bmax[2] >= z0;
		const bool leaf = node.i >= 0;
		if (leaf && overlap)
			out.push_back(node.i);
		if (overlap || leaf)
			++n;
		else
			n += static_cast<std::size_t>(-node.i);
	}
}

std::optional<BakedTile> encode(const Work& w, int tileX, int tileZ)
{
	std::vector<int> live;
	for (std::size_t i = 0; i < w.polys.size(); ++i)
		if (!w.polys[i].removed)
			live.push_back(static_cast<int>(i));
	std::vector<int> newIndex(w.polys.size(), -1);
	for (std::size_t k = 0; k < live.size(); ++k)
		newIndex[static_cast<std::size_t>(live[k])] = static_cast<int>(k);
	if (live.empty() || live.size() > kPolyCap)
		return std::nullopt;
	std::vector<int> vertIndex(w.verts.size(), -1);
	std::vector<unsigned short> verts;
	std::vector<unsigned short> polyData;
	std::vector<unsigned char> areas;
	std::vector<unsigned short> flags;
	std::vector<unsigned int> detailMeshes;
	std::vector<float> detailVerts;
	std::vector<unsigned char> detailTris;
	std::vector<DoorPoly> doors;
	const auto vid = [&](int id)
	{
		int& at = vertIndex[static_cast<std::size_t>(id)];
		if (at < 0)
		{
			at = static_cast<int>(verts.size() / 3);
			const IV& v = w.verts[static_cast<std::size_t>(id)];
			verts.insert(verts.end(), { static_cast<unsigned short>(v.x), static_cast<unsigned short>(v.y), static_cast<unsigned short>(v.z) });
		}
		return at;
	};
	// the original vertex order first, so an uncut tile encodes to the bytes it came from
	{
		// a tile no cut touched keeps its vertices that no polygon uses (the contour ground leaves some), so the codec gives the bytes back
		const bool untouched = live.size() == w.origPolys && w.verts.size() == w.origVerts;
		std::vector<char> used(w.verts.size(), untouched ? 1 : 0);
		for (const int p : live)
			for (const int id : w.polys[static_cast<std::size_t>(p)].v)
				used[static_cast<std::size_t>(id)] = 1;
		for (std::size_t id = 0; id < w.verts.size(); ++id)
			if (used[id])
				vid(static_cast<int>(id));
	}
	for (std::size_t k = 0; k < live.size(); ++k)
	{
		const WPoly& p = w.polys[static_cast<std::size_t>(live[k])];
		const std::size_t n = p.v.size();
		const std::size_t at = polyData.size();
		polyData.resize(at + 2 * kMaxCorners, 0xffff);
		for (std::size_t i = 0; i < n; ++i)
		{
			polyData[at + i] = static_cast<unsigned short>(vid(p.v[i]));
			const int nei = p.nei[i];
			polyData[at + kMaxCorners + i] = nei == kWall ? 0xffff : isPortal(nei) ? static_cast<unsigned short>(0x8000 | dirOf(nei)) : static_cast<unsigned short>(newIndex[static_cast<std::size_t>(nei)]);
			if (nei >= 0 && newIndex[static_cast<std::size_t>(nei)] < 0)
				polyData[at + kMaxCorners + i] = 0xffff;
		}
		areas.push_back(p.area);
		flags.push_back(p.flags);
		if (p.door != 0)
			doors.push_back({ static_cast<std::uint16_t>(k), p.door });
		detailMeshes.insert(detailMeshes.end(), { static_cast<unsigned int>(detailVerts.size() / 3), static_cast<unsigned int>(n),
			static_cast<unsigned int>(detailTris.size() / 4), static_cast<unsigned int>(p.tris.size()) });
		for (const int id : p.v)
		{
			const IV& v = w.verts[static_cast<std::size_t>(id)];
			detailVerts.insert(detailVerts.end(), { static_cast<float>(w.bx + v.x * w.cs), static_cast<float>(w.by + v.y * kCellY), static_cast<float>(w.bz + v.z * w.cs) });
		}
		for (const auto& t : p.tris)
		{
			std::array<std::size_t, 3> local{};
			for (std::size_t j = 0; j < 3; ++j)
			{
				const auto found = std::find(p.v.begin(), p.v.end(), t[j]);
				if (found == p.v.end())
					return std::nullopt;
				local[j] = static_cast<std::size_t>(found - p.v.begin());
			}
			unsigned char edgeFlags = 0;
			for (std::size_t j = 0; j < 3; ++j)
			{
				const std::size_t a = local[j], b = local[(j + 1) % 3];
				if ((a + 1) % n == b || (b + 1) % n == a)
					edgeFlags |= static_cast<unsigned char>(DT_DETAIL_EDGE_BOUNDARY << (j * 2));
			}
			detailTris.insert(detailTris.end(), { static_cast<unsigned char>(local[0]), static_cast<unsigned char>(local[1]), static_cast<unsigned char>(local[2]), edgeFlags });
		}
	}
	dtNavMeshCreateParams params{};
	params.verts = verts.data();
	params.vertCount = static_cast<int>(verts.size() / 3);
	params.polys = polyData.data();
	params.polyAreas = areas.data();
	params.polyFlags = flags.data();
	params.polyCount = static_cast<int>(live.size());
	params.nvp = kMaxCorners;
	params.detailMeshes = detailMeshes.data();
	params.detailVerts = detailVerts.data();
	params.detailVertsCount = static_cast<int>(detailVerts.size() / 3);
	params.detailTris = detailTris.data();
	params.detailTriCount = static_cast<int>(detailTris.size() / 4);
	params.userId = 0; // addToDetour fits the BV factor again (capBvQuant)
	params.tileX = w.hdr.x;
	params.tileY = w.hdr.y;
	params.tileLayer = w.hdr.layer;
	for (int k = 0; k < 3; ++k)
	{
		params.bmin[k] = w.hdr.bmin[k];
		params.bmax[k] = w.hdr.bmax[k];
	}
	params.walkableHeight = w.hdr.walkableHeight;
	params.walkableRadius = w.hdr.walkableRadius;
	params.walkableClimb = w.hdr.walkableClimb;
	params.cs = static_cast<float>(w.cs);
	params.ch = static_cast<float>(kCellY);
	params.buildBvTree = true;
	unsigned char* data = nullptr;
	int size = 0;
	if (!dtCreateNavMeshData(&params, &data, &size))
		return std::nullopt;
	BakedTile out;
	out.x = tileX;
	out.z = tileZ;
	out.data.assign(data, data + size);
	dtFree(data);
	out.doors = std::move(doors);
	return out;
}

// ---- integer clipping -------------------------------------------------------------------------------------------------------------------------

struct CP
{
	i64 x = 0, z = 0;
	int tag = -1; // the edge leaving this corner: the source polygon's edge it lies on, or -1 (a cut / seam)
};
using Ring = std::vector<CP>;

i64 side(const CP& a, const CP& b, const CP& p) { return (b.x - a.x) * (p.z - a.z) - (b.z - a.z) * (p.x - a.x); }

i64 ringArea2(const Ring& r)
{
	i64 sum = 0;
	for (std::size_t i = 1; i + 1 < r.size(); ++i)
		sum += side(r[0], r[i], r[i + 1]);
	return sum;
}

// The part of `r` less the footprints (kenshi-k16.7.664 round 3): one Clipper64 union of the footprints, one difference, then the triangles of what is
// left (holes included); the caller merges them into convex pieces. Corners are on the lattice; a triangle edge that lies on an edge of the source ring
// (within the 1.5 cell the vertex rule allows) takes that edge's tag, so the polygon keeps its neighbour or portal there.
bool usable(const Ring& r) { return r.size() >= 3 && ringArea2(r) <= -1; }

// The triangles of `region` (holes included), or false when they do not add up to the region's area (a triangulation that bridges a hole).
bool triangulateWhole(const Clipper2Lib::Paths64& region, Clipper2Lib::Paths64& tris)
{
	using namespace Clipper2Lib;
	tris.clear();
	Paths64 got;
	if (Triangulate(region, got, false) != TriangulateResult::success)
		return false;
	double have = 0.0;
	for (const Path64& t : got)
		have += std::abs(Clipper2Lib::Area(t));
	if (std::abs(have - std::abs(Clipper2Lib::Area(region))) > 0.5)
		return false;
	tris = std::move(got);
	return true;
}

// The triangles of `region` (holes included) whose areas add up to the region's own: a triangulation that bridges a hole (one touching the outline, or
// another hole) is, as a last resort, cut in two along the middle of the longer side of its box and each half done again (kenshi-k16.7.675: a leftover polygon over a footprint).
bool triangulateExact(const Clipper2Lib::Paths64& region, Clipper2Lib::Paths64& tris, int depth)
{
	using namespace Clipper2Lib;
	tris.clear();
	if (region.empty())
		return true;
	const double want = std::abs(Clipper2Lib::Area(region));
	Paths64 got;
	double have = 0.0;
	if (Triangulate(region, got, false) == TriangulateResult::success)
		for (const Path64& t : got)
			have += std::abs(Clipper2Lib::Area(t));
	else
		have = -1.0;
	if (have >= 0.0 && std::abs(have - want) <= 0.5)
	{
		tris = std::move(got);
		return true;
	}
	if (depth >= 8)
		return false;
	const Rect64 box = GetBounds(region);
	const bool alongX = box.Width() >= box.Height();
	const int64_t mid = alongX ? (box.left + box.right) / 2 : (box.top + box.bottom) / 2;
	for (int half = 0; half < 2; ++half)
	{
		Rect64 cell = box;
		if (alongX)
			(half == 0 ? cell.right : cell.left) = mid;
		else
			(half == 0 ? cell.bottom : cell.top) = mid;
		Paths64 part = RectClip(cell, region);
		Paths64 sub;
		if (!triangulateExact(part, sub, depth + 1))
			return false;
		tris.insert(tris.end(), sub.begin(), sub.end());
	}
	return true;
}

void cutRing(const Ring& r, const std::vector<std::vector<CP>>& fps, std::vector<Ring>& out)
{
	using namespace Clipper2Lib;
	Paths64 clips;
	for (const auto& f : fps)
	{
		Path64 path;
		for (const CP& c : f)
			path.emplace_back(c.x, c.z);
		clips.push_back(std::move(path));
	}
	Clipper64 unite;
	unite.AddSubject(clips);
	Paths64 merged;
	unite.Execute(ClipType::Union, FillRule::NonZero, merged);
	Path64 subject;
	for (const CP& c : r)
		subject.emplace_back(c.x, c.z);
	Clipper64 diff;
	diff.AddSubject({ subject });
	diff.AddClip(merged);
	Paths64 left;
	diff.Execute(ClipType::Difference, FillRule::NonZero, left);
	if (left.empty())
		return;
	Paths64 tris;
	if (!triangulateWhole(left, tris))
	{
		// a hole that touches the outline or another hole: the footprints one cell larger make it a notch of the outline (a cell is 1/64 u)
		Clipper64 grown;
		grown.AddSubject({ subject });
		grown.AddClip(InflatePaths(merged, 1.0, JoinType::Miter, EndType::Polygon, 2.0));
		grown.Execute(ClipType::Difference, FillRule::NonZero, left);
		if (left.empty())
			return;
		if (!triangulateWhole(left, tris) && !triangulateExact(left, tris, 0))
			return;
	}
	const std::size_t n = r.size();
	const auto tagOf = [&](const CP& a, const CP& b) -> int
	{
		for (std::size_t k = 0; k < n; ++k)
		{
			const CP &p = r[k], &q = r[(k + 1) % n];
			const double dx = double(q.x - p.x), dz = double(q.z - p.z), len2 = dx * dx + dz * dz;
			if (len2 <= 0.0)
				continue;
			bool on = true;
			for (const CP* e : { &a, &b })
			{
				const double c = dx * double(e->z - p.z) - dz * double(e->x - p.x), dot = double(e->x - p.x) * dx + double(e->z - p.z) * dz;
				on = on && c * c <= 2.25 * len2 && dot >= -1.5 * std::sqrt(len2) && dot <= len2 + 1.5 * std::sqrt(len2);
			}
			if (on)
			{
				// the same direction as the source edge
				if ((b.x - a.x) * dx + (b.z - a.z) * dz > 0)
					return static_cast<int>(k);
			}
		}
		return -1;
	};
	for (const Path64& t : tris)
	{
		if (t.size() != 3)
			continue;
		Ring tri;
		for (const Point64& q : t)
			tri.push_back({ q.x, q.y, -1 });
		if (ringArea2(tri) > 0)
			std::swap(tri[1], tri[2]);
		for (std::size_t i = 0; i < 3; ++i)
			tri[i].tag = tagOf(tri[i], tri[(i + 1) % 3]);
		if (usable(tri))
			out.push_back(std::move(tri));
	}
}

// ---- the cut ----------------------------------------------------------------------------------------------------------------------------------

struct Cutter
{
	Work& w;
	FurnitureCutStats& stats;
	std::vector<std::vector<std::vector<CP>>> footprints; // per source polygon: its footprints on the lattice
	std::vector<int> newVerts; // vertices made by the cut (T-junction candidates)

	CP corner(int id, int tag = -1) const
	{
		const IV& v = w.verts[static_cast<std::size_t>(id)];
		return { v.x, v.z, tag };
	}

	// The height (cells) of polygon `s` over the lattice point (x, z), from its detail triangles.
	double heightAt(const WPoly& s, i64 x, i64 z) const
	{
		double best = 1e300, y = w.verts[static_cast<std::size_t>(s.v[0])].y;
		for (const auto& t : s.tris)
		{
			const IV &a = w.verts[static_cast<std::size_t>(t[0])], &b = w.verts[static_cast<std::size_t>(t[1])], &c = w.verts[static_cast<std::size_t>(t[2])];
			const double det = static_cast<double>(b.x - a.x) * (c.z - a.z) - static_cast<double>(c.x - a.x) * (b.z - a.z);
			if (std::abs(det) < 1e-9)
				continue;
			const double u = (static_cast<double>(x - a.x) * (c.z - a.z) - static_cast<double>(c.x - a.x) * (z - a.z)) / det;
			const double v = (static_cast<double>(b.x - a.x) * (z - a.z) - static_cast<double>(x - a.x) * (b.z - a.z)) / det;
			const double out = std::max({ 0.0, -u, -v, u + v - 1.0 });
			if (out < best)
			{
				best = out;
				y = a.y + u * (b.y - a.y) + v * (c.y - a.y);
			}
		}
		return y;
	}

	// The vertex a ring corner becomes: an old corner of `s`, a point on one of its edges (the height along the edge, so two polygons that cut the same edge
	// agree), or inside it (the detail mesh).
	int vertexFor(const WPoly& s, i64 x, i64 z)
	{
		const std::size_t n = s.v.size();
		for (std::size_t k = 0; k < n; ++k)
		{
			const IV& v = w.verts[static_cast<std::size_t>(s.v[k])];
			if (v.x == x && v.z == z)
				return s.v[k];
		}
		double y = 0.0;
		bool onEdge = false;
		for (std::size_t k = 0; k < n && !onEdge; ++k)
		{
			int ia = s.v[k], ib = s.v[(k + 1) % n];
			if (w.verts[static_cast<std::size_t>(ib)].x < w.verts[static_cast<std::size_t>(ia)].x
				|| (w.verts[static_cast<std::size_t>(ib)].x == w.verts[static_cast<std::size_t>(ia)].x && w.verts[static_cast<std::size_t>(ib)].z < w.verts[static_cast<std::size_t>(ia)].z))
				std::swap(ia, ib);
			const IV &a = w.verts[static_cast<std::size_t>(ia)], &b = w.verts[static_cast<std::size_t>(ib)];
			const double dx = b.x - a.x, dz = b.z - a.z, len2 = dx * dx + dz * dz;
			if (len2 <= 0.0)
				continue;
			const double c = dx * (z - a.z) - dz * (x - a.x);
			const double dot = (x - a.x) * dx + (z - a.z) * dz;
			if (c * c <= 2.25 * len2 && dot >= 0.0 && dot <= len2)
			{
				y = a.y + (b.y - a.y) * dot / len2;
				onEdge = true;
			}
		}
		if (!onEdge)
			y = heightAt(s, x, z);
		const std::size_t before = w.verts.size();
		const int id = w.vertex(static_cast<int>(x), static_cast<int>(std::lround(y)), static_cast<int>(z));
		if (w.verts.size() > before)
			newVerts.push_back(id);
		return id;
	}

	WPoly polyOf(const WPoly& s, int sIndex, const Ring& r)
	{
		WPoly p;
		p.flags = s.flags;
		p.area = s.area;
		p.door = s.door;
		p.source = sIndex;
		for (const CP& c : r)
		{
			p.v.push_back(vertexFor(s, c.x, c.z));
			int nei = kWall;
			char dirty = 1;
			if (c.tag >= 0)
			{
				const int old = s.nei[static_cast<std::size_t>(c.tag)];
				if (isPortal(old))
				{
					nei = old;
					dirty = 0;
				} else if (old == kWall) {
					dirty = 0;
				}
			}
			p.nei.push_back(nei);
			p.dirty.push_back(dirty);
		}
		fan(p);
		return p;
	}

	void fan(WPoly& p) const
	{
		p.tris.clear();
		for (std::size_t i = 1; i + 1 < p.v.size(); ++i)
			p.tris.push_back({ p.v[0], p.v[i], p.v[i + 1] });
	}

	bool convexPoly(const WPoly& p) const
	{
		const std::size_t n = p.v.size();
		for (std::size_t i = 0; i < n; ++i)
			if (w.cross(p.v[(i + n - 1) % n], p.v[i], p.v[(i + 1) % n]) > 0)
				return false;
		return true;
	}

	// Converts the corner ring of two polygons that share the edge i of `a` (reversed in `b` at j) into one, if that stays convex and under seven corners.
	bool mergeable(const WPoly& a, std::size_t i, const WPoly& b, std::size_t j) const
	{
		const std::size_t na = a.v.size(), nb = b.v.size();
		if (na + nb - 2 > static_cast<std::size_t>(kMaxCorners))
			return false;
		const int va = a.v[i], vb = a.v[(i + 1) % na];
		return w.cross(a.v[(i + na - 1) % na], va, b.v[(j + 2) % nb]) <= 0 && w.cross(b.v[(j + nb - 1) % nb], vb, a.v[(i + 2) % na]) <= 0;
	}

	WPoly mergeTwo(const WPoly& a, std::size_t i, const WPoly& b, std::size_t j) const
	{
		const std::size_t na = a.v.size(), nb = b.v.size();
		WPoly m;
		m.flags = a.flags;
		m.area = a.area;
		m.door = a.door;
		m.source = a.source;
		for (std::size_t k = 0; k + 1 < na; ++k)
		{
			m.v.push_back(a.v[(i + 1 + k) % na]);
			m.nei.push_back(a.nei[(i + 1 + k) % na]);
			m.dirty.push_back(a.dirty[(i + 1 + k) % na]);
		}
		for (std::size_t k = 0; k + 1 < nb; ++k)
		{
			m.v.push_back(b.v[(j + 1 + k) % nb]);
			m.nei.push_back(b.nei[(j + 1 + k) % nb]);
			m.dirty.push_back(b.dirty[(j + 1 + k) % nb]);
		}
		m.tris = a.tris;
		m.tris.insert(m.tris.end(), b.tris.begin(), b.tris.end());
		return m;
	}

	// Pieces of one polygon, merged pairwise across a shared edge (longest first) while the result stays convex with at most six corners.
	void mergeAll(std::vector<WPoly>& list) const
	{
		for (;;)
		{
			// the directed edges of every piece; a piece's reverse edge is looked up, not searched for
			std::unordered_map<std::uint64_t, std::pair<std::size_t, std::size_t>> edges;
			for (std::size_t a = 0; a < list.size(); ++a)
				for (std::size_t i = 0; i < list[a].v.size(); ++i)
					edges.emplace(static_cast<std::uint64_t>(static_cast<unsigned>(list[a].v[i])) << 32 | static_cast<unsigned>(list[a].v[(i + 1) % list[a].v.size()]), std::make_pair(a, i));
			i64 best = -1;
			std::size_t ba = 0, bb = 0, bi = 0, bj = 0;
			for (std::size_t a = 0; a < list.size(); ++a)
			{
				const WPoly& pa = list[a];
				const std::size_t na = pa.v.size();
				for (std::size_t i = 0; i < na; ++i)
				{
					const auto found = edges.find(static_cast<std::uint64_t>(static_cast<unsigned>(pa.v[(i + 1) % na])) << 32 | static_cast<unsigned>(pa.v[i]));
					if (found == edges.end() || found->second.first == a || !mergeable(pa, i, list[found->second.first], found->second.second))
						continue;
					const IV &p = w.verts[static_cast<std::size_t>(pa.v[i])], &q = w.verts[static_cast<std::size_t>(pa.v[(i + 1) % na])];
					const i64 len = static_cast<i64>(p.x - q.x) * (p.x - q.x) + static_cast<i64>(p.z - q.z) * (p.z - q.z);
					if (len > best || (len == best && found->second.first < bb))
					{
						best = len;
						ba = a;
						bb = found->second.first;
						bi = i;
						bj = found->second.second;
					}
				}
			}
			if (best < 0)
				return;
			if (ba > bb)
			{
				std::swap(ba, bb);
				std::swap(bi, bj);
			}
			list[ba] = mergeTwo(list[ba], bi, list[bb], bj);
			list.erase(list.begin() + static_cast<std::ptrdiff_t>(bb));
		}
	}

	// Ear clipping of a negative-wound ring of vertex ids into triangles (vertex-id triples). False when the ring is not simple.
	bool earClip(std::vector<int> ring, std::vector<std::array<int, 3>>& out) const
	{
		while (ring.size() > 3)
		{
			bool clipped = false;
			const std::size_t n = ring.size();
			for (int pass = 0; pass < 2 && !clipped; ++pass)
				for (std::size_t i = 0; i < n && !clipped; ++i)
				{
					const int a = ring[(i + n - 1) % n], b = ring[i], c = ring[(i + 1) % n];
					const i64 cr = w.cross(a, b, c);
					if (pass == 0 ? cr >= 0 : cr != 0)
						continue;
					bool blocked = false;
					if (pass == 0)
						for (const int p : ring)
							if (!w.same(p, a) && !w.same(p, b) && !w.same(p, c) && w.cross(a, b, p) <= 0 && w.cross(b, c, p) <= 0 && w.cross(c, a, p) <= 0)
							{
								blocked = true;
								break;
							}
					if (blocked)
						continue;
					out.push_back({ a, b, c });
					ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(i));
					clipped = true;
				}
			if (!clipped)
				return false;
		}
		out.push_back({ ring[0], ring[1], ring[2] });
		return true;
	}

	// Takes out the spikes of a ring (a corner whose two neighbours are one point: the polygon runs out along a line and back, a zero-width neck a merge
	// left); true when it took any. The edge that leaves the spike's tip carries on from the corner before it.
	bool despike(WPoly& p) const
	{
		bool any = false;
		for (bool again = true; again && p.v.size() >= 3;)
		{
			again = false;
			for (std::size_t i = 0; i < p.v.size(); ++i)
			{
				const std::size_t n = p.v.size();
				if (!w.same(p.v[(i + n - 1) % n], p.v[(i + 1) % n]))
					continue;
				std::rotate(p.v.begin(), p.v.begin() + static_cast<std::ptrdiff_t>(i), p.v.end());
				std::rotate(p.nei.begin(), p.nei.begin() + static_cast<std::ptrdiff_t>(i), p.nei.end());
				std::rotate(p.dirty.begin(), p.dirty.begin() + static_cast<std::ptrdiff_t>(i), p.dirty.end());
				// now the tip is v[0], its neighbours v[n-1] and v[1]: drop the tip and the second copy
				p.v.erase(p.v.begin(), p.v.begin() + 2);
				p.nei[n - 1] = p.nei[1];
				p.dirty[n - 1] = 1;
				p.nei.erase(p.nei.begin(), p.nei.begin() + 2);
				p.dirty.erase(p.dirty.begin(), p.dirty.begin() + 2);
				any = again = true;
				break;
			}
		}
		return any;
	}

	// Splits polygon `at` into convex pieces of at most six corners (it has too many corners, or a corner turned the wrong way). The pieces carry the
	// edges of the polygon they lie on; the new diagonals are made again. False when it cannot be done.
	// A ring that touches itself at a point (a pinch) becomes two rings there, each despiked; true when it did anything.
	bool unpinch(WPoly p, std::vector<WPoly>& out) const
	{
		bool any = despike(p);
		const std::size_t n = p.v.size();
		for (std::size_t i = 0; i < n; ++i)
			for (std::size_t j = i + 2; j < n; ++j)
			{
				if (!w.same(p.v[i], p.v[j]) || (i == 0 && j + 1 == n))
					continue;
				WPoly one, two;
				for (std::size_t k = i; k < j; ++k)
				{
					one.v.push_back(p.v[k]);
					one.nei.push_back(p.nei[k]);
					one.dirty.push_back(p.dirty[k]);
				}
				for (std::size_t m = 0; m < n - (j - i); ++m)
				{
					const std::size_t k = (j + m) % n;
					two.v.push_back(p.v[k]);
					two.nei.push_back(p.nei[k]);
					two.dirty.push_back(p.dirty[k]);
				}
				for (WPoly* r : { &one, &two })
				{
					r->flags = p.flags;
					r->area = p.area;
					r->door = p.door;
					r->source = p.source;
				}
				unpinch(std::move(one), out);
				unpinch(std::move(two), out);
				return true;
			}
		if (p.v.size() >= 3)
			out.push_back(std::move(p));
		return any;
	}

	bool normalise(std::size_t at, std::vector<std::size_t>& made)
	{
		std::vector<WPoly> rings;
		const bool changed = unpinch(w.polys[at], rings);
		if (!changed && rings.size() == 1 && rings[0].v.size() <= static_cast<std::size_t>(kMaxCorners) && convexPoly(rings[0]))
			return true;
		std::vector<WPoly> list;
		for (const WPoly& src : rings)
		{
			std::vector<std::array<int, 3>> tris;
			if (!earClip(src.v, tris))
			{
				return false;
			}
			for (const auto& t : tris)
			{
				WPoly p;
				p.flags = src.flags;
				p.area = src.area;
				p.door = src.door;
				p.source = src.source;
				p.v = { t[0], t[1], t[2] };
				for (std::size_t k = 0; k < 3; ++k)
				{
					int nei = kWall;
					char dirty = 1;
					const int a = t[k], b = t[(k + 1) % 3];
					for (std::size_t e = 0; e < src.v.size(); ++e)
						if (src.v[e] == a && src.v[(e + 1) % src.v.size()] == b)
						{
							nei = src.nei[e];
							dirty = src.dirty[e] || nei >= 0; // a link to a polygon is made again with the neighbour's edge, which was reset
						}
					p.nei.push_back(nei);
					p.dirty.push_back(dirty);
				}
				p.tris = { t };
				list.push_back(std::move(p));
			}
		}
		mergeAll(list);
		w.polys[at].removed = true;
		++stats.splits;
		for (WPoly& p : list)
		{
			fan(p);
			made.push_back(w.polys.size());
			w.polys.push_back(std::move(p));
		}
		return true;
	}

	// A corner of `w` inside the edge a-b of a polygon (strictly between its ends, within a cell and a half of the line, at the height of the edge).
	std::vector<std::pair<double, int>> onEdge(int a, int b) const
	{
		std::vector<std::pair<double, int>> hit;
		const IV &va = w.verts[static_cast<std::size_t>(a)], &vb = w.verts[static_cast<std::size_t>(b)];
		const i64 dx = vb.x - va.x, dz = vb.z - va.z, len2 = dx * dx + dz * dz;
		if (len2 == 0)
			return hit;
		for (const int id : newVerts)
		{
			const IV& v = w.verts[static_cast<std::size_t>(id)];
			if ((v.x == va.x && v.z == va.z) || (v.x == vb.x && v.z == vb.z))
				continue;
			const i64 c = dx * (v.z - va.z) - dz * (v.x - va.x);
			const i64 dot = (v.x - va.x) * dx + (v.z - va.z) * dz;
			if (dot <= 0 || dot >= len2 || 4 * c * c > 9 * len2)
				continue;
			const double t = static_cast<double>(dot) / static_cast<double>(len2);
			if (std::abs(va.y + (vb.y - va.y) * t - v.y) > 12.0)
				continue;
			hit.emplace_back(t, id);
		}
		std::sort(hit.begin(), hit.end());
		return hit;
	}

	// Puts the new corners that lie in an edge of polygon `at` into it.
	void tJunctions(std::size_t at)
	{
		WPoly& p = w.polys[at];
		for (std::size_t i = 0; i < p.v.size(); ++i)
		{
			const std::size_t n = p.v.size();
			const auto hit = onEdge(p.v[i], p.v[(i + 1) % n]);
			if (hit.empty())
				continue;
			int from = p.v[i];
			const int to = p.v[(i + 1) % n];
			std::size_t where = i + 1;
			for (const auto& [t, id] : hit)
			{
				p.v.insert(p.v.begin() + static_cast<std::ptrdiff_t>(where), id);
				p.nei.insert(p.nei.begin() + static_cast<std::ptrdiff_t>(where), p.nei[i]);
				p.dirty.insert(p.dirty.begin() + static_cast<std::ptrdiff_t>(where), p.dirty[i]);
				bool done = false;
				for (auto& tri : p.tris)
				{
					for (std::size_t k = 0; k < 3 && !done; ++k)
						if ((tri[k] == from && tri[(k + 1) % 3] == to) || (tri[k] == to && tri[(k + 1) % 3] == from))
						{
							const int other = tri[(k + 2) % 3];
							const std::array<int, 3> second = { id, tri[(k + 1) % 3], other };
							tri = { tri[k], id, other };
							p.tris.push_back(second);
							done = true;
						}
					if (done)
						break;
				}
				if (!done)
					fan(p);
				++stats.tJunctions;
				from = id;
				++where;
			}
			i += hit.size();
		}
	}
};

struct EdgeRef
{
	int poly, edge;
};

std::uint64_t edgeKey(int a, int b) { return static_cast<std::uint64_t>(static_cast<unsigned>(a)) << 32 | static_cast<unsigned>(b); }

// The part of the segment a-b (cells) that lies in the convex F (negative winding), true if any of it does.
bool segmentTouches(const std::vector<CP>& F, const CP& a, const CP& b)
{
	double t0 = 0.0, t1 = 1.0;
	for (std::size_t i = 0; i < F.size(); ++i)
	{
		const CP &A = F[i], &B = F[(i + 1) % F.size()];
		const double sa = static_cast<double>(side(A, B, a)), sb = static_cast<double>(side(A, B, b));
		// inside: side <= 0
		if (sa > 0.0 && sb > 0.0)
			return false;
		if (sa > 0.0 || sb > 0.0)
		{
			const double t = sa / (sa - sb);
			if (sa > 0.0)
				t0 = std::max(t0, t);
			else
				t1 = std::min(t1, t);
		}
	}
	return t0 <= t1;
}

std::vector<CP> hullOf(std::vector<CP> pts)
{
	std::sort(pts.begin(), pts.end(), [](const CP& a, const CP& b) { return a.x != b.x ? a.x < b.x : a.z < b.z; });
	pts.erase(std::unique(pts.begin(), pts.end(), [](const CP& a, const CP& b) { return a.x == b.x && a.z == b.z; }), pts.end());
	if (pts.size() < 3)
		return {};
	std::vector<CP> h(2 * pts.size());
	std::size_t k = 0;
	for (std::size_t i = 0; i < pts.size(); ++i)
	{
		while (k >= 2 && side(h[k - 2], h[k - 1], pts[i]) >= 0)
			--k;
		h[k++] = pts[i];
	}
	for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i)
	{
		while (k >= t && side(h[k - 2], h[k - 1], pts[i - 1]) >= 0)
			--k;
		h[k++] = pts[i - 1];
	}
	h.resize(k - 1);
	return h; // a negative-winding hull (the chain turns clockwise in (x, z) with side < 0)
}

struct PieceRef
{
	const kworld::WorldShape* shape;
	const surfgen::Obstruction* obstruction;
};

std::optional<BakedTile> cutImpl(const BakedTile& blank, const std::vector<PieceRef>& pieces, FurnitureCutStats& stats, bool noCut)
{
	++stats.tilesSeen;
	const auto t0 = Clock::now();
	Work w;
	if (!decode(blank, w))
	{
		++stats.tilesRefused; ++stats.refusedBy[0];
		return std::nullopt;
	}
	// a polygon that is not negative-wound would break the clipping
	for (const WPoly& p : w.polys)
	{
		i64 sum = 0;
		for (std::size_t i = 1; i + 1 < p.v.size(); ++i)
			sum += w.cross(p.v[0], p.v[i], p.v[i + 1]);
		if (sum > 0)
		{
			++stats.tilesRefused; ++stats.refusedBy[1];
			return std::nullopt;
		}
	}
	const auto t1 = Clock::now();
	stats.msDecode += std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (noCut)
	{
		const auto out = encode(w, blank.x, blank.z);
		stats.msEncode += std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
		return out;
	}

	Cutter cut{ w, stats, std::vector<std::vector<std::vector<CP>>>(w.polys.size()), {} };
	const surfgen::Settings settings;
	const auto isDoor = [&](const WPoly& p) { return p.door != 0 || p.area == static_cast<std::uint8_t>(Area::DoorOpen) || p.area == static_cast<std::uint8_t>(Area::DoorClosed); };
	const auto cellOf = [&](double v, double base) { return static_cast<i64>(std::llround((v - base) / w.cs)); };
	struct Plane
	{
		bool ok = false, known = false;
		double a = 0, b = 0, c = 0;
	};
	std::vector<Plane> planes(w.polys.size());
	const auto planeOf = [&](std::size_t s) -> const Plane&
	{
		Plane& pl = planes[s];
		if (pl.known)
			return pl;
		pl.known = true;
		const WPoly& p = w.polys[s];
		double nx = 0, ny = 0, nz = 0, cx = 0, cy = 0, cz = 0;
		const std::size_t n = p.v.size();
		for (std::size_t i = 0; i < n; ++i)
		{
			const IV &u = w.verts[static_cast<std::size_t>(p.v[i])], &v = w.verts[static_cast<std::size_t>(p.v[(i + 1) % n])];
			const double ux = u.x * w.cs, uy = u.y * kCellY, uz = u.z * w.cs, vx = v.x * w.cs, vy = v.y * kCellY, vz = v.z * w.cs;
			nx += (uy - vy) * (uz + vz);
			ny += (uz - vz) * (ux + vx);
			nz += (ux - vx) * (uy + vy);
			cx += ux / n;
			cy += uy / n;
			cz += uz / n;
		}
		if (std::abs(ny) < 1e-6)
			return pl;
		const double ka = -nx / ny, kb = -nz / ny;
		pl.a = ka;
		pl.b = kb;
		pl.c = (w.by + cy) - ka * (w.bx + cx) - kb * (w.bz + cz);
		pl.ok = true;
		return pl;
	};
	std::vector<int> hits;
	for (const PieceRef& piece : pieces)
	{
		const auto box = piece.obstruction->box();
		const int x0 = static_cast<int>(std::floor((box[0] - w.bx) / w.cs)) - 1, x1 = static_cast<int>(std::ceil((box[2] - w.bx) / w.cs)) + 1;
		const int z0 = static_cast<int>(std::floor((box[1] - w.bz) / w.cs)) - 1, z1 = static_cast<int>(std::ceil((box[3] - w.bz) / w.cs)) + 1;
		hits.clear();
		queryBox(w, x0, z0, x1, z1, hits);
		++stats.pieceTiles;
		for (const int s : hits)
		{
			const WPoly& p = w.polys[static_cast<std::size_t>(s)];
			const Plane& pl = planeOf(static_cast<std::size_t>(s));
			if (!pl.ok)
				continue;
			double lo[2] = { 1e30, 1e30 }, hi[2] = { -1e30, -1e30 };
			for (const int id : p.v)
			{
				const IV& v = w.verts[static_cast<std::size_t>(id)];
				lo[0] = std::min(lo[0], w.bx + v.x * w.cs);
				hi[0] = std::max(hi[0], w.bx + v.x * w.cs);
				lo[1] = std::min(lo[1], w.bz + v.z * w.cs);
				hi[1] = std::max(hi[1], w.bz + v.z * w.cs);
			}
			const auto fps = piece.obstruction->footprints(pl.a, pl.b, pl.c, settings, { lo[0], lo[1] }, { hi[0], hi[1] });
			for (const auto& fp : fps)
			{
				std::vector<CP> pts;
				for (const auto& q : fp)
					pts.push_back({ cellOf(q[0], w.bx), cellOf(q[1], w.bz), -1 });
				std::vector<CP> ring = hullOf(std::move(pts));
				if (ring.size() < 3)
					continue;
				// the door rule (design 6.7): not over a door polygon, nor over an edge to the other mesh or to a door
				bool skip = isDoor(p);
				for (std::size_t k = 0; k < p.v.size() && !skip; ++k)
				{
					const int nei = p.nei[k];
					if (nei < 0)
						continue;
					const WPoly& other = w.polys[static_cast<std::size_t>(nei)];
					if ((((p.flags ^ other.flags) & kInteriorFlag) != 0 || isDoor(other))
						&& segmentTouches(ring, cut.corner(p.v[k]), cut.corner(p.v[(k + 1) % p.v.size()])))
						skip = true;
				}
				if (skip)
				{
					++stats.footprintsSkippedAtDoors;
					stats.skippedPieces.insert(piece.shape);
					continue;
				}
				cut.footprints[static_cast<std::size_t>(s)].push_back(std::move(ring));
			}
		}
	}

	// 1. the pieces of every polygon that has a footprint
	std::vector<char> hasFootprint(w.origPolys, 0);
	for (std::size_t s = 0; s < w.origPolys; ++s)
		hasFootprint[s] = !cut.footprints[s].empty();
	std::vector<char> touched(w.origPolys, 0);
	std::vector<std::vector<WPoly>> made(w.origPolys);
	for (std::size_t s = 0; s < w.origPolys; ++s)
	{
		if (!hasFootprint[s])
			continue;
		const WPoly& src = w.polys[s];
		const std::size_t n = src.v.size();
		Ring ring;
		for (std::size_t k = 0; k < n; ++k)
			ring.push_back(cut.corner(src.v[k], static_cast<int>(k)));
		std::vector<Ring> parts;
		cutRing(ring, cut.footprints[s], parts);
		i64 areaAfter = 0;
		for (const Ring& part : parts)
			areaAfter += ringArea2(part);
		const i64 areaBefore = ringArea2(ring);
		if (areaAfter == areaBefore)
			continue; // the footprints miss it
		touched[s] = 1;
		++stats.polysTouched;
		stats.areaRemoved += -0.5 * static_cast<double>(areaBefore - areaAfter) * w.cs * w.cs;
		for (const Ring& part : parts)
			made[s].push_back(cut.polyOf(src, static_cast<int>(s), part));
		if (made[s].empty())
			++stats.polysRemoved;
	}
	// 2. the pieces join the tile; the polygons that faced a cut one are the neighbours whose edges are made again
	std::vector<std::vector<std::size_t>> pieceOf(w.origPolys);
	for (std::size_t s = 0; s < w.origPolys; ++s)
		for (WPoly& piece : made[s])
		{
			pieceOf[s].push_back(w.polys.size());
			w.polys.push_back(std::move(piece));
			++stats.polysMade;
		}
	for (std::size_t s = 0; s < w.origPolys; ++s)
		if (touched[s])
			w.polys[s].removed = true;
	std::vector<char> inRegion(w.polys.size(), 0);
	const auto join = [&](std::size_t at)
	{
		if (inRegion.size() <= at)
			inRegion.resize(w.polys.size(), 0);
		inRegion[at] = 1;
	};
	for (std::size_t s = 0; s < w.origPolys; ++s)
		for (const std::size_t at : pieceOf[s])
			join(at);
	for (std::size_t q = 0; q < w.origPolys; ++q)
	{
		WPoly& other = w.polys[q];
		if (other.removed)
			continue;
		for (std::size_t k = 0; k < other.nei.size(); ++k)
			if (other.nei[k] >= 0 && touched[static_cast<std::size_t>(other.nei[k])])
			{
				other.nei[k] = kWall;
				other.dirty[k] = 1;
				join(q);
			}
	}
	// 3. the corners the cut made go into the edges they lie in (the neighbours', and the sibling pieces')
	for (std::size_t at = 0; at < w.polys.size(); ++at)
		if (inRegion[at] && !w.polys[at].removed)
			cut.tJunctions(at);
	// 4. the pieces of one polygon merge again across their shared edges
	for (std::size_t s = 0; s < w.origPolys; ++s)
	{
		if (pieceOf[s].size() < 2)
			continue;
		std::vector<WPoly> list;
		for (const std::size_t at : pieceOf[s])
		{
			list.push_back(std::move(w.polys[at]));
			w.polys[at].removed = true;
			w.polys[at].v.clear();
			w.polys[at].nei.clear();
			w.polys[at].dirty.clear();
			inRegion[at] = 0;
		}
		cut.mergeAll(list);
		for (WPoly& piece : list)
		{
			cut.fan(piece);
			piece.removed = false;
			const std::size_t at = w.polys.size();
			w.polys.push_back(std::move(piece));
			join(at);
		}
	}
	// 5. what has over six corners or a corner the wrong way is split
	const std::size_t beforeSplit = w.polys.size();
	for (std::size_t at = 0; at < beforeSplit; ++at)
	{
		if (!inRegion[at] || w.polys[at].removed)
			continue;
		std::vector<std::size_t> split;
		if (!cut.normalise(at, split))
		{
			++stats.tilesRefused; ++stats.refusedBy[2];
			return std::nullopt;
		}
		for (const std::size_t k : split)
			join(k);
	}
	// a split polygon's outside neighbours name it no more
	inRegion.resize(w.polys.size(), 0);
	std::vector<char> split(w.polys.size(), 0);
	for (std::size_t at = 0; at < w.polys.size(); ++at)
		split[at] = inRegion[at] && w.polys[at].removed && !w.polys[at].v.empty();
	for (WPoly& other : w.polys)
	{
		if (other.removed)
			continue;
		for (std::size_t k = 0; k < other.nei.size(); ++k)
			if (other.nei[k] >= 0 && split[static_cast<std::size_t>(other.nei[k])])
			{
				other.nei[k] = kWall;
				other.dirty[k] = 1;
			}
	}
	// 6. links: restore by the reversed edge, then by overlap
	std::vector<EdgeRef> dirty;
	std::unordered_map<std::uint64_t, EdgeRef> byKey;
	for (std::size_t at = 0; at < w.polys.size(); ++at)
	{
		WPoly& p = w.polys[at];
		if (p.removed)
			continue;
		for (std::size_t k = 0; k < p.v.size(); ++k)
			if (p.dirty[k])
			{
				p.nei[k] = kWall;
				dirty.push_back({ static_cast<int>(at), static_cast<int>(k) });
				byKey.emplace(edgeKey(p.v[k], p.v[(k + 1) % p.v.size()]), dirty.back());
			}
	}
	std::vector<EdgeRef> open;
	for (const EdgeRef& e : dirty)
	{
		WPoly& p = w.polys[static_cast<std::size_t>(e.poly)];
		if (p.nei[static_cast<std::size_t>(e.edge)] != kWall)
			continue;
		const auto found = byKey.find(edgeKey(p.v[(static_cast<std::size_t>(e.edge) + 1) % p.v.size()], p.v[static_cast<std::size_t>(e.edge)]));
		if (found != byKey.end() && found->second.poly != e.poly && w.polys[static_cast<std::size_t>(found->second.poly)].nei[static_cast<std::size_t>(found->second.edge)] == kWall)
		{
			p.nei[static_cast<std::size_t>(e.edge)] = found->second.poly;
			w.polys[static_cast<std::size_t>(found->second.poly)].nei[static_cast<std::size_t>(found->second.edge)] = e.poly;
			++stats.linksMatched;
		} else {
			open.push_back(e);
		}
	}
	struct Match
	{
		double along;
		std::size_t a, b;
	};
	std::vector<Match> matches;
	const auto edgeEnds = [&](const EdgeRef& e)
	{
		const WPoly& p = w.polys[static_cast<std::size_t>(e.poly)];
		return std::array<const IV*, 2>{ &w.verts[static_cast<std::size_t>(p.v[static_cast<std::size_t>(e.edge)])], &w.verts[static_cast<std::size_t>(p.v[(static_cast<std::size_t>(e.edge) + 1) % p.v.size()])] };
	};
	const double reach = 2.0 / w.cs; // cells
	for (std::size_t i = 0; i < open.size(); ++i)
		for (std::size_t j = i + 1; j < open.size(); ++j)
		{
			if (open[i].poly == open[j].poly)
				continue;
			const auto [a, b] = edgeEnds(open[i]);
			const auto [c, d] = edgeEnds(open[j]);
			const double dx = b->x - a->x, dz = b->z - a->z, len2 = dx * dx + dz * dz;
			if (len2 <= 0.0)
				continue;
			const double len = std::sqrt(len2);
			const double dc = (dx * (c->z - a->z) - dz * (c->x - a->x)) / len, dd = (dx * (d->z - a->z) - dz * (d->x - a->x)) / len;
			if (std::abs(dc) > reach || std::abs(dd) > reach) // the converter's reach: 2 u off the line
				continue;
			const double tc = ((c->x - a->x) * dx + (c->z - a->z) * dz) / len2, td = ((d->x - a->x) * dx + (d->z - a->z) * dz) / len2;
			if (!(tc > td))
				continue; // same way round
			const double lo = std::max(0.0, td), hi = std::min(1.0, tc);
			if ((hi - lo) * len < 2.0)
				continue;
			const double t = 0.5 * (lo + hi);
			const double yf = c->y + (d->y - c->y) * ((tc - t) / (tc - td));
			if (std::abs(a->y + (b->y - a->y) * t - yf) > 5.0 / kCellY) // the climb (agentClimb 5 u), as the converter matches edges
				continue;
			matches.push_back({ (hi - lo) * len, i, j });
		}
	std::stable_sort(matches.begin(), matches.end(), [](const Match& x, const Match& y) { return x.along > y.along; });
	for (const Match& m : matches)
	{
		WPoly &pa = w.polys[static_cast<std::size_t>(open[m.a].poly)], &pb = w.polys[static_cast<std::size_t>(open[m.b].poly)];
		int &na = pa.nei[static_cast<std::size_t>(open[m.a].edge)], &nb = pb.nei[static_cast<std::size_t>(open[m.b].edge)];
		if (na != kWall || nb != kWall)
			continue;
		na = open[m.b].poly;
		nb = open[m.a].poly;
		++stats.linksFallback;
	}
	for (const WPoly& p : w.polys)
		if (!p.removed)
			for (const int n : p.nei)
				if (n >= 0 && w.polys[static_cast<std::size_t>(n)].removed)
					++stats.linksLost;
	const auto t2 = Clock::now();
	stats.msCut += std::chrono::duration<double, std::milli>(t2 - t1).count();
	auto out = encode(w, blank.x, blank.z);
	stats.msEncode += std::chrono::duration<double, std::milli>(Clock::now() - t2).count();
	if (!out)
	{
		++stats.tilesRefused; ++stats.refusedBy[3];
		return std::nullopt;
	}
	++stats.tilesCut;
	return out;
}

} // namespace

std::optional<BakedTile> cutFurnitureTile(const BakedTile& blank, const std::vector<const kworld::WorldShape*>& pieces, FurnitureCutStats* stats)
{
	FurnitureCutStats local;
	std::vector<surfgen::Obstruction> obstructions;
	obstructions.reserve(pieces.size());
	std::vector<PieceRef> refs;
	for (const kworld::WorldShape* shape : pieces)
		obstructions.emplace_back(*shape);
	for (std::size_t i = 0; i < pieces.size(); ++i)
		refs.push_back({ pieces[i], &obstructions[i] });
	return cutImpl(blank, refs, stats != nullptr ? *stats : local, false);
}

std::optional<BakedTile> recodeFurnitureTile(const BakedTile& tile)
{
	FurnitureCutStats local;
	return cutImpl(tile, {}, local, true);
}

std::vector<TileCoord> cutFurnitureMesh(NavMesh& mesh, const std::vector<const kworld::WorldShape*>& pieces, FurnitureCutStats* stats)
{
	FurnitureCutStats local;
	FurnitureCutStats& st = stats != nullptr ? *stats : local;
	std::vector<surfgen::Obstruction> obstructions;
	obstructions.reserve(pieces.size());
	for (const kworld::WorldShape* shape : pieces)
		obstructions.emplace_back(*shape);
	const NavConfig& config = mesh.config();
	const double tileSize = config.tileSize;
	std::map<std::pair<int, int>, std::vector<PieceRef>> byTile;
	for (std::size_t i = 0; i < pieces.size(); ++i)
	{
		const auto box = obstructions[i].box();
		const int tx0 = static_cast<int>(std::floor((box[0] - config.originX) / tileSize)), tx1 = static_cast<int>(std::floor((box[2] - config.originX) / tileSize));
		const int tz0 = static_cast<int>(std::floor((box[1] - config.originZ) / tileSize)), tz1 = static_cast<int>(std::floor((box[3] - config.originZ) / tileSize));
		for (int tz = tz0; tz <= tz1; ++tz)
			for (int tx = tx0; tx <= tx1; ++tx)
				byTile[{ tx, tz }].push_back({ pieces[i], &obstructions[i] });
	}
	std::vector<BakedTile> changed;
	std::vector<TileCoord> coords;
	for (const auto& [at, refs] : byTile)
	{
		const BakedTile* blank = mesh.tile(at.first, at.second);
		if (blank == nullptr)
			continue;
		const auto began = std::chrono::steady_clock::now();
		auto cutTile = cutImpl(*blank, refs, st, false);
		const double tileMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
		if (tileMs > st.msWorstTile)
		{
			st.msWorstTile = tileMs;
			st.worstTile = { at.first, at.second };
		}
		if (cutTile)
		{
			coords.push_back({ at.first, at.second });
			changed.push_back(std::move(*cutTile));
		}
	}
	mesh.replaceTiles({}, std::move(changed));
	return coords;
}

} // namespace knav
