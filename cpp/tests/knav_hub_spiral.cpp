// Hub Watchtower spiral, floor 1 -> floors 2 and 3 (kenshi-k16.7.649, client kenshi-k16.7.648): from floor 1 at (-51793 1907 4851) the
// moves to (-51760 1963 4840) and (-51800 2066 4832) were refused no_route. Runtime mesh over the zones round the tower; exit 77
// without the game's navtiles.

#include "ksim/nav/navigator.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "knav_hub_spiral: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const kworld::ZoneCell mid = kworld::zoneCellOf(-51793.0, 4851.0);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ mid.x + dx, mid.z + dz });
		const auto nav = test::openWorldNav("", zones);
		constexpr double kBody = 4.0;
		const struct { double x, y, z; } goals[] = { { -51760.0, 1963.0, 4840.0 }, { -51800.0, 2066.0, 4832.0 }, { -51773.0, 1778.0, 4841.0 } };
		for (const auto& g : goals)
		{
			const ksim::Route up = nav->routeFrom({ -51792.9, 1907.1, 4850.9 }, g.x, g.z, g.y, false, kBody, true);
			std::cout << "goal y " << g.y << ": found " << up.found << " approach " << up.approach << " check " << up.check
				<< " end y " << (up.heights.empty() ? 0.0 : up.heights.back()) << "\n";
			test::require(up.found && !up.approach, std::string("refused: ") + std::string(up.check));
			test::require(std::fabs(up.heights.back() - g.y) < 12.0, "the route ends on another floor");
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_hub_spiral: FAILED: " << e.what() << "\n";
		return 1;
	}
}
