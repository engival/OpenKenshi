// Map discovery at a new game's start (kenshi-k16.5.44, kenshi-6vk5h): the original's 3x3 zone gate (kenshi-rwh.29) and the start-off's
// `town` refs. A Wanderer start in the Hub discovers the Hub and the Rebel Base the gate lets in; Stack (type 2, 16k out, 3 zones off) stays unknown.
// KSIM_DISCOVERY_DUMP=1 prints every discovered place with its position. argv[1]: the world navmesh bake directory.

#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/save/newgame.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "kworld/towns.hpp"

#include "test_util.hpp"
#include "nav_source.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

int main(int argc, char** argv)
try
{
	if (argc < 2 || !test::worldRegionReady(std::string(argv[1]), simlink::kHubZoneX, simlink::kHubZoneZ))
	{
		std::cout << "ksim_discovery_start: SKIPPED: needs the world navmesh (pass the bake directory)\n";
		return 77;
	}
	const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
	SpawnOptions options;
	options.seed = 1;
	Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
	const kdata::GameData& gd = *sim.gameData();
	std::string sid;
	for (const kdata::Record* record : gd.byType(kworld::itemTypeByName("NEW_GAME_STARTOFF")))
	{
		if (!record->boolOr("REMOVED", false) && record->name == "Wanderer")
			sid = record->stringID;
	}
	test::require(!sid.empty(), "no Wanderer start-off");
	sim.markPristine();
	CombatSettings settings;
	settings.substeps = 2;
	sim.enableCombat(CombatData::build(gd, KENSHI_DATA), settings);
	std::vector<kworld::ZoneCell> hubZones;
	for (int dz = -1; dz <= 1; ++dz)
	{
		for (int dx = -1; dx <= 1; ++dx)
			hubZones.push_back({simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz});
	}
	sim.enableNavigation(test::openWorldNav(argv[1], hubZones));
	NewGameOutcome outcome;
	bool seen = false;
	sim.addNewGameObserver(&outcome, [&](const NewGameOutcome& o) { outcome = o; seen = true; });
	sim.enqueue(Command::newGame(sid, "Tester", 1));
	sim.run(1);
	test::require(seen && outcome.reason.empty(), "the new game did not start: " + outcome.reason);
	sim.run(100); // five sim-seconds

	const kworld::Towns towns = kworld::Towns::join(gd, KENSHI_DATA);
	std::set<std::string> names;
	for (const Simulation::DiscoveredPlace& place : sim.discoveredPlaces())
	{
		const std::string& name = gd.find(place.sid)->name;
		names.insert(name);
		if (std::getenv("KSIM_DISCOVERY_DUMP") != nullptr)
		{
			for (const kworld::TownRecord& town : towns.towns())
			{
				if (town.stringID == place.sid)
					std::cout << name << " type " << place.type << (place.visited ? " visited" : "") << " at "
						<< towns.placements()[town.placementIndices.front()].x << " " << towns.placements()[town.placementIndices.front()].z << "\n";
			}
		}
	}
	if (std::getenv("KSIM_DISCOVERY_NEAR") != nullptr)
	{
		for (const kworld::TownRecord& town : towns.towns())
		{
			for (const std::size_t index : town.placementIndices)
			{
				const kworld::TownPlacement& p = towns.placements()[index];
				if (std::hypot(p.x + 50978.8, p.z - 2932.48) < 25000.0)
				{
					std::cout << "NEAR " << town.stringID << " " << town.name << " [" << gd.find(town.stringID)->intOr("type", -1) << "] at " << p.x << " " << p.z << " cell " << p.cell.x << "," << p.cell.z << " zones_count " << p.zonesCount << " declared";
					for (const auto& [zx, zz] : p.declaredCells)
						std::cout << " " << zx << "," << zz;
					std::cout << "\n";
				}
			}
		}
	}
	std::cout << "discovered:";
	for (const std::string& name : names)
		std::cout << " [" << name << "]";
	std::cout << "\n";
	test::require(names.count("The Hub") == 1, "The Hub is discovered");
	// The original's Hub start also shows Squin: kenshi-rwh.373, the start routine discovers every type-2 Town in the start cell's biome group.
	test::require(names.count("Squin") == 1, "Squin shares the Hub cell's biome group (the new-game biome rule)");
	test::require(names.count("Rebel Base") == 1, "Rebel Base (north of the Hub, the original's unexplored-name label) is in the Hub's zone block and range");
	test::require(names.count("Stack") == 0, "Stack is 3 zones from the Hub's zone block and stays unknown");
	// What the biome rule adds, per start (every place of a start: its forced position or each `town` ref).
	const StartCatalog catalog = StartCatalog::build(gd, KENSHI_DATA);
	for (const StartOff& start : catalog.all())
	{
		for (const StartOff::Place& place : start.places)
		{
			std::cout << "biome rule " << start.name << " @" << place.x << "," << place.z << ":";
			for (const std::string& sid : sim.biomeGroupTowns(place.x, place.z))
				std::cout << " [" << gd.find(sid)->name << "]";
			std::cout << "\n";
		}
	}
	return 0;
} catch (const std::exception& e) {
	std::cerr << "ksim_discovery_start: " << e.what() << "\n";
	return 1;
}
