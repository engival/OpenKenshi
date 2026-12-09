// knav_wall_building_survey: town wall pieces against the buildings with an interior mask beside them (kenshi-ffmi.89). Facts only; changes nothing.
//   knav_wall_building_survey OUT_DIR TREE [--data DIR] [--cutoff U] [--reach U] [--zone X Z]
// Stage 1, geometry, every zone (no bake): every placed wall piece (a BUILDING one of whose parts' meshes lies under buildings/walls/: walls,
// connectors, wedges, gates, ramps) against every placed building with an interior mask (CollisionLibrary::addInteriorMask) within --reach
// (default 150 u): how deep the piece's collision reaches into the mask's hull (kworld::interiorMaskHull, the volume knav::ground's carver drops
// the ground in), and the clear horizontal gap between the piece's collision and the building's collision, both at walking height (triangles
// whose height range meets the band terrain - 10 .. terrain + 25 at their corners; roofs and upper floors over the gap do not close it).
// Stage 2, navmesh, the pairs whose gap is under --cutoff (default 60 u), on the bake in TREE (a cache tree's zone_X_Z_*.knav files): the
// segment between the two closest points (the gap's narrowest line) against the baked polygons at ground height (15 u under to 30 u over the
// terrain, or the water plane where it is higher):
// "passage" when polygons cover part of it and the polygons joined to them (within 80 u of the gap) reach 12 u past the segment's line on
// both sides, else "sealed". The passage width is the longest covered stretch of the segment; side_reach is how far (to 80 u) the joined
// ground mesh goes past the line on each side; a side under 40 u is noted as a possible alcove, a width under 8 u as narrow.
// route_check is knav::planRoute across the same gap (crossCheck below), a check of the polygon test.
// Writes OUT_DIR/pairs.tsv (a row per pair with a gap up to --reach or a hull intersection) and OUT_DIR/records.tsv (the wall records found,
// the WALLS records the mesh rule leaves out, the wall pieces with no collision); counts on stdout. Site names, totals: tools/wall_survey_report.py.
#include "kdata/gamedata.hpp"
#include "knav/navmesh.hpp"
#include "knav/route.hpp"
#include "kworld/collision.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/zones.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "tool_args.hpp"

