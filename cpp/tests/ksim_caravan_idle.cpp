// kenshi-k16.6.254: the Slaver caravan of scenarios/cage_prisoner.kscen is spawned inside Heft. A trade_circuit squad that starts in a town gets the
// same stay as one that walks in (package 63477), so within the arrival window its members are on a real routine (bar hangout: relax / shopping /
// patrol), not 141 FOLLOW_SQUADLEADER at score 0, and the boss decides too. Needs the world navmesh bake (argv[1], exit 77 without the Heft region).
#include "ksim/core/simulation.hpp"

#include "scenario_rig.hpp"
#include "sim_access.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <cmath>
#include <iostream>
#include <string>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

int main(int argc, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/cage_prisoner.kscen"));
		const std::string world = argc > 1 ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_caravan_idle: SKIPPED: needs the world navmesh bake with the Heft region (pass its directory)\n";
			return 77;
		}
		// Seed 2 (was 1, kenshi-k16.7.576 / .579): on seed 1 the boss is at 68847,-71446 on Heft's east side at tick 77222, 65 u from an Outlaw Swordsman
		// that crosses its sight; it takes it as a target (state Between) and chases it west at run speed. The chase leaves the town reach, so the stay ends
		// (ai.cpp: `trip.staying && here == nullptr`) and the circuit walks on to the next town (a 4923 u route): goal TravelTo, no stay, 785 u from the start.
		// Not a navmesh fault: the rectangle door only shifts the walk's timing by a few ticks (no door lies on that stretch), which changes who sees whom.
		// Seeds 2 and 3 reach the table.
		// Seed: the caravan's first step comes before the first interval's table attach (the bug of k16.6.390: it idled where it stood); argv[2] another seed.
		scenario_rig::Rig rig(file, world, std::nullopt, argc > 2 ? std::stoull(argv[2]) : 2);
		Simulation& sim = rig.sim;
		sim.newWorld();
		sim.run(1);
		const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 3);
		const std::uint64_t bossId = placed.idOf.at(3);
		const state::Fighter* boss = sim.combat()->find(bossId);
		test::require(boss != nullptr, "the Slaver boss is built");
		const double startX = boss->x;
		const double startZ = boss->z;
		const flecs::entity bossEntity = ecsOf(sim).query_builder<const state::Id>().build().find([&](const state::Id& i) { return i.value == bossId; });
		const flecs::entity squad = bossEntity.target<state::MemberOf>();

		// Two game minutes after the spawn the squad has its stay and a table of the town's bar (Heft's UC bar is 1609 u from the town point: the
		// finder's reach is the town circle), and the boss is on its way (the squad was stamped on its first step, before it could hold a table).
		sim.run(1500);
		const state::TraderTrip* trip = squad.get<state::TraderTrip>();
		test::require(trip != nullptr && trip->staying, "the caravan spawned inside Heft has its stay");
		test::require(trip->stayHours >= 5.0 && trip->stayHours <= 8.0, "the stay is U(5, 8) h");
		const state::SquadRoutine* routine = squad.get<state::SquadRoutine>();
		test::require(routine != nullptr && routine->barTable != 0, "the caravan holds a bar table");
		// The 3000-tick mark is a fixture choice, not a claim: the boss walks at 15 u/s (no fight, no stall: steady progress on his route), so how soon he
		// is seated moves with the chase timing around him (seed 1 seats him ~3050 ticks later, the route curving round the town). Run until the squad idles, bounded.
		for (int waited = 0; waited < 6000 && squad.get<state::GroupAI>()->goal != state::GoalKind::Idle; waited += 50)
		{
			sim.run(50);
		}
		const state::Fighter* seated = sim.combat()->find(bossId);
		const double walked = std::hypot(seated->x - startX, seated->z - startZ);
		test::require(walked > 500.0, "the boss walked to the bar (" + std::to_string(walked) + " u from the Longhouse)");
		const state::GroupAI* ai = squad.get<state::GroupAI>();
		test::require(ai->goal == state::GoalKind::Idle && ai->until > sim.clockTick(), "goal " + std::to_string(static_cast<int>(ai->goal)) + " until " + std::to_string(ai->until)
			+ " now " + std::to_string(sim.clockTick()) + " walked " + std::to_string(walked) + " staying " + std::to_string(trip->staying) + ": at the table the squad idles until the departure, not before");
		std::cout << "boss walked " << walked << " u to the table, stay " << trip->stayHours << " h\n";
		std::cout << "ksim_caravan_idle ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "error: " << e.what() << "\n";
		return 1;
	}
}
