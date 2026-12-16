// The runtime furniture cut (kenshi-k16.7.664, docs/NAV_BLANK_SHELLS.md section 4): a zone baked with no layout children (the blank shell), cut by the
// footprints of its layout furniture, against the same zone baked furnished. Walkable area, islands, polygon size, internal edges and the named routes
// of the zone are compared; the cutter's cost is printed per piece, building and tile. Also: the codec round trip, and the coarse graph's update after
// a cut against a rebuild (design point 6.5).

#include "knav/area.hpp"
#include "knav/coarse.hpp"
#include "knav/furniture_cut.hpp"
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "knav/route.hpp"
#include "knav/seeds.hpp"
#include "knav/travel.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/heightmap.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>
#include "test_util.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>

namespace
{

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

struct Baked
{
	knav::NavConfig config;
	std::vector<knav::BakedTile> tiles;
	knav::AreaGeometry area;
};

Baked bake(kworld::AreaGatherer& gatherer, const kworld::Heightmap& terrain, const std::string& dataDir, kworld::ZoneCell zone)
{
	Baked b;
	b.area = gatherer.gather(zone, zone);
	b.config = knav::configForWorldZones(zone, zone);
	const auto seeds = knav::zoneBakeSeeds(terrain, b.area, knav::readSeedsDef(dataDir + "/navtiles"), zone, b.config.waterLevel);
	knav::ZoneGenReport report;
	b.tiles = knav::bakeZone(b.config, terrain, b.area, seeds, 4, &report);
	return b;
}

struct MeshCensus
{
	double area = 0.0;
	std::size_t polys = 0, over6 = 0, openEdges = 0, flat = 0, lone = 0;
};

// xz area of the walkable polygons, the polygon sizes, and the open internal edges: two wall edges of one tile that run reversed over each other on one line
// at one height (a seam the neighbour links should have joined).
MeshCensus census(const knav::NavMesh& mesh)
{
	MeshCensus c;
	const dtNavMesh& nav = mesh.detour();
	mesh.forEachTile([&](const knav::TileView& view)
	{
		const dtMeshTile* t = nav.getTileAt(view.x, view.z, 0);
		if (t == nullptr || t->header == nullptr)
			return;
		const float x0 = t->header->bmin[0] + 0.01f, x1 = t->header->bmax[0] - 0.01f, z0 = t->header->bmin[2] + 0.01f, z1 = t->header->bmax[2] - 0.01f;
		struct Edge { float a[3], b[3]; bool wall; int poly, edge, nei; };
		std::vector<Edge> walls;
		for (int i = 0; i < t->header->polyCount; ++i)
		{
			const dtPoly& p = t->polys[i];
			if (p.getType() != DT_POLYTYPE_GROUND)
				continue;
			++c.polys;
			c.over6 += p.vertCount > 6;
			double a2 = 0.0;
			for (int k = 0; k < p.vertCount; ++k)
			{
				const float* v = &t->verts[p.verts[k] * 3];
				const float* w = &t->verts[p.verts[(k + 1) % p.vertCount] * 3];
				a2 += double(v[0]) * w[2] - double(w[0]) * v[2];
				const bool border = (v[0] < x0 && w[0] < x0) || (v[0] > x1 && w[0] > x1) || (v[2] < z0 && w[2] < z0) || (v[2] > z1 && w[2] > z1);
				if (!border)
					walls.push_back({ { v[0], v[1], v[2] }, { w[0], w[1], w[2] }, p.neis[k] == 0, i, k, p.neis[k] });
			}
			c.flat += std::abs(a2) < 1e-4;
			{
				bool linked = false;
				for (int k = 0; k < p.vertCount; ++k)
					linked |= p.neis[k] != 0;
				c.lone += !linked;
			}
			if (p.flags != 0)
				c.area += std::abs(a2) * 0.5;
		}
		for (std::size_t i = 0; i < walls.size(); ++i)
			if (walls[i].wall)
			for (std::size_t j = 0; j < walls.size(); ++j)
			{
				if (i == j || walls[i].poly == walls[j].poly)
					continue;
				const Edge& e = walls[i];
				const Edge& f = walls[j];
				const double dx = e.b[0] - e.a[0], dz = e.b[2] - e.a[2], len = std::hypot(dx, dz);
				if (len < 1e-4)
					continue;
				const auto off = [&](const float* p) { return std::abs(((p[0] - e.a[0]) * dz - (p[2] - e.a[2]) * dx) / len); };
				if (off(f.a) > 0.02 || off(f.b) > 0.02)
					continue;
				const auto along = [&](const float* p) { return ((p[0] - e.a[0]) * dx + (p[2] - e.a[2]) * dz) / len; };
				const double fa = along(f.a), fb = along(f.b);
				if (fb >= fa) // the same way: not a seam
					continue;
				const double overlap = std::min(len, fa) - std::max(0.0, fb);
				if (overlap > 0.5 && std::abs((e.a[1] + e.b[1]) - (f.a[1] + f.b[1])) < 1.0)
				{
					++c.openEdges;
				}
			}
	});
	return c;
}

// xz area (u2) per island, largest first
std::vector<double> islandAreas(const knav::NavMesh& mesh, const knav::PolyComponents& sets)
{
	std::vector<double> area(sets.count(), 0.0);
	const dtNavMesh& nav = mesh.detour();
	sets.forEach([&](int tx, int tz, int poly, std::uint32_t label)
	{
		if (label >= area.size())
			return;
		const dtMeshTile* t = nav.getTileAt(tx, tz, 0);
		const dtPoly& p = t->polys[poly];
		double a2 = 0.0;
		for (int k = 0; k < p.vertCount; ++k)
		{
			const float* v = &t->verts[p.verts[k] * 3];
			const float* w = &t->verts[p.verts[(k + 1) % p.vertCount] * 3];
			a2 += double(v[0]) * w[2] - double(w[0]) * v[2];
		}
		area[label] += std::abs(a2) * 0.5;
	});
	std::sort(area.rbegin(), area.rend());
	return area;
}


struct Box { float x0, z0, x1, z1; };

// Area of a convex polygon inside an axis box (Sutherland-Hodgman, one side at a time).
double clippedArea(const float* px, const float* pz, int n, const Box& b)
{
	std::vector<std::array<double, 2>> v;
	for (int k = 0; k < n; ++k)
		v.push_back({ px[k], pz[k] });
	for (int side = 0; side < 4 && !v.empty(); ++side)
	{
		const auto val = [&](const std::array<double, 2>& q) { return side == 0 ? q[0] - b.x0 : side == 1 ? b.x1 - q[0] : side == 2 ? q[1] - b.z0 : b.z1 - q[1]; };
		std::vector<std::array<double, 2>> out;
		for (std::size_t i = 0; i < v.size(); ++i)
		{
			const auto& a = v[i];
			const auto& c = v[(i + 1) % v.size()];
			const double da = val(a), dc = val(c);
			if (da >= 0)
				out.push_back(a);
			if ((da >= 0) != (dc >= 0))
			{
				const double t = da / (da - dc);
				out.push_back({ a[0] + (c[0] - a[0]) * t, a[1] + (c[1] - a[1]) * t });
			}
		}
		v = std::move(out);
	}
	double a2 = 0.0;
	for (std::size_t i = 0; i < v.size(); ++i)
		a2 += v[i][0] * v[(i + 1) % v.size()][1] - v[(i + 1) % v.size()][0] * v[i][1];
	return std::abs(a2) * 0.5;
}

struct Reach
{
	double mainArea = 0.0;
	std::vector<double> building; // per box: walkable area (u2) of the polygons inside the box that are in the zone's main component
};

// What a building's door(s) reach (kenshi-k16.7.674): the polygons whose centre lies in the building's box and that are in the zone's largest component,
// the one the outdoor ground and every open door belong to. A pocket the cut closes off is a component of its own and is not counted.
Reach reachable(const knav::NavMesh& mesh, const knav::PolyComponents& sets, const std::vector<Box>& boxes)
{
	std::vector<double> area(sets.count(), 0.0);
	struct P { std::uint32_t label; double a; int n; float x[6], z[6]; bool interior; };
	std::vector<P> polys;
	const dtNavMesh& nav = mesh.detour();
	sets.forEach([&](int tx, int tz, int poly, std::uint32_t label)
	{
		if (label >= area.size())
			return;
		const dtMeshTile* t = nav.getTileAt(tx, tz, 0);
		const dtPoly& p = t->polys[poly];
		double a2 = 0.0;
		for (int k = 0; k < p.vertCount; ++k)
		{
			const float* v = &t->verts[p.verts[k] * 3];
			const float* w = &t->verts[p.verts[(k + 1) % p.vertCount] * 3];
			a2 += double(v[0]) * w[2] - double(w[0]) * v[2];
		}
		const double a = std::abs(a2) * 0.5;
		area[label] += a;
		P q{ label, a, p.vertCount, {}, {}, (p.flags & knav::kInteriorFlag) != 0 };
		for (int k = 0; k < p.vertCount && k < 6; ++k)
		{
			q.x[k] = t->verts[p.verts[k] * 3];
			q.z[k] = t->verts[p.verts[k] * 3 + 2];
		}
		polys.push_back(q);
	});
	Reach r;
	std::uint32_t main = 0;
	for (std::uint32_t i = 0; i < area.size(); ++i)
		if (area[i] > area[main])
			main = i;
	r.mainArea = area.empty() ? 0.0 : area[main];
	r.building.assign(boxes.size(), 0.0);
	for (const P& p : polys)
		if (p.label == main && p.interior)
			for (std::size_t i = 0; i < boxes.size(); ++i)
				r.building[i] += clippedArea(p.x, p.z, p.n, boxes[i]);
	return r;
}

std::size_t countAbove(const std::vector<double>& a, double u2) { return static_cast<std::size_t>(std::count_if(a.begin(), a.end(), [&](double x) { return x >= u2; })); }

struct RouteRow
{
	std::string name;
	double sx, sy, sz, gx, gy, gz, radius;
	bool anyY;
};

std::vector<RouteRow> routesIn(kworld::ZoneCell zone)
{
	std::vector<RouteRow> out;
	std::ifstream in(NAVCHECK_ROUTES);
	for (std::string line; std::getline(in, line);)
	{
		if (line.empty() || line[0] == '#')
			continue;
		std::vector<std::string> f;
		std::stringstream ss(line);
		for (std::string cell; std::getline(ss, cell, '\t');)
			f.push_back(cell);
		if (f.size() < 10 || f[1] != "open" || f[2] != "route")
			continue;
		RouteRow r{ f[0], std::atof(f[3].c_str()), std::atof(f[4].c_str()), std::atof(f[5].c_str()), std::atof(f[6].c_str()), 0.0, std::atof(f[8].c_str()), std::atof(f[9].c_str()), f[7] == "-" };
		r.gy = r.anyY ? 0.0 : std::atof(f[7].c_str());
		const kworld::ZoneCell s = kworld::zoneCellOf(r.sx, r.sz), g = kworld::zoneCellOf(r.gx, r.gz);
		if (s.x == zone.x && s.z == zone.z && g.x == zone.x && g.z == zone.z)
			out.push_back(r);
	}
	return out;
}

struct RouteOut
{
	bool found = false;
	double length = 0.0;
};

RouteOut route(const knav::NavMesh& mesh, const RouteRow& r)
{
	knav::NavQuery query(mesh, 32768);
	knav::RouteSets sets;
	knav::RouteRequest req;
	req.from = { r.sx, r.sy, r.sz };
	const auto outdoor = r.anyY ? knav::outdoorMesh(query, r.gx, r.gz, std::nullopt) : std::nullopt;
	req.to = { r.gx, r.anyY ? (outdoor ? outdoor->y() : r.gy) : r.gy, r.gz };
	req.radius = r.radius;
	const knav::RoutePlan plan = knav::planRoute(mesh, query, sets, req);
	RouteOut out;
	out.found = plan.found && !plan.approach;
	for (std::size_t i = 1; i < plan.points.size(); ++i)
		out.length += std::hypot(plan.points[i][0] - plan.points[i - 1][0], plan.points[i][2] - plan.points[i - 1][2]);
	return out;
}

std::vector<std::string> failures;

// A failed criterion is listed and the run goes on, so every zone prints; main fails at the end.
void check(bool ok, const std::string& what)
{
	if (!ok)
	{
		failures.push_back(what);
		std::printf("  FAIL: %s\n", what.c_str());
	}
}

// A point inside the shape's xz footprint (the union of its triangles) as far from the footprint's outline as a coarse grid finds (a pole of
// inaccessibility): the vertex mean of a hollow or non-convex shape can lie in a gap. `c` gets x, the shape's mid height, z.
float footprintPole(const kworld::WorldShape& sh, float c[3])
{
	const std::size_t nTri = sh.indices.size() / 3;
	auto vx = [&](std::uint32_t i) { return sh.vertices[i * 3]; };
	auto vz = [&](std::uint32_t i) { return sh.vertices[i * 3 + 2]; };
	c[1] = (sh.min[1] + sh.max[1]) * 0.5f;
	c[0] = (sh.min[0] + sh.max[0]) * 0.5f;
	c[2] = (sh.min[2] + sh.max[2]) * 0.5f;
	if (nTri == 0)
		return 0.0f;
	// The outline of the footprint: an edge whose triangles' xz windings do not cancel (a boundary edge of an open shape, or the fold of a closed one's silhouette).
	std::map<std::pair<std::uint32_t, std::uint32_t>, int> uses;
	for (std::size_t t = 0; t < nTri; ++t)
	{
		const std::uint32_t i0 = sh.indices[t * 3], i1 = sh.indices[t * 3 + 1], i2 = sh.indices[t * 3 + 2];
		const float area = (vx(i1) - vx(i0)) * (vz(i2) - vz(i0)) - (vz(i1) - vz(i0)) * (vx(i2) - vx(i0));
		if (area == 0.0f)
			continue;
		const int sign = area > 0 ? 1 : -1;
		const std::uint32_t ring[3] = { i0, i1, i2 };
		for (int e = 0; e < 3; ++e)
		{
			const std::uint32_t a = ring[e], b = ring[(e + 1) % 3];
			uses[{ std::min(a, b), std::max(a, b) }] += a < b ? sign : -sign;
		}
	}
	std::vector<std::array<float, 4>> outline;
	for (const auto& [e, n] : uses)
		if (n != 0)
			outline.push_back({ vx(e.first), vz(e.first), vx(e.second), vz(e.second) });
	float best = -1.0f;
	const int grid = 24;
	for (int gz = 0; gz < grid; ++gz)
		for (int gx = 0; gx < grid; ++gx)
		{
			const float px = sh.min[0] + (sh.max[0] - sh.min[0]) * (gx + 0.5f) / grid, pz = sh.min[2] + (sh.max[2] - sh.min[2]) * (gz + 0.5f) / grid;
			bool inside = false;
			for (std::size_t t = 0; t < nTri && !inside; ++t)
			{
				const std::uint32_t i0 = sh.indices[t * 3], i1 = sh.indices[t * 3 + 1], i2 = sh.indices[t * 3 + 2];
				const float d0 = (vx(i1) - vx(i0)) * (pz - vz(i0)) - (vz(i1) - vz(i0)) * (px - vx(i0));
				const float d1 = (vx(i2) - vx(i1)) * (pz - vz(i1)) - (vz(i2) - vz(i1)) * (px - vx(i1));
				const float d2 = (vx(i0) - vx(i2)) * (pz - vz(i2)) - (vz(i0) - vz(i2)) * (px - vx(i2));
				inside = (d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0);
			}
			if (!inside)
				continue;
			float dist = 1e30f;
			for (const auto& s : outline)
			{
				const float dx = s[2] - s[0], dz = s[3] - s[1], l2 = dx * dx + dz * dz;
				const float u = l2 > 0 ? std::clamp(((px - s[0]) * dx + (pz - s[1]) * dz) / l2, 0.0f, 1.0f) : 0.0f;
				dist = std::min(dist, std::hypot(px - (s[0] + u * dx), pz - (s[1] + u * dz)));
			}
			if (dist > best)
			{
				best = dist;
				c[0] = px;
				c[2] = pz;
			}
		}
	return best;
}

void zone(const std::string& dataDir, const kworld::Heightmap& terrain, const char* name, kworld::ZoneCell cell)
{
	kworld::AreaGatherer full(dataDir, terrain);
	Baked furnished = bake(full, terrain, dataDir, cell);
	kworld::AreaGatherer empty(dataDir, terrain);
	empty.omitLayoutChildren(true);
	Baked blank = bake(empty, terrain, dataDir, cell);

	// the furniture: every layout child the cutter is to cut (OBSTACLE; the rest are Ignore or not furniture)
	std::vector<std::vector<kworld::WorldShape>> perBuilding;
	std::vector<const kworld::WorldShape*> pieces;
	for (const kworld::AreaBuilding& b : furnished.area.buildings)
		perBuilding.push_back(full.layoutChildShapes(b.placed));
	std::size_t withFurniture = 0;
	for (const auto& shapes : perBuilding)
	{
		withFurniture += !shapes.empty();
		for (const kworld::WorldShape& s : shapes)
			if (s.furniture && s.use == kworld::NavUse::Obstacle)
				pieces.push_back(&s);
	}

	// the codec: decode and encode with no cut gives the bytes back
	std::size_t recoded = 0, refused = 0;
	for (const knav::BakedTile& t : blank.tiles)
	{
		const auto again = knav::recodeFurnitureTile(t);
		if (!again) { ++refused; continue; }
		test::require(again->data.size() == t.data.size() && std::equal(again->data.begin(), again->data.end(), t.data.begin()), std::string(name) + ": recode changed tile " + std::to_string(t.x) + "," + std::to_string(t.z));
		++recoded;
	}

	knav::NavMesh furnishedMesh = knav::NavMesh::fromTiles(furnished.config, furnished.tiles);
	knav::NavMesh cutMesh = knav::NavMesh::fromTiles(blank.config, blank.tiles);
	const knav::NavMesh uncut = knav::NavMesh::fromTiles(blank.config, blank.tiles);
	const std::size_t blankIslands = countAbove(islandAreas(uncut, knav::PolyComponents(uncut, 0xffff)), 100);
	const knav::TileRect clusters = knav::CoarseGraph::clustersOf(cutMesh.config().window);
	knav::CoarseGraph coarse = knav::CoarseGraph::build(cutMesh, clusters, 4);

	knav::FurnitureCutStats stats;
	const auto t0 = Clock::now();
	const std::vector<knav::TileCoord> changed = knav::cutFurnitureMesh(cutMesh, pieces, &stats);
	const double ms = msSince(t0);

	coarse.update(cutMesh, changed, 4);
	const knav::CoarseGraph rebuilt = knav::CoarseGraph::build(cutMesh, clusters, 4);
	const bool coarseSame = coarse.serialize() == rebuilt.serialize();

	const knav::PolyComponents setsFurnished(furnishedMesh, 0xffff), setsCut(cutMesh, 0xffff);
	const MeshCensus cf = census(furnishedMesh), cc = census(cutMesh);
	const std::vector<double> islF = islandAreas(furnishedMesh, setsFurnished), islC = islandAreas(cutMesh, setsCut);
	const double drift = cf.area > 0 ? (cc.area - cf.area) / cf.area * 100.0 : 0.0;

	std::printf("%s: %zu pieces in %zu buildings (%zu skipped at doors), %zu tiles cut (%zu refused, %zu recoded identical, %zu not recodable)\n", name, pieces.size(), withFurniture,
		stats.skippedPieces.size(), changed.size(), stats.tilesRefused, recoded, refused);
	std::printf("  cut %.2f ms: %.3f ms/piece, %.3f ms/building, %.3f ms/tile (decode %.2f cut %.2f encode %.2f); polys touched %zu removed %zu made %zu, T-junctions %zu splits %zu\n",
		ms, pieces.empty() ? 0.0 : ms / pieces.size(), withFurniture ? ms / withFurniture : 0.0, changed.empty() ? 0.0 : ms / changed.size(), stats.msDecode, stats.msCut, stats.msEncode,
		stats.polysTouched, stats.polysRemoved, stats.polysMade, stats.tJunctions, stats.splits);
	std::printf("  flat polys cut %zu furnished %zu; no-link polys cut %zu furnished %zu\n  refused by: decode %zu winding %zu normalise %zu encode %zu\n", cc.flat, cf.flat, cc.lone, cf.lone, stats.refusedBy[0], stats.refusedBy[1], stats.refusedBy[2], stats.refusedBy[3]);
	std::printf("  links restored %zu matched %zu fallback %zu lost %zu; area removed %.1f\n", stats.linksRestored, stats.linksMatched, stats.linksFallback, stats.linksLost, stats.areaRemoved);
	std::printf("  walkable area furnished %.1f blank %.1f (cut %.1f, %+.3f%%); islands furnished %u cut %u; polys %zu / %zu; >6 corners %zu; open edges %zu (furnished %zu, uncut blank %zu); coarse update==rebuild %d\n",
		cf.area, census(knav::NavMesh::fromTiles(blank.config, blank.tiles)).area, cc.area, drift, setsFurnished.count(), setsCut.count(), cf.polys, cc.polys, cc.over6, cc.openEdges, cf.openEdges, census(uncut).openEdges, coarseSame ? 1 : 0);

	std::printf("  islands >=100 u2: furnished %zu cut %zu (uncut blank %zu); largest furnished", countAbove(islF, 100), countAbove(islC, 100), blankIslands);
	for (std::size_t i = 0; i < std::min<std::size_t>(islF.size(), 8); ++i)
		std::printf(" %.0f", islF[i]);
	std::printf("; cut");
	for (std::size_t i = 0; i < std::min<std::size_t>(islC.size(), 12); ++i)
		std::printf(" %.0f", islC[i]);
	std::printf("\n");
	check(stats.tilesRefused == 0, std::string(name) + ": tiles the cutter refused");
	check(coarseSame, std::string(name) + ": the coarse graph's update differs from a rebuild");
	check(std::abs(drift) <= 1.0, std::string(name) + ": walkable area differs from the furnished bake by more than 1%");
	// Islands are printed, not asserted (kenshi-k16.7.674): the furnished bake runs narrow / prune stages the runtime cut does not need; PolyComponents of the
	// cut mesh keeps the pockets out of every route. The criterion is what the doors reach.
	std::vector<Box> boxes;
	for (const kworld::AreaBuilding& b : furnished.area.buildings)
	{
		// the building's own bounds (its collision shapes); only its interior-flag polygons count (the shell's floor, not the yard)
		Box box{ 1e30f, 1e30f, -1e30f, -1e30f };
		if (b.shapes)
			for (const kworld::WorldShape& sh : *b.shapes)
			{
				box.x0 = std::min(box.x0, sh.min[0]);
				box.z0 = std::min(box.z0, sh.min[2]);
				box.x1 = std::max(box.x1, sh.max[0]);
				box.z1 = std::max(box.z1, sh.max[2]);
			}
		boxes.push_back(box);
	}
	const Reach rf = reachable(furnishedMesh, setsFurnished, boxes), rc = reachable(cutMesh, setsCut, boxes), ru = reachable(uncut, knav::PolyComponents(uncut, 0xffff), boxes);
	const double mainDrift = rf.mainArea > 0 ? (rc.mainArea - rf.mainArea) / rf.mainArea * 100.0 : 0.0;
	std::printf("  main component furnished %.1f cut %.1f (%+.3f%%)\n", rf.mainArea, rc.mainArea, mainDrift);
	check(std::abs(mainDrift) <= 1.0, std::string(name) + ": main component area differs from the furnished bake by more than 1%");
	std::size_t checkedBuildings = 0, badBuildings = 0;
	for (std::size_t i = 0; i < boxes.size(); ++i)
	{
		if (perBuilding[i].empty() || rf.building[i] <= 0.0)
			continue;
		++checkedBuildings;
		const double d = (rc.building[i] - rf.building[i]) / rf.building[i] * 100.0;
		// Lost reach is the defect (a lost link, an island): asserted. The extra floor over the furnished bake is by design (the narrow / prune / clearance stages
		// are not ported; the runtime has PolyComponents and clearanceCorridor): printed, with a +25% guard against a whole piece left uncut (kenshi-k16.7.678).
		std::printf("  building %s: reachable furnished %.1f cut %.1f (%+.2f%%), uncut blank %.1f (%+.2f%%)\n", furnished.area.buildings[i].id.c_str(), rf.building[i], rc.building[i], d, ru.building[i], (ru.building[i] - rf.building[i]) / rf.building[i] * 100.0);
		if (d < -1.0 || d > 25.0)
		{
			++badBuildings;
			check(false, std::string(name) + ": building " + furnished.area.buildings[i].id + (d < 0 ? " lost reach (cut below furnished - 1%)" : " reach over furnished + 25%"));
		}
	}
	std::printf("  buildings with furniture and reach: %zu, outside -1%%..+25%%: %zu\n", checkedBuildings, badBuildings);
	// The cut itself: a point inside each footprint the cutter took (the mean of the shape's corners, in the convex hull), at the floor's height, has no cut-mesh polygon over it.
	{
		dtNavMeshQuery probe;
		probe.init(&cutMesh.detour(), 64);
		dtQueryFilter any;
		any.setIncludeFlags(0xffff);
		std::size_t tested = 0, over = 0, tallOver = 0, tall = 0;
		for (const kworld::WorldShape* sh : pieces)
		{
			if (stats.skippedPieces.count(sh) != 0 || sh->vertices.size() < 3)
				continue;
			float c[3] = {};
			const float radius = footprintPole(*sh, c);
			const float ext[3] = { 0.05f, (sh->max[1] - sh->min[1]) * 0.5f + 1.5f, 0.05f };
			const float at[3] = { c[0], (sh->min[1] + sh->max[1]) * 0.5f, c[2] };
			dtPolyRef refs[16];
			int count = 0;
			probe.queryPolygons(at, ext, &any, refs, &count, 16);
			const bool isTall = sh->max[1] - sh->min[1] > 4.0f; // counted apart; asserted like the rest (the point is inside the footprint, not the vertex mean)
			(isTall ? tall : tested)++;
			bool hit = false;
			float hitH = 0.0f;
			dtPolyRef hitRef = 0;
			for (int k = 0; k < count && !hit; ++k)
			{
				float h = 0.0f;
				if (!dtStatusSucceed(probe.getPolyHeight(refs[k], at, &h)))
					continue;
				// the polygon here is over the footprint when surfgen's cut rule, asked at this polygon's height, takes a footprint around the point (a shape too tall or
				// too low for that height is no obstruction there: a column through floors)
				hitH = h;
				hitRef = refs[k];
				for (const auto& fp : knav::surfgen::Obstruction(*sh).footprints(0.0, 0.0, h, knav::surfgen::Settings{}, { c[0] - 0.02, c[2] - 0.02 }, { c[0] + 0.02, c[2] + 0.02 }))
				{
					bool in = fp.size() >= 3;
					for (std::size_t q = 0; q < fp.size() && in; ++q)
					{
						const auto& a = fp[q];
						const auto& b = fp[(q + 1) % fp.size()];
						in = (b[0] - a[0]) * (c[2] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]) >= -1e-6;
					}
					hit = hit || in;
				}
			}
			if (hit)
			{
				++over;
				tallOver += isTall;
				{
					const dtMeshTile* tile = nullptr;
					const dtPoly* poly = nullptr;
					cutMesh.detour().getTileAndPolyByRef(hitRef, &tile, &poly);
					if (poly != nullptr)
						std::printf("  (tile %d,%d, poly area %d flags %x, %d corners, tile's box x %.1f..%.1f z %.1f..%.1f)\n", tile->header->x, tile->header->y, poly->getArea(), poly->flags, poly->vertCount, tile->header->bmin[0], tile->header->bmax[0], tile->header->bmin[2], tile->header->bmax[2]);
				}
				std::printf("  polygon over a cut footprint at %.1f %.1f %.1f (shape y %.1f..%.1f, polygon y %.2f, pole radius %.3f, %zu corners)\n", c[0], c[1], c[2], sh->min[1], sh->max[1], hitH, radius, sh->vertices.size() / 3);
			}
		}
		std::printf("  footprint points tested %zu, with a cut-mesh polygon over them %zu (of them over 4 u tall: %zu tested, %zu over)\n", tested, over, tall, tallOver);
		check(over == 0, std::string(name) + ": a cut-mesh polygon lies over a footprint the cutter took");
	}
	// Diagnosis: the cut mesh's interior islands that are not in the main component and sit in a building box where the furnished bake reaches: where they are
	// and which furniture lies on their rim.
	{
		struct Isl { double a = 0; float x0 = 1e30f, z0 = 1e30f, x1 = -1e30f, z1 = -1e30f; std::size_t polys = 0; };
		std::vector<Isl> isl(setsCut.count());
		const dtNavMesh& nav = cutMesh.detour();
		setsCut.forEach([&](int tx, int tz, int poly, std::uint32_t label)
		{
			if (label >= isl.size())
				return;
			const dtMeshTile* t = nav.getTileAt(tx, tz, 0);
			const dtPoly& p = t->polys[poly];
			if ((p.flags & knav::kInteriorFlag) == 0)
				return;
			double a2 = 0.0;
			for (int k = 0; k < p.vertCount; ++k)
			{
				const float* v = &t->verts[p.verts[k] * 3];
				const float* w = &t->verts[p.verts[(k + 1) % p.vertCount] * 3];
				a2 += double(v[0]) * w[2] - double(w[0]) * v[2];
				isl[label].x0 = std::min(isl[label].x0, v[0]);
				isl[label].x1 = std::max(isl[label].x1, v[0]);
				isl[label].z0 = std::min(isl[label].z0, v[2]);
				isl[label].z1 = std::max(isl[label].z1, v[2]);
			}
			isl[label].a += std::abs(a2) * 0.5;
			++isl[label].polys;
		});
		std::uint32_t mainLabel = 0;
		{
			std::vector<double> tot(setsCut.count(), 0.0);
			setsCut.forEach([&](int tx, int tz, int poly, std::uint32_t label)
			{
				if (label >= tot.size())
					return;
				const dtMeshTile* t = nav.getTileAt(tx, tz, 0);
				const dtPoly& p = t->polys[poly];
				double a2 = 0.0;
				for (int k = 0; k < p.vertCount; ++k)
				{
					const float* v = &t->verts[p.verts[k] * 3];
					const float* w = &t->verts[p.verts[(k + 1) % p.vertCount] * 3];
					a2 += double(v[0]) * w[2] - double(w[0]) * v[2];
				}
				tot[label] += std::abs(a2) * 0.5;
			});
			for (std::uint32_t i = 0; i < tot.size(); ++i)
				if (tot[i] > tot[mainLabel])
					mainLabel = i;
		}
		for (std::uint32_t i = 0; i < isl.size(); ++i)
		{
			if (i == mainLabel || isl[i].a < 1000.0)
				continue;
			std::printf("  non-main interior island of the cut mesh %.0f u2 (%zu polys) x %.1f..%.1f z %.1f..%.1f; furniture within 1.5 u:", isl[i].a, isl[i].polys, isl[i].x0, isl[i].x1, isl[i].z0, isl[i].z1);
			std::size_t shown = 0;
			for (const auto& shapes : perBuilding)
				for (const kworld::WorldShape& sh : shapes)
					if (sh.use == kworld::NavUse::Obstacle && sh.max[0] >= isl[i].x0 - 1.5f && sh.min[0] <= isl[i].x1 + 1.5f && sh.max[2] >= isl[i].z0 - 1.5f && sh.min[2] <= isl[i].z1 + 1.5f && shown++ < 6)
						std::printf(" [%.1f..%.1f,%.1f..%.1f y %.1f..%.1f%s]", sh.min[0], sh.max[0], sh.min[2], sh.max[2], sh.min[1], sh.max[1], sh.furniture ? "" : " NF");
			std::printf(" (%zu shown)\n", shown);
			// the closest approach to the main component: vertices of island polys against vertices of main polys near its box
			struct Pt { float x, y, z; };
			std::vector<Pt> mine, other;
			setsCut.forEach([&](int tx, int tz, int poly, std::uint32_t label)
			{
				if (label >= isl.size())
					return;
				const dtMeshTile* t = nav.getTileAt(tx, tz, 0);
				const dtPoly& p = t->polys[poly];
				for (int k = 0; k < p.vertCount; ++k)
				{
					const float* v = &t->verts[p.verts[k] * 3];
					if (v[0] < isl[i].x0 - 4 || v[0] > isl[i].x1 + 4 || v[2] < isl[i].z0 - 4 || v[2] > isl[i].z1 + 4)
						continue;
					if (label == i)
						mine.push_back({ v[0], v[1], v[2] });
					else if (label == mainLabel)
						other.push_back({ v[0], v[1], v[2] });
				}
			});
			float bestD = 1e30f;
			Pt ba{}, bb{};
			for (const Pt& a : mine)
				for (const Pt& b : other)
				{
					const float d = std::hypot(a.x - b.x, a.z - b.z) + std::abs(a.y - b.y) * 4.0f;
					if (d < bestD)
					{
						bestD = d;
						ba = a;
						bb = b;
					}
				}
			if (bestD < 1e29f)
			{
				std::printf("    nearest main: %.2f u apart, island (%.1f %.1f %.1f) main (%.1f %.1f %.1f); furniture within 1 u of the gap:", bestD, ba.x, ba.y, ba.z, bb.x, bb.y, bb.z);
				const float mx = (ba.x + bb.x) / 2, mz = (ba.z + bb.z) / 2;
				for (const auto& shapes : perBuilding)
					for (const kworld::WorldShape& sh : shapes)
						if (sh.use == kworld::NavUse::Obstacle && sh.max[0] >= mx - 1.0f && sh.min[0] <= mx + 1.0f && sh.max[2] >= mz - 1.0f && sh.min[2] <= mz + 1.0f)
							std::printf(" [%.1f..%.1f,%.1f..%.1f y %.1f..%.1f%s]", sh.min[0], sh.max[0], sh.min[2], sh.max[2], sh.min[1], sh.max[1], sh.furniture ? "" : " NF");
				std::printf("\n");
			}
		}
	}
	// The islands the blank shell already has (before any cut): named by place and by whether a building's box holds them (ground under an interior volume
	// is the shell's job, kenshi-k16.7.669 / 657; no fix here).
	{
		const knav::PolyComponents setsUncut(uncut, 0xffff);
		struct Isl { double a = 0, cx = 0, cz = 0; };
		std::vector<Isl> isl(setsUncut.count());
		const dtNavMesh& nav = uncut.detour();
		setsUncut.forEach([&](int tx, int tz, int poly, std::uint32_t label)
		{
			if (label >= isl.size())
				return;
			const dtPoly& p = nav.getTileAt(tx, tz, 0)->polys[poly];
			const dtMeshTile* t = nav.getTileAt(tx, tz, 0);
			double a2 = 0.0, cx = 0.0, cz = 0.0;
			for (int k = 0; k < p.vertCount; ++k)
			{
				const float* v = &t->verts[p.verts[k] * 3];
				const float* w = &t->verts[p.verts[(k + 1) % p.vertCount] * 3];
				a2 += double(v[0]) * w[2] - double(w[0]) * v[2];
				cx += v[0];
				cz += v[2];
			}
			const double a = std::abs(a2) * 0.5;
			isl[label].a += a;
			isl[label].cx += a * cx / p.vertCount;
			isl[label].cz += a * cz / p.vertCount;
		});
		std::size_t mainIdx = 0;
		for (std::size_t i = 0; i < isl.size(); ++i)
			if (isl[i].a > isl[mainIdx].a)
				mainIdx = i;
		std::printf("  islands >=100 u2 in the blank bake before any cut: %zu (furnished %zu); the non-main ones:\n", blankIslands, countAbove(islF, 100));
		for (std::size_t i = 0; i < isl.size(); ++i)
		{
			if (i == mainIdx || isl[i].a < 100.0)
				continue;
			const double cx = isl[i].cx / isl[i].a, cz = isl[i].cz / isl[i].a;
			std::string in = "outside every building box";
			for (std::size_t k = 0; k < boxes.size(); ++k)
				if (cx >= boxes[k].x0 && cx <= boxes[k].x1 && cz >= boxes[k].z0 && cz <= boxes[k].z1)
				{
					in = "inside building " + furnished.area.buildings[k].id;
					break;
				}
			std::printf("    island %.0f u2 at %.0f,%.0f: %s\n", isl[i].a, cx, cz, in.c_str());
		}
	}
	check(cc.over6 == 0, std::string(name) + ": a polygon over 6 corners");
	check(cc.openEdges <= cf.openEdges + cf.openEdges / 10 + 2, std::string(name) + ": the cut opened internal edges beyond the furnished bake's own (+10% +2)");

