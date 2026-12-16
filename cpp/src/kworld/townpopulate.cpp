#include "kworld/townpopulate.hpp"

#include "kdata/format.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/layouts.hpp"
#include "kworld/worldstate.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace kworld {

namespace {

// An interior building the default town took falls back to the nearest town within this reach, ignoring the radius (townbind_static.md Q1 step 5).
constexpr double kInteriorTownReach = 10000.0;

template <typename Func>
void forEachRef(const kdata::Record& record, std::string_view category, Func&& func)
{
	const kdata::RefCategory* refs = record.findRefs(category);
	if (refs == nullptr)
		return;
	for (const kdata::RefEntry& entry : refs->entries)
	{
		if (!entry.opaqueEntry)
			func(entry);
	}
}

std::string firstRef(const kdata::Record& record, std::string_view category)
{
	const kdata::RefCategory* refs = record.findRefs(category);
	if (refs == nullptr || refs->entries.empty())
		return {};
	return refs->entries.front().targetID;
}

const kdata::Record* recordOf(const kdata::GameData& data, std::string_view sid, std::int32_t type)
{
	const kdata::Record* record = sid.empty() ? nullptr : data.find(sid);
	return record != nullptr && record->type == type ? record : nullptr;
}

struct TownCover
{
	double x = 0.0;
	double z = 0.0;
	double radius = 0.0;
	bool marker = false;
	std::uint64_t hand = 0;
	const kdata::Record* root = nullptr;
	const kdata::Record* active = nullptr;
};

// A town list as the original loads it (140936e60): the owner faction's entries first, then the town's own, unless the town record has
// `residents override` (then only the town's).
std::vector<const kdata::RefEntry*> townList(const kdata::GameData& data, const kdata::Record& active, std::string_view list)
{
	std::vector<const kdata::RefEntry*> out;
	if (!active.boolOr("residents override", false))
	{
		const std::string factionSid = firstRef(active, "faction");
		if (const kdata::Record* faction = factionSid.empty() ? nullptr : data.find(factionSid))
			forEachRef(*faction, list, [&](const kdata::RefEntry& entry) { out.push_back(&entry); });
	}
	forEachRef(active, list, [&](const kdata::RefEntry& entry) { out.push_back(&entry); });
	return out;
}

} // namespace

double townBaseRadius(int type) noexcept
{
	switch (type)
	{
	case 2: return 2500.0; // TOWN
	case 3: return 937.5; // VILLAGE
	case 4: return 875.0; // RUINS
	case 9: return 437.5; // POI
	case 8: // NEST_MARKER
	case 10: return 0.0; // NULL
	default: return 1250.0; // NEST, OUTPOST, SLAVE_CAMP, MILITARY, PRISON
	}
}

double townRadius(int type, double radiusMult) noexcept
{
	if (radiusMult < 0.1)
		radiusMult = 1.0;
	return townBaseRadius(type) * std::clamp(radiusMult, 0.1, 5.0);
}

VariantHolds freshWorldHolds(const kdata::GameData& gameData)
{
	const std::int32_t stateType = itemTypeByName("WORLD_EVENT_STATE");
	return [&gameData, stateType](const kdata::Record& variant)
	{
		static const worldstate::Facts fresh;
		bool holds = true;
		forEachRef(variant, "world state", [&](const kdata::RefEntry& entry)
		{
			const kdata::Record* state = gameData.find(entry.targetID);
			holds = holds && state != nullptr && state->type == stateType
				&& worldstate::stateHolds(gameData, fresh, *state) == (entry.v0 != 0);
		});
		return holds;
	};
}

