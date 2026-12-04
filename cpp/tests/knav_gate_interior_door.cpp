// A gate whose passage floor lies in its own interior mesh, under the door slab (kenshi-k16.7.467; NAV_VALIDATION.md "Cause 1"). surfgen paints no door
// face for it on the zone side and the world mesh holds no floor under the slab, so cutUnkeyedDoors fell through and the gate could not be shut. The
// door volume is now the exe's (the shape's hull moved 5 u down, kenshi-rwh.401), so the floor under the slab is door. Bakes zone 6,23 from the game data and checks the gate's key is on door
// polygons that cover the slab (several hundred u2, not a sliver).

#include "knav/area.hpp"
#include "knav/navmesh.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>

#include <cmath>
#include <iostream>
#include <string>

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kworld::ZoneCell cell{ 6, 23 };
		const knav::AreaGeometry area = knav::gatherArea(dataDir, terrain, cell, cell);
		const knav::NavConfig config = knav::configForWorldZones(cell, cell);
		const knav::NavMesh mesh = knav::NavMesh::fromTiles(config, knav::bakeZone(config, terrain, area,
			knav::zoneBakeSeeds(terrain, area, knav::readSeedsDef(dataDir + "/navtiles"), cell, config.waterLevel), 4));
		constexpr std::uint64_t kGate = 4491257949469780577ull;
		double keyed = 0;
		for (const knav::BakedTile& baked : mesh.tiles())
		{
			const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
			for (const knav::DoorPoly& door : baked.doors)
			{
				if (!tile || door.door != kGate)
					continue;
				const dtPoly& poly = tile->polys[door.poly];
				double twice = 0;
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
					twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
				}
				keyed += std::fabs(twice) / 2;
			}
		}
		std::cout << "gate door polygons: " << keyed << " u2\n";
		test::require(keyed > 100.0, "the gate in zone 6,23 (floor in its own interior mesh) has door polygons over its slab");
		std::cout << "knav_gate_interior_door ok\n";
	}
	catch (const std::exception& e)
	{
		std::cerr << "knav_gate_interior_door: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
