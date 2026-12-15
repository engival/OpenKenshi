// Hub Watchtower floor 3 -> ground outside, in a running Simulation (kenshi-k16.7.654, client bug kenshi-k16.7.653): the tower_spiral script's
// moves are walked by the sim on a resident runtime mesh (the server's start-up: openNative, makeResident, enableNavigation, doors furnished,
// door paint), then the last move (floor 3 -> outside) is planned 10 times a few ticks apart with the walker's own body, as simlink does.
// The client saw it refused no_route in 2 of 3 runs; a refusal prints MeshNavigator::refusalDetail (the simlink log line's tail).
// Exit 77 without the game navtiles.

#include "ksim/core/command.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/combat/combat_data.hpp"
#include "knav/navmesh.hpp"
#include "knav/native.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "kdata/gamedata.hpp"

#include "nav_source.hpp"
#include "sim_access.hpp"
#include "test_util.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace {

struct Move { double x, y, z; };

}

int main()
{
	test::Watchdog watchdog("ksim_hub_spiral_down_sim", 900);
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_hub_spiral_down_sim: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		std::cout << std::unitbuf;
		const kworld::ZoneCell mid = kworld::zoneCellOf(-51793.0, 4851.0);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -2; dz <= 2; ++dz)
			for (int dx = -2; dx <= 2; ++dx)
				zones.push_back({ mid.x + dx, mid.z + dz });
		const auto mesh = test::openWorldNav("", zones);
		if (mesh->streaming())
			mesh->makeResident(zones);
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		SpawnOptions options;
		options.seed = 1;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
		sim.markPristine();
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(CombatData::build(*sim.gameData(), KENSHI_DATA), settings);
		sim.enableNavigation(mesh);
		std::string sid;
		for (const kdata::Record* record : sim.gameData()->byType(kworld::itemTypeByName("NEW_GAME_STARTOFF")))
			if (record->name == "Wanderer")
				sid = record->stringID;
		sim.enqueue(Command::newGame(sid, "Tester", 1));
		sim.run(3);
		std::uint64_t player = 0;
		for (const CombatArena::Member& member : sim.combat()->members())
			if (member.fighter.playerControlled)
				player = member.id;
		test::require(player != 0, "no player character");
		const auto me = [&]() -> state::Fighter& { return *fighterOf(sim, player); };
		// The script starts the character at the tower's foot (the scenario places it there).
		{
			state::Fighter& f = me();
			f.x = -51773.0;
			f.z = 4841.0;
			f.y = sim.groundHeight(f.x, f.z).value_or(1778.0);
			f.clearRoute();
			f.building = 0;
		}
		sim.run(40);
		const double radius = sim.combat()->data().pathRadius(me());
		std::cout << "player body radius " << radius << " at (" << me().x << " " << me().y << " " << me().z << ")\n";
		const auto order1 = [&](const Move& to, bool mustFind) -> bool
		{
			state::Fighter& f = me();
			Route route = sim.navigation()->routeFrom({ f.x, f.y, f.z }, to.x, to.z, to.y, false, sim.combat()->data().body(f), true);
			if (!route.found)
			{
				if (mustFind)
					std::cout << "refused: " << route.check << " " << sim.navigation()->refusalDetail({ f.x, f.y, f.z }, to.x, to.z, to.y, radius) << "\n";
				return false;
			}
			sim.enqueue(Command::fighterMoveTo(state::Id{ player }, std::move(route.points), std::move(route.heights), 1, false, route.approach));
			return true;
		};
		static const Move moves[] = { { -51793.0, 1907.0, 4851.0 }, { -51760.0, 1963.0, 4840.0 }, { -51800.0, 2066.0, 4832.0 } };
		for (const Move& move : moves)
		{
			test::require(order1(move, true), "an upward move of the script was refused");
			sim.run(2);
			for (int guard = 0; guard < 4000 && me().walking(); ++guard)
				sim.run(1);
			std::cout << "arrived (" << me().x << " " << me().y << " " << me().z << ")\n";
		}
		const Move down{ -51773.0, 1778.0, 4841.0 };
		int refused = 0;
		for (int i = 0; i < 10; ++i)
		{
			if (!order1(down, true))
				++refused;
			sim.run(7 + 13 * i);
		}
		std::cout << "refused " << refused << " of 10\n";
		test::require(refused == 0, "floor 3 -> ground outside refused " + std::to_string(refused) + " of 10 plans");
		std::cout << "ksim_hub_spiral_down_sim: OK\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_hub_spiral_down_sim: FAILED: " << e.what() << "\n";
		return 1;
	}
}
