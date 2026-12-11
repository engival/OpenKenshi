// Turret seats on a made wall (kenshi-k16.7.589, docs/MADE_WALL.md): the level 2 wall of zone 48,30 gives each turret its place on the walkway
// (kwall mounts), the sim's machine site stands there, the seat snaps to the navmesh within 1 u, and a route from the walkway reaches it.
// argv[1]: the navworld bake directory (exit 77 without the region file).

#include "ksim/nav/navigator.hpp"
#include "ksim/economy/machines.hpp"
#include "ksim/world/world.hpp"

#include "knav/navmesh.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "kworld/made_wall.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

int main(int argc, char** argv)
{
	test::Watchdog watchdog("ksim_turret_wall_seat", 240);
	try
	{
		test::require(argc == 2, "usage: ksim_turret_wall_seat NAVWORLD");
		if (!test::worldRegionReady(std::string(argv[1]), 48, 30))
		{
			std::cout << "ksim_turret_wall_seat: SKIPPED: needs the world navmesh bake\n";
			return 77;
		}
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const kdata::GameData gameData = kworld::loadMergedGameData(order);
		const World world = World::build(gameData, KENSHI_DATA, {});
		// the wall's mounts, world coordinates, from the same kwall call
		kworld::MadeWalls walls(gameData, world.placements(), KENSHI_DATA);
		const kwall::Wall* wall = nullptr;
		const auto made = walls.inCells({ 48, 30 }, { 48, 30 });
		for (const auto& m : made)
			if (m->name == "wall_48_30")
				wall = &m->wall;
		test::require(wall != nullptr, "wall_48_30");
		std::vector<const MachineSite*> seats;
		for (const MachineSite& s : world.machineSites())
		{
			if (world.machineInfo(s).kind != machines::Kind::Turret)
				continue;
			for (const kwall::Wall::Mount& m : wall->mounts)
				if (m.kind == "turret" && std::hypot(m.at[0] - s.x, m.at[2] - s.z) < 0.01 && std::fabs(m.at[1] - s.y) < 0.01)
					seats.push_back(&s);
		}
		test::require(seats.size() == 7, "7 turret seats at the made positions, got " + std::to_string(seats.size()));

		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ 48 + dx, 30 + dz });
		watchdog.pet(); // the wall and its seats are built; the zones load next
		const auto nav = test::openWorldNav(argv[1], zones);
		watchdog.pet();
		for (const MachineSite* s : seats)
		{
			const auto on = nav->walker().snap({ s->x, s->y, s->z }, 1.0);
			test::require(on.has_value() && std::fabs(on->y - s->y) <= 1.0, "turret " + std::to_string(s->id) + " at " + std::to_string(s->x) + "," + std::to_string(s->z) + " is not on the walkway");
		}
		int reached = 0;
		for (std::size_t i = 1; i < seats.size(); ++i)
		{
			const auto from = nav->walker().snap({ seats[0]->x, seats[0]->y, seats[0]->z }, 1.0);
			const Route route = nav->routeFrom({ from->x, from->y, from->z }, seats[i]->x, seats[i]->z, seats[i]->y, false, Body{ 4.0 }, true);
			if (route.found)
				++reached;
			else
				std::cout << "no route from seat 0 to seat " << i << "\n";
		}
		test::require(reached == 6, "a character on the wall reaches " + std::to_string(reached) + " of 6 other turret seats");
		std::cout << "ksim_turret_wall_seat: PASS\n";
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
}