	for (const RouteRow& r : routesIn(cell))
	{
		const RouteOut a = route(furnishedMesh, r), b = route(cutMesh, r), u = route(uncut, r);
		std::printf("  route %s: furnished %d %.1f, cut %d %.1f, uncut blank %d %.1f\n", r.name.c_str(), a.found ? 1 : 0, a.length, b.found ? 1 : 0, b.length, u.found ? 1 : 0, u.length);
		check(a.found == b.found, std::string(name) + ": route " + r.name + " changed");
		check(!a.found || std::abs(a.length - b.length) <= 0.15 * a.length + 4.0, std::string(name) + ": route " + r.name + " length changed");
	}
}

} // namespace

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		zone(dataDir, terrain, "Heft", { 46, 16 });
		zone(dataDir, terrain, "Hub", kworld::zoneCellOf(-51181.133, 2638.970));
		zone(dataDir, terrain, "Hub east", { 20, 33 });
		zone(dataDir, terrain, "Hub bar", kworld::zoneCellOf(-50612.7, -1158.0));
		zone(dataDir, terrain, "zone 18,35", { 18, 35 });
		test::require(failures.empty(), std::to_string(failures.size()) + " criteria failed (listed above)");
		std::cout << "knav_furniture_cut ok\n";
		return 0;
	} catch (const std::exception& e)
	{
		std::cerr << "knav_furniture_cut FAILED: " << e.what() << "\n";
		return 1;
	}
}
