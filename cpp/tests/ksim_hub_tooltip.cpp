// The Hub's world-map tooltip at a new game (kenshi-k16.6.849, oracle kenshi-rwh.372): resident factions in the original's order, Residents max 12/12,
// bar squads counted as residents. argv[1]: the world navmesh directory (the shipped navtiles are read from the game data).

#include "ksim/core/simulation.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/net/simlink_scenario.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"
#include "nav_source.hpp"

#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

int main(int argc, char** argv)
{
	try
	{
		using namespace ksim;
		if (argc < 2 || !test::worldRegionReady(std::string(argv[1]), simlink::kHubZoneX, simlink::kHubZoneZ))
		{
			std::cout << "ksim_hub_tooltip: SKIPPED: needs the world navmesh\n";
			return 77;
		}
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		SpawnOptions options;
		options.seed = 7;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
		sim.markPristine();
		const kdata::GameData& gd = *sim.gameData();
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(CombatData::build(gd, KENSHI_DATA), settings);
		std::vector<kworld::ZoneCell> hubZones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				hubZones.push_back({simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz});
		sim.enableNavigation(test::openWorldNav(argv[1], hubZones));
		std::string start;
		for (const kdata::Record* record : gd.byType(kworld::itemTypeByName("NEW_GAME_STARTOFF")))
			if (record->name == "Wanderer")
				start = record->stringID;
		sim.enqueue(Command::newGame(start, "Tester", 1)); // the Hub start; its first discovery check visits the Hub
		sim.run(1);
		sim.run(40);
		const Simulation::TownStateRow* hub = nullptr;
		const std::vector<Simulation::TownStateRow> rows = sim.townStates();
		for (const Simulation::TownStateRow& row : rows)
			if (const kdata::Record* town = gd.find(row.town); town != nullptr && town->name == "The Hub")
				hub = &row;
		test::require(hub != nullptr, "the Hub start town has a tooltip row");
		std::string got;
		std::vector<std::string> names;
		for (const std::string& sid : hub->residentFactions)
		{
			names.push_back(gd.find(sid)->name);
			got += names.back() + ", ";
		}
		const std::vector<std::string> want = {"Holy Nation Outlaws", "Drifters", "Hounds", "Vagrants", "Mercenary Guild", "Shinobi Thieves", "Trade Ninjas"};
		test::require(names == want, "resident factions in the original's order, got: " + got);
		test::require(hub->residentsMax == 12, "Residents max 12/12: " + std::to_string(hub->residentsMax));
		test::require((hub->live & 5) == 5, "residents max and roaming max are live");
		test::require(hub->roamingPop == 0 && hub->roamingSquads == 0, "roaming 0");
		test::require(hub->residentsActual > 12, "Actual residents above the max (bar squads count): " + std::to_string(hub->residentsActual));
		std::cout << "hub: actual " << hub->residentsActual << ", factions " << got << "\nksim_hub_tooltip ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_hub_tooltip FAILED: " << e.what() << "\n";
		return 1;
	}
}