namespace {

using V3 = std::array<double, 3>;
using Tri = std::array<V3, 3>;
using kworld::WorldShape;

constexpr double kBandBelow = 10, kBandAbove = 25; // walking height around the terrain (u)
// stage 2: a polygon is ground level from kGroundBelow under to kGroundAbove over the terrain or the water plane (the swim mesh lies on it);
// over the gaps the ground mesh stands up to 25 u over the heightmap, a wall top 45 u and more (the census of this tool's first run)
constexpr double kGroundBelow = 15, kGroundAbove = 30, kWater = 100;
constexpr double kSidePast = 12; // stage 2: the joined polygons must reach this far past the gap's line on both sides
constexpr double kSideCap = 80; // stage 2: how far past the line the side reach is followed (a polygon search within this of the gap)
constexpr double kDeadEnd = 40; // stage 2: a passage whose shorter side ends within this is noted as a possible dead end (an alcove)
constexpr double kBody = 8; // stage 2: a passage narrower than a 4 u body (the navcheck routes' default radius) is noted as narrow

struct Box2
{
	double x0 = 1e300, z0 = 1e300, x1 = -1e300, z1 = -1e300;
	void add(double x, double z) { x0 = std::min(x0, x); x1 = std::max(x1, x); z0 = std::min(z0, z); z1 = std::max(z1, z); }
	double dist(const Box2& o) const { return std::hypot(std::max({ 0.0, o.x0 - x1, x0 - o.x1 }), std::max({ 0.0, o.z0 - z1, z0 - o.z1 })); }
};

struct FlatTri
{
	std::array<std::array<double, 2>, 3> p;
	Box2 box;
};

struct Obj
{
	const kworld::PlacedInstance* placed = nullptr;
	std::string name, category;
	std::vector<Tri> tris; // every non-door collision triangle
	std::vector<FlatTri> low; // those at walking height, in xz
	Box2 box; // of `tris`, and the hull's points for a building
	std::vector<std::array<double, 4>> hull; // unit normal, d; inside: n . p <= d
	bool carver = false; // the bake's ground carver runs on it (walkable path mode, `interior terrain` 0, not a wall gate)
	bool gateway = false;
};

std::string num(double v, int prec = 1)
{
	char b[64];
	std::snprintf(b, sizeof b, "%.*f", prec, v);
	return b;
}

std::string lower(std::string s)
{
	for (char& c : s)
		c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

void collect(const std::vector<WorldShape>& shapes, const kworld::Heightmap& terrain, Obj& o)
{
	for (const WorldShape& s : shapes)
	{
		if (s.use == kworld::NavUse::Door)
			continue;
		for (std::size_t k = 0; k + 2 < s.indices.size(); k += 3)
		{
			Tri t;
			for (int c = 0; c < 3; ++c)
				for (int a = 0; a < 3; ++a)
					t[c][a] = s.vertices[s.indices[k + c] * 3 + a];
			double ylo = 1e300, yhi = -1e300, glo = 1e300, ghi = -1e300;
			FlatTri f;
			for (const V3& p : t)
			{
				ylo = std::min(ylo, p[1]);
				yhi = std::max(yhi, p[1]);
				const double g = terrain.terrainHeight(p[0], p[2]);
				glo = std::min(glo, g);
				ghi = std::max(ghi, g);
				o.box.add(p[0], p[2]);
			}
			const double g = terrain.terrainHeight((t[0][0] + t[1][0] + t[2][0]) / 3, (t[0][2] + t[1][2] + t[2][2]) / 3);
			glo = std::min(glo, g);
			ghi = std::max(ghi, g);
			if (yhi >= glo - kBandBelow && ylo <= ghi + kBandAbove)
			{
				for (int c = 0; c < 3; ++c)
				{
					f.p[c] = { t[c][0], t[c][2] };
					f.box.add(t[c][0], t[c][2]);
				}
				o.low.push_back(f);
			}
			o.tris.push_back(t);
		}
	}
}

// ---- 2D distances ----
using P2 = std::array<double, 2>;

double cross(const P2& o, const P2& a, const P2& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); }

// closest points of two segments; returns the distance
double segSeg(const P2& a, const P2& b, const P2& c, const P2& d, P2& pa, P2& pc)
{
	const double d1 = cross(a, b, c), d2 = cross(a, b, d), d3 = cross(c, d, a), d4 = cross(c, d, b);
	if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0)))
	{
		const double t = d3 / (d3 - d4);
		pa = pc = { a[0] + t * (b[0] - a[0]), a[1] + t * (b[1] - a[1]) };
		return 0;
	}
	double best = 1e300;
	const auto pointSeg = [&](const P2& p, const P2& s0, const P2& s1, bool pIsFirst) {
		const double ex = s1[0] - s0[0], ez = s1[1] - s0[1], l2 = ex * ex + ez * ez;
		const double t = l2 > 0 ? std::clamp(((p[0] - s0[0]) * ex + (p[1] - s0[1]) * ez) / l2, 0.0, 1.0) : 0.0;
		const P2 q{ s0[0] + t * ex, s0[1] + t * ez };
		const double dd = std::hypot(q[0] - p[0], q[1] - p[1]);
		if (dd < best)
		{
			best = dd;
			pa = pIsFirst ? p : q;
			pc = pIsFirst ? q : p;
		}
	};
	pointSeg(a, c, d, true);
	pointSeg(b, c, d, true);
	pointSeg(c, a, b, false);
	pointSeg(d, a, b, false);
	return best;
}

bool inTri(const P2& p, const FlatTri& t)
{
	const double a = cross(t.p[0], t.p[1], p), b = cross(t.p[1], t.p[2], p), c = cross(t.p[2], t.p[0], p);
	const double area = std::fabs(cross(t.p[0], t.p[1], t.p[2]));
	if (area < 1e-9)
		return false;
	return (a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0);
}

double triTri(const FlatTri& s, const FlatTri& t, P2& ps, P2& pt)
{
	double best = 1e300;
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j)
		{
			P2 a{}, b{};
			const double d = segSeg(s.p[i], s.p[(i + 1) % 3], t.p[j], t.p[(j + 1) % 3], a, b);
			if (d < best)
			{
				best = d;
				ps = a;
				pt = b;
			}
		}
	if (best > 0)
	{
		if (inTri(s.p[0], t)) { ps = pt = s.p[0]; return 0; }
		if (inTri(t.p[0], s)) { ps = pt = t.p[0]; return 0; }
	}
	return best;
}

// ---- hull depth ----
double insideDepth(const std::vector<std::array<double, 4>>& hull, const V3& p)
{
	double m = 1e300;
	for (const auto& h : hull)
		m = std::min(m, h[3] - (h[0] * p[0] + h[1] * p[1] + h[2] * p[2]));
	return m;
}

