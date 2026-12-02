// A container's use point is the mesh point within the interact reach (kInteractReach xz, kInteractReachY vertical), not a 20 u sphere
// (kenshi-k16.7.399): a box 25 u above its floor exists and is usable; one far off the mesh exists and is not (no use point, no interact target).
// Runs on the runtime mesh of the Hub's zone and its neighbours (tests/nav_source.hpp), so it is not behind the navmesh-landing fence.
// argv[1]: KSIM_NAVWORLD.

#include "ksim/world/interact.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/core/simulation.hpp"

#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"

#include "nav_source.hpp"

#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

constexpr double kBarX = -51181.0; // the Hub Bar, as ksim_containers
constexpr double kBarZ = 2639.0;

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_container_reach KSIM_NAVWORLD");
		const kworld::ZoneCell hub = kworld::zoneCellOf(kBarX, kBarZ);
		if (!test::worldRegionReady(argv[1], hub.x, hub.z))
			return 77;
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({hub.x + dx, hub.z + dz});
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(KENSHI_DATA));
		const std::shared_ptr<MeshNavigator> nav = test::openWorldNav(argv[1], zones);
		Simulation sim = Simulation::load(KENSHI_DATA, 91);
		sim.setGameData(gd);
		sim.enableNavigation(nav);
		const std::string record = "Weapon Cabinet";
		const auto floor = nav->walker().snap({kBarX, 0.0, kBarZ}, 400.0, nullptr, 100000.0);
		test::require(floor.has_value(), "no Hub floor near the Bar");

		// 25 u above its floor: outside the old 20 u sphere, inside the 30 u band.
		const flecs::entity raised = spawnContainerAt(sim, *nav, nullptr, record, floor->x, floor->y + 25.0, floor->z, 1);
		test::require(raised.is_valid(), "the raised box does not exist");
		const state::Container* raisedBox = raised.get<state::Container>();
		test::require(raisedBox->usable(), "a box 25 u above its floor is not usable");
		test::require(std::fabs(raisedBox->useY - floor->y) < 1.0 && std::hypot(raisedBox->useX - floor->x, raisedBox->useZ - floor->z) < 1.0,
			"the raised box's use point is not the floor under it");

		// 200 u above: no mesh point in reach. It exists, with no use point.
		const flecs::entity high = spawnContainerAt(sim, *nav, nullptr, record, floor->x, floor->y + 200.0, floor->z, 2);
		test::require(high.is_valid(), "the high box does not exist");
		test::require(!high.get<state::Container>()->usable(), "a box 200 u above its floor is usable");
		const state::Id* highId = high.get<state::Id>();
		const InteractTarget target = findInteractTarget(const_cast<flecs::world&>(sim.world().ecs()), nullptr, highId->value, &sim);
		test::require(target.kind == InteractKind::None, "an unusable box is an interact target");

		// Far off in xz (past the 12 u reach): the same.
		const flecs::entity far = spawnContainerAt(sim, *nav, nullptr, record, floor->x + 6000.0, floor->y, floor->z + 6000.0, 3);
		test::require(far.is_valid() && !far.get<state::Container>()->usable(), "a box far off the mesh is usable or missing");
		std::cout << "ksim_container_reach: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_container_reach: " << e.what() << "\n";
		return 1;
	}
}
