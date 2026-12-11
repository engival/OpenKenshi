// The per-save navmesh sidecar `<save>.knavz` (kenshi-k16.24.20; docs/formats/NAVMESH_CACHE.md "Per-save sidecar"). A constructed player building is saved;
// the first load has no sidecar and rebakes its zone, its save writes the sidecar; the second load reads the sidecar (no rebake, counted) and routes and
// hashes as the first; a sidecar of another recipe or a damaged one rebakes with the same result; the sidecar is not in the save (no file change to the
// ksav, the state hash is the same with and without it). Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "ksim/core/simulation.hpp"
#include "ksim/core/command.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "knav/native.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "build_altitude.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace
{
std::string readFile(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
void writeFile(const std::string& path, const std::string& bytes) { std::ofstream(path, std::ios::binary) << bytes; }
}

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "knav_sidecar: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, {});
		SpawnOptions spawn;
		spawn.seed = 1;
		const double bx = 29990.818, bz = -83488.695;
		const kworld::ZoneCell zone = kworld::zoneCellOf(bx, bz);
		const std::string path = std::string(KSIM_BINARY_DIR) + "/knav_sidecar.ksav";
		const std::string sidecar = path + ".knavz";
		std::remove(sidecar.c_str());

		Simulation game = Simulation::newGame(KENSHI_DATA, order, spawn);
		const auto gameData = game.gameData();
		game.setGameData(gameData);
		const kdata::Record* faction = nullptr;
		for (const kdata::Record* record : gameData->byType(kworld::itemTypeByName("FACTION")))
			if (record->name == "Nameless")
				faction = record;
		test::require(faction != nullptr, "the Nameless faction record");
		game.createPlayerFaction(faction->stringID);
		game.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, {zone}, {}, gameData.get(), NativeCacheOptions{}));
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
		test::require(test::waitStandBake(game), "the construction's zone bake landed");
		game.saveGame(path);
		test::require(std::filesystem::is_regular_file(sidecar), "a save with a stood player building writes the sidecar");
		std::remove(sidecar.c_str()); // the first load of a save that never had one

		const auto route = [&](const MeshNavigator& nav)
		{
			std::vector<knav::Position> points;
			for (int k = 0; k < 8; ++k)
			{
				const double a = k * 0.785398;
				if (const auto start = nav.walker().snap({bx + 250.0 * std::cos(a), build.y, bz + 250.0 * std::sin(a)}, 60.0, nullptr, 40.0))
				{
					const Route found = nav.routeFrom(*start, bx, bz, std::nullopt, false, {});
					for (const auto& point : found.points)
						points.push_back(knav::Position{point.x, 0.0, point.z});
				}
			}
			return points;
		};
		const auto loadOnce = [&](std::size_t& hits, std::size_t& rebakes, std::uint64_t& hash, std::vector<knav::Position>& points)
		{
			Simulation loaded = Simulation::loadGame(KENSHI_DATA, order, path, false, nullptr, RegionConfig{});
			loaded.setGameData(gameData);
			loaded.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, {zone}, {}, gameData.get(), NativeCacheOptions{}));
			hits = loaded.navigation()->sidecarZoneHits();
			rebakes = loaded.navigation()->standRebakes();
			hash = loaded.stateHash();
			points = route(*loaded.navigation());
			loaded.saveGame(path);
		};
		std::size_t hits = 0, rebakes = 0;
		std::uint64_t firstHash = 0, hash = 0;
		std::vector<knav::Position> firstRoute, points;
		const std::string saveBytes = readFile(path);
		loadOnce(hits, rebakes, firstHash, firstRoute);
		std::cout << "first load: " << hits << " sidecar zones, " << rebakes << " rebaked\n";
		test::require(hits == 0 && rebakes > 0, "the first load has no sidecar and rebakes");
		test::require(std::filesystem::is_regular_file(sidecar), "the first load's save writes the sidecar");
		test::require(!firstRoute.empty(), "a route from the street reaches the building");
		const std::string goodSidecar = readFile(sidecar);

		writeFile(path, saveBytes); // the save's own bytes, the sidecar beside it
		loadOnce(hits, rebakes, hash, points);
		std::cout << "second load: " << hits << " sidecar zones, " << rebakes << " rebaked\n";
		test::require(hits > 0 && rebakes == 0, "the second load reads the sidecar and rebakes nothing");
		test::require(hash == firstHash, "the same state hash with and without the sidecar");
		test::require(points.size() == firstRoute.size(), "the same routes from the sidecar's tiles");
		for (std::size_t i = 0; i < points.size(); ++i)
			test::require(points[i].x == firstRoute[i].x && points[i].y == firstRoute[i].y && points[i].z == firstRoute[i].z, "route point " + std::to_string(i) + " is the same");

		// A stale recipe (the first entry's recipe field: magic 4, version 4, count 4, zone 8) rebakes.
		std::string stale = goodSidecar;
		const std::uint32_t other = MeshNavigator::nativeCacheRecipe() + 1;
		std::memcpy(stale.data() + 20, &other, sizeof(other));
		writeFile(sidecar, stale);
		writeFile(path, saveBytes);
		loadOnce(hits, rebakes, hash, points);
		std::cout << "stale recipe: " << hits << " sidecar zones, " << rebakes << " rebaked\n";
		test::require(hits == 0 && rebakes > 0 && hash == firstHash, "a sidecar of another recipe rebakes");

		// A stale key (the entry's key field) rebakes.
		std::string wrongKey = goodSidecar;
		wrongKey[24] = static_cast<char>(wrongKey[24] ^ 0x5a);
		writeFile(sidecar, wrongKey);
		writeFile(path, saveBytes);
		loadOnce(hits, rebakes, hash, points);
		test::require(hits == 0 && rebakes > 0 && hash == firstHash, "a sidecar with another key rebakes");

		// A truncated or garbage sidecar is a rebake, never a load failure.
		writeFile(sidecar, goodSidecar.substr(0, goodSidecar.size() / 2));
		writeFile(path, saveBytes);
		loadOnce(hits, rebakes, hash, points);
		test::require(hits == 0 && rebakes > 0 && hash == firstHash, "a truncated sidecar rebakes");
		writeFile(sidecar, "not a sidecar");
		writeFile(path, saveBytes);
		loadOnce(hits, rebakes, hash, points);
		test::require(hits == 0 && rebakes > 0 && hash == firstHash, "a garbage sidecar rebakes");

		std::remove(path.c_str());
		std::remove(sidecar.c_str());
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << "knav_sidecar: " << e.what() << "\n";
		return 1;
	}
}
