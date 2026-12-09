// kenshi-k16.6.615: a far move from the Hub 26 ku east (the k16.6.604 travel run) reaches its goal, or ends with the order blocked; it never stops short
// with the order still held and nothing walking. Needs the world navmesh (exit 77 without).
#include "ksim/core/simulation.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/save/scenario_file.hpp"

#include "scenario_rig.hpp"
#include "sim_access.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"
#include "nav_source.hpp"

#include <cmath>
#include <iostream>

using namespace ksim;

int main(int argc, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/cage_prisoner.kscen"));
		const std::string world = argc > 1 ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_far_move_hub: SKIPPED: needs the world navmesh with the Heft region (pass its directory)\n";
			return 77;
		}
		// The server keeps the whole mesh resident, so the goal's zone is loaded and farGoal is false: the plain 26 ku route runs the node pool dry
		// (move_no_route "out of search nodes", the k16.7.185 recheck). routeFarFrom then walks it by legs: a clamped leg that makes progress.
		std::shared_ptr<MeshNavigator> mesh;
		{
			std::vector<kworld::ZoneCell> zones;
			for (int x = 20; x <= 26; ++x)
			{
				for (int z = 31; z <= 33; ++z)
					zones.push_back({x, z});
			}
			mesh = test::openWorldNav(world, zones);
			const knav::Position from{-50935.8f, 1537.4f, 2943.5f};
			constexpr double kFarX = -50935.8 + 26000.0;
			const Route plain = mesh->routeFrom(from, kFarX, 2943.5, std::nullopt, false, {}, true);
			std::cout << "plain: found " << plain.found << " outOfNodes " << plain.outOfNodes << " check " << plain.check << '\n';
			test::require(mesh->zoneLoaded(kworld::zoneCellOf(kFarX, 2943.5)), "the goal's zone is not loaded in the test mesh");
			test::require(plain.found || plain.outOfNodes, "the plain route failed for another reason than the node pool");
			const Route far = mesh->routeFarFrom(from, kFarX, 2943.5, std::nullopt, false, {}, true);
			test::require(far.found && !far.points.empty(), "routeFarFrom found no leg toward a loaded far goal");
			test::require(plain.found || far.clamped, "the leg is not clamped though the plain route ran out of nodes");
			test::require(far.points.back().x > from.x + 100.0, "the first leg makes no progress east");
		}
		scenario_rig::Rig rig(file, world, scenario_rig::Window{4, 7, 6, 9, 4});
		Simulation& sim = rig.sim;
		sim.newWorld();
		sim.run(1);
		const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 1);
		const std::uint64_t id = placed.idOf.at(1);
		sim.run(40);
		std::uint32_t seq = 0;
		// One far move east from (startX, startZ) to goalX, walked until the order is over; the end x.
		const auto walk = [&](double startX, double startZ, double goalX, double startY)
		{
			{
				state::Fighter* f = fighterOf(sim, id);
				f->x = startX;
				f->y = startY;
				f->z = startZ;
				f->clearRoute();
			}
			sim.run(60);
			sim.enqueue(Command::fighterMoveFar(state::Id{id}, goalX, startZ, 1537.4, ++seq));
			sim.run(2);
			double lastX = 0.0;
			for (int t = 0; t < 1500; ++t)
			{
				for (int k = 0; k < 20; ++k)
					sim.run(1);
				state::Fighter* f = fighterOf(sim, id);
				if (f->dead)
					break;
				f->blood = 150.0;
				f->bleeding = 0.0;
				f->hunger = 300.0;
				for (state::FighterPart& part : f->parts)
				{
					part.health = part.maxHealth;
					part.stun = 0.0;
				}
				f->koTimer = 0.0;
				if (t % 20 == 0)
				{
					const auto* held = sim.farOrder(id);
					std::cout << "t " << t << " at " << f->x << ' ' << f->z << " walking " << f->walking() << " order " << (held != nullptr)
						<< " blocked " << (held != nullptr && held->blocked) << " legs " << (held ? held->legs : 0) << '\n';
				}
				lastX = f->x;
				if (!f->walking() && sim.farOrder(id) == nullptr && t > 5)
					break;
			}
			std::cout << "ksim_far_move_hub: from " << startX << ' ' << startZ << " ended at x " << lastX << ", goal " << goalX << ", " << std::fabs(goalX - lastX) << " short\n";
			return lastX;
		};
		constexpr double kStartX = -51022.4;
		test::require(std::fabs(kStartX + 26000.0 - walk(kStartX, 2881.8, kStartX + 26000.0, 1537.4)) <= 300.0, "the far move stopped short of the goal");
		// k16.6.897: the third leg of the hub5x run (from the zone exit near -45.9 ku) was abandoned as shut at -43794,2439 and the order was dropped: the walk stood
		// 18.8 ku short. A shut route is re-planned from where the walker stands; the order ends (reason on the wire) only when that gets nowhere. This walk does not
		// wedge at that spot (the server's does, see the bead); it pins the third leg's ground as walkable end to end.
		const std::optional<knav::MeshPoint> stall = mesh->outdoorMesh(-45895.5, 2976.9);
		test::require(stall.has_value(), "no ground at the third hub leg");
		test::require(std::fabs(-25000.0 - walk(stall->x(), stall->z(), -25000.0, stall->y())) <= 300.0, "the far move from the third hub leg stopped short of the goal");
		std::cout << "ksim_far_move_hub: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_far_move_hub: " << e.what() << '\n';
		return 1;
	}
}
