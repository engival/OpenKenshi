// The made test town's demo (docs/RUNBOOK.md "Made test town", kenshi-k16.15.170): builds the town in memory, bakes its navmesh from scratch, and walks
// a character field_w -> door_outside -> door_inside -> bed, then to the roof of the stair building. Each leg asserts arrival, or reports why it did
// not (invariant class: a leg that does not arrive is a bug in the mesh or the walker, never a distance to tune). The bake and the build are timed.

#include "ksim/dev/made_town.hpp"
#include "ksim/world/world.hpp"

#include "sim_access.hpp"
#include "test_util.hpp"
#include "kworld/gamedata.hpp"

#include <chrono>
#include <cmath>
#include <iostream>
#include <optional>
#include <string>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace
{

using namespace ksim;

constexpr double kBakeLimitMs = 1000.0;
constexpr double kArrive = 8.0; // u: the walker ends within this of the point (horizontal)
constexpr int kLegTicks = 20 * 180; // three minutes of sim time per leg

std::string bodySid(const kdata::GameData& gd)
{
	for (const kdata::Record* record : gd.byType(kworld::itemTypeByName("CHARACTER")))
		if (record->name == "Escaped Servant")
			return record->stringID;
	throw std::runtime_error("no CHARACTER Escaped Servant");
}

} // namespace

int main()
{
	test::Watchdog watchdog("ksim_made_town", 120);
	try
	{
		const auto start = std::chrono::steady_clock::now();
		dev::MadeWorld town = dev::MadeWorld::open(KENSHI_DATA);
		const double openS = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		std::cout << "made town: open " << openS << " s, build " << town.buildMs << " ms, bake " << town.bakeMs << " ms, " << town.town->tiles().size() << " tiles\n";
		for (const auto& [name, point] : town.points)
			std::cout << "  " << name << " (" << point.x << ", " << point.y << ", " << point.z << ")\n";
		test::require(town.bakeMs < kBakeLimitMs, "the town bakes in under a second (took " + std::to_string(town.bakeMs) + " ms)");
		for (const char* name : { "field_w", "field_e", "door_outside", "door_inside", "bed", "counter_front", "roof", "cage" })
			test::require(town.points.count(name) != 0, std::string("fixture point ") + name);
		test::require(std::hypot(town.point("field_e").x - town.point("field_w").x, town.point("field_e").z - town.point("field_w").z) >= 600.0,
			"the open stretch is at least 600 u");

		Simulation& sim = *town.sim;
		std::uint64_t rng = 3;
		state::Fighter fighter = town.combatData->makeFighter(*town.gameData, bodySid(*town.gameData), "", rng);
		const dev::MadePoint& from = town.point("field_w");
		fighter.x = from.x;
		fighter.z = from.z;
		fighter.y = from.y;
		fighter.hunger = 300.0;
		const std::uint64_t id = sim.spawnFighter(std::move(fighter)).get<state::Id>()->value;
		sim.run(5);

		std::uint32_t seq = 100;
		const auto leg = [&](const std::string& name)
		{
			const dev::MadePoint& to = town.point(name);
			state::Fighter* f = fighterOf(sim, id);
			const double fromX = f->x, fromZ = f->z;
			const std::uint32_t before = f->routeVersion;
			sim.enqueue(Command::fighterMoveFar(state::Id{ id }, to.x, to.z, to.y, ++seq));
			bool installed = false;
			int tick = 0;
			for (; tick < kLegTicks; ++tick)
			{
				sim.run(1);
				f = fighterOf(sim, id);
				if (tick % 20 == 0) { f->blood = 150.0; f->bleeding = 0.0; f->hunger = 300.0; }
				installed = installed || (f->routeVersion != before && !f->route.empty());
				if (installed && f->route.empty())
					break;
				if (tick == 100 && !installed && f->routeVersion == before)
					break;
			}
			f = fighterOf(sim, id);
			const double miss = std::hypot(f->x - to.x, f->z - to.z);
			std::string why;
			if (!installed)
			{
				const Route r = sim.navigation()->routeFrom({ fromX, f->y, fromZ }, to.x, to.z, std::optional<double>(to.y), false, 4.0);
				why = "no route installed: routeFrom says " + std::string(r.check);
			} else if (miss > kArrive)
				why = "stopped " + std::to_string(miss) + " u short at (" + std::to_string(f->x) + ", " + std::to_string(f->y) + ", " + std::to_string(f->z) + ") after " + std::to_string(tick / 20.0) + " s";
			std::cout << "leg -> " << name << ": " << (why.empty() ? "arrived" : why) << " (" << tick / 20.0 << " s)\n";
			test::require(why.empty(), "leg to " + name + ": " + why);
		};
		leg("door_outside");
		leg("door_inside");
		leg("bed");
		leg("roof");

		const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		std::cout << "ksim_made_town: ok (" << total << " s)\n";
	} catch (const std::exception& e) {
		std::cerr << "ksim_made_town: FAIL: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
