// A game start loads each zone once from its right source (kenshi-k16.7.599.3): the resident load with a plan (a save's player buildings and town
// versions known first) holds, per zone, the same tiles byte for byte as the old path (base load, then stand the buildings, then swap the variants),
// and loads no base tile to replace it. A player building is saved (as knav_sidecar does), the plan read from the save file, both paths run over a
// private cache on the zones around the building and a variant town's zones. Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "ksim/core/simulation.hpp"
#include "ksim/core/command.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "knav/native.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "build_altitude.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstring>
#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <set>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace
{
constexpr std::size_t dtAlign4(std::size_t size) { return (size + 3) & ~static_cast<std::size_t>(3); }

void check(bool condition, const std::string& what)
{
	test::require(condition, what);
	std::printf("ok  %s\n", what.c_str());
}
}

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_nav_load_plan: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, {});
		SpawnOptions spawn;
		spawn.seed = 1;
		const double bx = 29990.818, bz = -83488.695;
		const kworld::ZoneCell home = kworld::zoneCellOf(bx, bz);
		const std::string path = std::string(KSIM_BINARY_DIR) + "/ksim_nav_load_plan.ksav";
		std::remove((path + ".knavz").c_str());

		// The save: a constructed player building.
		Simulation game = Simulation::newGame(KENSHI_DATA, order, spawn);
		const auto gameData = game.gameData();
		game.setGameData(gameData);
		const kdata::Record* faction = nullptr;
		for (const kdata::Record* record : gameData->byType(kworld::itemTypeByName("FACTION")))
			if (record->name == "Nameless")
				faction = record;
		test::require(faction != nullptr, "the Nameless faction record");
		game.createPlayerFaction(faction->stringID);
		game.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, {home}, {}, gameData.get(), NativeCacheOptions{}));
		BuildOrder build;
		for (const std::string& sid : game.unlockedBuildings(game.completedResearch()))
		{
			const kdata::Record* record = gameData->find(sid);
			if (record != nullptr && record->findRefs("doors") != nullptr && !record->findRefs("doors")->entries.empty())
			{
				build.record = sid;
				break;
			}
		}
		test::require(!build.record.empty(), "an unlocked building with doors");
		build.x = bx;
		build.z = bz;
		build.y = game.groundHeight(bx, bz).value_or(0.0);
		test::require(test::settleBuildAltitude(game, build).empty(), "the order is placeable at an altitude inside the window");
		game.enqueue(Command::buildPlace(build));
		game.run(3);
		game.saveGame(path);

		MeshNavigator::GamePlan plan = Simulation::gamePlanOfSave(path, *gameData, game.world().loadOrder());
		check(plan.placed.size() == 1, "the plan read from the save holds the player building");
		check(plan.sidecar == path + ".knavz", "the plan names the sidecar beside the save");

		NativeCacheOptions cache;
		cache.dir = std::string(KSIM_BINARY_DIR) + "/navcache_load_plan";
		std::filesystem::remove_all(cache.dir);
		cache.sharedDir.clear();
		cache.worldKey = kworld::dataHash(order);
		cache.keepTrees = 1;
		const auto log = [](const std::string&) {};
		const auto probe = MeshNavigator::openNative(KENSHI_DATA, {}, log, gameData.get(), cache);
		const kworld::TownVariant* variant = nullptr;
		const auto nearHome = [&](const kworld::TownVariant& one)
		{
			for (const kworld::ZoneCell zone : one.zones)
				if (std::abs(zone.x - home.x) <= 1 && std::abs(zone.z - home.z) <= 1)
					return true;
			return false;
		};
		for (const kworld::TownVariant& one : probe->townVariants())
			if (variant == nullptr && !one.zones.empty() && !nearHome(one))
				variant = &one;
		check(variant != nullptr, "a variant town with zones away from the building");
		plan.townVersions[variant->root] = variant->sid;

		std::set<int> wanted;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				wanted.insert(kworld::zoneIndexOf({home.x + dx, home.z + dz}));
		for (const kworld::ZoneCell zone : variant->zones)
			wanted.insert(kworld::zoneIndexOf(zone));
		std::vector<kworld::ZoneCell> zones;
		for (const int index : wanted)
			zones.push_back(kworld::zoneCellOfIndex(index));
		std::printf("%zu zones; variant %s of %s\n", zones.size(), variant->sid.c_str(), variant->root.c_str());

		// Today's path: the base world resident, then the buildings stand, then the town's version swaps in. This also fills the cache.
		const auto old = MeshNavigator::openNative(KENSHI_DATA, {}, log, gameData.get(), cache);
		old->makeResident(zones);
		std::size_t oldTiles = 0;
		old->standBuildings(plan.placed, &oldTiles);
		old->swapTownVariant(variant->root, variant->sid);
		check(oldTiles > 0, "the old path stands the building over base tiles it loaded (" + std::to_string(oldTiles) + " replaced)");

		// The plan's path.
		const auto fresh = MeshNavigator::openNative(KENSHI_DATA, {}, log, gameData.get(), cache);
		fresh->planGame(plan);
		fresh->makeResident(zones);
		check(fresh->loadReplacedTiles() == 0, "the planned load replaced no loaded tile");
		check(fresh->stoodBuildings() > 0, "the building stood before the load");
		check(fresh->townVersion(variant->root) == variant->sid, "the town is already (before any swap) in the variant's version");
		fresh->standBuildings(plan.placed); // what Simulation's restand does after the load: the planned ones are not stood twice
		check(fresh->swapTownVariant(variant->root, variant->sid), "the variant swap after the load is accepted (and does nothing)");
		check(fresh->stoodBuildings() == old->stoodBuildings(), "the later stand added nothing");

		// The tiles' bytes: Detour keeps its link table (neighbour polygon refs, which carry the tile pool's slot numbers, and each polygon's
		// firstLink) in the tile data, so two loads that add the same tiles in another order differ there and nowhere else. Compared: the whole
		// tile but that table.
		const auto sameButLinks = [](const knav::BakedTile& a, const knav::BakedTile& b)
		{
			if (a.data.size() != b.data.size() || a.doors.size() != b.doors.size())
				return false;
			const auto* header = reinterpret_cast<const dtMeshHeader*>(a.data.data());
			const std::size_t polys = dtAlign4(sizeof(dtMeshHeader)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(header->vertCount));
			const std::size_t links = polys + dtAlign4(sizeof(dtPoly) * static_cast<std::size_t>(header->polyCount));
			const std::size_t rest = links + dtAlign4(sizeof(dtLink) * static_cast<std::size_t>(header->maxLinkCount));
			if (std::memcmp(a.data.data(), b.data.data(), polys) != 0 || std::memcmp(a.data.data() + rest, b.data.data() + rest, a.data.size() - rest) != 0)
				return false;
			for (int i = 0; i < header->polyCount; ++i)
			{
				dtPoly one = reinterpret_cast<const dtPoly*>(a.data.data() + polys)[i], two = reinterpret_cast<const dtPoly*>(b.data.data() + polys)[i];
				one.firstLink = two.firstLink = 0;
				if (std::memcmp(&one, &two, sizeof(dtPoly)) != 0)
					return false;
			}
			return true;
		};
		std::size_t different = 0, linksOnly = 0, onlyNew = 0;
		for (const knav::BakedTile& tile : old->mesh().tiles())
		{
			const knav::BakedTile* other = fresh->mesh().tile(tile.x, tile.z);
			if (other == nullptr)
				++onlyNew;
			else if (other->data != tile.data)
				++different, linksOnly += sameButLinks(tile, *other) ? 1 : 0;
		}
		std::printf("tiles %zu: %zu with other bytes, of them %zu differ in the link table only; %zu missing in the new load\n", old->mesh().tiles().size(), different, linksOnly, onlyNew);
		check(onlyNew == 0 && linksOnly == different, "every tile is the old path's but for the link table (Detour's neighbour refs follow the order tiles were added)");
		check(fresh->mesh().tiles().size() == old->mesh().tiles().size() && fresh->mesh().polyCount() == old->mesh().polyCount(), "the same tile and polygon counts");

		std::filesystem::remove_all(cache.dir);
		std::remove(path.c_str());
		std::printf("PASS\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_nav_load_plan: " << e.what() << "\n";
		return 1;
	}
}
