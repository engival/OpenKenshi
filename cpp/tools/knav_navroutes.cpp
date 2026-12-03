// knav_navroutes: dev tool (kenshi-k16.7.340). The whole-world navmesh check's named routes: each route of a list file is planned on the cache tree's
// runtime mesh (the zone files of the zones around the start and the goal, merged as one mesh, routed by knav::planRoute as the sim routes), with
// every door open or every keyed door locked, and the result judged against what the list expects. One row per route; tools/navcheck.sh runs it
// beside knav_navcheck and tools/navcheck_report.py counts the rows (docs/formats/NAVMESH_CACHE.md "Whole-world navmesh check", "Named routes").
//   knav_navroutes TREE LIST      rows on stdout (two '#' header lines first); LIST: cpp/tests/navcheck_routes.tsv
//   knav_navroutes --header       the header lines alone
// LIST columns (tab separated, '#' lines are comments): name, doors (open | shut), expect (route | none), start x y z, goal x y z (y `-`: any height),
//   body radius (u), note.
// "reaches" = found, ends on the goal (not an approach point), within kReach u in xz and kReachY in height of it. A route row passes when its
// expectation holds: `route` reaches, `none` does not (a shut door's route that finds its way round is the failure).
#include "knav/navmesh.hpp"
#include "knav/route.hpp"
#include "kworld/coords.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include "tool_args.hpp"

namespace
{
constexpr double kReach = 6.0, kReachY = 6.0; // u: a route ends on its goal within this
constexpr int kMargin = 1; // zones around the start / goal box that are loaded
constexpr int kMaxZones = 64; // a route box larger than this many zones is not loaded
constexpr int kNodes = 32768; // the sim's query pool (MeshNavigator kClickNodes)

const char* const kHeader = "#R\tname\tdoors\texpect\tresult\tfound\tlength\tstraight\tpoints\tend_dxz\tend_dy\tstop_x\tstop_y\tstop_z\tzones\tcheck\tnote\n";

struct Route
{
	std::string name, doors, expect, note;
	double sx = 0, sy = 0, sz = 0, gx = 0, gy = 0, gz = 0, radius = 4.0;
	bool anyY = false;
};

std::vector<Route> readList(const std::string& path)
{
	std::ifstream in(path);
	if (!in)
		throw std::runtime_error("cannot read " + path);
	std::vector<Route> out;
	std::string line;
	while (std::getline(in, line))
	{
		if (line.empty() || line[0] == '#')
			continue;
		std::vector<std::string> f;
		std::stringstream ss(line);
		for (std::string cell; std::getline(ss, cell, '\t');)
			f.push_back(cell);
		if (f.size() < 10 || (f[1] != "open" && f[1] != "shut") || (f[2] != "route" && f[2] != "none"))
			throw std::runtime_error("bad route line: " + line);
		Route r;
		r.name = f[0]; r.doors = f[1]; r.expect = f[2];
		r.sx = std::atof(f[3].c_str()); r.sy = std::atof(f[4].c_str()); r.sz = std::atof(f[5].c_str());
		r.gx = std::atof(f[6].c_str()); r.anyY = f[7] == "-"; r.gy = r.anyY ? 0.0 : std::atof(f[7].c_str()); r.gz = std::atof(f[8].c_str());
		r.radius = std::atof(f[9].c_str());
		r.note = f.size() > 10 ? f[10] : "";
		out.push_back(r);
	}
	return out;
}

// the mesh of a zone rectangle, kept while the next route wants the same one
struct World
{
	std::map<std::pair<int, int>, std::string> files;
	kworld::ZoneCell lo{ -1, -1 }, hi{ -1, -1 };
	std::unique_ptr<knav::NavMesh> mesh;
	std::unique_ptr<knav::NavQuery> query;
	knav::RouteSets sets;
	bool shut = false;
	int loaded = 0;

	// the mesh over zones lo..hi (the files that exist); returns the number of zone files merged
	int open(kworld::ZoneCell a, kworld::ZoneCell b)
	{
		if (mesh && a.x == lo.x && a.z == lo.z && b.x == hi.x && b.z == hi.z)
			return loaded;
		std::vector<std::string> paths;
		for (int z = a.z; z <= b.z; ++z)
			for (int x = a.x; x <= b.x; ++x)
			{
				const auto f = files.find({ x, z });
				if (f != files.end())
					paths.push_back(f->second);
			}
		loaded = static_cast<int>(paths.size());
		query.reset();
		mesh.reset();
		sets = knav::RouteSets();
		if (paths.empty())
			return 0;
		mesh = std::make_unique<knav::NavMesh>(knav::NavMesh::load(paths, knav::configForWorldZones(a, b).window));
		query = std::make_unique<knav::NavQuery>(*mesh, kNodes);
		lo = a; hi = b; shut = false;
		return loaded;
	}

