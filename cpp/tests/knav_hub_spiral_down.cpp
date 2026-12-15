// Hub Watchtower floor 3 -> ground outside (kenshi-k16.7.654, client bug kenshi-k16.7.653): the last move of the tower_spiral script was
// refused no_route in 2 of 3 client runs. Plans it from the logged start under shuffled tile load orders (the one input that varies without
// the sim); not reproduced, so this pins the passing case. Runtime mesh over the zones round the tower; exit 77 without the game navtiles.

#include "ksim/nav/navigator.hpp"
#include "knav/navmesh.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <filesystem>
#include <iostream>

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "knav_hub_spiral_down: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const kworld::ZoneCell mid = kworld::zoneCellOf(-51793.0, 4851.0);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ mid.x + dx, mid.z + dz });
		constexpr double kBody = 4.0;
		int refused = 0;
		int planned = 0;
		std::mt19937 rng(7);
		for (int order = 0; order < 16; ++order)
		{
			if (order != 0)
				std::shuffle(zones.begin(), zones.end(), rng);
			const auto nav = test::openWorldNav("", zones);
			for (const double y : { 2065.833, 2065.8 })
				for (int rep = 0; rep < 3; ++rep)
				{
					const ksim::Route r = nav->routeFrom({ -51799.797, y, 4832.129 }, -51773.0, 4841.0, 1778.0, false, kBody, true);
					++planned;
					if (!r.found || r.approach)
					{
						++refused;
						std::cout << "refused in order " << order << " y " << y << ": check " << r.check << " approach " << r.approach << "\n";
					}
				}
		}
		std::cout << "refused " << refused << " of " << planned << "\n";
		test::require(refused == 0, "floor 3 -> ground refused with some tile load orders");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_hub_spiral_down: FAILED: " << e.what() << "\n";
		return 1;
	}
}