// UNSURE: a variant id with no TOWN record is skipped; world_model.py would fail on it (none in the shipped data).
const kdata::Record* activeTownVariant(const kdata::GameData& gameData, const kdata::Record& root, const VariantHolds& holds)
{
	const std::int32_t townType = itemTypeByName("TOWN");
	const kdata::Record* current = &root;
	std::unordered_set<std::string> seen;
	while (seen.insert(current->stringID).second)
	{
		const kdata::Record* next = nullptr;
		forEachRef(*current, "override town", [&](const kdata::RefEntry& entry)
		{
			if (next != nullptr)
				return;
			const kdata::Record* variant = recordOf(gameData, entry.targetID, townType);
			if (variant != nullptr && holds(*variant))
				next = variant;
		});
		if (next == nullptr)
			break;
		current = next;
	}
	return current;
}

// The town each building and gate is populated by (townbind_static.md Q1, kinspect 2026-11-04): a new game's zones are all fresh, and in a
// fresh zone the exe rebinds every non-player building by position, whatever hand its zone state stores: the nearest town centre among the
// towns whose radius covers it (townRadius: the type's base x `town radius mult`; a marker town, type 8, is skipped), else the default
// (wilderness) town, 0 here. A building with an `interior` the default town took falls back to the nearest town within 10000 u, ignoring the
// radius (Q1 step 5). Gates are buildings and bind the same way. UNSURE: the exe scans only the 3x3 zone cells around the point (a radius of
// 2500 x 5 can reach past them); the `vf 0x270` skip and the parent case (furniture binds through its outer building) are not modelled.
static std::uint64_t bindHand(const std::vector<TownCover>& towns, double x, double z, bool interior)
{
	const TownCover* best = nullptr;
	double bestD = 0.0;
	for (const TownCover& town : towns)
	{
		const double d = std::hypot(x - town.x, z - town.z);
		if (!town.marker && d <= town.radius && (best == nullptr || d < bestD))
		{
			best = &town;
			bestD = d;
		}
	}
	if (best == nullptr && interior)
	{
		for (const TownCover& town : towns)
		{
			const double d = std::hypot(x - town.x, z - town.z);
			if (d <= kInteriorTownReach && (best == nullptr || d < bestD))
			{
				best = &town;
				bestD = d;
			}
		}
	}
	return best != nullptr ? best->hand : 0;
}

