// kenshi-k16.6.370 (playtest cage_prisoner, third report): the caged Prisoner is in its cage. cage_prisoner loaded as scenario
// files load it; since k16.6.731 the sim holds no cage centre / floor height: the prisoner stays in the same cage machine slot (the machine tail the client
// draws from) at its plain stand point at the spawn and every second of 60 game s of the fight. Needs the world navmesh bake
// (argv[1], exit 77 without the Heft region).
#include "ksim/net/simlink.hpp"
#include "ksim/core/simulation.hpp"

#include "scenario_rig.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <cmath>
#include <iostream>
#include <string>


using namespace ksim;

int main(int argc, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/cage_prisoner.kscen"));
		const std::string world = argc > 1 ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_cage_inside: SKIPPED: needs the world navmesh bake with the Heft region (pass its directory)\n";
			return 77;
		}
		scenario_rig::Rig rig(file, world, scenario_rig::Window{4, 7, 6, 9, 4});
		Simulation& sim = rig.sim;
		sim.newWorld();
		sim.run(1);
		const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 3);
		const std::uint64_t prisoner = placed.idOf.at(2);
		const state::Fighter* held = sim.combat()->find(prisoner);
		test::require(held != nullptr && held->cageBuilding != 0, "the prisoner is caged");
		test::require(held->machineUse.in() && held->machineUse.building == held->cageBuilding, "the caged prisoner is in the cage machine (k16.6.730)");
		// k16.6.731: the sim holds no cage centre or floor height any more; the machine tail places the drawing. The body stays at its plain
		// stand point and in the same cage machine slot for the whole fight.
		const double x0 = held->x;
		const double z0 = held->z;
		const state::FighterMachineUse use0 = held->machineUse;
		std::size_t bad = 0;
		const auto check = [&](const std::string& when)
		{
			const state::Fighter* f = sim.combat()->find(prisoner);
			if (!f->machineUse.in() || f->machineUse.building != use0.building || f->machineUse.piece != use0.piece || f->machineUse.slot != use0.slot
				|| f->cageBuilding != use0.building || std::hypot(f->x - x0, f->z - z0) > 0.5)
			{
				std::cout << when << ": the prisoner left its cage machine or stand point (" << f->x << ", " << f->y << ", " << f->z << ")\n";
				++bad;
			}
		};
		check("spawn");
		sim.enqueue(Command::fighterAttack(state::Id{placed.idOf.at(1)}, state::Id{placed.idOf.at(3)}));
		for (int tick = 1; tick <= 1200; ++tick)
		{
			sim.tick();
			if (tick % 20 == 0)
				check("t=" + std::to_string(tick / 20) + "s");
		}
		test::require(bad == 0, std::to_string(bad) + " samples with the prisoner out of its cage machine");
		// kenshi-k16.6.929 (rwh428 q1): the put-in places the body at the cage's own origin and writes no facing; a prisoner that uses the cage
		// itself (goal 172, Task_UseCage) stands on one of its ring nodes, faces that node, and the per-tick re-snap holds it there.
		{
			const std::uint64_t carrier = placed.idOf.at(1);
			const std::uint64_t key = sim.combat()->find(prisoner)->cageBuilding;
			const routines::SiteEntry* cage = sim.cageOf(key);
			test::require(cage != nullptr && cage->nodes.size() >= 2, "the Prisoner Cage site lists its ring nodes");
			sim.leaveCage(prisoner, 0, false);
			constexpr double kYaw = 1.234;
			const_cast<state::Fighter*>(sim.combat()->find(prisoner))->yaw = kYaw;
			sim.imprison(carrier, prisoner, *cage);
			const state::Fighter* put = sim.combat()->find(prisoner);
			test::require(std::hypot(put->x - cage->occupantX(), put->z - cage->occupantZ()) < 0.5, "put-in: the body is at the cage origin, not on a node");
			test::require(put->yaw == kYaw, "put-in: the body keeps its facing");
			test::require(put->machineUse.slot == 0xFF, "put-in: the machine tail carries no node");
			sim.leaveCage(prisoner, 0, false);
			state::Fighter* walker = const_cast<state::Fighter*>(sim.combat()->find(prisoner));
			walker->x = cage->x; // at the walk spot: the use is in reach
			walker->z = cage->z;
			walker->clearRoute();
			flecs::entity entity;
			sim.world().ecs().each([&](flecs::entity e, const state::Id& id) { if (id.value == prisoner) entity = e; });
			const flecs::entity own = sim.spawnMover(cage->x, cage->z); // the executors run only for a character of a squad
			entity.add<state::MemberOf>(own);
			const_cast<state::Fighter*>(sim.combat()->find(prisoner))->squad = own.get<state::Id>()->value;
			state::Routine use;
			use.goal = routines::task::SlaveGetInCage;
			use.since = sim.clockTick();
			use.nextScore = sim.clockTick();
			use.target = {static_cast<std::uint8_t>(cage->site.kind), cage->site.object, cage->site.slot};
			entity.set<state::Routine>(use);
			sim.run(200);
			const state::Fighter* in = sim.combat()->find(prisoner);
			test::require(in->cageBuilding == key && in->machineUse.slot < cage->nodes.size(), "172: the prisoner uses the cage on a ring node");
			const routines::BedNode node = cage->nodes[in->machineUse.slot];
			const auto onNode = [&](const state::Fighter* f) { return std::hypot(f->x - node.x, f->z - node.z) < 0.01; };
			test::require(onNode(in), "172: it stands on that node");
			test::require(std::fabs(in->yaw - std::atan2(node.faceX, node.faceZ)) < 0.01, "172: it faces the node's stored facing");
			const_cast<state::Fighter*>(in)->x += 3.0; // the re-snap pulls it back
			sim.run(200);
			test::require(onNode(sim.combat()->find(prisoner)), "172: still on the node after 10 s (the per-tick re-snap)");
		}
		std::cout << "ksim_cage_inside ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "error: " << e.what() << "\n";
		return 1;
	}
}
