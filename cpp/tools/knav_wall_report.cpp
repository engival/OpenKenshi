// knav_wall_report: dev tool (kenshi-k16.7.587). What the bake did to each made wall's strip (docs/MADE_WALL.md), read from a baked cache tree:
//   knav_wall_report TREE [--wall NAME] [--data DIR]
// Per wall and zone, one line: the strip's horizontal area (stations' quads and patches, the generator's), the baked walkable area lying on it (a live
// detail triangle whose centre is inside a strip triangle and within 1.5 u of its height), what is left of the strip (strip - kept, 0 at least),
// baked area lying over itself on the strip (two live triangles of different polygons overlapping in plan within 3 u of height), walkable ground
// under the strip (a live outdoor triangle 2 to 150 u below it) and its biggest patch's position, ramps whose foot reaches the strip locally (a bounded
// walk over the live polygons' links, 40 u around the ramp), the strip's own overlap in the generator's output, and the strip's polygon components.
// A wall across two zones is read zone by zone: links across the zone border are not followed. TREE is a tree of zone_X_Z_*.knav files.
#include "kdata/gamedata.hpp"
#include "knav/navmesh.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/made_wall.hpp"
#include "kworld/zones.hpp"
#include "knav_mesh_scan.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include "tool_args.hpp"

namespace
{
using knav::scan::P2;

struct Tri
{
	std::array<P2, 3> xz;
	std::array<double, 3> y;
	double x0, x1, z0, z1;
};

Tri makeTri(const std::array<double, 3>& a, const std::array<double, 3>& b, const std::array<double, 3>& c)
{
	Tri t{ { P2{ a[0], a[2] }, P2{ b[0], b[2] }, P2{ c[0], c[2] } }, { a[1], b[1], c[1] }, 0, 0, 0, 0 };
	t.x0 = std::min({ a[0], b[0], c[0] });
	t.x1 = std::max({ a[0], b[0], c[0] });
	t.z0 = std::min({ a[2], b[2], c[2] });
	t.z1 = std::max({ a[2], b[2], c[2] });
	return t;
}

double area(const Tri& t)
{
	return std::fabs((t.xz[1][0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1])) * 0.5;
}

// the height of the triangle's plane at p when p is inside it
bool heightIn(const Tri& t, const P2& p, double& y)
{
	const double det = (t.xz[1][0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1]);
	if (std::fabs(det) < 1e-12)
		return false;
	const double u = ((p[0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (p[1] - t.xz[0][1])) / det;
	const double v = ((t.xz[1][0] - t.xz[0][0]) * (p[1] - t.xz[0][1]) - (p[0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1])) / det;
	if (u < -1e-9 || v < -1e-9 || u + v > 1 + 1e-9)
		return false;
	y = t.y[0] + u * (t.y[1] - t.y[0]) + v * (t.y[2] - t.y[0]);
	return true;
}

constexpr double kCell = 16.0;
using Key = std::pair<int, int>;
struct Grid
{
	std::map<Key, std::vector<int>> cells;
	void add(const Tri& t, int id)
	{
		for (int i = (int)std::floor(t.x0 / kCell); i <= (int)std::floor(t.x1 / kCell); ++i)
			for (int j = (int)std::floor(t.z0 / kCell); j <= (int)std::floor(t.z1 / kCell); ++j)
				cells[{ i, j }].push_back(id);
	}
	const std::vector<int>* at(double x, double z) const
	{
		const auto it = cells.find({ (int)std::floor(x / kCell), (int)std::floor(z / kCell) });
		return it == cells.end() ? nullptr : &it->second;
	}
};

struct Dsu
{
	std::vector<std::size_t> p;
	explicit Dsu(std::size_t n) : p(n) { std::iota(p.begin(), p.end(), 0); }
	std::size_t find(std::size_t a) { while (p[a] != a) a = p[a] = p[p[a]]; return a; }
	void join(std::size_t a, std::size_t b) { p[find(a)] = find(b); }
};

struct BakedTri
{
	Tri t;
	std::size_t poly;	// global polygon id in its zone's table
	bool interior;
	bool dead = false;	// cut by the bake's seed pruning (flags 0): the geometry is there, the walk is not
	int cls = 0;	// 1 on the strip, 2 under, 3 over
	double dy = 0;
	std::size_t strip = 0;
};

struct ZoneRead
{
	int x = 0, z = 0;
	std::vector<BakedTri> tris;
	std::vector<std::vector<std::size_t>> adj;	// per global polygon
	std::vector<char> live;
	std::vector<std::array<double, 5>> box;	// per polygon: x0 x1 z0 z1 lowest y
	std::vector<std::array<double, 3>> centre;	// per polygon: mean of its triangles' centroids' xz and y
};

ZoneRead readZone(const std::string& file, int x, int z)
{
	ZoneRead zr;
	zr.x = x;
	zr.z = z;
	const knav::NavMesh mesh = knav::NavMesh::load(file);
	const dtNavMesh& nav = mesh.detour();
	std::unordered_map<const dtMeshTile*, std::size_t> base;
	std::vector<const dtMeshTile*> tiles;
	std::size_t polys = 0;
	for (int i = 0; i < nav.getMaxTiles(); ++i)
	{
		const dtMeshTile* tile = nav.getTile(i);
		if (!tile || !tile->header)
			continue;
		base[tile] = polys;
		polys += static_cast<std::size_t>(tile->header->polyCount);
		tiles.push_back(tile);
	}
	zr.adj.assign(polys, {});
	zr.live.assign(polys, 0);
	zr.centre.assign(polys, { 0, 0, 0 });
	zr.box.assign(polys, { 1e30, -1e30, 1e30, -1e30, 1e30 });
	for (const dtMeshTile* tile : tiles)
	{
		const std::vector<knav::scan::Poly> shapes = knav::scan::polysOfTile(tile);
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& poly = tile->polys[p];
			if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
				continue;
			const bool dead = poly.flags == 0;
			const std::size_t id = base[tile] + static_cast<std::size_t>(p);
			zr.live[id] = dead ? 0 : 1;
			const bool interior = (poly.flags & knav::kInteriorFlag) != 0;
			const knav::scan::Poly& shape = shapes[static_cast<std::size_t>(p)];
			std::vector<Tri> parts;
			for (const knav::scan::Poly::Tri& d : shape.tris)
				parts.push_back(makeTri({ d.xz[0][0], d.ys[0], d.xz[0][1] }, { d.xz[1][0], d.ys[1], d.xz[1][1] }, { d.xz[2][0], d.ys[2], d.xz[2][1] }));
			if (parts.empty())
				for (std::size_t k = 1; k + 1 < shape.xz.size(); ++k)
					parts.push_back(makeTri({ shape.xz[0][0], shape.ys[0], shape.xz[0][1] }, { shape.xz[k][0], shape.ys[k], shape.xz[k][1] }, { shape.xz[k + 1][0], shape.ys[k + 1], shape.xz[k + 1][1] }));
			double cx = 0, cz = 0, cy = 0;
			for (const Tri& t : parts)
			{
				cx += (t.xz[0][0] + t.xz[1][0] + t.xz[2][0]) / 3;
				cz += (t.xz[0][1] + t.xz[1][1] + t.xz[2][1]) / 3;
				cy += (t.y[0] + t.y[1] + t.y[2]) / 3;
				zr.tris.push_back({ t, id, interior, dead });
				zr.box[id] = { std::min(zr.box[id][0], t.x0), std::max(zr.box[id][1], t.x1), std::min(zr.box[id][2], t.z0), std::max(zr.box[id][3], t.z1), std::min({ zr.box[id][4], t.y[0], t.y[1], t.y[2] }) };
			}
			if (!parts.empty())
				zr.centre[id] = { cx / parts.size(), cy / parts.size(), cz / parts.size() };
			if (dead)
				continue;
			for (unsigned int link = poly.firstLink; link != DT_NULL_LINK; link = tile->links[link].next)
			{
				const dtMeshTile* other = nullptr;
				const dtPoly* otherPoly = nullptr;
				if (dtStatusFailed(nav.getTileAndPolyByRef(tile->links[link].ref, &other, &otherPoly)) || !other || !base.count(other))
					continue;
				if (otherPoly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION || otherPoly->flags == 0)
					continue;
				zr.adj[id].push_back(base[other] + static_cast<std::size_t>(otherPoly - other->polys));
			}
		}
	}
	return zr;
}

int cellOf(double v) { return (int)std::floor((v + 147456.0) / 4608.0); }
}

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_wall_report TREE [--wall NAME] [--data DIR]", { "--wall", "--data" });
	std::string tree, only, dataDir = KENSHI_DATA;
	for (int a = 1; a < argc; ++a)
	{
		const std::string arg = argv[a];
		if (arg == "--wall" && a + 1 < argc) only = argv[++a];
		else if (arg == "--data" && a + 1 < argc) dataDir = argv[++a];
		else if (tree.empty()) tree = arg;
	}
	if (tree.empty())
	{
		std::fprintf(stderr, "usage: knav_wall_report TREE [--wall NAME] [--data DIR]\n");
		return 2;
	}
	std::map<Key, std::string> files;
	for (const auto& entry : std::filesystem::directory_iterator(tree))
	{
		const std::string name = entry.path().filename().string();
		int x = 0, z = 0;
		if (name.rfind("zone_", 0) == 0 && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2 && name.size() > 5 && name.compare(name.size() - 5, 5, ".knav") == 0)
			files[{ x, z }] = entry.path().string();
	}
	try
	{
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kdata::GameData gd = kworld::loadMergedGameData(dataDir);
		const auto placed = kworld::Zones::load(dataDir).placeMerged(terrain, gd);
		kworld::MadeWalls walls(gd, placed, dataDir);
		const auto all = walls.inCells({ 0, 0 }, { 63, 63 });
		std::printf("wall\tzone\tstrip_u2\tkept_u2\tpruned_u2\tleft_u2\tpruned_elsewhere_u2\tdouble_u2\tunder_2to12_u2\tunder_at\tover_u2\tramps\tramps_joined\tgen_overlap_u2\tstrip_comps\tmain_comp_u2\tnotes\n");
		for (const auto& made : all)
		{
			if (!only.empty() && made->name != only)
				continue;
			const kworld::WallSite* site = nullptr;
			for (const kworld::WallSite& s : walls.sites())
				if (s.name == made->name)
					site = &s;
			// the strip
			std::vector<Tri> strip;
			const kwall::Wall& wall = made->wall;
			const auto quad = [&](const std::array<std::array<double, 3>, 4>& q)
			{
				strip.push_back(makeTri(q[0], q[1], q[2]));
				strip.push_back(makeTri(q[0], q[2], q[3]));
			};
			for (std::size_t k = 0; k + 1 < wall.stations.size(); ++k)
				if (wall.stations[k].run == wall.stations[k + 1].run)
					quad({ wall.stations[k].inner, wall.stations[k + 1].inner, wall.stations[k + 1].outer, wall.stations[k].outer });
			for (const kwall::Wall::Patch& p : wall.patches)
				quad(p.at);
			Grid sgrid;
			for (std::size_t i = 0; i < strip.size(); ++i)
				sgrid.add(strip[i], (int)i);
			// the generator's own overlap
			std::map<Key, double> genOverlap;	// by zone
			{
				std::set<std::pair<int, int>> seen;
				for (const auto& [cell, ids] : sgrid.cells)
					for (std::size_t a = 0; a < ids.size(); ++a)
						for (std::size_t b = a + 1; b < ids.size(); ++b)
						{
							const int i = std::min(ids[a], ids[b]), j = std::max(ids[a], ids[b]);
							if (!seen.insert({ i, j }).second)
								continue;
							const Tri& s = strip[(std::size_t)i];
							const Tri& t = strip[(std::size_t)j];
							if (s.x1 < t.x0 || t.x1 < s.x0 || s.z1 < t.z0 || t.z1 < s.z0)
								continue;
							const auto ccw = [](const Tri& q) { return (q.xz[1][0] - q.xz[0][0]) * (q.xz[2][1] - q.xz[0][1]) - (q.xz[2][0] - q.xz[0][0]) * (q.xz[1][1] - q.xz[0][1]) > 0; };
							std::vector<P2> ra{ s.xz[0], s.xz[1], s.xz[2] }, rb{ t.xz[0], t.xz[1], t.xz[2] };
							if (!ccw(s)) std::swap(ra[1], ra[2]);
							if (!ccw(t)) std::swap(rb[1], rb[2]);
							P2 c;
							const double ov = knav::scan::clippedArea(ra, rb, c);
							if (ov > 0.05)
							{
								genOverlap[{ cellOf(c[0]), cellOf(c[1]) }] += ov;
							}
						}
			}
			double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
			for (const Tri& t : strip)
			{
				x0 = std::min(x0, t.x0); x1 = std::max(x1, t.x1); z0 = std::min(z0, t.z0); z1 = std::max(z1, t.z1);
			}
			// ramps (world points)
			std::vector<std::array<double, 3>> ramps;
			if (site)
			{
				std::istringstream in(site->text);
				std::string line;
				while (std::getline(in, line))
				{
					std::vector<std::string> f;
					std::istringstream ls(line);
					std::string cell;
					while (std::getline(ls, cell, '\t'))
						f.push_back(cell);
					double lx = 0, ly = 0, lz = 0;
					if (f.size() > 7 && f[0] == "piece" && f[1] == "ramp" && std::sscanf(f[7].c_str(), "%lf %lf %lf", &lx, &ly, &lz) == 3)
						ramps.push_back({ site->origin[0] + lx, site->origin[1] + ly, site->origin[2] + lz });
				}
			}
			if (const char* probe = std::getenv("WALLPROBE"))
			{
				double px = 0, pz = 0;
				std::sscanf(probe, "%lf %lf", &px, &pz);
				for (const Tri& t : strip)
{					double ys;
					if (heightIn(t, { px, pz }, ys))
						std::fprintf(stderr, "probe %s: strip y %.1f\n", made->name.c_str(), ys);
}			}
			std::map<Key, double> stripArea;
			for (const Tri& t : strip)
				stripArea[{ cellOf((t.x0 + t.x1) / 2), cellOf((t.z0 + t.z1) / 2) }] += area(t);
			std::set<Key> zonesOf;
			for (const auto& [zone, a] : stripArea)
				zonesOf.insert(zone);
			if (zonesOf.empty())
				continue;
			// the baked zones the strip reaches (its bounding box grown by 40 u)
			std::vector<Key> toRead;
			for (int cx = cellOf(x0 - 40); cx <= cellOf(x1 + 40); ++cx)
				for (int cz = cellOf(z0 - 40); cz <= cellOf(z1 + 40); ++cz)
					if (files.count({ cx, cz }))
						toRead.push_back({ cx, cz });
			std::map<Key, double> kept, pruned, deadOther, dbl, under, over, underAtArea;
			std::map<Key, std::string> underAt;
			std::map<Key, int> comps;
			std::map<Key, double> mainComp;
			std::map<Key, int> rampsHere, rampsJoined;
			for (const Key& zk : toRead)
			{
				ZoneRead zr = readZone(files[zk], zk.first, zk.second);
				Grid bgrid;
				std::vector<std::size_t> onStrip;
				for (std::size_t i = 0; i < zr.tris.size(); ++i)
				{
					BakedTri& b = zr.tris[i];
					if (b.t.x1 < x0 - 1 || b.t.x0 > x1 + 1 || b.t.z1 < z0 - 1 || b.t.z0 > z1 + 1)
						continue;
					const P2 c{ (b.t.xz[0][0] + b.t.xz[1][0] + b.t.xz[2][0]) / 3, (b.t.xz[0][1] + b.t.xz[1][1] + b.t.xz[2][1]) / 3 };
					const double cy = (b.t.y[0] + b.t.y[1] + b.t.y[2]) / 3;
					const std::vector<int>* near = sgrid.at(c[0], c[1]);
					if (!near)
						continue;
					double bestDy = 1e30;
					std::size_t bestStrip = 0;
					for (int s : *near)
					{
						double ys;
						if (heightIn(strip[(std::size_t)s], c, ys) && std::fabs(cy - ys) < std::fabs(bestDy))
						{
							bestDy = cy - ys;
							bestStrip = (std::size_t)s;
						}
					}
					if (bestDy > 1e29)
						continue;
					b.dy = bestDy;
					b.strip = bestStrip;
					if (b.dead)
					{
						if (std::fabs(bestDy) <= 1.5)
							pruned[zk] += area(b.t);
						else
							deadOther[zk] += area(b.t);
						continue;
					}
					if (std::fabs(bestDy) <= 1.5)
					{
						b.cls = 1;
						kept[zk] += area(b.t);
						onStrip.push_back(i);
						bgrid.add(b.t, (int)i);
					} else if (bestDy < -2 && bestDy > -12 && !b.interior) {
						b.cls = 2;
						under[zk] += area(b.t);
						if (area(b.t) > underAtArea[zk])
						{
							underAtArea[zk] = area(b.t);
							char text[96];
							std::snprintf(text, sizeof(text), "%.0f,%.0f dy%.1f", c[0], c[1], bestDy);
							underAt[zk] = text;
						}
					} else if (bestDy > 2 && bestDy < 60 && !b.interior) {
						b.cls = 3;
						over[zk] += area(b.t);
					}
				}
				// baked area over itself on the strip
				std::set<std::pair<int, int>> seen;
				for (const auto& [cell, ids] : bgrid.cells)
					for (std::size_t a = 0; a < ids.size(); ++a)
						for (std::size_t b = a + 1; b < ids.size(); ++b)
						{
							const int i = std::min(ids[a], ids[b]), j = std::max(ids[a], ids[b]);
							const BakedTri& p = zr.tris[(std::size_t)i];
							const BakedTri& q = zr.tris[(std::size_t)j];
							if (p.poly == q.poly || !seen.insert({ i, j }).second)
								continue;
							if (p.t.x1 < q.t.x0 || q.t.x1 < p.t.x0 || p.t.z1 < q.t.z0 || q.t.z1 < p.t.z0)
								continue;
							const auto ccw = [](const Tri& t) { return (t.xz[1][0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1]) > 0; };
							std::vector<P2> ra{ p.t.xz[0], p.t.xz[1], p.t.xz[2] }, rb{ q.t.xz[0], q.t.xz[1], q.t.xz[2] };
							if (!ccw(p.t)) std::swap(ra[1], ra[2]);
							if (!ccw(q.t)) std::swap(rb[1], rb[2]);
							P2 c;
							const double ov = knav::scan::clippedArea(ra, rb, c);
							if (ov > 0.1 && std::fabs(p.dy - q.dy) < 3)
								dbl[zk] += ov;
						}
				// the strip's polygon components (area weighted), links within this zone file
				Dsu dsu(zr.adj.size());
				for (std::size_t p = 0; p < zr.adj.size(); ++p)
					for (std::size_t o : zr.adj[p])
						dsu.join(p, o);
				std::map<std::size_t, double> compArea;
				for (std::size_t i : onStrip)
					compArea[dsu.find(zr.tris[i].poly)] += area(zr.tris[i].t);
				// count components that hold at least 20 u2 of strip
				int n = 0;
				double biggest = 0;
				for (const auto& [root, a] : compArea)
				{
					if (a >= 20)
						++n;
					biggest = std::max(biggest, a);
				}
				comps[zk] = n;
				mainComp[zk] = biggest;
				// ramps: a ramp whose origin lies in this zone; a bounded walk from the on-strip polygons near it to a polygon well below the strip
				std::set<std::size_t> stripPolys;
				for (std::size_t i : onStrip)
					stripPolys.insert(zr.tris[i].poly);
				for (const auto& r : ramps)
				{
					if (cellOf(r[0]) != zk.first || cellOf(r[2]) != zk.second)
						continue;
					++rampsHere[zk];
					const auto near = [&](std::size_t p, double d) { const auto& b = zr.box[p]; return std::hypot(std::max({ b[0] - r[0], 0.0, r[0] - b[1] }), std::max({ b[2] - r[2], 0.0, r[2] - b[3] })) <= d; };
					std::vector<std::size_t> stack;
					std::set<std::size_t> visited;
					double stripY = -1e30;
					for (std::size_t p : stripPolys)
						if (near(p, 25))
						{
							stack.push_back(p);
							visited.insert(p);
							stripY = std::max(stripY, zr.centre[p][1]);
						}
					bool joined = false;
					while (!stack.empty() && !joined)
					{
						const std::size_t p = stack.back();
						stack.pop_back();
						for (std::size_t o : zr.adj[p])
						{
							if (visited.count(o) || !near(o, 40))
								continue;
							visited.insert(o);
							if (!stripPolys.count(o) && zr.box[o][4] <= r[1] + 8)
							{
								joined = true;
								break;
							}
							stack.push_back(o);
						}
					}
					{
						std::set<std::size_t> roots;
						for (std::size_t q : stripPolys)
							roots.insert(dsu.find(q));
						for (std::size_t q = 0; q < zr.adj.size() && !joined; ++q)
							joined = zr.live[q] && near(q, 15) && !stripPolys.count(q) && zr.box[q][4] <= r[1] + 8 && roots.count(dsu.find(q));
					}
					if (std::getenv("WALLDBG"))
					{
						std::size_t nearLive = 0, nearLow = 0;
						for (std::size_t q = 0; q < zr.adj.size(); ++q)
							if (zr.live[q] && near(q, 15))
							{
								++nearLive;
								nearLow += zr.box[q][4] <= r[1] + 8 && !stripPolys.count(q);
							}
						std::fprintf(stderr, "  near live %zu, low non-strip %zu\n", nearLive, nearLow);
					}
					if (std::getenv("WALLDBG"))
						std::fprintf(stderr, "ramp %.0f %.0f %.0f: start %zu stripY %.1f visited %zu joined %d\n", r[0], r[1], r[2], visited.size() ? stack.size() : 0, stripY, visited.size(), joined);
					if (joined)
						++rampsJoined[zk];
				}
			}
			for (const Key& zone : zonesOf)
			{
				const double s = stripArea[zone], k = kept[zone];
				std::string notes;
				if (!files.count(zone)) notes += "no zone file; ";
				std::printf("%s\t%d,%d\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.1f\t%.1f\t%s\t%.1f\t%d\t%d\t%.1f\t%d\t%.0f\t%s\n", made->name.c_str(), zone.first, zone.second, s, k, pruned[zone], std::max(0.0, s - k - pruned[zone]), deadOther[zone], dbl[zone],
					under[zone], underAt[zone].empty() ? "-" : underAt[zone].c_str(), over[zone], rampsHere[zone], rampsJoined[zone], genOverlap[zone], comps[zone], mainComp[zone], notes.c_str());
			}
			std::fflush(stdout);
		}
	} catch (const std::exception& e) {
		std::fprintf(stderr, "knav_wall_report: %s\n", e.what());
		return 1;
	}
	return 0;
}
