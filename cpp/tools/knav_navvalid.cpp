// knav_navvalid: dev tool (kenshi-k16.7.457; docs/reference/NAV_VALIDATION.md levels 0-2). Rule-based navmesh validation of the towns named on
// the command line, on the runtime mesh of a nav cache tree (the zone files around the town, merged as one mesh, as knav_navroutes loads it).
//   knav_navvalid TREE REVIEWED GENERATED KNOWN TOWN_ID...     rows on stdout, the summary per level too; exit 1 on a failure not in KNOWN
//   knav_navvalid --header                                      the header lines alone
// REVIEWED: cpp/tests/nav_towns.tsv (enclosed per town; '#' lines before the header). GENERATED: tools/nav_towns.py's output (gates, buildings).
// KNOWN: cpp/tests/nav_known_failures.tsv: key, bead (or `kenshi-bug`), note; key = level:rule:town_id:from:to:doors; a key ending in `*` lists
// every case that starts with it (one row for a town's cases of one cause).
// Every route is planned as the sim plans one (knav::planRoute, body radius 4 u); "reaches" is as in knav_navroutes. A source's floods are the
// planned routes to every target of its level (a town's few dozen doors; the 4 u clearance search is the sim's own, not a plain component label).
// Points: a building door is the centre of its mesh door polygons (key = doorKey("<placement>#<index>")); a gate's in / out point is the
// door polygons' centre -/+ kGateStep along the slab normal (the generated row's origin is only a fallback: not the slab centre), snapped to the mesh within kSnap in xz.
// Levels:
//   (a gate the generated row marks `nodoor` has no door list: no door_on_mesh, snap or reach case, and its town skips the outside-in sealing rules; kenshi-k16.7.478)
//   0 mesh: edge_two_way (every Detour link of a polygon has its mirror in the neighbour), door_on_mesh (every door key of the town has polygons),
//     sea_ground_flat (a ground polygon, no top / interior / door, with every corner over water has every corner at the water level +- 0.25; one case per tile,
//     needs the heightmap under KENSHI_DATA, skipped without; kenshi-k16.7.526)
//   1 reach, doors open: gate_point_snap, gate_out_reaches_door (from each gate's outside point to every building door), gate_wall_walk (the wall tops either side
//     of a gate join over it)
//   2 sealing, the town's gates shut (Locked as knav_navroutes shuts a door; building doors open): door_to_door (every building door to every
//     other), and for enclosed=yes towns only: door_to_gate_out and gate_out_to_door must NOT reach (the outside-in flood), skipped for an inner gate (generated `inner`).
// KNAV_NAVVALID_SHIPPED=1 (kenshi-k16.7.478): the same rules on the shipped navtiles in place of the tree's mesh (dev diagnosis of a seal: does the original seal too?).
//   The tree still supplies the door keys: a shipped door face (faceData 4 / 5) takes the key of the nearest door centre of the tree's mesh within 25 u (xz, 15 u in height).
// Not run (the generated row has no data for them): interactable use points, floors and roofs, wall tops, locked building doors; the slope and
// collision-body rules and zone seam / determinism rules of level 0 need the bake's inputs.
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "knav/route.hpp"
#include "kworld/collision.hpp"
#include "kworld/coords.hpp"
#include "kworld/heightmap.hpp"
#include "knav/travel.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>
#include "tool_args.hpp"

