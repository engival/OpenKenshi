#include "knav/tile_codec.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace knav
{
namespace
{

constexpr std::uint8_t kRaw = 0;
constexpr std::uint8_t kCompact = 1;
constexpr int kNarrowPolys = 240; // neis in one byte: 0 none, 1..polyCount a polygon, 248 + side (0..7) a tile border
constexpr int kBorderBase = 248;
constexpr int kNoFan = 8; // poly byte bit: the detail triangles are listed (else the fan 0, i + 1, i + 2)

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

std::uint32_t zig(int v) { return (static_cast<std::uint32_t>(v) << 1) ^ static_cast<std::uint32_t>(v >> 31); }
int unzig(std::uint32_t v) { return static_cast<int>(v >> 1) ^ -static_cast<int>(v & 1); }

void putVar(std::vector<std::uint8_t>& out, std::uint32_t v)
{
	while (v >= 0x80)
	{
		out.push_back(static_cast<std::uint8_t>(v | 0x80));
		v >>= 7;
	}
	out.push_back(static_cast<std::uint8_t>(v));
}

template <class T>
void putRaw(std::vector<std::uint8_t>& out, const T& v)
{
	const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
	out.insert(out.end(), p, p + sizeof(T));
}

struct Reader
{
	const std::uint8_t* at;
	const std::uint8_t* end;
	bool bad = false;

	std::uint32_t var()
	{
		std::uint32_t v = 0;
		for (int shift = 0; shift < 35; shift += 7)
		{
			if (at >= end) { bad = true; return 0; }
			const std::uint8_t b = *at++;
			v |= static_cast<std::uint32_t>(b & 0x7f) << shift;
			if (!(b & 0x80))
				return v;
		}
		bad = true;
		return 0;
	}
	std::uint8_t u8()
	{
		if (at >= end) { bad = true; return 0; }
		return *at++;
	}
	std::uint16_t u16() { const std::uint16_t lo = u8(); return static_cast<std::uint16_t>(lo | (u8() << 8)); }
	template <class T>
	T raw()
	{
		T v{};
		if (end - at < static_cast<std::ptrdiff_t>(sizeof(T))) { bad = true; return v; }
		std::memcpy(&v, at, sizeof(T));
		at += sizeof(T);
		return v;
	}
};

// The vertex a quantised cell makes, as dtCreateNavMeshData computes it.
float cell(float origin, std::uint16_t q, float size) { return origin + static_cast<float>(q) * size; }


// Detour's createBVTree (DetourNavMeshBuilder.cpp, 1.6.0; static there), over each ground polygon's corners, with the same qsort.
struct BVItem
{
	unsigned short bmin[3];
	unsigned short bmax[3];
	int i;
};

template <int A>
int compareItem(const void* va, const void* vb)
{
	const auto* a = static_cast<const BVItem*>(va);
	const auto* b = static_cast<const BVItem*>(vb);
	return a->bmin[A] < b->bmin[A] ? -1 : a->bmin[A] > b->bmin[A] ? 1 : 0;
}

void subdivide(BVItem* items, int imin, int imax, int& curNode, dtBVNode* nodes)
{
	const int inum = imax - imin;
	const int icur = curNode;
	dtBVNode& node = nodes[curNode++];
	if (inum == 1)
	{
		std::copy(items[imin].bmin, items[imin].bmin + 3, node.bmin);
		std::copy(items[imin].bmax, items[imin].bmax + 3, node.bmax);
		node.i = items[imin].i;
		return;
	}
	std::copy(items[imin].bmin, items[imin].bmin + 3, node.bmin);
	std::copy(items[imin].bmax, items[imin].bmax + 3, node.bmax);
	for (int i = imin + 1; i < imax; ++i)
		for (int k = 0; k < 3; ++k)
		{
			node.bmin[k] = std::min(node.bmin[k], items[i].bmin[k]);
			node.bmax[k] = std::max(node.bmax[k], items[i].bmax[k]);
		}
	int axis = 0;
	unsigned short maxVal = static_cast<unsigned short>(node.bmax[0] - node.bmin[0]);
	if (static_cast<unsigned short>(node.bmax[1] - node.bmin[1]) > maxVal) { axis = 1; maxVal = static_cast<unsigned short>(node.bmax[1] - node.bmin[1]); }
	if (static_cast<unsigned short>(node.bmax[2] - node.bmin[2]) > maxVal) axis = 2;
	std::qsort(items + imin, static_cast<std::size_t>(inum), sizeof(BVItem), axis == 0 ? compareItem<0> : axis == 1 ? compareItem<1> : compareItem<2>);
	const int isplit = imin + inum / 2;
	subdivide(items, imin, isplit, curNode, nodes);
	subdivide(items, isplit, imax, curNode, nodes);
	node.i = -(curNode - icur);
}

void buildBvTree(std::vector<std::uint8_t>& blob, const Layout& l, const dtMeshHeader& h, float cs)
{
	const float quant = 1 / cs;
	const auto* verts = reinterpret_cast<const float*>(blob.data() + l.verts);
	const auto* polys = reinterpret_cast<const dtPoly*>(blob.data() + l.polys);
	std::vector<BVItem> items(static_cast<std::size_t>(h.offMeshBase));
	for (int i = 0; i < h.offMeshBase; ++i)
	{
		float lo[3], hi[3];
		for (int k = 0; k < 3; ++k) lo[k] = hi[k] = verts[polys[i].verts[0] * 3 + k];
		for (int j = 1; j < polys[i].vertCount; ++j)
			for (int k = 0; k < 3; ++k)
			{
				lo[k] = std::min(lo[k], verts[polys[i].verts[j] * 3 + k]);
				hi[k] = std::max(hi[k], verts[polys[i].verts[j] * 3 + k]);
			}
		items[static_cast<std::size_t>(i)].i = i;
		for (int k = 0; k < 3; ++k)
		{
			items[static_cast<std::size_t>(i)].bmin[k] = static_cast<unsigned short>(std::clamp(static_cast<int>((lo[k] - h.bmin[k]) * quant), 0, 0xffff));
			items[static_cast<std::size_t>(i)].bmax[k] = static_cast<unsigned short>(std::clamp(static_cast<int>((hi[k] - h.bmin[k]) * quant), 0, 0xffff));
		}
	}
	int cur = 0;
	if (!items.empty())
		subdivide(items.data(), 0, static_cast<int>(items.size()), cur, reinterpret_cast<dtBVNode*>(blob.data() + l.bv));
}

} // namespace

namespace
{

// The factor a tile of this extent can carry: `base` when 0xffff holds its largest axis, else the largest that does (a unit of margin for the +1 in
// Detour's upper bound).
float fittedBvQuant(const float* bmin, const float* bmax, float base)
{
	float extent = 0.0f;
	for (int k = 0; k < 3; ++k)
		extent = std::max(extent, bmax[k] - bmin[k]);
	return extent * base > 65533.0f ? 65533.0f / extent : base;
}

} // namespace

float baseBvQuant(const dtMeshHeader& h)
{
	if (h.userId == 0)
		return h.bvQuantFactor;
	float base;
	std::memcpy(&base, &h.userId, sizeof base);
	return base;
}

bool bvNeedsCap(const std::vector<std::uint8_t>& blob)
{
	if (blob.size() < sizeof(dtMeshHeader))
		return false;
	dtMeshHeader h;
	std::memcpy(&h, blob.data(), sizeof h);
	const float base = baseBvQuant(h);
	return base > 0.0f && fittedBvQuant(h.bmin, h.bmax, base) != h.bvQuantFactor;
}

bool capBvQuant(std::vector<std::uint8_t>& blob)
{
	if (!bvNeedsCap(blob))
		return false;
	dtMeshHeader h;
	std::memcpy(&h, blob.data(), sizeof h);
	const float base = baseBvQuant(h);
	const float fitted = fittedBvQuant(h.bmin, h.bmax, base);
	h.bvQuantFactor = fitted;
	if (fitted < base)
		std::memcpy(&h.userId, &base, sizeof base);
	else
		h.userId = 0;
	std::memcpy(blob.data(), &h, sizeof h);
	if (h.bvNodeCount > 0)
		buildBvTree(blob, layoutOf(h), h, 1.0f / fitted);
	return true;
}

TileTemplate tileTemplateOf(const std::vector<std::uint8_t>& blob, float cellHeight)
{
	dtMeshHeader h;
	std::memcpy(&h, blob.data(), sizeof h);
	return { h.walkableHeight, h.walkableRadius, h.walkableClimb, baseBvQuant(h), cellHeight };
}

bool encodeTile(const std::vector<std::uint8_t>& blob, const TileTemplate& tmpl, std::vector<std::uint8_t>& out, TileParts* parts)
{
	const std::size_t start = out.size();
	const auto raw = [&]()
	{
		out.resize(start);
		out.push_back(kRaw);
		out.insert(out.end(), blob.begin(), blob.end());
		return false;
	};
	if (blob.size() < sizeof(dtMeshHeader) || tmpl.bvQuantFactor <= 0 || tmpl.cellHeight <= 0)
		return raw();
	dtMeshHeader h;
	std::memcpy(&h, blob.data(), sizeof h);
	// A tile capBvQuant lowered goes compact too: decodeTile fits its factor again from the bounds.
	const float base = baseBvQuant(h);
	h.bvQuantFactor = base;
	h.userId = 0;
	const Layout l = layoutOf(h);
	const float cs = 1.0f / tmpl.bvQuantFactor;
	const int ground = h.offMeshBase;
	const int groundVerts = h.vertCount - 2 * h.offMeshConCount;
	if (l.end != blob.size() || h.magic != DT_NAVMESH_MAGIC || h.version != DT_NAVMESH_VERSION || h.layer != 0 || h.userId != 0
		|| h.detailVertCount != 0 || h.detailMeshCount != ground || ground < 0 || ground > h.polyCount || groundVerts < 0
		|| h.polyCount - ground != h.offMeshConCount || h.polyCount > 0xffff || h.vertCount > 0xffff
		|| h.walkableHeight != tmpl.walkableHeight || h.walkableRadius != tmpl.walkableRadius || h.walkableClimb != tmpl.walkableClimb
		|| base != tmpl.bvQuantFactor)
		return raw();

	out.push_back(kCompact);
	putVar(out, zig(h.x));
	putVar(out, zig(h.y));
	for (int k = 0; k < 3; ++k) putRaw(out, h.bmin[k]);
	for (int k = 0; k < 3; ++k) putRaw(out, h.bmax[k]);
	putVar(out, static_cast<std::uint32_t>(h.polyCount));
	putVar(out, static_cast<std::uint32_t>(h.vertCount));
	putVar(out, static_cast<std::uint32_t>(h.maxLinkCount));
	putVar(out, static_cast<std::uint32_t>(ground));
	putVar(out, static_cast<std::uint32_t>(h.bvNodeCount));
	putVar(out, static_cast<std::uint32_t>(h.offMeshConCount));

	const std::size_t headerEnd = out.size();
	const auto* verts = reinterpret_cast<const float*>(blob.data() + l.verts);
	for (int i = 0; i < groundVerts; ++i)
		for (int k = 0; k < 3; ++k)
		{
			const float size = k == 1 ? tmpl.cellHeight : cs;
			const double q = std::round((static_cast<double>(verts[i * 3 + k]) - h.bmin[k]) / size);
			if (q < 0 || q > 65535 || cell(h.bmin[k], static_cast<std::uint16_t>(q), size) != verts[i * 3 + k])
				return raw();
			const auto u = static_cast<std::uint16_t>(q);
			putRaw(out, u);
		}
	for (int i = groundVerts; i < h.vertCount; ++i)
		for (int k = 0; k < 3; ++k)
			putRaw(out, verts[i * 3 + k]);

	const std::size_t vertsEnd = out.size();
	std::uint64_t trisBytes = 0;
	const bool narrow = h.vertCount < 256 && h.polyCount < kNarrowPolys;
	const auto* polys = reinterpret_cast<const dtPoly*>(blob.data() + l.polys);
	const auto* details = reinterpret_cast<const dtPolyDetail*>(blob.data() + l.detailMeshes);
	const auto* tris = blob.data() + l.detailTris;
	std::uint32_t triBase = 0;
	for (int p = 0; p < h.polyCount; ++p)
	{
		const dtPoly& poly = polys[p];
		const int n = poly.vertCount;
		if (n > DT_VERTS_PER_POLYGON || poly.firstLink != 0)
			return raw();
		for (int j = n; j < DT_VERTS_PER_POLYGON; ++j)
			if (poly.verts[j] != 0 || poly.neis[j] != 0)
				return raw();
		bool fan = true;
		if (p < ground)
		{
			const dtPolyDetail& d = details[p];
			if (d.vertBase != 0 || d.vertCount != 0 || d.triBase != triBase || d.triCount != std::max(0, n - 2))
				return raw();
			for (int t = 0; t < d.triCount; ++t)
			{
				const std::uint8_t* tri = tris + (triBase + t) * 4;
				if (tri[0] != 0 || tri[1] != t + 1 || tri[2] != t + 2)
					fan = false;
				unsigned flags = 0;
				for (int e = 0; e < 3; ++e)
				{
					const int a = tri[e], b = tri[(e + 1) % 3];
					if (a >= n || b >= n)
						return raw();
					if ((a + 1) % n == b || (b + 1) % n == a)
						flags |= 1u << (e * 2);
				}
				if (tri[3] != flags)
					return raw();
			}
			triBase += d.triCount;
		}
		out.push_back(static_cast<std::uint8_t>(n | (fan ? 0 : kNoFan)));
		out.push_back(poly.areaAndtype);
		putVar(out, poly.flags);
		for (int j = 0; j < n; ++j)
		{
			if (poly.verts[j] >= h.vertCount)
				return raw();
			if (narrow) out.push_back(static_cast<std::uint8_t>(poly.verts[j]));
			else putRaw(out, poly.verts[j]);
		}
		for (int j = 0; j < n; ++j)
		{
			const unsigned short v = poly.neis[j];
			if (!narrow) { putRaw(out, v); continue; }
			if (v & 0x8000)
			{
				if ((v & 0x7fff) > 7) return raw();
				out.push_back(static_cast<std::uint8_t>(kBorderBase + (v & 0x7fff)));
			} else {
				if (v > h.polyCount) return raw();
				out.push_back(static_cast<std::uint8_t>(v));
			}
		}
		if (!fan)
			trisBytes += 3 * static_cast<std::uint64_t>(n - 2);
		if (!fan)
			for (int t = 0; t < n - 2; ++t)
				out.insert(out.end(), tris + (triBase - (n - 2) + t) * 4, tris + (triBase - (n - 2) + t) * 4 + 3);
	}
	if (triBase != static_cast<std::uint32_t>(h.detailTriCount) || (h.bvNodeCount != 2 * ground && h.bvNodeCount != 0))
		return raw();
	const std::size_t polysEnd = out.size();
	const auto* cons = blob.data() + l.off;
	out.insert(out.end(), cons, cons + sizeof(dtOffMeshConnection) * static_cast<std::size_t>(h.offMeshConCount));

	const std::size_t consEnd = out.size();
	// The decoder rebuilds the BV tree: it must make the bytes this blob has (it is Detour's own builder, not ours, so the check is the proof).
	std::vector<std::uint8_t> back;
	if (!decodeTile(out.data() + start, out.size() - start, tmpl, back) || back != blob)
		return raw();
	if (parts != nullptr)
	{
		parts->header += headerEnd - start;
		parts->verts += vertsEnd - headerEnd;
		parts->polys += polysEnd - vertsEnd - trisBytes;
		parts->detailTris += trisBytes;
		parts->offMesh += consEnd - polysEnd;
	}
	return true;
}

bool decodeTile(const std::uint8_t* data, std::size_t size, const TileTemplate& tmpl, std::vector<std::uint8_t>& blob)
{
	if (size < 1)
		return false;
	if (data[0] == kRaw)
	{
		blob.assign(data + 1, data + size);
		capBvQuant(blob); // a cache written before the cap
		return true;
	}
	if (data[0] != kCompact)
		return false;
	Reader in{ data + 1, data + size };
	dtMeshHeader h{};
	h.magic = DT_NAVMESH_MAGIC;
	h.version = DT_NAVMESH_VERSION;
	h.walkableHeight = tmpl.walkableHeight;
	h.walkableRadius = tmpl.walkableRadius;
	h.walkableClimb = tmpl.walkableClimb;
	h.x = unzig(in.var());
	h.y = unzig(in.var());
	for (int k = 0; k < 3; ++k) h.bmin[k] = in.raw<float>();
	for (int k = 0; k < 3; ++k) h.bmax[k] = in.raw<float>();
	h.bvQuantFactor = fittedBvQuant(h.bmin, h.bmax, tmpl.bvQuantFactor);
	if (h.bvQuantFactor < tmpl.bvQuantFactor)
		std::memcpy(&h.userId, &tmpl.bvQuantFactor, sizeof h.userId);
	h.polyCount = static_cast<int>(in.var());
	h.vertCount = static_cast<int>(in.var());
	h.maxLinkCount = static_cast<int>(in.var());
	const int ground = static_cast<int>(in.var());
	h.bvNodeCount = static_cast<int>(in.var());
	h.offMeshConCount = static_cast<int>(in.var());
	if (in.bad || h.polyCount > 0xffff || h.vertCount > 0xffff || h.maxLinkCount > (1 << 24) || ground > h.polyCount || h.offMeshConCount > h.polyCount
		|| h.vertCount < 2 * h.offMeshConCount || tmpl.bvQuantFactor <= 0)
		return false;
	h.offMeshBase = ground;
	h.detailMeshCount = ground;
	const int groundVerts = h.vertCount - 2 * h.offMeshConCount;
	const float cs = 1.0f / tmpl.bvQuantFactor;

	std::vector<std::uint8_t> verts(static_cast<std::size_t>(h.vertCount) * 12);
	for (int i = 0; i < h.vertCount; ++i)
		for (int k = 0; k < 3; ++k)
		{
			const float v = i < groundVerts ? cell(h.bmin[k], in.u16(), k == 1 ? tmpl.cellHeight : cs) : in.raw<float>();
			std::memcpy(&verts[static_cast<std::size_t>(i * 3 + k) * 4], &v, 4);
		}
	std::vector<dtPoly> polys(static_cast<std::size_t>(h.polyCount));
	std::vector<dtPolyDetail> details(static_cast<std::size_t>(ground));
	std::vector<std::uint8_t> tris;
	const bool narrow = h.vertCount < 256 && h.polyCount < kNarrowPolys;
	for (int p = 0; p < h.polyCount && !in.bad; ++p)
	{
		dtPoly& poly = polys[static_cast<std::size_t>(p)];
		std::memset(&poly, 0, sizeof poly);
		const std::uint8_t head = in.u8();
		const int n = head & 7;
		if (n > DT_VERTS_PER_POLYGON)
			return false;
		poly.vertCount = static_cast<std::uint8_t>(n);
		poly.areaAndtype = in.u8();
		poly.flags = static_cast<unsigned short>(in.var());
		for (int j = 0; j < n; ++j)
			poly.verts[j] = narrow ? in.u8() : in.u16();
		for (int j = 0; j < n; ++j)
		{
			if (!narrow) { poly.neis[j] = in.u16(); continue; }
			const unsigned v = in.u8();
			poly.neis[j] = static_cast<unsigned short>(v >= kBorderBase ? 0x8000 | (v - kBorderBase) : v);
		}
		if (p >= ground)
			continue;
		dtPolyDetail& d = details[static_cast<std::size_t>(p)];
		d = {};
		d.triBase = static_cast<unsigned int>(tris.size() / 4);
		d.triCount = static_cast<unsigned char>(std::max(0, n - 2));
		for (int t = 0; t < d.triCount; ++t)
		{
			std::uint8_t tri[3] = { 0, static_cast<std::uint8_t>(t + 1), static_cast<std::uint8_t>(t + 2) };
			if (head & kNoFan)
				for (std::uint8_t& v : tri)
					v = in.u8();
			unsigned flags = 0;
			for (int e = 0; e < 3; ++e)
			{
				const int a = tri[e], b = tri[(e + 1) % 3];
				if (a >= n || b >= n)
					return false;
				if ((a + 1) % n == b || (b + 1) % n == a)
					flags |= 1u << (e * 2);
			}
			tris.insert(tris.end(), { tri[0], tri[1], tri[2], static_cast<std::uint8_t>(flags) });
		}
	}
	h.detailTriCount = static_cast<int>(tris.size() / 4);
	const std::size_t conBytes = sizeof(dtOffMeshConnection) * static_cast<std::size_t>(h.offMeshConCount);
	if (in.bad || static_cast<std::size_t>(in.end - in.at) != conBytes)
		return false;

	const Layout l = layoutOf(h);
	blob.assign(l.end, 0);
	std::memcpy(blob.data(), &h, sizeof h);
	std::memcpy(blob.data() + l.verts, verts.data(), verts.size());
	std::memcpy(blob.data() + l.polys, polys.data(), polys.size() * sizeof(dtPoly));
	std::memcpy(blob.data() + l.detailMeshes, details.data(), details.size() * sizeof(dtPolyDetail));
	std::memcpy(blob.data() + l.detailTris, tris.data(), tris.size());
	std::memcpy(blob.data() + l.off, in.at, conBytes);
	if (h.bvNodeCount > 0)
	{
		if (h.bvNodeCount != 2 * ground)
			return false;
		buildBvTree(blob, l, h, 1.0f / h.bvQuantFactor);
	}
	return true;
}

} // namespace knav
