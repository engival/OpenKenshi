// knav_route_ship: dev tool (kenshi-k16.8.56). The same start -> goal routed on our runtime mesh (openNative: the shared cache, rebaked where stale)
// and on the shipped navtiles through nativeTiles (the original's own mesh, no stale check): found, polygon path length, search nodes.
//   knav_route_ship RADIUS SX SZ GX GZ [SX SZ GX GZ ...]      env KENSHI_NAV_CACHE_SHARED for the cache
#include "ksim/nav/navigator.hpp"

#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "knav/route.hpp"
#include "kworld/coords.hpp"
#include "kworld/loadorder.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <vector>
#include "tool_args.hpp"

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace
{

void report(const char* side, const knav::NavMesh& mesh, double radius, double sx, double sz, double gx, double gz)
{
	const knav::NavQuery query(mesh, 32768);
	knav::RouteSets sets;
	knav::RouteRequest request;
	const knav::Point s{ static_cast<float>(sx), 0.0f, static_cast<float>(sz) };
	knav::Point nearest;
	if (!query.nearestPointXZ(s, 20.0f, nearest))
	{
		std::printf("  %-7s start off mesh\n", side);
		return;
	}
	request.from = { sx, nearest[1], sz };
	const std::optional<knav::MeshPoint> goal = knav::outdoorMesh(query, gx, gz, std::nullopt); // a 2D goal: the outdoor rule
	if (!goal)
	{
		std::printf("  %-7s goal off mesh\n", side);
		return;
	}
	request.to = { gx, goal->y(), gz };
	request.radius = radius;
	const knav::RoutePlan plan = knav::planRoute(mesh, query, sets, request);
	double len = 0.0;
	for (std::size_t i = 1; i < plan.points.size(); ++i)
		len += std::hypot(plan.points[i][0] - plan.points[i - 1][0], plan.points[i][2] - plan.points[i - 1][2]);
	std::printf("  %-7s found %d  %zu pts  %.0f u  clearanceNodes %llu  %s\n", side, plan.found ? 1 : 0, plan.points.size(), len,
		static_cast<unsigned long long>(plan.clearanceNodes), plan.found ? "" : std::string(plan.check).c_str());
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_route_ship RADIUS SX SZ GX GZ [SX SZ GX GZ ...]");
	if (argc < 6 || (argc - 2) % 4 != 0)
	{
		std::fputs("usage: knav_route_ship RADIUS SX SZ GX GZ [...]\n", stderr);
		return 2;
	}
	try
	{
		const double radius = std::atof(argv[1]);
		for (int a = 2; a + 3 < argc; a += 4)
		{
			const double sx = std::atof(argv[a]), sz = std::atof(argv[a + 1]), gx = std::atof(argv[a + 2]), gz = std::atof(argv[a + 3]);
			const kworld::ZoneCell c0 = kworld::zoneCellOf(std::min(sx, gx), std::min(sz, gz)), c1 = kworld::zoneCellOf(std::max(sx, gx), std::max(sz, gz));
			const kworld::ZoneCell lo{ c0.x - 1, c0.z - 1 }, hi{ c1.x + 1, c1.z + 1 };
			std::printf("route (%.0f, %.0f) -> (%.0f, %.0f) r %.1f, zones %d,%d..%d,%d\n", sx, sz, gx, gz, radius, lo.x, lo.z, hi.x, hi.z);
			std::vector<kworld::ZoneCell> zones;
			for (int z = lo.z; z <= hi.z; ++z)
				for (int x = lo.x; x <= hi.x; ++x)
					zones.push_back({ x, z });
			ksim::NativeCacheOptions cache;
			cache.worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));
			const auto ours = ksim::MeshNavigator::openNative(KENSHI_DATA, zones, {}, nullptr, cache);
			report("ours", ours->mesh(), radius, sx, sz, gx, gz);

			const knav::NavConfig config = knav::configForWorldZones(lo, hi);
			std::vector<knav::TileCoord> coords;
			for (int z = config.window.z0; z <= config.window.z1; ++z)
				for (int x = config.window.x0; x <= config.window.x1; ++x)
					coords.push_back({ x, z });
			std::vector<knav::native::Mesh> meshes;
			for (const kworld::ZoneCell& zone : zones)
				for (knav::native::Mesh& m : knav::native::loadTile(knav::native::navtilesDir(KENSHI_DATA), zone.x, zone.z))
					if (!m.interior())
						meshes.push_back(std::move(m));
			const knav::NavMesh ship = knav::NavMesh::fromTiles(config, knav::nativeTiles(config, meshes, coords));
			report("shipped", ship, radius, sx, sz, gx, gz);
		}
	} catch (const std::exception& e) {
		std::fprintf(stderr, "knav_route_ship: %s\n", e.what());
		return 1;
	}
	return 0;
}
