// kenshi-k16.7.714: nearestWalkable(x, z, reach, radius, y) with a body: the candidate moves inward off the walls on its own
// polygon (and the query runs at the body's y), so a stand point that has room within 0.5 u answers within ~1 u, not on a far polygon.
// Heft E and Old Village are the k16.7.698 spots (kenshi-inspect findings/navmesh/k16.7.698). Needs the world navmesh (exit 77 without).
#include "ksim/nav/navigator.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <cmath>
#include <iostream>

using namespace ksim;

int main(int argc, char** argv)
{
	try
	{
		const std::string world = argc > 1 ? argv[1] : "";
		const struct { const char* name; double x, z; } spots[] = {
			{ "Heft E", 70238.0, -71239.0 }, { "Heft E 2", 70235.0, -71253.0 }, { "Old Village", 76047.6, -85596.6 } };
		for (const auto& spot : spots)
		{
			const kworld::ZoneCell cell = kworld::zoneCellOf(spot.x, spot.z);
			if (!test::worldRegionReady(world, cell.x, cell.z))
			{
				std::cout << "ksim_nearest_walkable_inset: SKIPPED: needs the world navmesh\n";
				return 77;
			}
		}
		for (const auto& spot : spots)
		{
			const kworld::ZoneCell cell = kworld::zoneCellOf(spot.x, spot.z);
			std::vector<kworld::ZoneCell> zones;
			for (int dx = -1; dx <= 1; ++dx)
			{
				for (int dz = -1; dz <= 1; ++dz)
					zones.push_back({cell.x + dx, cell.z + dz});
			}
			const auto nav = test::openWorldNav(world, zones);
			const auto under = nav->outdoorMesh(spot.x, spot.z);
			test::require(under.has_value(), std::string(spot.name) + ": no ground under the stand point");
			const auto at = nav->nearestWalkable(spot.x, spot.z, 40.0, 0.5, under->y());
			test::require(at.has_value(), std::string(spot.name) + ": nearestWalkable found nothing");
			const double moved = std::hypot(at->x - spot.x, at->z - spot.z);
			std::cout << spot.name << ": answer " << moved << " u from the stand point\n";
			test::require(moved <= 1.0, std::string(spot.name) + ": the answer is " + std::to_string(moved) + " u away (own polygon within 1 u)");
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
