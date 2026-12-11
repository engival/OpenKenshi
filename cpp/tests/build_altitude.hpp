#pragma once

#include "ksim/core/simulation.hpp"

#include "ksim/nav/navigator.hpp"

#include <chrono>
#include <string>
#include <thread>

namespace test {

// A client pulls the build ghost into the placement window (kenshi-00zbd.34): sets order.y to the altitude nearest the terrain height that the judge accepts,
// as a ghost would sit. Returns the judge's reason at the end ("" = placeable); when no altitude passes, the first reason other than bad_value (an altitude
// outside the window) that any altitude gave, e.g. "overlap", and order.y is back at the terrain height.
inline std::string settleBuildAltitude(const ksim::Simulation& sim, ksim::BuildOrder& order)
{
	const double ground = order.y;
	std::string cause;
	for (double dy = 0.0; dy <= 60.0; dy += 0.5)
	{
		for (const double y : {ground + dy, ground - dy})
		{
			order.y = y;
			const std::string why = sim.checkBuildPlace(order);
			if (why.empty()) return why;
			if (cause.empty() && why != "bad_value") cause = why;
		}
	}
	order.y = ground;
	return cause.empty() ? sim.checkBuildPlace(order) : cause;
}

// A construction's zone bake runs on the pool (kenshi-00zbd.39): runs ticks until it is patched in (up to `seconds`); true when none is pending.
inline bool waitStandBake(ksim::Simulation& sim, int seconds = 240)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
	while (sim.navigation() != nullptr && sim.navigation()->standPending() != 0 && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		sim.run(1);
	}
	return sim.navigation() == nullptr || sim.navigation()->standPending() == 0;
}

}
