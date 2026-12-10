// knav_interior_cull: another building's solids lose their upward faces inside a building's interior mask parts (kworld::insideInteriorMask) (kenshi-k16.7.585,
// docs/MADE_WALL.md "Interiors"). Zone 43,11 (Sho-Battai, wall blocks running into houses): after cuttersOfArea no upward triangle of a
// solid other than the hull's own building lies inside the hull, and the cull took triangles there (before it, wall tops lay inside).
#include "knav/area.hpp"
#include "knav/ground.hpp"
#include "knav/native_tiles.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		if (!std::filesystem::exists(dataDir + "/newland/land/fullmap.tif"))
		{
			std::cerr << "knav_interior_cull: SKIPPED: no game data in " << dataDir << "\n";
			return 77;
		}
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kworld::ZoneCell cell{ 43, 11 };
		const knav::NavConfig config = knav::configForWorldZones(cell, cell);
		kworld::AreaGatherer gatherer(dataDir, terrain);
		knav::ground::CutterCounts counts;
		const std::vector<knav::ground::Cutter> cutters = knav::ground::cuttersOfArea(gatherer.gather(cell, cell), terrain,
			config.originX + config.window.x0 * config.tileSize, config.originZ + config.window.z0 * config.tileSize,
			config.originX + (config.window.x1 + 1) * config.tileSize, config.originZ + (config.window.z1 + 1) * config.tileSize, &counts);
		std::cout << "knav_interior_cull: " << counts.cullTris << " upward triangles of " << counts.cullSolids << " solids cut at interiors\n";
		test::require(counts.cullTris > 0, "the cull took no triangle in Sho-Battai: a wall piece's top inside a house's hull stays");
		// what is left inside a hull: an upward triangle of a solid of another building with its centroid deeper than 1 cm inside
		std::size_t inside = 0, hulls = 0;
		for (const knav::ground::Cutter& h : cutters)
		{
			if (!h.carve || !h.maskParts)
				continue;
			++hulls;
			for (const knav::ground::Cutter& c : cutters)
			{
				if (c.carve || c.prebuilt || c.label == h.label || c.label == "foliage" || c.label.rfind("feature @", 0) == 0)
					continue;
				for (std::size_t t = 0; t + 2 < c.tris.size(); t += 3)
				{
					const auto& a = c.tris[t];
					const std::array<double, 3> u{ c.tris[t + 1][0] - a[0], c.tris[t + 1][1] - a[1], c.tris[t + 1][2] - a[2] }, w{ c.tris[t + 2][0] - a[0], c.tris[t + 2][1] - a[1], c.tris[t + 2][2] - a[2] };
					const std::array<double, 3> n{ u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
					if (n[1] <= 0.3 * std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]))
						continue;
					// the mask mesh's cut is by quarters of a triangle (4 rounds): a kept piece may have a corner in; its centroid is out
					const std::array<double, 3> centroid{ (a[0] + c.tris[t + 1][0] + c.tris[t + 2][0]) / 3, (a[1] + c.tris[t + 1][1] + c.tris[t + 2][1]) / 3, (a[2] + c.tris[t + 1][2] + c.tris[t + 2][2]) / 3 };
					if (kworld::insideInteriorMask(*h.maskParts, centroid, 0.01))
						++inside;
				}
			}
		}
		std::cout << "knav_interior_cull: " << hulls << " interior hulls, " << inside << " upward triangles of other buildings inside their parts\n";
		test::require(hulls > 0, "no interior hull gathered in zone 43,11");
		test::require(inside == 0, std::to_string(inside) + " upward triangles of another building's solid lie inside an interior mask part");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_interior_cull: FAILED: " << e.what() << "\n";
		return 1;
	}
}
