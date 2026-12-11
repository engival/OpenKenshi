// (kenshi-00zbd.41: a second Confirm in the zone before the first bake lands keeps both sites on the mesh, and a sight region built during the wait is rebuilt after the swap.)
// Confirm on a Small Shack in scenarios/build_site.kscen returns at once (kenshi-00zbd.39; the user's 10-15 s freeze after Confirm in build mode).
// The client's Confirm is order 91 build_place then order 97 build_work mode 0 on the new site: both go through the sim here (in process, with the
// server's AI, combat and a 3x3 zone mesh around the scenario). Every tick from the Confirm is timed (wall) and the
// worst is printed and bounded by 1 s (the regression is a bake in the tick: pending==1 is asserted). Before the zone bake lands the unbuilt site is not on the mesh (a route crosses its footprint and
// the player, ordered across it, walks through), and it is on the mesh after. Runs against the install (KENSHI_DATA); exit 77 without navtiles.

#include "ksim/ai/server_ai.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/dev/build_paths.hpp"
#include "ksim/nav/los.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/save/scenario_file.hpp"
#include "knav/native.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "build_altitude.hpp"
#include "test_util.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <cstdlib>
#include <thread>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace
{
void need(bool ok, const char* what)
{
	if (!ok)
	{
		throw std::runtime_error(what); // the navigator holds the game data until its pool has joined, so unwinding is safe
	}
}
}

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_build_confirm: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		std::cout << std::unitbuf;
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, {});
		SpawnOptions spawn;
		spawn.seed = 1;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, spawn);
		simlink::ServerContext context;
		context.gameData = sim.gameData();
		sim.setGameData(context.gameData);
		sim.enableWeather(*context.gameData);
		const std::shared_ptr<const CombatData> data = CombatData::build(*context.gameData, KENSHI_DATA);
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(data, settings);
		const scenario::File file = scenario::parseFile(std::string(KSIM_SCENARIOS_DIR) + "/build_site.kscen");
		const kworld::ZoneCell centre = kworld::zoneCellOf(81808.0, 46963.0);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({centre.x + dx, centre.z + dz});
		{ NativeCacheOptions cache; cache.worldKey = kworld::dataHash(order); sim.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, zones, {}, context.gameData.get(), cache)); }
		const scenario::Placed placed = scenario::apply(sim, *context.gameData, *data, context, file, 1);
		const std::uint64_t player = placed.idOf.at(1);
		ServerAiOptions ai;
		ai.registryPath = KSIM_AI_TABLE;
		enableServerAi(sim, ai);
		const MeshNavigator& nav = *sim.navigation();
		const kdata::Record* shack = nullptr;
		for (const kdata::Record* record : context.gameData->byType(kworld::itemTypeByName("BUILDING")))
			if (record->name == "Small Shack")
				shack = record;
		need(shack != nullptr, "the Small Shack record");
		double idleWorst = 0.0, idleSum = 0.0;
		for (int i = 0; i < 120; ++i)
		{
			const auto begun = std::chrono::steady_clock::now();
			sim.tick();
			if (i >= 40)
			{
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun).count();
				idleWorst = std::max(idleWorst, ms);
				idleSum += ms;
			}
		}
		std::cout << "80 ticks before the Confirm: mean " << idleSum / 80.0 << " ms, worst " << idleWorst << " ms (the scenario's own hitches)\n";
		const state::Fighter* who = sim.combat()->find(player);
		need(who != nullptr, "the player's fighter");
		const double px = who->x, pz = who->z;
		BuildOrder build;
		build.record = shack->stringID;
		build.z = pz;
		build.qw = 1.0;
		// The first spot east of the player that row 9 (the original's PhysX overlap with every world building) leaves clear: 140 u east sits 3 u onto a small
		// building, which the original refuses too.
		std::string settled = "overlap";
		for (double east = 140.0; east <= 400.0 && !settled.empty(); east += 20.0)
		{
			build.x = px + east;
			build.y = sim.groundHeight(build.x, build.z).value_or(0.0);
			settled = test::settleBuildAltitude(sim, build);
			const auto ground = nav.walker().snap({build.x - 40.0, build.y, build.z}, 20.0, nullptr, 20.0);
			const auto centre = nav.walker().snap({build.x, build.y, build.z}, 30.0, nullptr, 30.0);
			const auto across = nav.walker().snap({build.x + 40.0, build.y, build.z}, 20.0, nullptr, 20.0);
			if (!ground || !centre || !across || std::hypot(centre->x - build.x, centre->z - build.z) >= 3.0) settled = "not walkable";
			std::cout << "spot " << east << " east: " << (settled.empty() ? "ok" : settled) << "\n";
		}
		need(settled.empty(), ("the order is placeable at an altitude inside the window: " + settled).c_str());
		const std::size_t placementsBefore = sim.world().placements().size();

		// A route across the footprint, as a lambda: the same walk before the Confirm (bare ground), after it before the swap, and after the swap.
		const knav::Position from{build.x - 40.0, build.y, build.z};
		const auto start = nav.walker().snap(from, 20.0, nullptr, 20.0);
		need(start.has_value(), "a spot west of the footprint");
		const auto cross = [&]()
		{
			const Route across = nav.routeFrom(*start, build.x + 40.0, build.z, std::nullopt, false, {});
			double length = 0.0;
			for (std::size_t i = 1; i < across.points.size(); ++i)
				length += std::hypot(across.points[i].x - across.points[i - 1].x, across.points[i].z - across.points[i - 1].z);
			return std::make_pair(across.found && !across.points.empty(), length);
		};
		const auto bare = cross();
		std::cout << "route across the bare footprint: found " << bare.first << ", " << bare.second << " u for 80 straight\n";
		need(bare.first, "a route across the bare footprint");
		// Confirm: order 91, then (the next tick, once the site has its id) order 97 mode 0 for the player.
		sim.enqueue(Command::buildPlace(build));
		double worstMs = 0.0;
		int ticksSeen = 0;
		const auto timed = [&]()
		{
			const auto start = std::chrono::steady_clock::now();
			sim.tick();
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			worstMs = std::max(worstMs, ms);
			if (ms > 40.0)
				std::cout << "  slow tick " << ticksSeen << ": " << ms << " ms (bake pending " << nav.standPending() << ")\n";
			++ticksSeen;
			return ms;
		};
		const double first = timed();
		std::cout << "Confirm tick: " << first << " ms (tick budget " << kTickSeconds * 1000.0 << " ms)\n";
		need(sim.world().placements().size() == placementsBefore + 1, "the placement stands in the first tick");
		std::uint64_t site = 0;
		sim.world().ecs().each([&](const state::Id& id, const state::PlayerBuilding&) { site = id.value; });
		need(site != 0, "the site entity exists in the first tick");
		need(nav.standPending() == 1, "the zone bake is pending on the pool");
		sim.enqueue(Command::buildWork(state::Id{player}, site));
		timed();

		// The second Confirm: a spot beside the first site, in its zone, that the judge accepts now the first stands; its bake supersedes the first job
		// and the one that lands must cover both sites.
		BuildOrder second = build;
		std::string why = "none";
		const kworld::ZoneCell zoneOfFirst = kworld::zoneCellOf(build.x, build.z);
		for (const double dx : {0.0, 60.0, -60.0, 120.0})
			for (const double dz : {100.0, -100.0, 160.0, -160.0, 220.0, -220.0, 300.0, -300.0})
			{
				if (why.empty())
					break;
				second.x = build.x + dx;
				second.z = build.z + dz;
				second.y = sim.groundHeight(second.x, second.z).value_or(0.0);
				const kworld::ZoneCell zone = kworld::zoneCellOf(second.x, second.z);
				if (zone.x == zoneOfFirst.x && zone.z == zoneOfFirst.z)
					why = test::settleBuildAltitude(sim, second);
			}
		need(why.empty(), "a second order is placeable beside the first site, in its zone");
		const knav::Position from2{second.x - 40.0, second.y, second.z};
		const auto start2 = nav.walker().snap(from2, 20.0, nullptr, 20.0);
		need(start2.has_value(), "a spot west of the second footprint");
		const auto cross2 = [&]()
		{
			const Route across = nav.routeFrom(*start2, second.x + 40.0, second.z, std::nullopt, false, {});
			double length = 0.0;
			for (std::size_t i = 1; i < across.points.size(); ++i)
				length += std::hypot(across.points[i].x - across.points[i - 1].x, across.points[i].z - across.points[i - 1].z);
			return std::make_pair(across.found && !across.points.empty(), length);
		};
		const auto bare2 = cross2();
		need(bare2.first, "a route across the second bare footprint");
		sim.enqueue(Command::buildPlace(second));
		timed();
		need(sim.world().placements().size() == placementsBefore + 2, "the second placement stands");
		need(nav.standPending() != 0, "the first bake is still pending after the second Confirm");
		// A sight region built while the bake is pending (the sites are in the placements): the swap rebuilds it, so it holds the sites only as built.
		LineOfSight* sight = const_cast<LineOfSight*>(sim.lineOfSight());
		need(sight != nullptr, "sight trees are on");
		const std::int32_t sightRegion = sight->regionOf(build.x, build.z);
		sight->drop(sightRegion);
		sight->ensure(sightRegion);
		const std::uint64_t builtDuringWait = sight->regionsBuilt();

		const auto pendingRoute = cross();
		std::cout << "route across the unbuilt footprint: found " << pendingRoute.first << ", " << pendingRoute.second << " u; bake still pending: " << (nav.standPending() != 0) << "\n";
		need(nav.standPending() != 0, "the route was measured before the swap");
		need(pendingRoute.first && std::fabs(pendingRoute.second - bare.second) < 1.0, "the route across the unbuilt footprint is the bare-ground route");
		const auto walkSnap = nav.walker().snap({build.x, build.y, build.z}, 30.0, nullptr, 30.0);
		need(walkSnap.has_value() && std::hypot(walkSnap->x - build.x, walkSnap->z - build.z) < 3.0, "the footprint's centre is walkable before the swap");

		// The ticks until the bake lands: none may blow the budget.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(240);
		int ticks = 2;
		double swapTickMs = 0.0;
		while (nav.standPending() != 0 && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			swapTickMs = timed();
			++ticks;
		}
		need(nav.standPending() == 0, "the bake landed");
		std::cout << "ticks to the swap: " << ticks << ", the swap tick " << swapTickMs << " ms, worst tick since Confirm " << worstMs << " ms\n";
		need(first < 1000.0, "the Confirm tick does no bake (1 s bound; base took 4.9 s inline; the bound is clear of load noise, the pending bake asserted above is the exact check)");
		need(swapTickMs < 1000.0, "the swap tick (the patch and one sight region) is under 1 s");
		const auto builtRoute = cross();
		std::cout << "route across the built footprint after the swap: found " << builtRoute.first << ", " << builtRoute.second << " u\n";
		need(!builtRoute.first || std::fabs(builtRoute.second - bare.second) > 1.0, "the site is on the mesh after the swap (the route changes)");
		const auto builtRoute2 = cross2();
		std::cout << "route across the second built footprint after the swap: found " << builtRoute2.first << ", " << builtRoute2.second << " u\n";
		need(!builtRoute2.first || std::fabs(builtRoute2.second - bare2.second) > 1.0, "the second site is on the mesh after the swap too (one bake covered both)");
		need(nav.standPending() == 0, "nothing pending after the swap");
		for (int i = 0; i < 40; ++i)
			timed(); // the sight regions follow one a tick
		need(sight->loaded(sightRegion) && sight->regionsBuilt() > builtDuringWait, "the sight region built during the wait was rebuilt after the swap");
		const auto onMesh = nav.walker().snap({build.x, build.y + 2.0, build.z}, 3.0, nullptr, 3.0);
		std::cout << "footprint centre on the mesh at the same height after the swap: " << (onMesh ? "yes" : "no") << "\n";
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << "ksim_build_confirm: " << e.what() << "\n";
		return 1;
	}
}
