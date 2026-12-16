// Town population rewrites a building's interior layout from the template it assigns (kenshi-k16.7.668; kinspect findings/rwh316_*,
// rwh326_*, rwh327_*): a new game's World's End Storm House (-25280, -86163; the zone file says Hydroponic) is the Waystation bar.
// The in-repo cases are the Storm House and the three Heft 4104-D shells of rwh316. With KSIM_RWH327_TABLE set to the oracle's
// rwh327_town_interior_layouts_table.tsv, every one of its 81 rows must agree too (the table is game-derived: it is not in the repo).

#include "kworld/collision.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/layouts.hpp"
#include "kworld/townpopulate.hpp"
#include "kworld/towns.hpp"
#include "kworld/zones.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

int failures = 0;

void check(bool condition, const std::string& what)
{
	std::printf("%s  %s\n", condition ? "ok" : "FAIL", what.c_str());
	failures += condition ? 0 : 1;
}

std::vector<std::string> splitTabs(const std::string& line)
{
	std::vector<std::string> fields;
	std::istringstream stream(line);
	std::string field;
	while (std::getline(stream, field, '\t'))
		fields.push_back(field);
	return fields;
}

const kworld::PlacedInstance* nearest(const std::vector<kworld::PlacedInstance>& placed, double x, double z)
{
	const kworld::PlacedInstance* best = nullptr;
	double bestD = 1e30;
	for (const kworld::PlacedInstance& p : placed)
	{
		const double d = std::hypot(p.x - x, p.z - z);
		if (d < bestD)
		{
			bestD = d;
			best = &p;
		}
	}
	return bestD < 2.0 ? best : nullptr;
}

} // namespace

int main()
{
	const std::string dataDir = KENSHI_DATA;
	const kdata::GameData gameData = kworld::loadMergedGameData(dataDir);
	const auto heightmap = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
	const std::vector<kworld::PlacedInstance> shipped = kworld::Zones::load(dataDir).placeMerged(heightmap, gameData);
	std::vector<kworld::PlacedInstance> placed = shipped;
	const kworld::Towns towns = kworld::Towns::join(gameData, dataDir);
	kworld::CollisionLibrary library(dataDir, gameData);
	const kworld::InteriorLayouts layouts = kworld::InteriorLayouts::load(dataDir);
	kworld::applyTownTemplates(gameData, towns, layouts, library, placed);

	const kworld::PlacedInstance* storm = nearest(placed, -25280.0, -86163.0);
	check(storm != nullptr, "the Storm House placement is at -25280, -86163");
	if (storm != nullptr)
	{
		check(storm->interiorLayout == "Bar", "population gives it the Bar layout, not " + (nearest(shipped, -25280.0, -86163.0) != nullptr ? nearest(shipped, -25280.0, -86163.0)->interiorLayout : std::string("?")));
		check(storm->label == "Waystation", "its name is the template's building name: " + storm->label);
	}

	std::size_t changed = 0;
	for (std::size_t i = 0; i < placed.size(); ++i)
		changed += placed[i].interiorLayout != shipped[i].interiorLayout ? 1 : 0;
	std::printf("%zu placements change layout against the zone files\n", changed);

	if (const char* table = std::getenv("KSIM_RWH327_TABLE"))
	{
		std::ifstream in(table);
		std::string line;
		std::getline(in, line);
		int rows = 0, bad = 0;
		while (std::getline(in, line))
		{
			const std::vector<std::string> f = splitTabs(line);
			if (f.size() < 14)
				continue;
			const double x = std::atof(f[5].c_str()), z = std::atof(f[6].c_str());
			const kworld::PlacedInstance* p = nearest(placed, x, z);
			++rows;
			const std::string saveLayout = f[11];
			const bool agree = p != nullptr && p->interiorLayout == saveLayout;
			if (!agree)
			{
				++bad;
				std::printf("row %s %s: oracle '%s' (%s), ours '%s'\n", f[0].c_str(), f[2].c_str(), saveLayout.c_str(), f[13].c_str(),
					p != nullptr ? p->interiorLayout.c_str() : "<no placement>");
			}
		}
		check(rows == 81 && bad == 0, "all " + std::to_string(rows) + " rwh327 rows agree (" + std::to_string(bad) + " differ)");
	}
	return failures == 0 ? 0 : 1;
}