// Town::populateBuildings (GRADES_GATESQUADS_KO_STATIC_b "How a town assigns"; kinspect findings/town_populate.md), for any building. The
// zone data has already given most buildings a template (TownSiteIn::preset, the GAMESTATE_BUILDING `squad template` the exe loads into
// b+0xf0). Then the `residents` entries (the owner faction's first unless the town has `residents override`), priority 5 to 0 (`v1`; 100
// counts as 0), each take up to `v0` buildings by selectBuildingForEntry: a building not taken this pass whose template is none or the
// `default resident` (a preset building is a candidate too: rwh316), score 1, x10 if its type is in the template's `building` list,
// x0.05 if in `building dislike`; argmax, ties to the first. A gate is a candidate only for a template with a non-empty `building` list
// that names it and no `layout interior`. Every eligible building still empty gets the `default resident`. An entry that finds no building is
// dropped: the original only spawns residents through buildings, with no retry. A template with a `layout interior` takes only a building whose BUILDING offers that layout
// (rwh316, 14055ad40); candidates are tried in ascending handle S (rwh326); a building taken gets the template's layout (townLayout). UNSURE: the 0.4 base score ("layout exterior" test) and the exe's exact layout comparison are not modelled.
static void populateTown(const kdata::GameData& data, const kdata::Record& active, const std::vector<TownSiteIn>& in, const std::vector<std::size_t>& members,
	std::vector<TownSiteOut>& out, std::size_t& dropped)
{
	const std::int32_t squadType = itemTypeByName("SQUAD_TEMPLATE");
	const std::vector<const kdata::RefEntry*> residents = townList(data, active, "residents");
	std::string defaultSid;
	for (const kdata::RefEntry* entry : townList(data, active, "default resident"))
		defaultSid = entry->targetID; // the town's own wins over its faction's
	const kdata::Record* fallback = recordOf(data, defaultSid, squadType);
	std::vector<const kdata::Record*> assigned(members.size());
	std::vector<bool> used(members.size(), false), laidOut(members.size(), false);
	for (std::size_t m = 0; m < members.size(); ++m)
		assigned[m] = in[members[m]].preset;
	const auto lists = [](const kdata::RefCategory* refs, std::string_view type)
	{
		return refs != nullptr && std::any_of(refs->entries.begin(), refs->entries.end(),
			[&](const kdata::RefEntry& entry) { return !entry.opaqueEntry && entry.v0 != kdata::kReferenceRemoved && entry.targetID == type; });
	};
	for (std::int32_t priority = 5; priority >= 0; --priority)
	{
		for (const kdata::RefEntry* entry : residents)
		{
			const std::int32_t entryPriority = entry->v1 == 100 ? 0 : entry->v1;
			const kdata::Record* squad = recordOf(data, entry->targetID, squadType);
			if (entryPriority != priority || squad == nullptr)
				continue;
			const kdata::RefCategory* listed = squad->findRefs("building");
			const kdata::RefCategory* disliked = squad->findRefs("building dislike");
			const bool listsAny = listed != nullptr && !listed->entries.empty();
			const std::string layoutName = squad->stringOr("layout interior", "");
			const bool hasLayout = !layoutName.empty();
			std::int32_t left = entry->v0;
			for (; left > 0; --left)
			{
				std::size_t best = members.size();
				double bestScore = 0.0;
				for (std::size_t m = 0; m < members.size(); ++m)
				{
					const TownSiteIn& site = in[members[m]];
					const bool eligible = site.gate || site.interior;
					if (used[m] || !eligible)
						continue;
					if (hasLayout && site.offered != nullptr && std::find(site.offered->begin(), site.offered->end(), layoutName) == site.offered->end())
						continue;
					if (site.gate && (!listsAny || hasLayout || !lists(listed, site.buildingSid)))
						continue;
					const double score = (lists(listed, site.buildingSid) ? 10.0 : 1.0) * (lists(disliked, site.buildingSid) ? 0.05 : 1.0);
					if (score > bestScore)
					{
						bestScore = score;
						best = m;
					}
				}
				if (best == members.size())
				{
					dropped += static_cast<std::size_t>(left);
					break;
				}
				used[best] = true;
				laidOut[best] = true;
				assigned[best] = squad;
			}
		}
	}
	for (std::size_t m = 0; m < members.size(); ++m)
	{
		const TownSiteIn& site = in[members[m]];
		if (assigned[m] == nullptr && (site.gate || site.interior))
		{
			assigned[m] = fallback;
			laidOut[m] = fallback != nullptr;
		}
		out[members[m]].assigned = assigned[m];
		out[members[m]].fallback = assigned[m] != nullptr && assigned[m] == fallback;
		out[members[m]].laidOut = laidOut[m];
	}
}

TownLayout townLayout(const kdata::Record& squadTemplate)
{
	TownLayout layout{squadTemplate.stringOr("layout interior", ""), squadTemplate.stringOr("building name", "")};
	if (layout.name.empty())
		layout.name = layout.interior;
	return layout;
}

