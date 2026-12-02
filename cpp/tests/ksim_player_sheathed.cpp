// k16.6.596: a new game's player characters idle with the weapon sheathed (Inventory::kSheathed, kFlagDrawn clear) and draw it through the generic
// path (stepRearm: a target) when attacked. "Guy with a dog". argv[1]: the world navmesh bake directory (exit 77 without it).
#include "ksim/ai/ai.hpp"
#include "ksim/ai/behaviours.hpp"
#include "ksim/core/clock.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/world/factions.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "knav/navmesh.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"
#include "nav_source.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace
{
template <typename Func>
void forEachRef(const kdata::Record& record, std::string_view category, Func&& func)
{
	if (const kdata::RefCategory* refs = record.findRefs(category))
		for (const kdata::RefEntry& entry : refs->entries)
			if (!entry.opaqueEntry)
				func(entry);
}
}

int main(int argc, char** argv)
try
{
	if (argc < 2 || !test::worldRegionReady(std::string(argv[1]), simlink::kHubZoneX, simlink::kHubZoneZ))
	{
		std::cout << "ksim_start_guy_dog: SKIPPED: needs the world navmesh bake (pass its directory)\n";
		return 77;
	}
	const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
	SpawnOptions options;
	options.seed = 1;
	Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
	sim.markPristine();
	CombatSettings settings;
	settings.substeps = 2;
	sim.enableCombat(CombatData::build(*sim.gameData(), KENSHI_DATA), settings);
	std::vector<kworld::ZoneCell> hubZones;
	for (int dz = -1; dz <= 1; ++dz)
	{
		for (int dx = -1; dx <= 1; ++dx)
			hubZones.push_back({simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz});
	}
	sim.enableNavigation(test::openWorldNav(argv[1], hubZones));
	AiSystem::Config ai;
	ai.registry = std::make_shared<BehaviourRegistry>(sim.world(), BehaviourRegistry::readRules(KSIM_AI_TABLE));
	ai.navigator = KnavNavigator::open(KENSHI_DATA, argv[1], 4, 7, 6, 9, 4);
	ai.factions = FactionBook::build(sim.gameData());
	sim.enableAi(std::move(ai));

	// The start, by name; its squad as the data lists it.
	const kdata::GameData& data = *sim.gameData();
	const kdata::Record* start = nullptr;
	for (const kdata::Record* record : data.byType(kworld::itemTypeByName("NEW_GAME_STARTOFF")))
	{
		if (record->name == "Guy with a dog")
			start = record;
	}
	test::require(start != nullptr, "the data has the start \"Guy with a dog\" (rebirth.mod)");
	NewGameOutcome outcome;
	sim.addNewGameObserver(&outcome, [&](const NewGameOutcome& o) { outcome = o; });
	sim.enqueue(Command::newGame(start->stringID, "Tester", 1));
	sim.run(1);
	test::require(outcome.reason.empty() && !outcome.members.empty(), "NEW_GAME refused: '" + outcome.reason + "'");

	std::uint64_t armed = 0;
	std::uint64_t other = 0;
	for (const std::uint64_t id : outcome.members)
	{
		const state::Fighter* f = sim.combat()->find(id);
		if (f->animal)
			continue;
		test::require(f->playerControlled, "a start member is player controlled");
		if (!sim.sheathedWeaponOf(id).empty())
			armed = id;
	}
	test::require(armed != 0, "a start member carries a weapon on the back, not in the hand");
	sim.run(30);
	test::require(sim.combat()->find(armed)->weapon.weaponType == 5 && !sim.sheathedWeaponOf(armed).empty(), "the member idles sheathed");
	for (const std::uint64_t id : outcome.members)
		if (id != armed)
			other = id;
	test::require(other != 0, "the start has a second member to be the attacker");
	const_cast<state::Fighter*>(sim.combat()->find(armed))->target = other;
	sim.run(10);
	test::require(sim.combat()->find(armed)->weapon.weaponType != 5 && sim.sheathedWeaponOf(armed).empty(), "attacked, the member draws the weapon");
	std::cout << "ksim_player_sheathed: OK\n";
	return 0;
}
catch (const std::exception& e)
{
	std::cerr << "ksim_player_sheathed: FAILED: " << e.what() << "\n";
	return 1;
}
