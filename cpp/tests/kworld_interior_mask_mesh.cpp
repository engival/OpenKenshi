// kworld_interior_mask_mesh: the interior volume is the mask's drawn mesh, and a turret on a roof lies outside it (kenshi-k16.7.596, user 2026-12-09;
// client k16.2.565 round 3: the Mounted Crossbows 2881 / 2887 on Holy Farm's 3795-TwoStorey, 4078-D-TwoStorey and 4063-TwoStorey were cut by the
// collision hull, which reaches the roof deck). Real placements: each is inside the house's collision-shape volumes and outside its mesh volumes.
#include "kworld/collision_area.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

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
			std::cerr << "kworld_interior_mask_mesh: SKIPPED: no game data in " << dataDir << "\n";
			return 77;
		}
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		kworld::AreaGatherer gatherer(dataDir, terrain);
		struct Case
		{
			kworld::ZoneCell cell;
			const char* house;	// the building's id
			const char* record;	// its record
			std::vector<const char*> turrets;
		};
		const Case cases[] = {
			{ { 22, 26 }, "22,26/2-Newwworld-INGAME", "3795-TwoStorey", { "22,26/8888-Newwworld-INGAME", "22,26/8900-Newwworld-INGAME" } },
			{ { 23, 22 }, "23,22/854782-rebirth-INGAME", "4078-D-TwoStorey", { "23,22/854952-rebirth-INGAME", "23,22/854954-rebirth-INGAME" } },
			{ { 27, 19 }, "27,19/2-Newwworld-INGAME", "4063-TwoStorey", { "27,19/535-Newwworld-INGAME", "27,19/545-Newwworld-INGAME", "27,19/551-Newwworld-INGAME" } },
		};
		for (const Case& c : cases)
		{
			const kworld::AreaGeometry area = gatherer.gather(c.cell, c.cell);
			const kworld::AreaBuilding* house = nullptr;
			for (const kworld::AreaBuilding& b : area.buildings)
				if (b.id == c.house)
					house = &b;
			test::require(house && house->mask && house->maskMesh && house->placed.buildingID.rfind(c.record, 0) == 0, std::string("house ") + c.house + " not gathered with a mask mesh");
			const kworld::InteriorMaskVolumes xml = kworld::interiorMaskVolumes(*house->mask), mesh = kworld::interiorMaskVolumes(*house->mask, house->maskMesh.get());
			for (const char* id : c.turrets)
			{
				const kworld::AreaBuilding* turret = nullptr;
				for (const kworld::AreaBuilding& b : area.buildings)
					if (b.id == id)
						turret = &b;
				test::require(turret != nullptr, std::string("turret ") + id + " not gathered");
				const std::array<double, 3> at{ turret->placed.x, turret->placed.y, turret->placed.z };
				std::cout << "kworld_interior_mask_mesh: " << id << " (" << turret->placed.buildingID << ") in " << c.record << ": collision volumes "
					<< kworld::insideInteriorMask(xml, at) << ", mesh " << kworld::insideInteriorMask(mesh, at) << "\n";
				test::require(kworld::insideInteriorMask(xml, at), std::string(id) + " is not in the collision hull: the case is not the one the mesh answers");
				test::require(!kworld::insideInteriorMask(mesh, at), std::string(id) + " lies inside the mask mesh of " + c.record);
			}
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "kworld_interior_mask_mesh: FAILED: " << e.what() << "\n";
		return 1;
	}
}