TownAssignment assignTownSites(const kdata::GameData& gameData, const Towns& towns, const VariantHolds& holds, const std::vector<TownSiteIn>& sites)
{
	TownAssignment result;
	result.sites.resize(sites.size());
	const std::int32_t townType = itemTypeByName("TOWN");
	std::unordered_map<std::string, const TownRecord*> placedRoots;
	for (const TownRecord& town : towns.towns())
	{
		if (!town.placementIndices.empty())
			placedRoots.emplace(town.stringID, &town);
	}
	const std::vector<const kdata::Record*> records = gameData.byType(townType);
	std::unordered_set<std::string> overrideTargets;
	for (const kdata::Record* record : records)
		forEachRef(*record, "override town", [&](const kdata::RefEntry& entry) { overrideTargets.insert(entry.targetID); });

	// The placed default roots in spawn order.
	std::vector<TownCover> covers;
	for (const kdata::Record* root : records)
	{
		const auto placed = placedRoots.find(root->stringID);
		if (overrideTargets.count(root->stringID) != 0 || placed == placedRoots.end())
			continue;
		const TownPlacement& placement = towns.placements()[placed->second->placementIndices.front()];
		const kdata::Record* active = activeTownVariant(gameData, *root, holds);
		const int type = active->intOr("type", 2);
		covers.push_back({placement.x, placement.z, townRadius(type, active->floatOr("town radius mult", 1.0f)), type == kTownTypeMarker, placement.hand, root, active});
	}
	for (std::size_t i = 0; i < sites.size(); ++i)
		result.sites[i].hand = bindHand(covers, sites[i].x, sites[i].z, !sites[i].gate && sites[i].interior);
	for (const TownCover& town : covers)
	{
		if (town.hand == 0)
			continue;
		// buildings first, then gates, each in World order
		std::vector<std::size_t> members;
		for (const bool gates : {false, true})
			for (std::size_t i = 0; i < sites.size(); ++i)
				if (sites[i].gate == gates && result.sites[i].hand == town.hand)
					members.push_back(i);
		// candidates in ascending signed handle S, the exe's list order (rwh326); stable: the same S keeps World order
		const auto firstGate = std::find_if(members.begin(), members.end(), [&](std::size_t i) { return sites[i].gate; });
		const auto byS = [&](std::size_t a, std::size_t b) { return sites[a].handleS < sites[b].handleS; };
		std::stable_sort(members.begin(), firstGate, byS);
		std::stable_sort(firstGate, members.end(), byS);
		if (!members.empty())
			populateTown(gameData, *town.active, sites, members, result.sites, result.dropped);
	}
	return result;
}

std::optional<Footprint> footprintOf(const PlacedInstance& instance, const std::vector<WorldShape>& shapes)
{
	const double w = instance.qw, x = instance.qx, y = instance.qy, z = instance.qz;
	Footprint f;
	f.ax = 1 - 2 * (y * y + z * z);
	f.az = 2 * (x * z - w * y);
	const double length = std::hypot(f.ax, f.az);
	if (length < 1.0e-6)
		return std::nullopt;
	f.ax /= length;
	f.az /= length;
	f.minA = f.minB = f.minY = 1e30;
	f.maxA = f.maxB = f.maxY = -1e30;
	for (const WorldShape& shape : shapes)
	{
		if (shape.use == NavUse::Door)
			continue;
		for (std::size_t i = 0; i + 2 < shape.vertices.size(); i += 3)
		{
			const double dx = shape.vertices[i] - instance.x;
			const double dz = shape.vertices[i + 2] - instance.z;
			const double a = dx * f.ax + dz * f.az;
			const double b = -dx * f.az + dz * f.ax;
			f.minA = std::min(f.minA, a);
			f.maxA = std::max(f.maxA, a);
			f.minB = std::min(f.minB, b);
			f.maxB = std::max(f.maxB, b);
			f.minY = std::min(f.minY, static_cast<double>(shape.vertices[i + 1]));
			f.maxY = std::max(f.maxY, static_cast<double>(shape.vertices[i + 1]));
		}
	}
	if (f.minA > f.maxA)
		return std::nullopt;
	f.cx = instance.x + f.ax * (f.minA + f.maxA) * 0.5 - f.az * (f.minB + f.maxB) * 0.5;
	f.cz = instance.z + f.az * (f.minA + f.maxA) * 0.5 + f.ax * (f.minB + f.maxB) * 0.5;
	return f;
}

const WorldShape* gateSlab(const std::vector<WorldShape>& shapes, std::uint64_t doorKey)
{
	for (const WorldShape& shape : shapes)
	{
		if (shape.use == NavUse::Door && shape.door == doorKey && !shape.vertices.empty())
			return &shape;
	}
	return nullptr;
}

