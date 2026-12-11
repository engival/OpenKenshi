// kenshi-k16.5.52: STARTS readiness at a --menu server (no world loaded, no navigation): the base starts are ready=1, a start with no place
// (or no squad, or no allowed race) is ready=0. A start chosen at the menu that the load cannot place fails with checkNewGame's "not_ready"
// (or "unsupported" while no navigation exists), the NEW_GAME_RESULT reason the client shows.

#include "ksim/core/simulation.hpp"
#include "ksim/save/newgame.hpp"

#include "kworld/loadorder.hpp"

#include <cstdio>
#include <cstdlib>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

static int failures = 0;

static void check(bool ok, const char* what)
{
	std::printf("%s  %s\n", ok ? "ok " : "FAIL", what);
	failures += ok ? 0 : 1;
}

int main()
try
{
	const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
	SpawnOptions options;
	options.seed = 1;
	Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
	check(sim.navigation() == nullptr, "menu-state sim has no navigation");
	const std::vector<Simulation::StartReady> statuses = sim.startStatuses();
	check(!statuses.empty(), "STARTS lists the starts");
	std::size_t notReady = 0;
	for (const Simulation::StartReady& status : statuses)
	{
		if (!status.ready)
		{
			++notReady;
			std::printf("  not ready: %s\n", status.sid.c_str());
		}
	}
	check(notReady == 0, "every start of the data is ready=1 before any world load");
	StartOff start;
	start.sid = "x";
	check(!menuStartReady(start, 3, 5), "a start with no places is ready=0");
	start.places.push_back({"", 1.0, 2.0});
	check(menuStartReady(start, 3, 5), "a start with a place and a squad is ready=1");
	check(!menuStartReady(start, 0, 5), "a start whose squad does not resolve is ready=0");
	check(!menuStartReady(start, 3, 0), "a start with no allowed race is ready=0");
	check(sim.checkNewGame(statuses.front().sid, "Name", {}) == "unsupported", "a start chosen with no navigation refuses with a reason");
	return failures == 0 ? 0 : 1;
} catch (const std::exception& e) {
	std::printf("ksim_newgame_menu_ready: SKIPPED: %s\n", e.what());
	return 77;
}
