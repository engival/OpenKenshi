// k16.6.18 (rwh.18, idle-player-wander): an idle player character with no orders never walks on its own. The original runs no task for 1.8 game h after
// a finished move order (0.0000 u, task -1); the AI offers 14 IDLE and commits nothing that moves. Guard: after a move order ends the member stays put
// for 60 s of game time and takes no route, both near its squad (case 1) and 1000 u away from it (case 2). "Guy with a dog". argv[1]: the navmesh bake dir.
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
		std::cout << "ksim_player_idle_stays: SKIPPED: needs the world navmesh bake (pass its directory)\n";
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

	std::uint64_t mover = 0;
	for (const std::uint64_t id : outcome.members)
		if (!sim.combat()->find(id)->animal)
			mover = id;
	test::require(mover != 0, "the start has a person");
	auto* me = const_cast<state::Fighter*>(sim.combat()->find(mover));
	sim.run(30);

	// One case: a move order of `dist` u on a full route, to its end, then 60 s of game time with no orders.
	auto idleAfterMove = [&](double dist, const char* what)
	{
		double goalX = 0.0, goalZ = 0.0;
		bool goalFound = false;
		for (int k = 0; k < 16 && !goalFound; ++k)
		{
			const double angle = k * 3.14159265358979 / 8.0;
			goalX = me->x + dist * std::cos(angle);
			goalZ = me->z + dist * std::sin(angle);
			const Route route = sim.navigation()->routeFrom({me->x, me->y, me->z}, goalX, goalZ);
			goalFound = route.found && !route.approach && route.points.size() >= 2 && std::hypot(route.points.back().x - goalX, route.points.back().z - goalZ) < 5.0;
		}
		test::require(goalFound, std::string(what) + ": a move goal with a full route");
		sim.enqueue(Command::fighterMoveFar(state::Id{mover}, goalX, goalZ, me->y, 4343));
		sim.run(10);
		test::require(me->routeSeq != 0 || me->taskRunning(), std::string(what) + ": the move order is running");
		for (int i = 0; i < 20000 && (me->routeSeq != 0 || me->taskRunning()); ++i)
			sim.run(1);
		test::require(me->routeSeq == 0, std::string(what) + ": the move order ended");
		sim.run(120); // the order's end settles (on the contour ground the body's one correction onto the mesh, about 2 u, lands ~80 ticks after the end; kenshi-k16.7.701)
		const double x0 = me->x, z0 = me->z;
		double drift = 0.0;
		std::uint32_t routedTicks = 0;
		const int ticks = static_cast<int>(60.0 / kTickSeconds);
		for (int i = 0; i < ticks; ++i)
		{
			sim.run(1);
			drift = std::max(drift, std::hypot(me->x - x0, me->z - z0));
			if (me->routeSeq != 0)
				++routedTicks;
		}
		test::require(routedTicks == 0, std::string(what) + ": no route installed while idle (ticks with a route: " + std::to_string(routedTicks) + ")");
		test::require(drift < 0.5, std::string(what) + ": idle, the character stays put (moved " + std::to_string(drift) + " u)");
	};
	idleAfterMove(40.0, "near the squad");
	idleAfterMove(1000.0, "away from the squad");
	std::cout << "ksim_player_idle_stays: OK\n";
	return 0;
}
catch (const std::exception& e)
{
	std::cerr << "ksim_player_idle_stays: FAILED: " << e.what() << "\n";
	return 1;
}