std::pair<double, double> slabCentre(const WorldShape& slab)
{
	return {0.5 * (static_cast<double>(slab.min[0]) + static_cast<double>(slab.max[0])), 0.5 * (static_cast<double>(slab.min[2]) + static_cast<double>(slab.max[2]))};
}

CollectedSites collectTownSites(const kdata::GameData& gameData, const Towns& towns, const InteriorLayouts& layouts, CollisionLibrary& library, const std::vector<PlacedInstance>& placed)
{
	CollectedSites out;
	const std::int32_t buildingType = itemTypeByName("BUILDING");
	const std::int32_t squadType = itemTypeByName("SQUAD_TEMPLATE");
	// A site only matters where a town can bind it: within the interior reach of a town placement (the footprint centre is within a building's
	// size of the placement).
	constexpr double kMargin = 1000.0;
	const auto nearTown = [&](const PlacedInstance& instance)
	{
		for (const TownPlacement& town : towns.placements())
			if (std::hypot(instance.x - town.x, instance.z - town.z) <= kInteriorTownReach + kMargin)
				return true;
		return false;
	};
	for (std::size_t p = 0; p < placed.size(); ++p)
	{
		const PlacedInstance& instance = placed[p];
		const kdata::Record* record = gameData.find(instance.buildingID);
		if (record == nullptr || record->type != buildingType || !nearTown(instance))
			continue;
		std::size_t doors = 0;
		forEachRef(*record, "doors", [&](const kdata::RefEntry& entry)
		{
			if (entry.v0 != kdata::kReferenceRemoved)
				++doors;
		});
		const bool wallGate = record->boolOr("is wall gate", false);
		const bool gateway = record->boolOr("is gateway", false);
		TownSiteIn site;
		site.key = doorKey(placementId(instance));
		site.buildingSid = instance.buildingID;
		site.layout = instance.interiorLayout;
		site.offered = &layouts.offered(instance.buildingID);
		site.handleS = instance.handleS;
		site.preset = recordOf(gameData, instance.squadTemplate, squadType);
		std::vector<WorldShape> shapes;
		CollisionCoverage coverage;
		if (doors > 0 && wallGate && !placementRuined(gameData, instance))
		{
			library.addBuilding(instance, shapes, coverage);
			const WorldShape* slab = gateSlab(shapes, doorKey(doorId(instance, 0)));
			if (slab == nullptr)
				continue;
			site.gate = true;
			std::tie(site.x, site.z) = slabCentre(*slab);
		}
		else if (doors > 0 && !wallGate && !gateway)
		{
			library.addBuilding(instance, shapes, coverage);
			const std::optional<Footprint> footprint = footprintOf(instance, shapes);
			if (!footprint.has_value())
				continue;
			const kdata::RefCategory* interior = record->findRefs("interior");
			site.interior = interior != nullptr && std::any_of(interior->entries.begin(), interior->entries.end(),
				[](const kdata::RefEntry& entry) { return entry.v0 != kdata::kReferenceRemoved; });
			site.x = footprint->cx;
			site.z = footprint->cz;
		} else {
			continue;
		}
		out.sites.push_back(site);
		out.placement.push_back(p);
	}
	return out;
}

// The template a populate result puts on a building placement (the exe applies it once, as setDestroyed, and only to a record with a destroyed
// mesh: kinspect findings/rwh410_ruin_state_template_vs_zone_static.md; ours: a `destroyed boundary`). A preset keeps the zone's own rule.
// "" when the site takes none.
static std::string siteTemplate(const kdata::GameData& gameData, const PlacedInstance& instance, const TownSiteIn& site, const TownSiteOut& out)
{
	if (site.gate || out.hand == 0 || out.assigned == nullptr || out.assigned->stringID == instance.squadTemplate)
		return {};
	const kdata::Record* building = gameData.find(instance.buildingID);
	return building != nullptr && !building->fileOr("destroyed boundary").empty() ? out.assigned->stringID : std::string();
}

