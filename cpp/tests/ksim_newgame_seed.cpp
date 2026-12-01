// A seedless server rolls a new world seed per new game (kenshi-zj3k): with Simulation::setRollSeedPerGame each new_world gives a new
// seed, so a start's squad (names included, startSquad) changes per game; a pinned seed gives the same squad every time; a save keeps
// its own seed and names.

#include "ksim/combat/combat_data.hpp"
#include "ksim/core/simulation.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "test_util.hpp"
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <string>

using namespace ksim;

int main()
{
	try
	{
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		SpawnOptions options;
		options.seed = 1;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
		sim.markPristine();
		CombatSettings settings;
		sim.enableCombat(CombatData::build(*sim.gameData(), KENSHI_DATA), settings);
		const StartOff* start = nullptr;
		for (const StartOff& candidate : sim.startCatalog()->all())
			start = candidate.name == "Nobodies" ? &candidate : start;
		test::require(start != nullptr, "the Nobodies start-off exists");
		const auto look = [&]()
		{
			std::string all = std::to_string(sim.seed());
			for (const StartMember& member : sim.startSquad(*start))
				all += "|" + member.name;
			return all;
		};
		const std::string pinned = look();
		sim.newWorld();
		test::require(look() == pinned && sim.seed() == 1, "a pinned seed: new_world keeps seed and squad");
		sim.setRollSeedPerGame(true);
		std::set<std::string> rolled;
		for (int game = 0; game < 4; ++game)
		{
			sim.newWorld();
			rolled.insert(look());
		}
		test::require(rolled.size() == 4, "a rolled seed: four new games, four different seeds and squads");
		const std::string kept = look();
		std::ostringstream saved;
		sim.save(saved);
		sim.newWorld();
		std::istringstream back(saved.str());
		sim.reload(back);
		test::require(look() == kept, "a save keeps its seed and so its names");
		std::cout << "ksim_newgame_seed: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_newgame_seed: FAILED: " << e.what() << "\n";
		return 1;
	}
}
