// Dev-only probe (kenshi-k16.7.336): routes on the whole-world runtime mesh (zone cache from KENSHI_NAV_CACHE / KENSHI_NAV_CACHE_SHARED).
//   storm : kenshi-k16.6.351, the user's short open-floor move at Storm House floor 0 (first point vs the character, length vs straight, U-turn)
//   outpost: kenshi-7acz, Outpost s-IV floor 0 <-> the floor-2 bunk room: both ways route, every leg of the route walks at the body radius
// argv[1] = the navworld dir (unused on the runtime mesh), argv[2] = storm | outpost
#include "ksim/nav/navigator.hpp"

#include "knav/navmesh.hpp"
#include "kworld/coords.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

using namespace ksim;

namespace {

constexpr double kBody = 4.0;

std::shared_ptr<MeshNavigator> openAround(const char* world, double x, double z)
{
	const kworld::ZoneCell cell = kworld::zoneCellOf(x, z);
	std::vector<kworld::ZoneCell> zones;
	for (int dz = -1; dz <= 1; ++dz)
		for (int dx = -1; dx <= 1; ++dx)
			zones.push_back({ cell.x + dx, cell.z + dz });
	return test::openWorldNav(world, zones);
}

// Prints the route; returns the number of legs that do not walk at the body radius.
int report(const char* name, const Route& route, const MeshNavigator& nav, double sx, double sz, double gx, double gz, bool uturn)
{
	if (!route.found)
	{
		std::printf("%s: NO ROUTE (%s)\n", name, std::string(route.check).c_str());
		return 1;
	}
	const knav::NavQuery query(nav.walker().mesh());
	knav::TravelFilter travel;
	travel.radius = static_cast<float>(kBody);
	double length = 0.0;
	int badLegs = 0, backward = 0;
	const double dx = gx - sx, dz = gz - sz, straight = std::hypot(dx, dz);
	std::printf("%s: %zu points, approach %d\n", name, route.points.size(), route.approach ? 1 : 0);
	for (std::size_t i = 0; i < route.points.size(); ++i)
	{
		std::printf("  %zu (%.2f %.2f %.2f)", i, route.points[i].x, route.heights[i], route.points[i].z);
		if (i)
		{
			const double sdx = route.points[i].x - route.points[i - 1].x, sdz = route.points[i].z - route.points[i - 1].z;
			length += std::hypot(sdx, sdz);
			const bool back = (sdx * dx + sdz * dz) < 0.0;
			backward += back ? 1 : 0;
			const knav::Point a{ static_cast<float>(route.points[i - 1].x), static_cast<float>(route.heights[i - 1]), static_cast<float>(route.points[i - 1].z) };
			const knav::Point b{ static_cast<float>(route.points[i].x), static_cast<float>(route.heights[i]), static_cast<float>(route.points[i].z) };
			const bool ok = query.walkLeg(a, b, travel.radius, travel);
			badLegs += ok ? 0 : 1;
			std::printf("  leg %.1f u %s%s", std::hypot(sdx, sdz), ok ? "walks" : "NOT WALKABLE", back ? "  BACKWARD (against start->goal)" : "");
		}
		std::printf("\n");
	}
	std::printf("%s: first point %.2f u from the start, length %.1f u vs straight %.1f u (%.2fx), backward legs %d, legs that do not walk %d\n", name,
		std::hypot(route.points.front().x - sx, route.points.front().z - sz), length, straight, length / straight, backward, badLegs);
	std::printf("%s: end %.2f u from the goal, end y %.2f\n", name, std::hypot(route.points.back().x - gx, route.points.back().z - gz), route.heights.back());
	return badLegs + (uturn ? backward : 0);
}

} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	test::require(argc == 3, "usage: ksim_verify_routes NAVWORLD storm|outpost");
	int bad = 0;
	if (std::strcmp(argv[2], "storm") == 0)
	{
		const double sx = -50604.12, sy = 1079.92, sz = -1159.23, gx = -50607.602, gy = 1080.115, gz = -1169.638;
		const auto nav = openAround(argv[1], sx, sz);
		bad += report("storm short move", nav->routeFrom({ sx, sy, sz }, gx, gz, std::optional<double>(gy), false, kBody), *nav, sx, sz, gx, gz, true);
		const auto back = nav->routeFrom({ gx, gy, gz }, sx, sz, std::optional<double>(sy), false, kBody);
		bad += report("storm short move, reverse", back, *nav, gx, gz, sx, sz, true);
	} else {
		const double sx = 67772.7, sy = 1203.4, sz = -71427.9, gx = 67724.0, gy = 1246.29, gz = -71480.0;
		const auto nav = openAround(argv[1], sx, sz);
		const Route up = nav->routeFrom({ sx, sy, sz }, gx, gz, std::optional<double>(gy), false, kBody);
		bad += report("outpost floor 0 -> 2", up, *nav, sx, sz, gx, gz, false);
		const Route down = nav->routeFrom({ gx, 1246.3, gz }, sx, sz, std::optional<double>(sy), false, kBody);
		bad += report("outpost floor 2 -> 0", down, *nav, gx, gz, sx, sz, false);
		if (up.found && (up.approach || up.heights.back() < 1240.0 || up.heights.back() > 1252.0))
			++bad, std::printf("outpost up: the route does not end on floor 2\n");
		if (down.found && down.heights.back() > 1210.0)
			++bad, std::printf("outpost down: the route does not end on floor 0\n");
	}
	std::printf("RESULT %s\n", bad == 0 ? "ok" : "FAIL");
	return bad == 0 ? 0 : 1;
}