	void doors(bool wantShut)
	{
		if (!mesh || shut == wantShut)
			return;
		knav::DoorBook book;
		if (wantShut)
			for (const knav::DoorKey key : mesh->doorKeys())
				book.setState(key, knav::DoorState::Locked);
		mesh->applyDoors(book);
		shut = wantShut;
	}
};
} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_navroutes TREE LIST | --header", { "--header" });
	if (argc == 2 && std::strcmp(argv[1], "--header") == 0)
	{
		std::fputs(kHeader, stdout);
		return 0;
	}
	if (argc != 3)
	{
		std::cerr << "usage: knav_navroutes TREE LIST | --header\n";
		return 2;
	}
	namespace fs = std::filesystem;
	try
	{
		const std::vector<Route> routes = readList(argv[2]);
		World world;
		for (const fs::directory_entry& entry : fs::directory_iterator(argv[1]))
		{
			const std::string name = entry.path().filename().string();
			int x = 0, z = 0;
			if (name.rfind("zone_", 0) == 0 && name.size() > 5 && name.compare(name.size() - 5, 5, ".knav") == 0 && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2)
				world.files[{ x, z }] = entry.path().string();
		}
		std::fputs(kHeader, stdout);
		int failed = 0;
		for (const Route& r : routes)
		{
			const kworld::ZoneCell s = kworld::zoneCellOf(r.sx, r.sz), g = kworld::zoneCellOf(r.gx, r.gz);
			const kworld::ZoneCell a{ std::max(0, std::min(s.x, g.x) - kMargin), std::max(0, std::min(s.z, g.z) - kMargin) };
			const kworld::ZoneCell b{ std::min(kworld::kZoneCellsPerAxis - 1, std::max(s.x, g.x) + kMargin), std::min(kworld::kZoneCellsPerAxis - 1, std::max(s.z, g.z) + kMargin) };
			const std::string zones = std::to_string(s.x) + "," + std::to_string(s.z) + ">" + std::to_string(g.x) + "," + std::to_string(g.z);
			bool found = false, reached = false;
			double length = 0, straight = std::hypot(r.sx - r.gx, r.sz - r.gz), dxz = -1, dy = 0, stopX = 0, stopY = 0, stopZ = 0;
			std::size_t points = 0;
			std::string check;
			if ((b.x - a.x + 1) * (b.z - a.z + 1) > kMaxZones)
				check = "route box too large";
			else if (world.open(a, b) == 0)
				check = "no zone file";
			else
			{
				world.doors(r.doors == "shut");
				knav::RouteRequest req;
				req.from = { r.sx, r.sy, r.sz };
				const std::optional<knav::MeshPoint> outdoor = r.anyY ? knav::outdoorMesh(*world.query, r.gx, r.gz, std::nullopt) : std::nullopt;
				req.to = { r.gx, r.anyY ? (outdoor ? outdoor->y() : r.gy) : r.gy, r.gz };
				req.radius = r.radius;
				const knav::RoutePlan plan = knav::planRoute(*world.mesh, *world.query, world.sets, req);
				found = plan.found;
				check = std::string(plan.check);
				points = plan.points.size();
				if (found && !plan.points.empty())
				{
					for (std::size_t i = 1; i < plan.points.size(); ++i)
						length += std::hypot(plan.points[i][0] - plan.points[i - 1][0], plan.points[i][2] - plan.points[i - 1][2]);
					if (std::getenv("KNAV_ROUTE_POINTS") != nullptr) // dev aid: the route's corners, to see where a way round a shut door runs
						for (const knav::Point& p : plan.points)
							std::fprintf(stderr, "point %s %.1f %.1f %.1f\n", r.name.c_str(), p[0], p[1], p[2]);
					const knav::Point& end = plan.points.back();
					dxz = std::hypot(end[0] - r.gx, end[2] - r.gz);
					dy = r.anyY ? 0.0 : end[1] - r.gy;
					stopX = end[0]; stopY = end[1]; stopZ = end[2];
					reached = !plan.approach && dxz < kReach && std::fabs(dy) < kReachY;
				}
			}
			const bool pass = r.expect == "route" ? reached : !reached;
			failed += pass ? 0 : 1;
			if (!pass && r.expect == "route" && world.mesh)
			{
				// Dev aid: where the search closed. The partial path's last point at the route's radius and at 0, so a clearance refusal shows.
				const knav::Point from{ static_cast<float>(r.sx), static_cast<float>(r.sy), static_cast<float>(r.sz) };
				const knav::Point to{ static_cast<float>(r.gx), static_cast<float>(r.anyY ? r.sy : r.gy), static_cast<float>(r.gz) };
				const knav::Point ext{ 340.0f, r.anyY ? 1.0e5f : 340.0f, 340.0f };
				for (const double radius : { r.radius, 0.0 })
				{
					knav::TravelFilter travel;
					travel.radius = static_cast<float>(radius);
					const knav::PathResult pr = world.query->findPath(from, to, ext, travel);
					const knav::Point stop = pr.points.empty() ? knav::Point{ 0, 0, 0 } : pr.points.back();
					std::fprintf(stderr, "stop %s r=%.1f: found %d complete %d failure %d points %zu last (%.1f %.1f %.1f) to goal %.1f\n", r.name.c_str(), radius,
						pr.found ? 1 : 0, pr.complete ? 1 : 0, static_cast<int>(pr.failure), pr.points.size(), stop[0], stop[1], stop[2],
						std::hypot(stop[0] - r.gx, stop[2] - r.gz));
				}
			}
			std::printf("R\t%s\t%s\t%s\t%s\t%d\t%.1f\t%.1f\t%zu\t%.1f\t%.1f\t%.1f\t%.1f\t%.1f\t%s\t%s\t%s\n", r.name.c_str(), r.doors.c_str(), r.expect.c_str(), pass ? "pass" : "FAIL",
				found ? 1 : 0, length, straight, points, dxz, dy, stopX, stopY, stopZ, zones.c_str(), check.c_str(), r.note.c_str());
			std::fflush(stdout);
		}
		std::fprintf(stderr, "knav_navroutes: %zu routes, %d failed\n", routes.size(), failed);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_navroutes: " << e.what() << "\n";
		return 1;
	}
}
