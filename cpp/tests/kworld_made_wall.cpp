// The made wall (docs/MADE_WALL.md) from the real world data: the walled towns are found, the gather of a walled zone carries its wall, the wall's
// strip is continuous, its boxes are closed in number, the placed blocks it stands in for are among the gathered buildings, a wall crossing a
// zone border is the same object from both sides, and two gatherers agree.

#include "kdata/gamedata.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/made_wall.hpp"
#include "kworld/zones.hpp"
#include "test_util.hpp"

#include <atomic>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		kworld::AreaGatherer gatherer(dataDir, terrain);

		// the level 2 wall 1.7 k west of Farming Village (zone 48,30; it goes on into 49,30)
		const kworld::AreaGeometry area = gatherer.gather({ 48, 30 }, { 48, 30 });
		test::require(!area.madeWalls.empty(), "zone 48,30 has no made wall");
		const kworld::MadeWall* ring = nullptr;
		for (const auto& made : area.madeWalls)
			if (made->name == "wall_48_30")
				ring = made.get();
		test::require(ring != nullptr, "wall_48_30 is not in the gather of zone 48,30");
		const kwall::Wall& wall = ring->wall;
		test::require(wall.stations.size() >= 90 && wall.boxes.size() >= 2 * (wall.stations.size() - 4), "wall_48_30: " + std::to_string(wall.stations.size()) + " stations, "
			+ std::to_string(wall.boxes.size()) + " boxes");
		std::set<int> runs;
		for (std::size_t i = 1; i < wall.stations.size(); ++i)
		{
			const kwall::Wall::Station& a = wall.stations[i - 1];
			const kwall::Wall::Station& b = wall.stations[i];
			runs.insert(b.run);
			if (a.run != b.run)
				continue;
			// a station at least every 40 u along the centre line; the walkway is 10 to 60 u wide
			const double step = std::hypot((a.inner[0] + a.outer[0] - b.inner[0] - b.outer[0]) / 2, (a.inner[2] + a.outer[2] - b.inner[2] - b.outer[2]) / 2);
			const double width = std::hypot(b.inner[0] - b.outer[0], b.inner[2] - b.outer[2]);
			test::require(step > 0.01 && step < 60.0, "wall_48_30: stations " + std::to_string(i - 1) + " and " + std::to_string(i) + " are " + std::to_string(step) + " u apart");
			test::require(width > 10.0 && width < 60.0, "wall_48_30: station " + std::to_string(i) + " is " + std::to_string(width) + " u wide");
		}
		test::require(runs.size() == 2, "wall_48_30: " + std::to_string(runs.size()) + " runs, want 2 (the gate parts them)");
		std::size_t turrets = 0, lights = 0, nodes = 0;
		for (const kwall::Wall::Mount& m : wall.mounts)
		{
			turrets += m.kind == "turret";
			lights += m.kind == "lightmount";
			nodes += m.kind == "turretnode";
		}
		test::require(turrets == 7 && lights > 0 && nodes > 0, "wall_48_30 mounts: " + std::to_string(turrets) + " turrets, " + std::to_string(lights) + " light mounts, "
			+ std::to_string(nodes) + " turret nodes");
		// every block the wall stands in for is a gathered building, and nothing else is taken
		std::size_t replaced = 0;
		for (const kworld::AreaBuilding& b : area.buildings)
			replaced += area.replacedByMadeWall(b.placed);
		std::size_t expected = 0;
		for (const auto& made : area.madeWalls)
			expected += made->wall.replaced.size();
		test::require(replaced == expected && replaced >= wall.replaced.size() && wall.replaced.size() >= 26, "zone 48,30: " + std::to_string(replaced) + " gathered buildings are replaced, the walls name "
			+ std::to_string(expected));

		// Heft's wall stands in zones 46,16 and 47,16: one object for both
		const kworld::AreaGeometry west = gatherer.gather({ 46, 16 }, { 46, 16 }), east = gatherer.gather({ 47, 16 }, { 47, 16 });
		const auto named = [](const kworld::AreaGeometry& a, const char* name) -> const kworld::MadeWall*
		{
			for (const auto& made : a.madeWalls)
				if (made->name == name)
					return made.get();
			return nullptr;
		};
		test::require(named(west, "wall_46_16") != nullptr && named(west, "wall_46_16") == named(east, "wall_46_16"), "Heft's wall is not one object in zones 46,16 and 47,16");

		// a zone with no wall carries none; a second gatherer makes the same wall
		test::require(gatherer.gather({ 2, 2 }, { 2, 2 }).madeWalls.empty(), "zone 2,2 has a made wall");
		kworld::AreaGatherer again(dataDir, terrain);
		test::require(kworld::areaDigest(again.gather({ 48, 30 }, { 48, 30 })) == kworld::areaDigest(area), "two gatherers give zone 48,30 different digests");

		// kwall::generate from several threads at once gives each wall as one thread alone does (kenshi-ffmi.104)
		const kdata::GameData gameData = kworld::loadMergedGameData(dataDir);
		const std::vector<kworld::WallSite> sites = kworld::wallSites(gameData, kworld::Zones::load(dataDir).placeMerged(terrain, gameData), dataDir);
		const std::string root = std::filesystem::path(dataDir).parent_path().string();
		const auto generateAll = [&](std::size_t threads)
		{
			std::vector<kwall::Wall> walls(sites.size());
			std::atomic<std::size_t> next{ 0 };
			std::vector<std::thread> pool;
			for (std::size_t t = 0; t < threads; ++t)
				pool.emplace_back([&]
				{
					for (std::size_t i = next++; i < sites.size(); i = next++)
					{
						std::string err;
						kwall::generate(sites[i].text, sites[i].name, root, false, walls[i], err);
					}
				});
			for (std::thread& thread : pool)
				thread.join();
			return walls;
		};
		const std::vector<kwall::Wall> alone = generateAll(1), together = generateAll(8);
		for (std::size_t i = 0; i < sites.size(); ++i)
		{
			const kwall::Wall& a = alone[i];
			const kwall::Wall& b = together[i];
			bool same = a.report == b.report && a.boxes == b.boxes && a.stations.size() == b.stations.size() && a.mounts.size() == b.mounts.size() && a.patches.size() == b.patches.size();
			for (std::size_t k = 0; same && k < a.stations.size(); ++k)
				same = a.stations[k].run == b.stations[k].run && a.stations[k].inner == b.stations[k].inner && a.stations[k].outer == b.stations[k].outer;
			for (std::size_t k = 0; same && k < a.mounts.size(); ++k)
				same = a.mounts[k].kind == b.mounts[k].kind && a.mounts[k].at == b.mounts[k].at && a.mounts[k].yaw == b.mounts[k].yaw;
			for (std::size_t k = 0; same && k < a.patches.size(); ++k)
				same = a.patches[k].at == b.patches[k].at;
			test::require(same, sites[i].name + " generated on 8 threads differs from the same wall generated alone");
		}

		std::cout << "made wall: wall_48_30 " << wall.stations.size() << " stations, " << wall.boxes.size() << " boxes, " << wall.replaced.size() << " placed blocks replaced, " << wall.mounts.size()
			<< " mounts; Heft one wall in two zones; " << sites.size() << " walls the same on 8 threads; PASS\n";
	}
	catch (const std::exception& error)
	{
		std::cerr << "made wall: " << error.what() << "\n";
		return 1;
	}
	return 0;
}
