// The town populate's assignment as the bake sees it (kworld/townpopulate.hpp), one tab-separated row per building the populate gave a
// different template or interior layout than the zone state's: town, zone, placement id, building, base template, assigned template, ruined (base -> assigned),
// interior layout (zone -> assigned; the layout column of a building the populate did not lay out repeats the zone's).
// Usage: kworld_town_templates [DATA_DIR]   (kenshi-k16.7.571; the input of kenshi-k16.7.572)

#include "kworld/collision.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/layouts.hpp"
#include "kworld/townpopulate.hpp"
#include "kworld/towns.hpp"
#include "kworld/zones.hpp"
#include "tool_args.hpp"

#include <cstdio>
#include <exception>
#include <string>
#include <unordered_map>
#include <vector>

int main(int argc, char** argv)
{
	tool_args(argc, argv, "kworld_town_templates [DATA_DIR]");
	const std::string dataDir = argc > 1 ? argv[1] : KENSHI_DATA;
	try
	{
		const kdata::GameData gameData = kworld::loadMergedGameData(dataDir);
		const auto heightmap = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		std::vector<kworld::PlacedInstance> placed = kworld::Zones::load(dataDir).placeMerged(heightmap, gameData);
		const kworld::Towns towns = kworld::Towns::join(gameData, dataDir);
		kworld::CollisionLibrary library(dataDir, gameData);
		const kworld::InteriorLayouts layouts = kworld::InteriorLayouts::load(dataDir);
		const kworld::CollectedSites collected = kworld::collectTownSites(gameData, towns, layouts, library, placed);
		const kworld::TownAssignment result = kworld::assignTownSites(gameData, towns, kworld::freshWorldHolds(gameData), collected.sites);
		std::unordered_map<std::uint64_t, std::string> townOfHand;
		for (const kworld::TownPlacement& placement : towns.placements())
			townOfHand.emplace(placement.hand, placement.targetID);
		const auto nameOf = [&](const std::string& sid)
		{
			const kdata::Record* record = sid.empty() ? nullptr : gameData.find(sid);
			return record != nullptr ? record->name : std::string();
		};
		std::size_t changed = 0, ruins = 0, gates = 0;
		for (std::size_t i = 0; i < collected.sites.size(); ++i)
		{
			const kworld::PlacedInstance& p = placed[collected.placement[i]];
			const kworld::TownSiteOut& out = result.sites[i];
			if (out.hand == 0)
				continue;
			const std::string assigned = out.assigned != nullptr ? out.assigned->stringID : std::string();
			const std::string layoutAfter = out.laidOut && !collected.sites[i].gate ? kworld::townLayout(*out.assigned).interior : p.interiorLayout;
			if (assigned == p.squadTemplate && layoutAfter == p.interiorLayout)
				continue;
			kworld::PlacedInstance after = p;
			const kdata::Record* building = gameData.find(p.buildingID);
			if (building != nullptr && !building->fileOr("destroyed boundary").empty())
				after.townTemplate = assigned;
			const bool before = kworld::placementRuined(gameData, p), now = kworld::placementRuined(gameData, after);
			const kdata::Record* town = townOfHand.count(out.hand) != 0 ? gameData.find(townOfHand[out.hand]) : nullptr;
			++changed;
			gates += collected.sites[i].gate ? 1 : 0;
			ruins += now && !before && !collected.sites[i].gate ? 1 : 0;
			std::printf("%s\t%d,%d\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", town != nullptr ? town->name.c_str() : "?", p.cell.x, p.cell.z, p.instanceID.c_str(),
				nameOf(p.buildingID).c_str(), nameOf(p.squadTemplate).c_str(), nameOf(assigned).c_str(), before ? "ruined" : "intact",
				collected.sites[i].gate ? "gate (not applied)" : now ? "ruined" : "intact", p.interiorLayout.c_str(), layoutAfter.c_str());
		}
		std::fprintf(stderr, "%zu sites, %zu changed (%zu gates), %zu buildings newly ruined, %zu entries dropped\n", collected.sites.size(), changed, gates, ruins, result.dropped);
	} catch (const std::exception& e) {
		std::fprintf(stderr, "kworld_town_templates: %s\n", e.what());
		return 1;
	}
	return 0;
}
