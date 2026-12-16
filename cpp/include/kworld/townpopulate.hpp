#pragma once

// Which squad template each placed town building holds after the town's populate (Town::populateBuildings; GRADES_GATESQUADS_KO_LIVE.md b,
// kinspect findings/town_populate.md; docs/reference/WORLD_MODEL.md d "Town populate and ruins").
//
// The zone data presets most buildings (GAMESTATE_BUILDING `squad template`); the town's `residents` entries then take the free interior
// buildings, and an empty one gets the `default resident`. A template with `building ruined` makes its building a ruin (placementRuined):
// Berserker Village's tower is intact in the zone data and a ruin only through the assignment.
//
// The assignment is a pure function of (game data, load order, World order: the placements' order, with the footprints their collision
// gives): it draws no random number (the residents' `housemates` counts are drawn later, by the sim's spawn). The sim (spawn.cpp) and the
// bake's gather (applyTownTemplates) both call assignTownSites; neither has a copy of the rule.

#include "kworld/collision.hpp"
#include "kworld/towns.hpp"
#include "kworld/zones.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

namespace kdata {
class GameData;
class Record;
}

namespace kworld {
class InteriorLayouts;
}

namespace kworld {

inline constexpr int kTownTypeMarker = 8; // NEST_MARKER: binds no building

// The base radius of a TOWN type and its record's `town radius mult` (clamped 0.1..5; below 0.1 reads as 1).
double townBaseRadius(int type) noexcept;
double townRadius(int type, double radiusMult) noexcept;

// Whether a town variant's own `world state` list holds (the world the caller asks about).
using VariantHolds = std::function<bool(const kdata::Record& variant)>;

// The fresh world's: every unique NPC alive, no player relations (worldstate::Facts{}). The bake's.
VariantHolds freshWorldHolds(const kdata::GameData& gameData);

// Follows `override town` in stored order; the first variant whose own `world state` holds wins, and its chain is followed in turn.
const kdata::Record* activeTownVariant(const kdata::GameData& gameData, const kdata::Record& root, const VariantHolds& holds);

// One building or gate of the world, as the town binding and populate see it.
struct TownSiteIn
{
	std::uint64_t key = 0; // the caller's identity of the site (the sim: BuildingSite::key / GateSite::building)
	bool gate = false; // a wall gate (first door's slab); else a building with doors
	double x = 0.0; // the binding point: the footprint's centre, a gate's slab centre
	double z = 0.0;
	bool interior = false; // the BUILDING record has an `interior`
	std::string_view buildingSid;
	std::string_view layout; // the placement's `interior layout name`
	const kdata::Record* preset = nullptr; // the zone state's `squad template` (a SQUAD_TEMPLATE), or none
	const std::vector<std::string>* offered = nullptr; // the layout names the BUILDING offers (InteriorLayouts::offered); null = unknown, no layout test
	std::int32_t handleS = 0; // the placement state's `handleS`: candidates are tried in ascending signed S (rwh326)
};

struct TownSiteOut
{
	std::uint64_t hand = 0; // the town hand that populates it (0: none)
	const kdata::Record* assigned = nullptr; // the template it holds after populate (the preset, an entry's, or the default resident)
	bool fallback = false; // `assigned` is the town's default resident
	bool laidOut = false; // an entry took it (the exe's Assign): `assigned`'s layout interior and building name replace the placement's (townLayout)
};

struct TownAssignment
{
	std::vector<TownSiteOut> sites; // per input site, same order
	std::size_t dropped = 0; // resident entries that found no building
};

// Binds every site to the town whose centre covers it (the nearest among the towns whose radius covers it, else for an interior building the
// nearest within 10000 u) and runs each placed default town's populate, in spawn order. `holds` picks each town's active variant.
TownAssignment assignTownSites(const kdata::GameData& gameData, const Towns& towns, const VariantHolds& holds, const std::vector<TownSiteIn>& sites);

// What the exe's Assign (140552140) writes on a building an entry took: the template's `layout interior` (blank when it has none: the shell's
// default, not the shipped name; rwh327) and the building name (the template's `building name`, or the layout name when that is blank).
struct TownLayout
{
	std::string interior;
	std::string name;
};
TownLayout townLayout(const kdata::Record& squadTemplate);

// The oriented footprint of a building placement's collision (doors excluded): the box about the placement's axis, and the centre of it.
struct Footprint
{
	double ax = 1.0; // the placement's local x column on the plane (unit)
	double az = 0.0;
	double minA = 0.0, maxA = 0.0, minB = 0.0, maxB = 0.0, minY = 0.0, maxY = 0.0;
	double cx = 0.0; // centre
	double cz = 0.0;
};
std::optional<Footprint> footprintOf(const PlacedInstance& instance, const std::vector<WorldShape>& shapes);

// A wall gate's door slab: the door shape whose key is `doorKey` (nullptr when the door has no collision), and its bounding-box centre.
const WorldShape* gateSlab(const std::vector<WorldShape>& shapes, std::uint64_t doorKey);
std::pair<double, double> slabCentre(const WorldShape& slab);

// The sites of `placed` (World order), with the index of the placement each came from. Only placements a town could bind get a footprint
// computed (the rest cannot be in a site list that matters).
struct CollectedSites
{
	std::vector<TownSiteIn> sites;
	std::vector<std::size_t> placement; // per site: index into `placed`
};
CollectedSites collectTownSites(const kdata::GameData& gameData, const Towns& towns, const InteriorLayouts& layouts, CollisionLibrary& library, const std::vector<PlacedInstance>& placed);

// One alt-town version (an `override town` variant) as the bake sees it: the placements whose townTemplate differs from the fresh world's
// (applyTownTemplates), with the template each gets in this version (kenshi-k16.7.572). Only that town's chain is forced; every other town
// keeps the fresh world's version.
struct TownVariantTemplates
{
	std::string root; // the town's default record (stringID)
	std::string sid; // the variant's record
	std::vector<std::pair<std::size_t, std::string>> templates; // index into `placed`, the townTemplate it gets ("" = none)
};

// Sets PlacedInstance::townTemplate on every building the fresh world's populate gives a template (the bake's gather).
// Wall gates are not touched (placementRuined on a gate would remove its door; not shown to be the original's).
// `variants`, when given, receives every alt-town version whose result differs from the fresh world's, in town and chain order (the
// complete list: every variant reachable from a placed default town through `override town`).
void applyTownTemplates(const kdata::GameData& gameData, const Towns& towns, const InteriorLayouts& layouts, CollisionLibrary& library, std::vector<PlacedInstance>& placed,
	std::vector<TownVariantTemplates>* variants = nullptr);

} // namespace kworld
