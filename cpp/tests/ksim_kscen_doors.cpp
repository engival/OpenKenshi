// kenshi-k16.6.710: a `.kscen` building row places its doors as a new game does, and `locked=1` starts them locked (docs/reference/SCENARIO_IMPORT.md).
// tests/data/door_locked.kscen: one finished player house. Locked, every door of it is state 2 (the state the interactables stream sends as `state`) and
//  faction; the same file with `locked=0` has the doors shut (state 1), so the key is what flips them. Needs the world navmesh bake
// (argv[1], exit 77 without the Heft region).
#include "ksim/combat/combat_data.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/save/scenario_file.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "kworld/coords.hpp"
#include "kworld/loadorder.hpp"
#include "test_util.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <vector>
#include "nav_source.hpp"
#include "ksim/dev/build_paths.hpp"

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace {

struct Doors
{
	std::size_t count = 0;
	std::size_t locked = 0;
	std::size_t shut = 0;
};

Doors run(const std::string& world, const std::vector<kworld::ZoneCell>& zones, const scenario::File& file)
{
	const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
	SpawnOptions spawn;
	spawn.seed = 7;
	Simulation sim = Simulation::newGame(KENSHI_DATA, order, spawn);
	sim.markPristine();
	const std::shared_ptr<const kdata::GameData> gameData = sim.gameData();
	const std::shared_ptr<const CombatData> combatData = CombatData::build(*gameData, KENSHI_DATA);
	CombatSettings settings;
	settings.substeps = 2;
	sim.enableCombat(combatData, settings);
	NativeCacheOptions cache;
	cache.worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));
	sim.enableNavigation(test::bakeNav() ? test::openWorldNav(world, zones) : MeshNavigator::openNative(KENSHI_DATA, zones, {}, gameData.get(), cache));
	simlink::ServerContext context;
	context.gameData = gameData;
	scenario::check(*gameData, file);
	sim.newWorld();
	sim.run(1);
	const scenario::Placed placed = scenario::apply(sim, *gameData, *combatData, context, file, 5);
	test::require(placed.buildingOf.count(1) != 0, "the building row was not placed");
	for (int tick = 0; tick < 40; ++tick)
		sim.tick();
	const std::string player = sim.playerFactionSid();
	Doors out;
	sim.world().ecs().each([&](const state::Door& door)
	{
		if (door.ownerSid != player || door.building == 0)
			return; // the house's doors: the Hub's are nobody's or a town's
		++out.count;
		out.locked += door.state == 2;
		out.shut += door.state == 1;
	});
	return out;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		scenario::File file = scenario::parseFile(KSIM_KSCEN_DOORS);
		const kworld::ZoneCell zone = kworld::zoneCellOf(file.centreX, file.centreZ);
		if (argc < 2 || !test::worldRegionReady(std::string(argv[1]), zone.x, zone.z))
		{
			std::cout << "ksim_kscen_doors: SKIPPED: needs the world navmesh bake with the scenario's region (pass its directory)\n";
			return 77;
		}
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({zone.x + dx, zone.z + dz});
		test::require(file.buildings.size() == 1 && file.buildings[0].locked, "the file's building row does not parse locked=1");
		const Doors locked = run(argv[1], zones, file);
		std::cout << "locked=1: " << locked.count << " doors, " << locked.locked << " locked\n";
		test::require(locked.count > 0, "the building placed no doors");
		test::require(locked.locked == locked.count, "a door of the locked=1 building is not locked");
		file.buildings[0].locked = false;
		file.buildings[0].stand = true; // locked=1 implies the stand; the control run asks for it
		const Doors shut = run(argv[1], zones, file);
		test::require(shut.count == locked.count && shut.shut == shut.count, "locked=0: the doors are not all shut");
		std::cout << "ksim_kscen_doors: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_kscen_doors: FAIL: " << e.what() << "\n";
		return 1;
	}
}
