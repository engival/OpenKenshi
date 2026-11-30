// A navmesh tile swap re-plans a walker mid-route once, to its same goal, and it arrives; a door paint change does not (kenshi-e9s9.27; nav msg 0xb, PATH_WALK.md re-plan kinds).
// Needs the install (KENSHI_DATA); exit 77 without it.

#include "ksim/combat/combat_data.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "knav/native.hpp"

#include "test_util.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

constexpr double kTick = 0.05;
constexpr int kLimitTicks = 20 * 90;

} // namespace

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_tile_swap_replan: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		std::vector<kworld::ZoneCell> hub;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				hub.push_back({ simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz });
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(KENSHI_DATA, hub);
		const kdata::GameData gd = kworld::loadMergedGameData(KENSHI_DATA);
		const std::shared_ptr<const CombatData> data = CombatData::build(gd, KENSHI_DATA);
		Simulation sim = Simulation::load(KENSHI_DATA, 77);
		CombatSettings settings;
		settings.substeps = 2;
		sim.setClockTick(tickAt(kNewGameDay, kNewGameHour, kNewGameMinute));
		sim.enableCombat(data, settings);
		sim.enableNavigation(nav);
		std::string sid;
		for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("CHARACTER")))
			if (r->name == "Escaped Servant")
				sid = r->stringID;
		std::uint64_t rng = 12345;
		const double radius = data->pathRadius(data->makeFighter(gd, sid, "", rng).raceSid);

		// A long street walk: the first goal 250-500 u from the street spot with a route that long.
		const auto start = nav->walker().snap({ -51320.0, 1567.16, 2700.0 }, 8.0);
		test::require(start.has_value(), "the street spot is off the mesh");
		Route route;
		for (const double dx : { 300.0, -300.0, 400.0, -400.0 })
		{
			const Route cand = nav->routeFrom({ start->x, start->y, start->z }, start->x + dx, start->z, std::nullopt, false, radius, true);
			if (!cand.found || cand.points.size() < 3)
				continue;
			double len = 0.0;
			for (std::size_t i = 0; i + 1 < cand.points.size(); ++i)
				len += std::hypot(cand.points[i + 1].x - cand.points[i].x, cand.points[i + 1].z - cand.points[i].z);
			if (len >= 250.0)
			{
				route = cand;
				break;
			}
		}
		test::require(route.found, "no street walk of 250 u or more from the street spot");

		const auto run = [&](bool swap)
		{
			state::Fighter f = data->makeFighter(gd, sid, "", rng);
			f.playerControlled = true;
			f.x = start->x;
			f.y = start->y;
			f.z = start->z;
			const std::uint64_t id = sim.spawnFighter(std::move(f)).get<state::Id>()->value;
			sim.enqueue(Command::fighterMoveTo(state::Id{id}, route.points, route.heights, 1));
			const auto fighter = [&] { return const_cast<state::Fighter*>(sim.combat()->find(id)); };
			for (int tick = 0; tick < 60; ++tick) // 3 s of the walk
				sim.run(1);
			test::require(fighter()->walking(), "the walk ended before the change");
			const std::uint32_t version = fighter()->routeVersion;
			const std::uint64_t before = sim.combat()->tileSwapReplans();
			if (swap)
			{
				// A zone beside the hub joins (tiles added): a tile swap, off the route.
				std::vector<kworld::ZoneCell> more = hub;
				bool joined = false;
				for (const kworld::ZoneCell extra : { kworld::ZoneCell{ simlink::kHubZoneX + 2, simlink::kHubZoneZ }, kworld::ZoneCell{ simlink::kHubZoneX - 2, simlink::kHubZoneZ }, kworld::ZoneCell{ simlink::kHubZoneX, simlink::kHubZoneZ + 2 }, kworld::ZoneCell{ simlink::kHubZoneX, simlink::kHubZoneZ - 2 } })
				{
					if (nav->canCover(extra))
					{
						more.push_back(extra);
						joined = true;
						break;
					}
				}
				test::require(joined && nav->setCoverage(more).tilesAdded > 0, "no zone beside the hub to swap in");
				nav->settleTiles(); // the batch is drained
			} else {
				nav->applyDoors(knav::DoorBook{}); // a door paint, no tile swap
			}
			sim.run(1);
			const std::uint64_t replans = sim.combat()->tileSwapReplans() - before;
			test::require(replans == (swap ? 1u : 0u), std::string(swap ? "tile swap" : "door paint") + ": " + std::to_string(replans) + " tile-swap re-plans");
			test::require((fighter()->routeVersion != version) == swap, "the route version did not follow the swap");
			for (int tick = 0; tick < kLimitTicks && fighter()->walking(); ++tick)
				sim.run(1);
			test::require(sim.combat()->tileSwapReplans() - before == replans, "re-planned again on the way");
			const state::Fighter* me = fighter();
			test::require(std::hypot(me->x - route.points.back().x, me->z - route.points.back().z) < 4.0, "did not arrive");
			sim.removeFighter(id);
		};
		run(false);
		run(true);
		std::cout << "ksim_tile_swap_replan: a tile swap re-plans once and arrives; a door paint does not\n";
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << "ksim_tile_swap_replan: " << e.what() << "\n";
		return 1;
	}
}