// The deepest point of the triangle inside the hull (sampled on the clipped polygon), -1 when no part of it is inside.
double triDepth(const std::vector<std::array<double, 4>>& hull, const Tri& t)
{
	std::vector<V3> poly(t.begin(), t.end());
	for (const auto& h : hull)
	{
		std::vector<V3> next;
		for (std::size_t i = 0; i < poly.size(); ++i)
		{
			const V3& a = poly[i];
			const V3& b = poly[(i + 1) % poly.size()];
			const double da = h[3] - (h[0] * a[0] + h[1] * a[1] + h[2] * a[2]), db = h[3] - (h[0] * b[0] + h[1] * b[1] + h[2] * b[2]);
			if (da >= 0)
				next.push_back(a);
			if ((da >= 0) != (db >= 0))
			{
				const double s = da / (da - db);
				next.push_back({ a[0] + s * (b[0] - a[0]), a[1] + s * (b[1] - a[1]), a[2] + s * (b[2] - a[2]) });
			}
		}
		poly.swap(next);
		if (poly.size() < 3)
			return -1;
	}
	double best = 0;
	constexpr int n = 6;
	for (std::size_t k = 1; k + 1 < poly.size(); ++k)
		for (int i = 0; i <= n; ++i)
			for (int j = 0; i + j <= n; ++j)
			{
				const double u = double(i) / n, v = double(j) / n, w = 1 - u - v;
				V3 p;
				for (int a = 0; a < 3; ++a)
					p[a] = w * poly[0][a] + u * poly[k][a] + v * poly[k + 1][a];
				best = std::max(best, insideDepth(hull, p));
			}
	return best;
}

struct Pair
{
	const Obj* wall = nullptr;
	const Obj* bldg = nullptr;
	double depth = -1; // into the hull; -1 none
	double gap = 1e300; // horizontal, at walking height; 1e300: neither has triangles at walking height within reach
	P2 pw{}, pb{}; // the closest points
	std::string route = "-", note;
	double width = -1, covered = -1;
	std::string check = "-"; // the route planner across the gap (a cross-check of `route`)
	double sidePlus = -1, sideMinus = -1; // how far past the gap's line the joined ground mesh reaches on each side (capped at kSideCap)
};

// ---- stage 2: the baked mesh ----
struct MPoly
{
	std::vector<V3> v;
	Box2 box;
	std::vector<int> next; // joined polygons in this load (-2: a link out of it)
};

struct Mesh
{
	std::vector<MPoly> polys;
	std::map<std::pair<int, int>, std::vector<int>> grid; // 64 u cells
	static constexpr double kCell = 64;

