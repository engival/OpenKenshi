// Positions 4 (kenshi-k16.7.400; docs/ARCHITECTURE.md "Positions: the navmesh is the world"): MeshPoint / WorldPoint, the one 3D conversion
// (toMesh, within a named reach), the one outdoor rule (outdoorMesh), and the three height-less rules gone:
//  - the walker's own level is no goal's height: a 2D goal asked from the Hub bar's upper floor ends on the outdoor rule's floor, not the walker's;
//  - the 2D start of MeshNavigator::route is the outdoor rule's point (not the level nearest y = 0);
//  - "any height" is gone: a point farther than the click reach in 3D is unreachable, however near in xz.
// argv[1]: the navworld bake directory (exit 77 without the region file).

#include "ksim/nav/navigator.hpp"

#include "knav/points.hpp"
#include "kworld/coords.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

using namespace ksim;

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: knav_positions_points NAVWORLD");
		const kworld::ZoneCell cell = kworld::zoneCellOf(-51181.0, 2639.0);
		if (!test::worldRegionReady(std::string(argv[1]), cell.x, cell.z))
		{
			std::cout << "knav_positions_points: SKIPPED: needs the world navmesh bake\n";
			return 77;
		}
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ cell.x + dx, cell.z + dz });
		const auto nav = test::openWorldNav(argv[1], zones);
		const knav::NavQuery query(nav->mesh());
		// The Hub bar: floors at about 1580 and 1646 over the same xz (ksim_fight_levels).
		const double barX = -51181.0, barZ = 2639.0;
		const auto lower = knav::toMesh(query, { barX, 1580.0, barZ }, knav::reach::kClick);
		const auto upper = knav::toMesh(query, { barX, 1646.0, barZ }, 20.0);
		test::require(lower && upper && upper->y() - lower->y() > 30.0, "the bar has two floors over one xz");

		// toMesh is the one 3D snap: the nearest mesh point in 3D, and it keeps the floor of the point's own height.
		test::require(std::fabs(upper->y() - 1646.0) < 20.0, "toMesh seeded at the upper floor lands on it");
		// Rule "any height" (route.cpp): a point farther than the reach in 3D is unreachable, however near in xz.
		test::require(!knav::toMesh(query, { barX, lower->y() + 600.0, barZ }, knav::reach::kClick), "600 u over the mesh is out of the click reach");
		test::require(!knav::toMesh(query, { barX, upper->y() + 300.0, barZ }, knav::reach::kPlacement), "a placement reach (100 u) does not reach a floor 300 u away");

		// The outdoor rule: a terrain seed picks the floor nearest the seed.
		const auto seededUp = knav::outdoorMesh(query, barX, barZ, upper->y());
		const auto seededDown = knav::outdoorMesh(query, barX, barZ, lower->y());
		test::require(seededUp && seededDown && std::fabs(seededUp->y() - upper->y()) < 1.0 && std::fabs(seededDown->y() - lower->y()) < 1.0,
			"outdoorMesh seeds with the terrain height, then snaps");

		// The walker's level (route.cpp end.y = from.y): a 2D goal asked from the upper floor ends at outdoorMesh's floor, not the walker's.
		const auto goal = nav->outdoorMesh(barX, barZ);
		test::require(goal.has_value(), "the outdoor rule finds the bar");
		const Route route = nav->routeFrom({ upper->x(), upper->y(), upper->z() }, barX, barZ, std::nullopt, true);
		test::require(route.found && !route.heights.empty(), "the 2D goal is routed");
		test::require(std::fabs(route.heights.back() - goal->y()) < 5.0 || route.approach,
			"a goal with no height ends on the outdoor rule's floor, not the walker's own level");
		if (std::fabs(goal->y() - upper->y()) > 30.0)
			test::require(std::fabs(route.heights.back() - upper->y()) > 30.0 || route.approach, "the walker's own level is not the goal's height");

		// The 2D start (navigator.cpp, nearest y = 0): the token route starts at outdoorMesh's point.
		const Route token = nav->route(barX, barZ, barX + 40.0, barZ);
		test::require(!token.found || std::fabs(token.heights.front() - goal->y()) < 5.0, "a token route starts on the outdoor rule's floor");
		std::cout << "knav_positions_points: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
}
