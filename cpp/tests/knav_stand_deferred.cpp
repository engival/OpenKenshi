// A save import's stood zones leave the start path (kenshi-k16.24.29): with a stand focus set, a stood building far from the focus is not baked
// inside standBuilding. Until the pool's bake is polled in the mesh keeps the shipped tiles; then the zone holds the same tiles an inline stand
// gives. Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "ksim/core/simulation.hpp"
#include "ksim/nav/navigator.hpp"
#include "knav/native.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "test_util.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace
{
int walkableSpots(const MeshNavigator& nav, const kworld::PlacedInstance& at)
{
	int count = 0;
	for (double dx = -150; dx <= 150; dx += 10)
		for (double dz = -150; dz <= 150; dz += 10)
			for (double above = -20; above <= 160; above += 20)
				if (const auto spot = nav.walker().snap({at.x + dx, at.y + above, at.z + dz}, 6.0, nullptr, 10.0); spot && std::fabs(spot->y - (at.y + above)) < 10.0)
					++count;
	return count;
}
}

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "knav_stand_deferred: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, {});
		SpawnOptions spawn;
		spawn.seed = 1;
		kworld::PlacedInstance placed; // the Storm House at the Longhouse pose of ksim_stand_building
		placed.instanceID = "save/longhouse";
		placed.buildingID = "4028-TwoStorey.mod";
		placed.x = 29990.818;
		placed.y = 1016.181;
		placed.z = -83488.695;
		placed.qw = 0.5578;
		placed.qx = -0.0169;
		placed.qy = 0.8295;
		placed.qz = -0.0214;
		const kworld::ZoneCell zone = kworld::zoneCellOf(placed.x, placed.z);
		int inlineSpots = 0, shippedSpots = 0;
		for (const bool deferred : {false, true})
		{
			Simulation sim = Simulation::newGame(KENSHI_DATA, order, spawn);
			const auto gameData = sim.gameData();
			sim.setGameData(gameData);
			{ NativeCacheOptions cache; cache.worldKey = kworld::dataHash(order); sim.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, {zone}, {}, gameData.get(), cache)); }
			const MeshNavigator& nav = *sim.navigation();
			const int before = walkableSpots(nav, placed);
			const std::uint64_t epoch = nav.tileEpoch();
			if (deferred)
				nav.setStandFocus({{zone.x + 5, zone.z}}); // the player is five zones away
			const Simulation::Stood stood = sim.standBuilding(placed);
			nav.setStandFocus({});
			test::require(stood.placed == 1 && stood.nav == 1, "the building stands with collision");
			if (!deferred)
			{
				inlineSpots = walkableSpots(nav, placed);
				shippedSpots = before;
				test::require(nav.standPending() == 0 && nav.standDeferred() == 0, "no focus: baked inline");
				test::require(stood.navTiles > 0, "inline: tiles replaced");
				continue;
			}
			test::require(nav.standPending() == 1 && nav.standDeferred() == 1, "a far zone is queued, not baked");
			test::require(stood.navTiles == 0, "no tile replaced at the stand");
			test::require(walkableSpots(nav, placed) == before && nav.tileEpoch() == epoch, "until the bake lands the shipped tiles serve");
			nav.waitBakeIdle();
			test::require(nav.pollStood() == 1, "the finished bake is polled in");
			test::require(nav.standPending() == 0, "nothing pending");
			test::require(nav.tileEpoch() > epoch, "the polled bake replaced tiles");
			const int after = walkableSpots(nav, placed);
			std::cout << "walkable spots: shipped " << shippedSpots << ", inline " << inlineSpots << ", deferred " << after << "\n";
			test::require(after == inlineSpots, "the deferred bake gives the inline result");
		}
		std::cout << "knav_stand_deferred: OK\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_stand_deferred: " << e.what() << "\n";
		return 1;
	}
}
