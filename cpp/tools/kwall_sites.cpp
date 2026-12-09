// kwall_sites: the made wall's input for every walled town, from the world data (docs/MADE_WALL.md; kenshi-ffmi.90).
//   kwall_sites OUT_DIR [--data DIR]
// Writes kworld::wallSites as files: OUT_DIR/site_<name>.tsv per wall (kwall_gen --site reads it) and OUT_DIR/sites.tsv, the list: name, origin,
// plan box, pieces per role, house rows, zones.
#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/made_wall.hpp"
#include "kworld/zones.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include "tool_args.hpp"

int main(int argc, char** argv)
{
	tool_args(argc, argv, "kwall_sites OUT_DIR [--data DIR]", { "--data" });
	std::string out, dataDir = KENSHI_DATA;
	for (int a = 1; a < argc; ++a)
	{
		const std::string arg = argv[a];
		if (arg == "--data" && a + 1 < argc) dataDir = argv[++a];
		else if (out.empty()) out = arg;
	}
	if (out.empty())
	{
		std::fprintf(stderr, "usage: kwall_sites OUT_DIR [--data DIR]\n");
		return 2;
	}
	try
	{
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const kdata::GameData gd = kworld::loadMergedGameData(dataDir);
		const auto placed = kworld::Zones::load(dataDir).placeMerged(terrain, gd);
		kworld::WallSiteCensus census;
		const std::vector<kworld::WallSite> sites = kworld::wallSites(gd, placed, dataDir, &census);
		std::filesystem::create_directories(out);
		std::ofstream index(std::filesystem::path(out) / "sites.tsv");
		index << "# name\torigin x y z\tplan box x0 z0 x1 z1 (world)\twall\tfence\tconnector\twedge\ttower\tramp\tgate\tturret\thouse rows\tzones\n";
		for (const kworld::WallSite& site : sites)
		{
			std::ofstream(std::filesystem::path(out) / ("site_" + site.name + ".tsv")) << site.text;
			index << site.name << "\t" << site.origin[0] << " " << site.origin[1] << " " << site.origin[2] << "\t" << site.box[0] << " " << site.box[1] << " " << site.box[2] << " " << site.box[3];
			for (const char* role : { "wall", "fence", "connector", "wedge", "tower", "ramp", "gate", "turret" })
				index << "\t" << (site.roles.count(role) != 0 ? site.roles.at(role) : 0);
			index << "\t" << site.houseRows << "\t";
			for (const kworld::ZoneCell& cell : site.cells)
				index << cell.x << "," << cell.z << " ";
			index << "\n";
		}
		std::fprintf(stderr, "placements %zu, wall family rows %zu, walls %zu (%zu with no walkable block: not written), sites written %zu\n", placed.size(), census.familyRows, census.walls,
			census.notWalkable, sites.size());
	}
	catch (const std::exception& e)
	{
		std::fprintf(stderr, "kwall_sites: %s\n", e.what());
		return 1;
	}
	return 0;
}
