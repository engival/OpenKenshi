// Raised doors up outside stairs (kenshi-k16.7.440, client kenshi-b7qnv): the Hub Storm House door at -51253, 2663 (zone 20,32; the
// client's floor walk called it the Lone Shack), 22 u over the terrain, and the Squin Watchtower door at -61598, 16332 (zone 18,35), 50 u
// over it. The client's walker stopped at the foot of both stairs. The stairs are in the mesh and linked, as in the shipped navtiles; the
// orders carried no height (the script's `move X Z`), and a goal with no height is an outdoor point (ARCHITECTURE "Positions", rule 6): the
// terrain under the door seeds it and the nearest mesh point in 3D is the ground beside the stair, nearer than the floor above.
// Checked here: an order with the door's own height routes up the stair to the door and indoors, from open ground and from the spot the
// client's walker stopped on, at radius 0, 2.6 and the Greenlander's 4; the same order with no height ends on the ground; and a character
// walks the route up the stair, through the shut door and stands indoors on the floor.
// argv[1]: the navworld bake directory (exit 77 without the region file).

#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "knav/navmesh.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;
namespace ks = ksim::simlink;

namespace {

struct Site
{
	const char* name;
	double doorX, doorZ; // the door (state::Door x, z), the point the client ordered
	double farX, farZ; // open ground before the stair
	double stopX, stopZ; // where the client's walker stopped (kenshi-0ka6e)
	double inX, inZ; // a point indoors, on the door's floor
};
constexpr Site kSites[] = {
	{ "Hub Storm House 20,32", -51253.0, 2663.0, -51290.0, 2680.0, -51272.2, 2664.7, -51240.0, 2640.0 },
	{ "Squin Watchtower 18,35", -61598.0, 16332.0, -61625.0, 16300.0, -61610.3, 16312.8, -61585.0, 16335.0 },
};

// The Greenlander's clearance (CombatData::pathRadius, NAVMESH_CACHE.md "Clearance").
constexpr double kBody = 4.0;
// A route's end against its goal (the click snap), and a height on the door's floor.
constexpr double kEndSnap = 2.0;
constexpr double kFloorBand = 4.0;

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: knav_raised_door NAVWORLD");
		if (!test::worldRegionReady(std::string(argv[1]), 20, 32) || !test::worldRegionReady(std::string(argv[1]), 18, 35))
		{
			std::cout << "knav_raised_door: SKIPPED: needs the world navmesh bake\n";
			return 77;
		}
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(KENSHI_DATA));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const auto nav = test::openWorldNav(argv[1], { { 20, 32 }, { 18, 35 } });
		Simulation sim = Simulation::load(KENSHI_DATA, 91);
		sim.setGameData(gd);
		ks::ServerContext context;
		context.gameData = gd;
		context.dataHash = ks::dataHash(kworld::vanillaLoadOrder(KENSHI_DATA));
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(data, settings);
		sim.enableNavigation(nav);
		const ks::Duel duel = ks::spawnDuel(sim, *gd, *data, context);
		sim.removeFighter(duel.enemy);
		sim.run(2);
		flecs::world& ecs = const_cast<flecs::world&>(sim.world().ecs());
		std::uint32_t seq = 0;
		for (const Site& site : kSites)
		{
			const std::string at = std::string(site.name) + ": ";
			state::Door door;
			bool haveDoor = false;
			ecs.each([&](const state::Door& d)
			{
				// The door's centre is the mean of its keyed polygons: the exe's 5 u door volume (recipe 139, kenshi-k16.7.467) moved the
				// Squin one 3.0 u from the client's point, so match within half a door width.
				if (std::hypot(d.x - site.doorX, d.z - site.doorZ) < 6.0)
				{
					door = d;
					haveDoor = true;
				}
			});
			if (!haveDoor)
				ecs.each([&](const state::Door& d)
				{
					if (std::hypot(d.x - site.doorX, d.z - site.doorZ) < 60.0)
						std::printf("  near: door %llu at %.1f %.1f %.1f, %.1f u in xz\n", static_cast<unsigned long long>(d.key), d.x, d.y, d.z,
							std::hypot(d.x - site.doorX, d.z - site.doorZ));
				});
			test::require(haveDoor, at + "the door is in the world");
			const std::optional<double> terrain = sim.groundHeight(door.x, door.z);
			test::require(terrain.has_value(), at + "no terrain under the door");
			std::printf("== %s: door %.1f %.1f %.1f (state %d), terrain under it %.1f\n", site.name, door.x, door.y, door.z, door.state, *terrain);
			test::require(door.y - *terrain > 15.0, at + "the door is raised over the terrain");
			const std::pair<const char*, std::pair<double, double>> starts[] = { { "open ground", { site.farX, site.farZ } }, { "the client's stop", { site.stopX, site.stopZ } } };
			for (const auto& [startName, xz] : starts)
			{
				const std::optional<knav::MeshPoint> start = nav->outdoorMesh(xz.first, xz.second);
				test::require(start.has_value() && std::hypot(start->x() - xz.first, start->z() - xz.second) < 1.0, at + startName + " is not on the ground mesh");
				for (const double radius : { 0.0, 2.6, kBody })
				{
					for (const bool indoors : { false, true })
					{
						const double gx = indoors ? site.inX : door.x;
						const double gz = indoors ? site.inZ : door.z;
						const Route r = nav->routeFrom({ start->x(), start->y(), start->z() }, gx, gz, door.y, false, Body{ radius }, true);
						const std::string what = at + "from " + startName + " to " + (indoors ? "indoors" : "the door") + " with the door's height at radius "
							+ std::to_string(radius).substr(0, 3) + ": ";
						test::require(r.found && !r.approach, what + "no route (" + std::string(r.check) + ")");
						test::require(std::hypot(r.points.back().x - gx, r.points.back().z - gz) <= kEndSnap && std::fabs(r.heights.back() - door.y) <= kFloorBand,
							what + "ends at " + std::to_string(r.points.back().x) + ", " + std::to_string(r.heights.back()) + ", " + std::to_string(r.points.back().z));
					}
					// The same order with no height: an outdoor point, seeded from the terrain under the door. It never ends on the door's floor.
					const Route flat = nav->routeFrom({ start->x(), start->y(), start->z() }, door.x, door.z, std::nullopt, false, Body{ radius }, true);
					if (flat.found)
						std::printf("  from %s, no height, radius %.1f: ends %.1f %.1f %.1f, %.1f u from the door in xz\n", startName, radius, flat.points.back().x,
							flat.heights.back(), flat.points.back().z, std::hypot(flat.points.back().x - door.x, flat.points.back().z - door.z));
					else
						std::printf("  from %s, no height, radius %.1f: no route (%s)\n", startName, radius, std::string(flat.check).c_str());
					test::require(!flat.found || flat.heights.back() < door.y - 10.0, at + "an order with no height ended on the raised floor (the outdoor rule changed?)");
				}
			}
			// The walk: from open ground up the stair, through the shut door, to the point indoors.
			const std::optional<knav::MeshPoint> start = nav->outdoorMesh(site.farX, site.farZ);
			state::Fighter& player = *const_cast<CombatArena*>(sim.combat())->find(duel.player);
			player.x = start->x();
			player.y = start->y();
			player.z = start->z();
			sim.run(2);
			const Route route = nav->routeFrom({ player.x, player.y, player.z }, site.inX, site.inZ, door.y, false, data->body(player), true);
			test::require(route.found && !route.approach, at + "the walk has no route (" + std::string(route.check) + ")");
			sim.enqueue(Command::fighterMoveTo(state::Id{ duel.player }, route.points, route.heights, ++seq));
			int idle = 0;
			int ticks = 0;
			double highest = -1.0e9;
			for (; ticks < 4000 && idle <= 5; ++ticks)
			{
				sim.tick();
				const state::Fighter& me = *sim.combat()->find(duel.player);
				highest = std::max(highest, me.y);
				idle = !me.walking() && ecs.count<state::DoorStep>() == 0 ? idle + 1 : 0;
			}
			const state::Fighter& me = *sim.combat()->find(duel.player);
			std::printf("  walk: %d ticks, ends %.1f %.1f %.1f, %.1f u from the goal, building %llu (the door's %llu)\n", ticks, me.x, me.y, me.z,
				std::hypot(me.x - site.inX, me.z - site.inZ), static_cast<unsigned long long>(me.building), static_cast<unsigned long long>(door.building));
			test::require(idle > 5, at + "the walk never ended");
			test::require(std::hypot(me.x - site.inX, me.z - site.inZ) <= kEndSnap + 1.0 && std::fabs(me.y - door.y) <= kFloorBand,
				at + "the walk ended at " + std::to_string(me.x) + ", " + std::to_string(me.y) + ", " + std::to_string(me.z) + ", not indoors on the door's floor");
			test::require(door.building == 0 || me.building == door.building, at + "the walker is not in the door's building after the walk");
		}
		std::cout << "knav_raised_door: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_raised_door: " << e.what() << "\n";
		return 1;
	}
}
