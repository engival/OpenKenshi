// Dev-only probe (kenshi-k16.7.336, kenshi-yin0 / k16.6.467): gate_heft, the Wanderer walks ~10k u south (+z) in short move orders by simulated ticks,
// no teleport. Per order: the route installs, the squad keeps a full-detail area over it, the nav tiles cover it. Prints one row per order.
// argv[1] = navworld dir (runtime mesh: unused beyond the region check), argv[2] = leg length u (default 250), argv[3] = total u (default 10000).
#include "ksim/core/simulation.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/save/scenario_file.hpp"
#include "ksim/world/region.hpp"

#include "scenario_rig.hpp"
#include "sim_access.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <optional>

using namespace ksim;

namespace {

bool areaCovers(const Simulation& sim, double x, double z)
{
	const std::int32_t region = sim.regions().regionOf(x, z);
	for (const Area& area : sim.regions().areas())
		if (std::binary_search(area.regions.begin(), area.regions.end(), region))
			return true;
	return false;
}

} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/gate_heft.kscen"));
	if (argc < 2 || !scenario_rig::hasRegion(file, argv[1])) { std::cout << "SKIPPED\n"; return 77; }
	const double leg = argc > 2 ? std::atof(argv[2]) : 250.0, total = argc > 3 ? std::atof(argv[3]) : 10000.0;
	scenario_rig::Rig rig(file, argv[1]);
	Simulation& sim = rig.sim;
	sim.newWorld();
	sim.run(1);
	const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 1);
	test::require(!placed.players.empty(), "gate_heft places no player");
	const std::uint64_t id = placed.players.front();
	sim.run(40);
	const double startX = fighterOf(sim, id)->x, startZ = fighterOf(sim, id)->z;
	std::printf("start (%.1f, %.1f); %zu orders of %.0f u south (+z), walked by ticks\n", startX, startZ, static_cast<std::size_t>(std::ceil(total / leg)), leg);
	const auto t0 = std::chrono::steady_clock::now();
	int orders = 0, routed = 0, noRoute = 0, noArea = 0, noTiles = 0, stuck = 0, noMove = 0;
	std::uint32_t seq = 100;
	std::uint64_t ticks = 0;
	for (double goneZ = 0.0; goneZ < total; )
	{
		state::Fighter* f = fighterOf(sim, id);
		const double fx = f->x, fz = f->z;
		static const double kShift[] = { 0.0, 40.0, -40.0, 80.0, -80.0, 140.0, -140.0, 220.0, -220.0 };
		const double gz = fz + leg, gx = fx + kShift[std::min<int>(noMove, 8)]; // straight south; after a refusal the goal slides sideways (a click on rock or cliff is refused as in play)
		const std::uint32_t before = f->routeVersion;
		sim.enqueue(Command::fighterMoveFar(state::Id{ id }, gx, gz, f->y, ++seq));
		++orders;
		bool installed = false, arrived = false;
		double routeLen = 0.0; std::size_t routePts = 0;
		double lastX = f->x, lastZ = f->z, peak = 0.0, moved = 0.0;
		int tick = 0;
		for (; tick < 20 * 120; ++tick) // two minutes of sim time per order
		{
			sim.run(1);
			++ticks;
			f = fighterOf(sim, id);
			if (tick % 20 == 0) { f->blood = 150.0; f->bleeding = 0.0; f->hunger = 300.0; for (auto& p : f->parts) { p.health = p.maxHealth; p.stun = 0.0; } f->koTimer = 0.0; }
			{ const double step = std::hypot(f->x - lastX, f->z - lastZ); peak = std::max(peak, step); moved += step; lastX = f->x; lastZ = f->z; }
			if (!installed && f->routeVersion != before && !f->route.empty())
			{
				installed = true;
				double px = f->x, pz = f->z;
				routeLen = 0.0;
				for (const auto& p : f->route) { routeLen += std::hypot(p.x - px, p.z - pz); px = p.x; pz = p.z; }
				routePts = f->route.size();
			}
			if (installed && f->route.empty()) { arrived = true; break; } // the route is walked out (it ends at the goal, or at the nearest walkable point)
			if (tick == 100 && !installed && f->routeVersion == before) break; // five seconds and no route: refused
		}
		f = fighterOf(sim, id);
		const bool area = areaCovers(sim, f->x, f->z), tiles = sim.navigation()->covers(f->x, f->z);
		routed += installed ? 1 : 0;
		noRoute += installed ? 0 : 1;
		noArea += area ? 0 : 1;
		noTiles += tiles ? 0 : 1;
		stuck += (!arrived && installed) ? 1 : 0;
		if (!installed) { const Route r = sim.navigation()->routeFrom({ fx, f->y, fz }, gx, gz, std::optional<double>(f->y), false, 4.0); std::printf("  refused goal (%.0f, %.0f): %s\n", gx, gz, std::string(r.check).c_str()); }
		std::printf("order %3d  from (%.0f, %.0f) to z %.0f  routed %d  arrived %d in %.1f s  at (%.0f, %.0f)  route %zu pts %.0f u, path %.0f u, peak %.2f u/tick (%.1f u/s)  area %d  tiles %d\n", orders, fx, fz, gz, installed, arrived, tick / 20.0, f->x, f->z, routePts, routeLen, moved, peak, peak * 20.0, area, tiles);
		noMove = (!installed && std::hypot(f->x - fx, f->z - fz) < 1.0) ? noMove + 1 : 0;
		if (noMove >= 9) { std::printf("nine refused orders at one spot: stop\n"); break; }
		goneZ = f->z - startZ;
		if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(25)) { std::printf("wall-clock cap hit\n"); break; }
	}
	const state::Fighter* f = fighterOf(sim, id);
	std::printf("SUMMARY orders %d routed %d refused %d, arrived-not %d, no-area %d, no-tiles %d; walked %.0f u south, %.0f u east, %llu ticks (%.0f s sim), %.0f s wall\n", orders, routed, noRoute, stuck, noArea, noTiles,
		f->z - startZ, f->x - startX, static_cast<unsigned long long>(ticks), ticks / 20.0, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
	return (noRoute == 0 && noArea == 0 && noTiles == 0 && f->z - startZ >= total * 0.9) ? 0 : 1;
}