void applyTownTemplates(const kdata::GameData& gameData, const Towns& towns, const InteriorLayouts& layouts, CollisionLibrary& library, std::vector<PlacedInstance>& placed,
	std::vector<TownVariantTemplates>* variants)
{
	const CollectedSites collected = collectTownSites(gameData, towns, layouts, library, placed);
	const TownAssignment result = assignTownSites(gameData, towns, freshWorldHolds(gameData), collected.sites);
	std::vector<std::string> base(collected.sites.size());
	for (std::size_t i = 0; i < collected.sites.size(); ++i)
		base[i] = siteTemplate(gameData, placed[collected.placement[i]], collected.sites[i], result.sites[i]);
	if (variants != nullptr)
	{
		const std::int32_t townType = itemTypeByName("TOWN");
		std::unordered_set<std::string> overrideTargets;
		for (const kdata::Record* record : gameData.byType(townType))
			forEachRef(*record, "override town", [&](const kdata::RefEntry& entry) { overrideTargets.insert(entry.targetID); });
		std::unordered_set<std::string> placedRoots;
		for (const TownPlacement& placement : towns.placements())
			placedRoots.insert(placement.targetID);
		const VariantHolds fresh = freshWorldHolds(gameData);
		for (const kdata::Record* root : gameData.byType(townType))
		{
			if (overrideTargets.count(root->stringID) != 0 || placedRoots.count(root->stringID) == 0 || root->findRefs("override town") == nullptr)
				continue;
			// every variant reachable from the root, with the chain that leads to it (each variant once)
			std::vector<std::pair<const kdata::Record*, std::vector<std::string>>> reach;
			std::unordered_set<std::string> seen{root->stringID};
			reach.push_back({ root, { root->stringID } });
			for (std::size_t at = 0; at < reach.size(); ++at)
			{
				const kdata::Record* from = reach[at].first;
				std::vector<std::string> chain = reach[at].second;
				forEachRef(*from, "override town", [&](const kdata::RefEntry& entry)
				{
					const kdata::Record* variant = recordOf(gameData, entry.targetID, townType);
					if (variant == nullptr || !seen.insert(variant->stringID).second)
						return;
					std::vector<std::string> path = chain;
					path.push_back(variant->stringID);
					reach.push_back({ variant, std::move(path) });
				});
			}
			for (std::size_t at = 1; at < reach.size(); ++at)
			{
				const std::unordered_set<std::string> onPath(reach[at].second.begin(), reach[at].second.end());
				const VariantHolds forced = [&](const kdata::Record& variant)
				{
					return seen.count(variant.stringID) != 0 ? onPath.count(variant.stringID) != 0 : fresh(variant);
				};
				const TownAssignment forcedResult = assignTownSites(gameData, towns, forced, collected.sites);
				TownVariantTemplates entry{ root->stringID, reach[at].first->stringID, {} };
				for (std::size_t i = 0; i < collected.sites.size(); ++i)
				{
					const std::string wanted = siteTemplate(gameData, placed[collected.placement[i]], collected.sites[i], forcedResult.sites[i]);
					if (wanted == base[i])
						continue;
					// only a change the bake sees: the building's ruin state (the template's `building ruined`) is what the navmesh reads of it
					PlacedInstance was = placed[collected.placement[i]], now = was;
					was.townTemplate = base[i];
					now.townTemplate = wanted;
					if (placementRuined(gameData, was) != placementRuined(gameData, now))
						entry.templates.push_back({ collected.placement[i], wanted });
				}
				if (!entry.templates.empty())
					variants->push_back(std::move(entry));
			}
		}
	}
	for (std::size_t i = 0; i < collected.sites.size(); ++i)
	{
		PlacedInstance& instance = placed[collected.placement[i]];
		if (!base[i].empty())
			instance.townTemplate = base[i];
		const TownSiteOut& out = result.sites[i];
		if (out.laidOut && !collected.sites[i].gate)
		{
			const TownLayout layout = townLayout(*out.assigned);
			instance.interiorLayout = layout.interior;
			instance.label = layout.name;
		}
	}
}

} // namespace kworld