	void load(const knav::NavMesh& nav)
	{
		const dtNavMesh& m = nav.detour();
		std::unordered_map<dtPolyRef, int> index;
		for (int ti = 0; ti < m.getMaxTiles(); ++ti)
		{
			const dtMeshTile* tile = m.getTile(ti);
			if (tile == nullptr || tile->header == nullptr)
				continue;
			const dtPolyRef base = m.getPolyRefBase(tile);
			for (int pi = 0; pi < tile->header->polyCount; ++pi)
			{
				const dtPoly& p = tile->polys[pi];
				if (p.getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
					continue;
				MPoly mp;
				for (int k = 0; k < p.vertCount; ++k)
				{
					const float* v = &tile->verts[p.verts[k] * 3];
					mp.v.push_back({ v[0], v[1], v[2] });
					mp.box.add(v[0], v[2]);
				}
				index[base | static_cast<dtPolyRef>(pi)] = static_cast<int>(polys.size());
				polys.push_back(std::move(mp));
			}
		}
		for (int ti = 0; ti < m.getMaxTiles(); ++ti)
		{
			const dtMeshTile* tile = m.getTile(ti);
			if (tile == nullptr || tile->header == nullptr)
				continue;
			const dtPolyRef base = m.getPolyRefBase(tile);
			for (int pi = 0; pi < tile->header->polyCount; ++pi)
			{
				const auto self = index.find(base | static_cast<dtPolyRef>(pi));
				if (self == index.end())
					continue;
				for (unsigned l = tile->polys[pi].firstLink; l != DT_NULL_LINK; l = tile->links[l].next)
				{
					const auto to = index.find(tile->links[l].ref);
					polys[self->second].next.push_back(to == index.end() ? -2 : to->second);
				}
			}
		}
		for (std::size_t i = 0; i < polys.size(); ++i)
		{
			const Box2& b = polys[i].box;
			for (int gz = static_cast<int>(std::floor(b.z0 / kCell)); gz <= static_cast<int>(std::floor(b.z1 / kCell)); ++gz)
				for (int gx = static_cast<int>(std::floor(b.x0 / kCell)); gx <= static_cast<int>(std::floor(b.x1 / kCell)); ++gx)
					grid[{ gx, gz }].push_back(static_cast<int>(i));
		}
	}

	std::vector<int> near(const Box2& b) const
	{
		std::set<int> out;
		for (int gz = static_cast<int>(std::floor(b.z0 / kCell)); gz <= static_cast<int>(std::floor(b.z1 / kCell)); ++gz)
			for (int gx = static_cast<int>(std::floor(b.x0 / kCell)); gx <= static_cast<int>(std::floor(b.x1 / kCell)); ++gx)
				if (const auto it = grid.find({ gx, gz }); it != grid.end())
					for (const int i : it->second)
						if (polys[static_cast<std::size_t>(i)].box.dist(b) <= 0)
							out.insert(i);
		return { out.begin(), out.end() };
	}
};

// the height of a convex polygon at (x, z), over its fan; false when outside
bool polyHeight(const MPoly& p, double x, double z, double& y)
{
	for (std::size_t k = 1; k + 1 < p.v.size(); ++k)
	{
		const V3& a = p.v[0];
		const V3& b = p.v[k];
		const V3& c = p.v[k + 1];
		const double det = (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
		if (std::fabs(det) < 1e-12)
			continue;
		const double u = ((x - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (z - a[2])) / det;
		const double v = ((b[0] - a[0]) * (z - a[2]) - (x - a[0]) * (b[2] - a[2])) / det;
		if (u >= -1e-6 && v >= -1e-6 && u + v <= 1 + 1e-6)
		{
			y = a[1] + u * (b[1] - a[1]) + v * (c[1] - a[1]);
			return true;
		}
	}
	return false;
}

// the parameter range of segment a..b inside a convex polygon (xz); false when it misses
bool clipSegment(const MPoly& p, const P2& a, const P2& b, double& t0, double& t1)
{
	t0 = 0;
	t1 = 1;
	double area = 0;
	for (std::size_t i = 0; i < p.v.size(); ++i)
	{
		const V3& u = p.v[i];
		const V3& w = p.v[(i + 1) % p.v.size()];
		area += u[0] * w[2] - w[0] * u[2];
	}
	if (std::fabs(area) < 1e-9)
		return false;
	const double s = area > 0 ? 1 : -1;
	for (std::size_t i = 0; i < p.v.size(); ++i)
	{
		const V3& u = p.v[i];
		const V3& w = p.v[(i + 1) % p.v.size()];
		// inside: s * cross(edge, point - u) >= 0
		const auto f = [&](const P2& q) { return s * ((w[0] - u[0]) * (q[1] - u[2]) - (w[2] - u[2]) * (q[0] - u[0])); };
		const double fa = f(a), fb = f(b);
		if (fa < 0 && fb < 0)
			return false;
		if (fa < 0)
			t0 = std::max(t0, fa / (fa - fb));
		else if (fb < 0)
			t1 = std::min(t1, fa / (fa - fb));
		if (t0 > t1)
			return false;
	}
	return true;
}

void classify(Pair& pr, const Mesh& mesh, const kworld::Heightmap& terrain)
{
	const P2 a = pr.pw, b = pr.pb;
	const double len = std::hypot(b[0] - a[0], b[1] - a[1]);
	if (len < 0.25)
	{
		pr.route = "sealed";
		pr.width = 0;
		pr.covered = 0;
		pr.note = "collisions touch";
		return;
	}
	const P2 mid{ (a[0] + b[0]) / 2, (a[1] + b[1]) / 2 };
	const P2 n{ -(b[1] - a[1]) / len, (b[0] - a[0]) / len };
	Box2 sb;
	sb.add(a[0], a[1]);
	sb.add(b[0], b[1]);
	std::vector<std::pair<double, double>> spans;
	std::vector<std::pair<std::pair<double, double>, int>> crossing;
	int high = 0;
	for (const int i : mesh.near(sb))
	{
		double t0, t1, y;
		if (!clipSegment(mesh.polys[static_cast<std::size_t>(i)], a, b, t0, t1))
			continue;
		const double tm = (t0 + t1) / 2, x = a[0] + tm * (b[0] - a[0]), z = a[1] + tm * (b[1] - a[1]);
		if (!polyHeight(mesh.polys[static_cast<std::size_t>(i)], x, z, y))
			continue;
		if (const double g = std::max(terrain.terrainHeight(x, z), kWater); y < g - kGroundBelow || y > g + kGroundAbove)
		{
			++high;
			continue;
		}
		spans.push_back({ t0, t1 });
		crossing.push_back({ { t0, t1 }, i });
	}
	std::sort(spans.begin(), spans.end());
	double best0 = 0, best1 = -1, total = 0;
	for (std::size_t k = 0; k < spans.size();)
	{
		double lo = spans[k].first, hi = spans[k].second;
		std::size_t j = k + 1;
		for (; j < spans.size() && spans[j].first <= hi + 0.25 / len; ++j)
			hi = std::max(hi, spans[j].second);
		total += hi - lo;
		if (hi - lo > best1 - best0)
		{
			best0 = lo;
			best1 = hi;
		}
		k = j;
	}
	pr.covered = total * len;
	pr.width = best1 > best0 ? (best1 - best0) * len : 0;
	if (high > 0)
		pr.note = std::to_string(high) + " polygon(s) over the gap off the ground band";
	if (pr.width <= 0)
	{
		pr.route = "sealed";
		return;
	}
	// joined polygons, near the gap, out past its line on both sides
	const double reach = len / 2 + kSideCap;
	Box2 disc;
	disc.add(mid[0] - reach, mid[1] - reach);
	disc.add(mid[0] + reach, mid[1] + reach);
	std::vector<int> stack;
	std::set<int> seen;
	for (const auto& [span, i] : crossing)
		if (span.second >= best0 - 1e-9 && span.first <= best1 + 1e-9)
			if (seen.insert(i).second)
				stack.push_back(i);
	double plus = 0, minus = 0;
	bool out = false;
	while (!stack.empty() && !(plus >= kSideCap && minus >= kSideCap))
	{
		const MPoly& p = mesh.polys[static_cast<std::size_t>(stack.back())];
		stack.pop_back();
		for (const V3& v : p.v)
		{
			const double s = (v[0] - mid[0]) * n[0] + (v[2] - mid[1]) * n[1];
			plus = std::max(plus, std::min(s, kSideCap));
			minus = std::max(minus, std::min(-s, kSideCap));
		}
		for (const int j : p.next)
		{
			if (j < 0)
				out = true;
			else if (mesh.polys[static_cast<std::size_t>(j)].box.dist(disc) <= 0 && seen.insert(j).second)
				stack.push_back(j);
		}
	}
	pr.sidePlus = plus;
	pr.sideMinus = minus;
	const auto note = [&](const std::string& t) { pr.note += (pr.note.empty() ? "" : "; ") + t; };
	pr.route = plus >= kSidePast && minus >= kSidePast ? "passage" : "sealed";
	if (pr.route == "sealed")
		note(std::string("mesh in the gap reaches ") + (plus >= kSidePast || minus >= kSidePast ? "one side only" : "neither side") + (out ? " (links out of the load)" : ""));
	else
	{
		if (std::min(plus, minus) < kDeadEnd)
			note("one side ends within " + num(std::min(plus, minus), 0) + " u (an alcove?)");
		if (pr.width < kBody)
			note("narrow: under 8 u");
	}
}

// The cross-check: knav::planRoute (body radius 0) from 20 u past the gap's line on one side to 20 u past it on the other, at the terrain's
// height. "through L": the route (L u long) crosses the gap's segment and runs from 12 u past its line on one side to 12 u past it on the
// other; "stub L": it crosses but stops short of that on a side; "around L": it goes another way; "none": no route; "off": an end off the mesh. A goal inside an obstacle ends the route short (noted); the crossing is what counts.
void crossCheck(Pair& pr, const knav::NavMesh& nav, const knav::NavQuery& query, knav::RouteSets& sets, const kworld::Heightmap& terrain)
{
	const P2 a = pr.pw, b = pr.pb;
	const double len = std::hypot(b[0] - a[0], b[1] - a[1]);
	if (len < 0.25)
		return;
	const P2 mid{ (a[0] + b[0]) / 2, (a[1] + b[1]) / 2 };
	const P2 n{ -(b[1] - a[1]) / len, (b[0] - a[0]) / len };
	const double fx = mid[0] + 20 * n[0], fz = mid[1] + 20 * n[1], tx = mid[0] - 20 * n[0], tz = mid[1] - 20 * n[1];
	knav::RouteRequest req;
	req.from = { fx, terrain.terrainHeight(fx, fz), fz };
	req.to = { tx, terrain.terrainHeight(tx, tz), tz };
	const knav::RoutePlan plan = knav::planRoute(nav, query, sets, req);
	if (!plan.found || plan.points.empty())
	{
		pr.check = plan.failure == knav::RoutePlan::Failure::OffMesh ? "off" : "none";
		return;
	}
	const knav::Point& end = plan.points.back();
	const double miss = std::hypot(end[0] - tx, end[2] - tz);
	double length = 0;
	bool through = false;
	for (std::size_t i = 1; i < plan.points.size(); ++i)
	{
		const P2 p{ plan.points[i - 1][0], plan.points[i - 1][2] }, q{ plan.points[i][0], plan.points[i][2] };
		length += std::hypot(q[0] - p[0], q[1] - p[1]);
		P2 u{}, v{};
		through = through || segSeg(p, q, a, b, u, v) < 0.5;
	}
	if (miss > 6)
		pr.note += (pr.note.empty() ? "" : "; ") + std::string("check route ends ") + num(miss, 0) + " u short of its goal";
	const auto past = [&](const knav::Point& p) { return (p[0] - mid[0]) * n[0] + (p[2] - mid[1]) * n[1]; };
	if (through && (past(plan.points.front()) < kSidePast || past(end) > -kSidePast))
		pr.check = "stub " + num(length, 0); // it crosses the gap's line but does not get 12 u past it on both sides
	else
		pr.check = std::string(through ? "through " : "around ") + num(length, 0);
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_wall_building_survey OUT_DIR TREE [--data DIR] [--cutoff U] [--reach U] [--zone X Z]", { "--data", "--cutoff", "--reach", "--zone" });
	std::string out, tree, dataDir = KENSHI_DATA;
	double cutoff = 60, reachMax = 150;
	int onlyX = -1, onlyZ = -1;
	for (int a = 1; a < argc; ++a)
	{
		const std::string arg = argv[a];
		if (arg == "--data" && a + 1 < argc) dataDir = argv[++a];
		else if (arg == "--cutoff" && a + 1 < argc) cutoff = std::atof(argv[++a]);
		else if (arg == "--reach" && a + 1 < argc) reachMax = std::atof(argv[++a]);
		else if (arg == "--zone" && a + 2 < argc) { onlyX = std::atoi(argv[a + 1]); onlyZ = std::atoi(argv[a + 2]); a += 2; }
		else if (out.empty()) out = arg;
		else if (tree.empty()) tree = arg;
	}
	if (out.empty() || tree.empty())
	{
		std::fprintf(stderr, "usage: knav_wall_building_survey OUT_DIR TREE [--data DIR] [--cutoff U] [--reach U] [--zone X Z]\n");
		return 2;
	}
	try
	{
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kdata::GameData gd = kworld::loadMergedGameData(dataDir);
		const auto zones = kworld::Zones::load(dataDir);
		const auto placed = zones.placeMerged(terrain, gd);
		kworld::CollisionLibrary lib(dataDir, gd);

		// ---- the wall records: a part mesh under buildings/walls/ ----
		std::map<std::string, bool> isWall;
		std::map<std::string, std::size_t> wallCount, maskedWalls;
		const auto wallRecord = [&](const kdata::Record& r) {
			const auto it = isWall.find(r.stringID);
			if (it != isWall.end())
				return it->second;
			bool w = lower(r.fileOr("mesh")).find("buildings/walls/") != std::string::npos;
			if (const auto* parts = r.findRefs("parts"))
				for (const auto& e : parts->entries)
					if (const kdata::Record* pr = gd.find(e.targetID))
						w = w || lower(pr->fileOr("phs or mesh")).find("buildings/walls/") != std::string::npos;
			return isWall[r.stringID] = w;
		};

		std::vector<std::unique_ptr<Obj>> walls, bldgs;
		std::size_t maskNoShapes = 0;
		std::vector<std::string> noCollision; // wall pieces with no collision: not surveyed
		for (const auto& p : placed)
		{
			const kdata::Record* r = gd.find(p.buildingID);
			if (r == nullptr)
				continue;
			const bool wall = wallRecord(*r);
			std::vector<WorldShape> mask;
			const bool masked = lib.addInteriorMask(p, mask) && !mask.empty();
			if (!wall && !masked)
				continue;
			auto o = std::make_unique<Obj>();
			o->placed = &p;
			o->name = r->name;
			o->category = r->stringOr("building category");
			std::vector<WorldShape> shapes;
			kworld::CollisionCoverage cov;
			const auto nav = lib.addBuilding(p, shapes, cov);
			collect(shapes, terrain, *o);
			if (nav)
				o->gateway = nav->wallGate;
			if (wall)
			{
				++wallCount[p.buildingID];
				if (masked)
					++maskedWalls[p.buildingID];
				if (!o->tris.empty())
					walls.push_back(std::move(o));
				else
					noCollision.push_back(p.instanceID + " " + r->name);
				continue;
			}
			for (const auto& h : kworld::interiorMaskHull(mask))
			{
				const double l = std::sqrt(double(h[0]) * h[0] + double(h[1]) * h[1] + double(h[2]) * h[2]);
				if (l > 0)
					o->hull.push_back({ h[0] / l, h[1] / l, h[2] / l, h[3] / l });
			}
			for (const WorldShape& s : mask)
			{
				o->box.add(s.min[0], s.min[2]);
				o->box.add(s.max[0], s.max[2]);
			}
			o->carver = nav && nav->pathMode == kworld::PathMode::Walkable && !nav->interiorTerrain && !nav->wallGate && !shapes.empty();
			maskNoShapes += shapes.empty();
			bldgs.push_back(std::move(o));
		}
		std::fprintf(stderr, "placements %zu, wall pieces %zu, buildings with a mask %zu (%zu without collision)\n", placed.size(), walls.size(), bldgs.size(), maskNoShapes);

		std::map<std::pair<int, int>, std::vector<const Obj*>> bgrid; // 512 u cells
		constexpr double kG = 512;
		for (const auto& b : bldgs)
			for (int gz = static_cast<int>(std::floor(b->box.z0 / kG)); gz <= static_cast<int>(std::floor(b->box.z1 / kG)); ++gz)
				for (int gx = static_cast<int>(std::floor(b->box.x0 / kG)); gx <= static_cast<int>(std::floor(b->box.x1 / kG)); ++gx)
					bgrid[{ gx, gz }].push_back(b.get());

		// ---- stage 1 ----
		std::vector<Pair> pairs;
		for (const auto& w : walls)
		{
			if (onlyX >= 0 && (w->placed->positionCell.x != onlyX || w->placed->positionCell.z != onlyZ))
				continue;
			std::set<const Obj*> cand;
			for (int gz = static_cast<int>(std::floor((w->box.z0 - reachMax) / kG)); gz <= static_cast<int>(std::floor((w->box.z1 + reachMax) / kG)); ++gz)
				for (int gx = static_cast<int>(std::floor((w->box.x0 - reachMax) / kG)); gx <= static_cast<int>(std::floor((w->box.x1 + reachMax) / kG)); ++gx)
					if (const auto it = bgrid.find({ gx, gz }); it != bgrid.end())
						for (const Obj* b : it->second)
							if (b->box.dist(w->box) <= reachMax)
								cand.insert(b);
			for (const Obj* b : cand)
			{
				Pair pr;
				pr.wall = w.get();
				pr.bldg = b;
				if (!b->hull.empty())
					for (const Tri& t : w->tris)
						pr.depth = std::max(pr.depth, triDepth(b->hull, t));
				std::vector<const FlatTri*> bt;
				Box2 wl;
				for (const FlatTri& t : w->low)
				{
					wl.add(t.box.x0, t.box.z0);
					wl.add(t.box.x1, t.box.z1);
				}
				for (const FlatTri& t : b->low)
					if (t.box.dist(wl) <= reachMax)
						bt.push_back(&t);
				double best = reachMax;
				for (const FlatTri& s : w->low)
				{
					if (best <= 0)
						break;
					for (const FlatTri* t : bt)
					{
						if (t->box.dist(s.box) >= best)
							continue;
						P2 a{}, c{};
						const double d = triTri(s, *t, a, c);
						if (d < best)
						{
							best = d;
							pr.gap = d;
							pr.pw = a;
							pr.pb = c;
							if (best <= 0)
								break;
						}
					}
				}
				if (pr.depth > 0 || pr.gap <= reachMax)
					pairs.push_back(pr);
			}
		}
		std::fprintf(stderr, "stage 1: %zu pairs\n", pairs.size());

		// ---- stage 2 ----
		namespace fs = std::filesystem;
		std::map<std::pair<int, int>, std::string> files;
		for (const fs::directory_entry& e : fs::directory_iterator(tree))
		{
			const std::string name = e.path().filename().string();
			int x = 0, z = 0;
			if (name.rfind("zone_", 0) == 0 && name.ends_with(".knav") && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2)
				files[{ x, z }] = e.path().string();
		}
		// by the zone window the gap's bounding box (plus the side reach) needs
		std::map<std::array<int, 4>, std::vector<Pair*>> byWindow;
		std::size_t unclassed = 0;
		for (Pair& pr : pairs)
		{
			if (pr.gap >= cutoff)
				continue;
			const double r = kSideCap + 20;
			const kworld::ZoneCell lo = kworld::zoneCellOf(std::min(pr.pw[0], pr.pb[0]) - r, std::min(pr.pw[1], pr.pb[1]) - r);
			const kworld::ZoneCell hi = kworld::zoneCellOf(std::max(pr.pw[0], pr.pb[0]) + r, std::max(pr.pw[1], pr.pb[1]) + r);
			byWindow[{ lo.x, lo.z, hi.x, hi.z }].push_back(&pr);
		}
		for (const auto& [win, list] : byWindow)
		{
			std::vector<std::string> paths;
			bool missing = false;
			for (int z = win[1]; z <= win[3]; ++z)
				for (int x = win[0]; x <= win[2]; ++x)
				{
					const auto f = files.find({ x, z });
					if (f == files.end())
						missing = true;
					else
						paths.push_back(f->second);
				}
			if (missing)
			{
				for (Pair* pr : list)
				{
					pr->route = "unclassed";
					pr->note = "no zone file in the tree";
					++unclassed;
				}
				continue;
			}
			const knav::NavMesh nav = knav::NavMesh::load(paths, knav::configForWorldZones({ win[0], win[1] }, { win[2], win[3] }).window);
			Mesh mesh;
			mesh.load(nav);
			const knav::NavQuery query(nav, 32768);
			knav::RouteSets sets;
			for (Pair* pr : list)
			{
				classify(*pr, mesh, terrain);
				crossCheck(*pr, nav, query, sets, terrain);
			}
		}
		std::fprintf(stderr, "stage 2: %zu windows, %zu unclassed\n", byWindow.size(), unclassed);

		// ---- output ----
		std::ofstream f(out + "/pairs.tsv");
		f << "zone\tx\tz\tclass\troute\tdepth\tgap\tpassage_width\tcovered\tside_reach\troute_check\twall_instance\twall_record\twall_name\twall_category\twall_gate\tbldg_instance\tbldg_record\tbldg_name\tbldg_carver\twall_x\twall_z\tbldg_x\tbldg_z\tnote\n";
		std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) {
			const auto ka = std::make_tuple(a.wall->placed->positionCell.x, a.wall->placed->positionCell.z, a.gap, a.wall->placed->instanceID, a.bldg->placed->instanceID);
			const auto kb = std::make_tuple(b.wall->placed->positionCell.x, b.wall->placed->positionCell.z, b.gap, b.wall->placed->instanceID, b.bldg->placed->instanceID);
			return ka < kb;
		});
		for (const Pair& p : pairs)
		{
			const kworld::PlacedInstance& w = *p.wall->placed;
			const kworld::PlacedInstance& b = *p.bldg->placed;
			const bool hasGap = p.gap < 1e299;
			const double x = hasGap ? (p.pw[0] + p.pb[0]) / 2 : w.x, z = hasGap ? (p.pw[1] + p.pb[1]) / 2 : w.z;
			const std::string cls = p.depth > 0 ? "intersects" : p.gap < cutoff ? "close " + p.route : "far";
			f << w.positionCell.x << ',' << w.positionCell.z << '\t' << num(x, 0) << '\t' << num(z, 0) << '\t' << cls << '\t' << p.route << '\t'
				<< (p.depth > 0 ? num(p.depth) : "-") << '\t' << (hasGap ? num(p.gap) : "-") << '\t' << (p.width >= 0 ? num(p.width) : "-") << '\t'
				<< (p.covered >= 0 ? num(p.covered) : "-") << '\t' << (p.sidePlus >= 0 ? num(p.sidePlus, 0) + "/" + num(p.sideMinus, 0) : "-") << '\t' << p.check << '\t' << w.instanceID << '\t' << w.buildingID << '\t' << p.wall->name << '\t' << p.wall->category << '\t'
				<< p.wall->gateway << '\t' << b.instanceID << '\t' << b.buildingID << '\t' << p.bldg->name << '\t' << p.bldg->carver << '\t'
				<< (hasGap ? num(p.pw[0]) : "-") << '\t' << (hasGap ? num(p.pw[1]) : "-") << '\t' << (hasGap ? num(p.pb[0]) : "-") << '\t'
				<< (hasGap ? num(p.pb[1]) : "-") << '\t' << p.note << '\n';
		}
		std::ofstream rf(out + "/records.tsv");
		rf << "record\tname\tcategory\tplacements\tplacements_with_mask\n";
		for (const auto& [id, n] : wallCount)
		{
			const kdata::Record* r = gd.find(id);
			rf << id << '\t' << r->name << '\t' << r->stringOr("building category") << '\t' << n << '\t' << (maskedWalls.contains(id) ? maskedWalls[id] : 0) << '\n';
		}
		// WALLS-category records placed but not matched by the mesh rule (a check of the rule)
		std::map<std::string, std::size_t> unmatched;
		for (const auto& p : placed)
			if (const kdata::Record* r = gd.find(p.buildingID); r && r->stringOr("building category") == "WALLS" && !wallRecord(*r))
				++unmatched[p.buildingID];
		for (const auto& [id, n] : unmatched)
			rf << id << '\t' << gd.find(id)->name << "\tWALLS (not under buildings/walls/: not surveyed)\t" << n << "\t-\n";
		for (const std::string& w : noCollision)
			rf << "no collision\t" << w << "\t-\t-\t-\n";
		std::printf("wall pieces without collision (not surveyed) %zu\n", noCollision.size());
		std::printf("wall pieces %zu, buildings with a mask %zu, pairs %zu, unclassed %zu\n", walls.size(), bldgs.size(), pairs.size(), unclassed);
	} catch (const std::exception& e) {
		std::cerr << "knav_wall_building_survey: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