namespace
{
constexpr double kBody = 4.0, kReach = 6.0, kReachY = 6.0, kSnap = 12.0, kGateStep = 10.0;
constexpr double kWallLo = 10.0, kWallTopSpan = 400.0, kWallStep = 8.0, kWallReach = 240.0, kWallLevel = 12.0, kWallAcross = 14.0, kWingNear = 30.0, kWalkDetour = 1.6, kWalkSlack = 40.0;
// a wall top's farthest sample can sit at the tip of a top narrower than the body: the route ends where the 4 u body fits, up to kBody short of it,
// on top of kReach's own slack (kenshi-k16.7.527: 9 ours-only sides ended 6.1 - 8.8 u short; the shipped navtiles end 6.2 - 6.3 u short at such tips)
constexpr double kTipReach = kReach + kBody;
constexpr int kNodes = 32768;
const char* const kHeader = "#F\tstatus\tlevel\trule\ttown\tfrom\tto\tdoors\tresult\tx\ty\tz\tnote\n#S\tlevel\trule\ttown\tcases\tfailed\tnote\n";

using Row = std::map<std::string, std::string>;

std::vector<std::string> split(const std::string& s, char sep)
{
	std::vector<std::string> out;
	std::stringstream ss(s);
	for (std::string cell; std::getline(ss, cell, sep);)
		out.push_back(cell);
	if (!s.empty() && s.back() == sep)
		out.emplace_back();
	return out;
}

// the rows of a TSV with a header line (the first line not starting with '#'), by column name
std::vector<Row> readTsv(const std::string& path)
{
	std::ifstream in(path);
	if (!in)
		throw std::runtime_error("cannot read " + path);
	std::vector<Row> out;
	std::vector<std::string> head;
	for (std::string line; std::getline(in, line);)
	{
		if (line.empty() || line[0] == '#')
			continue;
		const std::vector<std::string> f = split(line, '\t');
		if (head.empty()) { head = f; continue; }
		Row r;
		for (std::size_t i = 0; i < head.size(); ++i)
			r[head[i]] = i < f.size() ? f[i] : "";
		out.push_back(r);
	}
	return out;
}

struct Pt { double x = 0, y = 0, z = 0; bool ok = false; };
struct Target { std::string name; Pt at; knav::DoorKey door = 0; };
struct Case
{
	int level; std::string rule, from, to, doors, result, note;
	double x, y, z;
};

struct Mesh
{
	std::unique_ptr<knav::NavMesh> mesh;
	std::unique_ptr<knav::NavQuery> query;
	knav::RouteSets sets;
};

std::vector<std::string> zoneFiles(const std::string& tree, kworld::ZoneCell a, kworld::ZoneCell b)
{
	std::vector<std::string> out;
	for (const auto& entry : std::filesystem::directory_iterator(tree))
	{
		const std::string name = entry.path().filename().string();
		int x = 0, z = 0;
		if (name.rfind("zone_", 0) == 0 && name.size() > 5 && name.compare(name.size() - 5, 5, ".knav") == 0 && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2
			&& x >= a.x && x <= b.x && z >= a.z && z <= b.z)
			out.push_back(entry.path().string());
	}
	std::sort(out.begin(), out.end());
	return out;
}

bool parseXZ(const std::string& s, double& x, double& z) { return std::sscanf(s.c_str(), "%lf,%lf", &x, &z) == 2; }

struct Town
{
	std::string id, name, enclosed;
	std::vector<Target> gateIn, gateOut, buildings;
	std::vector<knav::DoorKey> gateKeys;
	std::vector<std::string> gateNames;
	std::vector<bool> gateNoDoor; // the generated `nodoor` flag: the gate record has no door list, so nothing can be shut or keyed (kenshi-k16.7.478)
	std::vector<bool> gateInner; // the generated `inner` flag: the out point lies inside the wall ring, so the sealing rules skip the gate (kenshi-k16.7.471)
	std::vector<std::pair<double, double>> xz;
};

std::string keyName(const Case& c, const std::string& town)
{
	return std::to_string(c.level) + ":" + c.rule + ":" + town + ":" + c.from + ":" + c.to + ":" + c.doors;
}
} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_navvalid TREE REVIEWED GENERATED KNOWN TOWN_ID... | --header", { "--header" });
	if (argc == 2 && std::string(argv[1]) == "--header")
	{
		std::fputs(kHeader, stdout);
		return 0;
	}
	std::unique_ptr<kworld::Heightmap> terrain; // the sea-plane rule's floor; none = the rule is skipped (a fixture tree has no game data)
	try { terrain = std::make_unique<kworld::Heightmap>(kworld::Heightmap::open(std::string(KENSHI_DATA) + "/newland/land/fullmap.tif")); }
	catch (const std::exception& e) { std::fprintf(stderr, "knav_navvalid: no heightmap, sea_ground_flat skipped: %s\n", e.what()); }
	if (argc < 6)
	{
		std::cerr << "usage: knav_navvalid TREE REVIEWED GENERATED KNOWN TOWN_ID... | --header\n";
		return 2;
	}
	try
	{
		const std::string tree = argv[1];
		std::map<std::string, Row> reviewed, generated;
		for (const Row& r : readTsv(argv[2])) reviewed[r.at("town_id")] = r;
		for (const Row& r : readTsv(argv[3])) generated[r.at("town_id")] = r;
		std::map<std::string, std::string> known; // key -> bead
		{
			std::ifstream in(argv[4]);
			for (std::string line; std::getline(in, line);)
			{
				const std::vector<std::string> f = split(line, '\t');
				if (!line.empty() && line[0] != '#' && f[0] != "key") known[f[0]] = f.size() > 1 ? f[1] : "";
			}
		}
		std::set<std::string> seen;
		int unlisted = 0;
		std::fputs(kHeader, stdout);
		for (int ti = 5; ti < argc; ++ti)
		{
			const std::string id = argv[ti];
			try
			{
			if (!reviewed.count(id) || !generated.count(id))
				throw std::runtime_error("town " + id + " is not in both the reviewed and the generated file");
			const Row& g = generated[id];
			Town town;
			town.id = id; town.name = g.at("name"); town.enclosed = reviewed[id].at("enclosed");
			std::vector<Case> cases;
			std::map<std::pair<int, std::string>, std::pair<int, int>> tally; // (level, rule) -> cases, failed
			auto fail = [&](const Case& c) { cases.push_back(c); };
			auto count = [&](int level, const std::string& rule, bool failed) { auto& t = tally[{ level, rule }]; t.first++; t.second += failed ? 1 : 0; };

			for (const std::string& gate : split(g.at("gates"), ';'))
			{
				const std::vector<std::string> f = split(gate.substr(gate.find_first_not_of(' '), gate.find_last_not_of(' ') + 1 - gate.find_first_not_of(' ')), '|'); // the list is joined with ' ; ': trim both sides, or the last field of a middle gate never matches
				if (f.size() < 5) continue;
				Target in, out;
				in.name = f[0] + "/in"; out.name = f[0] + "/out";
				parseXZ(f[3], in.at.x, in.at.z); parseXZ(f[4], out.at.x, out.at.z);
				town.gateIn.push_back(in); town.gateOut.push_back(out);
				town.gateKeys.push_back(kworld::doorKey(f[0] + "#0"));
				town.gateNames.push_back(f[0]);
				town.gateInner.push_back(f.size() > 7 && f[7] == "inner");
				town.gateNoDoor.push_back(f.size() > 8 && f[8] == "nodoor");
				town.xz.push_back({ in.at.x, in.at.z }); town.xz.push_back({ out.at.x, out.at.z });
			}
			for (const std::string& b : split(g.at("buildings"), ';'))
			{
				const std::vector<std::string> f = split(b[0] == ' ' ? b.substr(1) : b, '|');
				if (f.size() < 4) continue;
				Target t;
				t.name = f[0];
				parseXZ(f[2], t.at.x, t.at.z);
				t.door = kworld::doorKey(f[0] + "#0");
				town.buildings.push_back(t);
				town.xz.push_back({ t.at.x, t.at.z });
			}
			double minX = 1e18, maxX = -1e18, minZ = 1e18, maxZ = -1e18;
			for (const auto& p : town.xz) { minX = std::min(minX, p.first); maxX = std::max(maxX, p.first); minZ = std::min(minZ, p.second); maxZ = std::max(maxZ, p.second); }
			const kworld::ZoneCell lo = kworld::zoneCellOf(minX, minZ), hi = kworld::zoneCellOf(maxX, maxZ);
			const kworld::ZoneCell a{ std::max(0, std::min(lo.x, hi.x) - 1), std::max(0, std::min(lo.z, hi.z) - 1) };
			const kworld::ZoneCell b{ std::min(kworld::kZoneCellsPerAxis - 1, std::max(lo.x, hi.x) + 1), std::min(kworld::kZoneCellsPerAxis - 1, std::max(lo.z, hi.z) + 1) };
			const std::vector<std::string> files = zoneFiles(tree, a, b);
			if (files.empty())
				throw std::runtime_error("no zone file of " + town.name + " in " + tree);
			Mesh m;
			m.mesh = std::make_unique<knav::NavMesh>(knav::NavMesh::load(files, knav::configForWorldZones(a, b).window));
			if (std::getenv("KNAV_NAVVALID_SHIPPED"))
			{
				std::vector<std::pair<knav::DoorKey, knav::Point>> centres;
				for (const knav::DoorKey k : m.mesh->doorKeys())
				{
					knav::Point c;
					if (m.mesh->doorCentre(k, c)) centres.push_back({ k, c });
				}
				std::vector<knav::native::Mesh> shipped;
				for (int j = a.z - 1; j <= b.z + 1; ++j)
					for (int i = a.x - 1; i <= b.x + 1; ++i)
						for (knav::native::Mesh& sm : knav::native::loadTile(knav::native::navtilesDir(KENSHI_DATA), i, j))
							shipped.push_back(std::move(sm));
				for (knav::native::Mesh& sm : shipped)
					for (knav::native::Face& face : sm.faces)
					{
						if (face.data != 4 && face.data != 5) continue;
						double cx = 0, cy = 0, cz = 0;
						for (std::uint32_t e = face.startEdge; e < face.startEdge + face.numEdges; ++e)
						{
							const auto& v = sm.vertices[sm.edges[e].a];
							cx += v[0] / face.numEdges; cy += v[1] / face.numEdges; cz += v[2] / face.numEdges;
						}
						double best = 25.0 * 25.0;
						for (const auto& [k, c] : centres)
						{
							const double d = (c[0] - cx) * (c[0] - cx) + (c[2] - cz) * (c[2] - cz);
							if (d < best && std::fabs(c[1] - cy) <= 15.0) { best = d; face.door = k; }
						}
					}
				const knav::NavConfig config = knav::configForWorldZones(a, b);
				std::vector<knav::TileCoord> coords;
				for (int z = config.window.z0; z <= config.window.z1; ++z)
					for (int x = config.window.x0; x <= config.window.x1; ++x)
						coords.push_back({ x, z });
				m.mesh = std::make_unique<knav::NavMesh>(knav::NavMesh::fromTiles(config, knav::nativeTiles(config, shipped, coords)));
			}
			m.query = std::make_unique<knav::NavQuery>(*m.mesh, kNodes);
			const knav::NavMesh& mesh = *m.mesh;
			std::fprintf(stderr, "knav_navvalid: %s: %zu zone files (%d,%d..%d,%d), %zu polygons, %zu gates, %zu buildings\n", town.name.c_str(), files.size(), a.x, a.z, b.x, b.z,
				mesh.polyCount(), town.gateKeys.size(), town.buildings.size());

			// Level 0: every link has its mirror
			const dtNavMesh& dt = mesh.detour();
			for (int ti2 = 0; ti2 < dt.getMaxTiles(); ++ti2)
			{
				const dtMeshTile* tile = dt.getTile(ti2);
				if (!tile || !tile->header) continue;
				for (int p = 0; p < tile->header->polyCount; ++p)
				{
					const dtPoly& poly = tile->polys[p];
					if (poly.getType() != DT_POLYTYPE_GROUND) continue;
					const dtPolyRef self = dt.getPolyRefBase(tile) | static_cast<dtPolyRef>(p);
					for (unsigned k = poly.firstLink; k != DT_NULL_LINK; k = tile->links[k].next)
					{
						const dtPolyRef other = tile->links[k].ref;
						const dtMeshTile* ot = nullptr; const dtPoly* op = nullptr;
						if (dt.getTileAndPolyByRef(other, &ot, &op) != DT_SUCCESS || !op || op->getType() != DT_POLYTYPE_GROUND) continue;
						bool mirrored = false;
						for (unsigned j = op->firstLink; j != DT_NULL_LINK && !mirrored; j = ot->links[j].next)
							mirrored = ot->links[j].ref == self;
						count(0, "edge_two_way", !mirrored);
						if (!mirrored)
						{
							float cx = 0, cy = 0, cz = 0;
							for (int v = 0; v < poly.vertCount; ++v) { cx += tile->verts[poly.verts[v] * 3] / poly.vertCount; cy += tile->verts[poly.verts[v] * 3 + 1] / poly.vertCount; cz += tile->verts[poly.verts[v] * 3 + 2] / poly.vertCount; }
							char buf[64]; std::snprintf(buf, sizeof buf, "tile %d,%d poly %d", tile->header->x, tile->header->y, p);
							fail({ 0, "edge_two_way", buf, "", "-", "one-way link", "", cx, cy, cz });
						}
					}
				}
			}

			// Level 0: the ground over water is the sea plane (the ground's height is max(plane, terrain) by construction). One case per town: the
			// polygons off the plane, the tiles they lie in, the first one's place.
			if (terrain)
			{
				const double water = knav::NavConfig{}.waterLevel;
				int bad = 0, badTiles = 0;
				float fx = 0, fy = 0, fz = 0;
				for (int ti2 = 0; ti2 < dt.getMaxTiles(); ++ti2)
				{
					const dtMeshTile* tile = dt.getTile(ti2);
					if (!tile || !tile->header) continue;
					int inTile = 0;
					for (int p = 0; p < tile->header->polyCount; ++p)
					{
						const dtPoly& poly = tile->polys[p];
						if (poly.getType() != DT_POLYTYPE_GROUND || (poly.flags & (knav::kTopFlag | knav::kInteriorFlag)) || poly.getArea() == static_cast<unsigned>(knav::Area::DoorOpen)) continue;
						bool wet = true, flat = true;
						for (int v = 0; v < poly.vertCount && wet; ++v)
						{
							const float* c = &tile->verts[poly.verts[v] * 3];
							wet = terrain->height(c[0], c[2]) < water;
							flat = flat && std::fabs(c[1] - water) <= 0.25;
						}
						if (!wet) continue;
						count(0, "sea_ground_flat", !flat);
						if (flat) continue;
						if (bad++ == 0)
						{
							const float* c = &tile->verts[poly.verts[0] * 3];
							fx = c[0]; fy = c[1]; fz = c[2];
						}
						inTile++;
					}
					badTiles += inTile > 0;
				}
				if (bad)
					fail({ 0, "sea_ground_flat", "town window", "", "-", std::to_string(bad) + " ground polygon(s) over water off the plane, in " + std::to_string(badTiles) + " tile(s); first corner here", "", fx, fy, fz });
			}

			// door points; gate in / out snapped to the mesh
			std::set<knav::DoorKey> onMesh;
			for (const knav::DoorKey k : mesh.doorKeys()) onMesh.insert(k);
			for (std::size_t i = 0; i < town.buildings.size(); ++i)
			{
				Target& t = town.buildings[i];
				knav::Point c;
				const bool has = onMesh.count(t.door) && mesh.doorCentre(t.door, c);
				count(0, "door_on_mesh", !has);
				if (has) t.at = { c[0], c[1], c[2], true };
				else fail({ 0, "door_on_mesh", t.name, "", "-", "no door polygons", "", t.at.x, 0, t.at.z });
			}
			bool unshut = false; // a gate with no door: the town cannot be shut, so its outside-in sealing is not a rule
			for (std::size_t i = 0; i < town.gateKeys.size(); ++i)
			{
				unshut = unshut || town.gateNoDoor[i];
				if (!town.gateNoDoor[i]) count(0, "door_on_mesh", !onMesh.count(town.gateKeys[i]));
			}
			for (std::size_t i = 0; i < town.gateKeys.size(); ++i)
				if (!town.gateNoDoor[i] && !onMesh.count(town.gateKeys[i]))
					fail({ 0, "door_on_mesh", town.gateNames[i], "", "-", "no door polygons", "", town.gateIn[i].at.x, 0, town.gateIn[i].at.z });
			// a gate's in / out point stands kGateStep either side of the door polygons' centre, along the slab normal (the direction the generated row gives):
			// the generated origin is not the slab centre (Squin's gates: 97 and 119 u from the door polygons, kenshi-k16.7.461)
			for (std::size_t i = 0; i < town.gateKeys.size(); ++i)
			{
				knav::Point c;
				knav::NavMesh::DoorFootprint fp;
				if (!onMesh.count(town.gateKeys[i]) || !mesh.doorCentre(town.gateKeys[i], c, &fp)) continue;
				double nx = fp.axisZ, nz = -fp.axisX;
				if (nx * (town.gateOut[i].at.x - town.gateIn[i].at.x) + nz * (town.gateOut[i].at.z - town.gateIn[i].at.z) < 0) { nx = -nx; nz = -nz; }
				town.gateIn[i].at.x = c[0] - nx * kGateStep; town.gateIn[i].at.z = c[2] - nz * kGateStep;
				town.gateOut[i].at.x = c[0] + nx * kGateStep; town.gateOut[i].at.z = c[2] + nz * kGateStep;
			}
			for (auto* list : { &town.gateIn, &town.gateOut })
				for (std::size_t gi = 0; gi < list->size(); ++gi)
				{
					Target& t = (*list)[gi];
					if (town.gateNoDoor[gi]) continue;
					knav::Point p;
					const bool snapped = m.query->nearestPointXZ({ static_cast<float>(t.at.x), 0.0f, static_cast<float>(t.at.z) }, static_cast<float>(kSnap), p)
						&& std::hypot(p[0] - t.at.x, p[2] - t.at.z) <= kSnap;
					count(1, "gate_point_snap", !snapped);
					if (snapped) t.at = { p[0], p[1], p[2], true };
					else fail({ 1, "gate_point_snap", t.name, "", "open", "no mesh within snap", "", t.at.x, 0, t.at.z });
				}

			auto setGates = [&](bool shut)
			{
				knav::DoorBook book;
				if (shut)
					for (const knav::DoorKey k : town.gateKeys) book.setState(k, knav::DoorState::Locked);
				m.mesh->applyDoors(book);
			};
			// a route: reached = found, ends on the goal; `check` says why not
			auto route = [&](const Pt& from, const Pt& to, std::string& check)
			{
				knav::RouteRequest req;
				req.from = { from.x, from.y, from.z };
				req.to = { to.x, to.y, to.z };
				req.radius = kBody;
				const knav::RoutePlan plan = knav::planRoute(*m.mesh, *m.query, m.sets, req);
				check = std::string(plan.check);
				if (std::getenv("KNAV_ROUTE_POINTS") != nullptr)
					std::fprintf(stderr, "plan %.0f,%.0f>%.0f,%.0f found %d approach %d check '%s' points %zu end %.1f %.1f %.1f goal y %.1f\n", from.x, from.z, to.x, to.z, plan.found ? 1 : 0, plan.approach ? 1 : 0, check.c_str(), plan.points.size(),
						plan.points.empty() ? 0.0f : plan.points.back()[0], plan.points.empty() ? 0.0f : plan.points.back()[1], plan.points.empty() ? 0.0f : plan.points.back()[2], to.y);
				if (!plan.found || plan.points.empty()) return false;
				if (std::getenv("KNAV_ROUTE_POINTS") != nullptr) // dev aid: the corners of every found route (stderr)
					for (const knav::Point& p : plan.points)
						std::fprintf(stderr, "point %.0f,%.0f>%.0f,%.0f %.1f %.1f %.1f\n", from.x, from.z, to.x, to.z, p[0], p[1], p[2]);
				const knav::Point& end = plan.points.back();
				return std::hypot(end[0] - to.x, end[2] - to.z) < kReach && std::fabs(end[1] - to.y) < kReachY;
			};
			auto expect = [&](int level, const std::string& rule, const Target& from, const Target& to, const char* doors, bool wantReach)
			{
				if (!from.at.ok || !to.at.ok) return; // its own level 0 / 1 case already
				std::string check;
				const bool reached = route(from.at, to.at, check);
				const bool bad = reached != wantReach;
				count(level, rule, bad);
				if (bad)
					fail({ level, rule, from.name, to.name, doors, wantReach ? "no route: " + (check.empty() ? "stops short" : check) : "reaches", "", to.at.x, to.at.y, to.at.z });
			};

			setGates(false);
			for (std::size_t gi = 0; gi < town.gateOut.size(); ++gi)
				for (const Target& d : town.buildings)
					if (!town.gateNoDoor[gi]) expect(1, "gate_out_reaches_door", town.gateOut[gi], d, "open", true);
			// Level 1, from the ground up: the wall walk reaches a gate's wings and runs on (kenshi-k16.7.474, the Defensive Gate III at Dust King Tower: its wing
			// tops had no faces and the walk stopped 90 - 170 u short of the gate). Along the door slab, either side of the door polygons' centre, the mesh points
			// that are top faces (kTopFlag) at least kWallLo above the door floor (each side, every kWallStep u out to kWallReach) are that side's wall top. A side with a wall top
			// within reach must have one within kWingNear of the slab's end (the wing), and the first must join the farthest one at its level over a route no
			// longer than kWalkDetour times the straight way plus kWalkSlack. A side with no wall top within reach has no wall walk: no case.
			for (std::size_t i = 0; i < town.gateKeys.size(); ++i)
			{
				knav::Point c;
				knav::NavMesh::DoorFootprint fp;
				if (!onMesh.count(town.gateKeys[i]) || !mesh.doorCentre(town.gateKeys[i], c, &fp)) continue;
				struct Walk { knav::PolyLoc first, last; double firstAt = 0.0; bool any = false; } walk[2];
				for (int side = 0; side < 2; ++side)
					for (double d = kWallStep; d <= kWallReach; d += kWallStep)
					{
						const double sign = side == 0 ? -1.0 : 1.0;
						const knav::Point at{ static_cast<float>(c[0] + fp.axisX * d * sign), c[1] + static_cast<float>(kWallLo), static_cast<float>(c[2] + fp.axisZ * d * sign) };
						// the wall's own top: a polygon the bake tagged kTopFlag (not interior), at least kWallLo above the door floor, no upper bound on the height
						knav::PolyLoc hit;
						const bool found = m.query->locateWhere(at, { static_cast<float>(kWallAcross), static_cast<float>(kWallTopSpan), static_cast<float>(kWallAcross) }, [&](knav::PolyLoc& loc)
						{
							const dtMeshTile* tile = dt.getTileAt(loc.tileX, loc.tileZ, 0);
							if (!tile || loc.point[1] < c[1] + kWallLo) return false;
							const unsigned short flags = tile->polys[loc.poly].flags;
							return (flags & knav::kTopFlag) != 0 && (flags & knav::kInteriorFlag) == 0;
						}, hit);
						if (!found) continue;
						Walk& w = walk[side];
						if (!w.any) { w.first = hit; w.firstAt = d; w.any = true; }
						else if (std::fabs(hit.point[1] - w.first.point[1]) <= kWallLevel) w.last = hit;
					}
				if (!walk[0].any || !walk[1].any) continue; // a wall walk on one side only is no wall walk across the gate
				for (int side = 0; side < 2; ++side)
				{
					const double sign = side == 0 ? -1.0 : 1.0;
					const knav::PolyLoc& first = walk[side].first;
					const knav::PolyLoc& last = walk[side].last;
					const double firstAt = walk[side].firstAt;
					const char* const sideName = side == 0 ? "-" : "+";
					const bool near = firstAt <= fp.halfLong + kWingNear;
					double length = 0.0, straight = 0.0;
					bool reached = true;
					if (near && last.point[1] != 0.0f)
					{
						straight = std::hypot(first.point[0] - last.point[0], first.point[2] - last.point[2]);
						knav::RouteRequest req;
						req.from = { first.point[0], first.point[1], first.point[2] };
						req.to = { last.point[0], last.point[1], last.point[2] };
						req.radius = kBody;
						const knav::RoutePlan plan = knav::planRoute(*m.mesh, *m.query, m.sets, req);
						for (std::size_t k = 1; k < plan.points.size(); ++k)
							length += std::hypot(plan.points[k][0] - plan.points[k - 1][0], plan.points[k][2] - plan.points[k - 1][2]);
						reached = plan.found && !plan.points.empty() && std::hypot(plan.points.back()[0] - last.point[0], plan.points.back()[2] - last.point[2]) < kTipReach;
						if (std::getenv("KNAV_ROUTE_POINTS") != nullptr)
							for (const knav::Point& q : plan.points)
								std::fprintf(stderr, "wallpoint %s %s %.1f %.1f %.1f\n", town.gateNames[i].c_str(), sideName, q[0], q[1], q[2]);
					}
					const bool bad = !near || !reached || length > kWalkDetour * straight + kWalkSlack;
					if (std::getenv("KNAV_ROUTE_POINTS") != nullptr) // dev aid: what the wall walk measured
						std::fprintf(stderr, "wallwalk %s %s centre %.1f %.1f %.1f axis %.3f %.3f half %.1f first %.1f %.1f %.1f at %.0f last %.1f %.1f %.1f reached %d length %.0f\n", town.gateNames[i].c_str(), sideName,
							c[0], c[1], c[2], fp.axisX, fp.axisZ, fp.halfLong, first.point[0], first.point[1], first.point[2], firstAt, last.point[0], last.point[1], last.point[2], reached ? 1 : 0, length);
					count(1, "gate_wall_walk", bad);
					if (bad)
					{
						char note[120];
						if (!near) std::snprintf(note, sizeof note, "no wall top within %.0f u of the slab end: the first is %.0f u out", kWingNear, firstAt - fp.halfLong);
						else if (!reached) std::snprintf(note, sizeof note, "no route along %.0f u of wall top", straight);
						else std::snprintf(note, sizeof note, "walk %.0f u for %.0f u of wall top", length, straight);
						fail({ 1, "gate_wall_walk", town.gateNames[i], sideName, "open", note, "", c[0] + fp.axisX * firstAt * sign, first.point[1], c[2] + fp.axisZ * firstAt * sign });
					}
				}
			}

			setGates(true);
			for (const Target& d : town.buildings)
				for (const Target& e : town.buildings)
					if (d.name != e.name) expect(2, "door_to_door", d, e, "gates_shut", true);
			if (town.enclosed == "yes" && !unshut)
				for (size_t gi = 0; gi < town.gateOut.size(); ++gi)
					for (const Target& d : town.buildings)
					{
						if (town.gateInner[gi]) continue;
						const Target& o = town.gateOut[gi];
						expect(2, "door_to_gate_out", d, o, "gates_shut", false);
						expect(2, "gate_out_to_door", o, d, "gates_shut", false);
					}
			setGates(false);

			std::sort(cases.begin(), cases.end(), [](const Case& l, const Case& r) { return std::tie(l.level, l.rule, l.from, l.to) < std::tie(r.level, r.rule, r.from, r.to); });
			for (const Case& c : cases)
			{
				const std::string key = keyName(c, id);
				std::string hit = known.count(key) != 0 ? key : "";
				for (const auto& [k, ref] : known)
					if (hit.empty() && k.size() > 1 && k.back() == '*' && key.compare(0, k.size() - 1, k, 0, k.size() - 1) == 0) hit = k;
				const bool listed = !hit.empty();
				seen.insert(hit.empty() ? key : hit);
				unlisted += listed ? 0 : 1;
				std::printf("F\t%s\t%d\t%s\t%s\t%s\t%s\t%s\t%s\t%.1f\t%.1f\t%.1f\t%s\n", listed ? "known" : "NEW", c.level, c.rule.c_str(), id.c_str(), c.from.c_str(), c.to.c_str(),
					c.doors.c_str(), c.result.c_str(), c.x, c.y, c.z, listed ? known[hit].c_str() : "");
			}
			for (const auto& [lr, t] : tally)
				std::printf("S\t%d\t%s\t%s\t%d\t%d\t\n", lr.first, lr.second.c_str(), id.c_str(), t.first, t.second);
			for (const auto& [key, ref] : known)
				if (key.find(":" + id + ":") != std::string::npos && !seen.count(key))
					std::printf("F\tFIXED\t-\t-\t%s\t-\t-\t-\tlisted case now passes: remove the row\t0\t0\t0\t%s\n", id.c_str(), key.c_str());
				} catch (const std::exception& e) {
				// one town the validator cannot run is a row, not the end of the run (kenshi-k16.7.488)
				std::fflush(stdout);
				std::fprintf(stderr, "knav_navvalid: town %s: %s\n", id.c_str(), e.what());
				std::printf("F\tNEW\t-\ttown_error\t%s\t-\t-\t-\t%s\t0\t0\t0\t\n", id.c_str(), e.what());
				++unlisted;
			}
		}
		std::fprintf(stderr, "knav_navvalid: %d failed cases not in the known list\n", unlisted);
		return unlisted != 0 ? 1 : 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_navvalid: " << e.what() << "\n";
		return 2;
	}
}
