// k16.6.852 (rwh.254): after a fight a player character sheathes when the AI commits IDLE (task 7), not on a timer; a move order keeps the weapon out
// until it ends. Setup of ksim_player_sheathed. a new game's player characters idle with the weapon sheathed (Inventory::kSheathed, kFlagDrawn clear) and draw it through the generic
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
		std::cout << "ksim_player_idle_sheathe: SKIPPED: needs the world navmesh bake (pass its directory)\n";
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
	auto* me = const_cast<state::Fighter*>(sim.combat()->find(armed));
	for (int i = 0; i < 10; ++i)
	{
		me->target = other; // the squad mate is no enemy, so the arena drops the target each tick: hold it
		sim.run(1);
	}
	test::require(sim.weaponInHands(armed), "attacked, the member draws the weapon");
	// The fight goes on: the weapon stays out however long it lasts (no timer).
	for (int i = 0; i < 300; ++i)
	{
		me->target = other;
		sim.run(1);
	}
	test::require(sim.weaponInHands(armed), "target held, the weapon stays in the hand");
	// The fight ends (target gone) and the member has no order: IDLE commits, task 7 sheathes within a few ticks.
	me->target = 0;
	me->engaged.clear();
	me->technique = -1;
	me->state = state::CombatState::Hub;
	sim.run(30);
	test::require(!sim.weaponInHands(armed) && !sim.sheathedWeaponOf(armed).empty(), "fight over, no order: the weapon is sheathed (task 7)");

	// The client's case: attack, then a move order 1000 u away. The weapon stays drawn while the order runs, sheathes when it ends.
	for (int i = 0; i < 10; ++i)
	{
		me->target = other;
		sim.run(1);
	}
	test::require(sim.weaponInHands(armed), "re-drawn on the next fight");
	me->target = 0;
	me->engaged.clear();
	me->technique = -1;
	me->state = state::CombatState::Hub;
	// A goal with a full route (not an approach, not cut short): the test is about the weapon, not about reaching an arbitrary point (kenshi-cws9w:
	// with recipe 130's building heights the point 1000 u east became unreachable, the order ended short and the member went back to following).
	double goalX = 0.0, goalZ = 0.0;
	bool goalFound = false;
	for (int k = 0; k < 16 && !goalFound; ++k)
	{
		const double angle = k * 3.14159265358979 / 8.0;
		goalX = me->x + 1000.0 * std::cos(angle);
		goalZ = me->z + 1000.0 * std::sin(angle);
		const Route route = sim.navigation()->routeFrom({me->x, me->y, me->z}, goalX, goalZ);
		goalFound = route.found && !route.approach && route.points.size() >= 2 && std::hypot(route.points.back().x - goalX, route.points.back().z - goalZ) < 5.0;
	}
	test::require(goalFound, "a move goal 1000 u away with a full route");
	// The goal's own height (a click's, positions rule 3), not the member's: 1000 u off on a hillside the two differ by more than the click reach.
	sim.enqueue(Command::fighterMoveFar(state::Id{armed}, goalX, goalZ, sim.groundHeight(goalX, goalZ).value_or(me->y), 4242));
	sim.run(10);
	test::require(me->routeSeq != 0 || me->taskRunning(), "the move order is running");
	test::require(sim.weaponInHands(armed), "under a move order the weapon stays in the hand");
	for (int i = 0; i < 20000 && (me->routeSeq != 0 || me->taskRunning()); ++i)
		sim.run(1);
	test::require(me->routeSeq == 0, "the move order ended");
	test::require(std::hypot(me->x - goalX, me->z - goalZ) < 50.0, "the move order arrived");
	sim.run(30);
	test::require(!sim.weaponInHands(armed), "the order ended: IDLE commits and the weapon is sheathed");
	std::cout << "ksim_player_idle_sheathe: OK\n";
	return 0;
}
catch (const std::exception& e)
{
	std::cerr << "ksim_player_idle_sheathe: FAILED: " << e.what() << "\n";
	return 1;
}
