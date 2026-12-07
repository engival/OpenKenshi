// kenshi-00zbd.29: a `.kscen` `research sid=<RESEARCH>` line adds completed research to the player faction at start, so an inside-only BUILDING record
// the start set locks passes the build-order unlock check (docs/reference/SCENARIO_IMPORT.md). Without the line the same order is refused `locked`;
// a missing or non-RESEARCH sid fails the load, naming it. Needs the world navmesh bake (argv[1], exit 77 without; the order's other tests may refuse it, only `locked` is asserted).
#include "ksim/combat/combat_data.hpp"
#include "ksim/nav/navigator.hpp"
#include "kworld/coords.hpp"
#include "nav_source.hpp"
#include "ksim/core/command.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/save/scenario_file.hpp"
#include "ksim/core/simulation.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace {

std::string slurp(const std::string& path)
{
	std::ifstream in(path);
	std::ostringstream text;
	text << in.rdbuf();
	return text.str();
}

// Loads the base fixture plus `extra` lines and returns what checkBuildPlace says about `record`.
std::string judge(const std::string& base, const std::string& extra, const std::string& record, const std::shared_ptr<const kdata::GameData>&, const std::string& world)
{
	const std::string path = "ksim_kscen_research.kscen";
	std::ofstream(path) << base << extra;
	const scenario::File file = scenario::parseFile(path);
	const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
	SpawnOptions spawn;
	spawn.seed = 7;
	Simulation sim = Simulation::newGame(KENSHI_DATA, order, spawn);
	sim.markPristine();
	const std::shared_ptr<const kdata::GameData> gameData = sim.gameData();
	const std::shared_ptr<const CombatData> combatData = CombatData::build(*gameData, KENSHI_DATA);
	CombatSettings settings;
	settings.substeps = 2;
	sim.enableCombat(combatData, settings);
	const kworld::ZoneCell zone = kworld::zoneCellOf(file.centreX, file.centreZ);
	std::vector<kworld::ZoneCell> zones;
	for (int dz = -1; dz <= 1; ++dz)
		for (int dx = -1; dx <= 1; ++dx)
			zones.push_back({zone.x + dx, zone.z + dz});
	NativeCacheOptions cache;
	cache.worldKey = kworld::dataHash(order);
	sim.enableNavigation(test::bakeNav() ? test::openWorldNav(world, zones) : MeshNavigator::openNative(KENSHI_DATA, zones, {}, gameData.get(), cache));
	simlink::ServerContext context;
	context.gameData = gameData;
	scenario::check(*gameData, file);
	sim.newWorld();
	sim.run(1);
	scenario::apply(sim, *gameData, *combatData, context, file, 5);
	BuildOrder build;
	build.record = record;
	build.x = file.centreX;
	build.z = file.centreZ;
	return sim.checkBuildPlace(build);
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		const std::string fixture = KSIM_KSCEN_FIXTURE;
		const kworld::ZoneCell centre = kworld::zoneCellOf(scenario::parseFile(fixture).centreX, scenario::parseFile(fixture).centreZ);
		if (argc < 2 || !test::worldRegionReady(std::string(argv[1]), centre.x, centre.z))
		{
			std::cout << "ksim_kscen_research: SKIPPED: needs the world navmesh bake (pass its directory)\n";
			return 77;
		}
		const std::string world = argv[1];
		const std::string base = slurp(KSIM_KSCEN_FIXTURE);
		test::require(!base.empty(), "the fixture reads");
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::int32_t buildingType = kworld::itemTypeByName("BUILDING");
		const std::int32_t researchType = kworld::itemTypeByName("RESEARCH");
		// The start set's unlocked buildings: an inside-only piece (interior, not exterior, creates a player town) outside it.
		SpawnOptions spawn;
		spawn.seed = 7;
		Simulation probe = Simulation::newGame(KENSHI_DATA, order, spawn);
		const std::vector<std::string> startUnlocked = probe.unlockedBuildings(probe.completedResearch());
		std::string research;
		std::string piece;
		for (const kdata::Record* rec : gd->byType(researchType))
		{
			if (rec->boolOr("REMOVED", false))
				continue;
			const kdata::RefCategory* refs = rec->findRefs("enable buildings");
			if (refs == nullptr)
				continue;
			for (const kdata::RefEntry& entry : refs->entries)
			{
				const kdata::Record* b = gd->find(entry.targetID);
				if (b != nullptr && b->type == buildingType && !b->boolOr("REMOVED", false) && b->boolOr("is interior furniture", false) && !b->boolOr("is exterior furniture", false)
					&& b->boolOr("creates player town", true) && std::find(startUnlocked.begin(), startUnlocked.end(), b->stringID) == startUnlocked.end() && research.empty())
				{
					research = rec->stringID;
					piece = b->stringID;
				}
			}
		}
		test::require(!research.empty(), "an inside-only piece the start set locks, and a research that enables it");
		std::cout << "research " << research << " unlocks inside-only piece " << piece << " (" << gd->find(piece)->name << ")\n";
		test::require(judge(base, "", piece, gd, world) == "locked", "without a research line the piece is locked");
		test::require(judge(base, "research sid=" + research + "\n", piece, gd, world) != "locked", "with the research line the piece passes the unlock check");
		bool refused = false;
		try { judge(base, "research sid=" + piece + "\n", piece, gd, world); } catch (const std::exception& e) { refused = std::string(e.what()).find(piece) != std::string::npos; }
		test::require(refused, "a non-RESEARCH sid fails the load, naming it");
		std::cout << "ksim_kscen_research: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_kscen_research: FAIL: " << e.what() << "\n";
		return 1;
	}
}
