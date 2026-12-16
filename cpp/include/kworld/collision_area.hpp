#pragma once

// Collision geometry of a rectangle of zones, gathered from the game data: the shapes the
// navmesh bakes from (knav) and the client's click ray tests against. Moved from knav/area.

#include "kworld/collision.hpp"
#include "kworld/coords.hpp"
#include "kworld/made_wall.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kdata {
class GameData;
}

namespace kworld {

class BiomeMap;
class Features;
class Heightmap;
class InteriorLayouts;
class Towns;

// The game data an AreaGatherer loads once, for the consumers beside it (the navtile hash recipe, navhash_source.hpp).
struct AreaSources
{
	const kdata::GameData& gameData;
	const InteriorLayouts& layouts;
	const Heightmap& terrain;
	const BiomeMap& biomes;
	const Features& features;
	const Towns& towns;
};

struct AreaBuilding
{
	std::string id; // "cellX,cellZ/instanceID"
	PlacedInstance placed;
	BuildingNav nav;
	std::shared_ptr<const std::vector<WorldShape>> shapes; // empty for IGNORE
	// The building's interior-mask boxes / hulls (CollisionLibrary::addInteriorMask) when the surface generator can take it (walkable path
	// mode, `interior terrain` 0, a mask): the building's identity for knav::surfgen and the tile assembly (kenshi-k16.7.145). Null otherwise.
	std::shared_ptr<const std::vector<WorldShape>> mask;
	// Where `mask` is set: the same shapes and mask placed at the identity pose (the building's own frame, the placement's scale), for
	// knav::surfgen (Input::pose turns its mesh into the world). Undoing the world placement instead is lossy: float vertices near x 51,000
	// carry 0.004 u of noise, the size of surfgen's lattice, and flush pieces stop meeting (the Hub bar lost its entry).
	std::shared_ptr<const std::vector<WorldShape>> localShapes;
	std::shared_ptr<const std::vector<WorldShape>> localMask;
	// The interior mask's drawn mesh placed in the world (CollisionLibrary::addInteriorMaskMesh), where `mask` is set and every mask part has a
	// readable mesh; null otherwise. The volume of the interior test (kenshi-k16.7.596).
	std::shared_ptr<const std::vector<WorldShape>> maskMesh;
};

struct AreaGeometry
{
	std::vector<AreaBuilding> buildings; // placement order
	std::shared_ptr<const std::vector<WorldShape>> foliage;
	// Map features' collision (kenshi-k16.7.194), Walkable and unfilled. Not in flatShapes() nor areaDigest(): the Recast bake and its
	// cache key stay as they were; knav::ground reads it.
	std::shared_ptr<const std::vector<WorldShape>> features;
	// The made walls with a piece in the gathered cells (docs/MADE_WALL.md), in world coordinates. A building of `buildings` that a wall
	// replaces (replacedByMadeWall) is still listed: the ground bake leaves it out and takes the wall's strip and boxes.
	std::vector<std::shared_ptr<const MadeWall>> madeWalls;
	CollisionCoverage coverage;

	// The placed block is one a made wall of this area stands in for.
	bool replacedByMadeWall(const PlacedInstance& placed) const;

	// Every shape, buildings in id order then foliage: the order NavWorld rebuilds in.
	std::vector<WorldShape> flatShapes() const;
};

// A digest of everything a bake reads from the gathered geometry: per building its id, pose (the rotation included), nav fields
// and every shape's vertices, indices, use and frame, then the foliage shapes. A mod that swaps a collision mesh, rotates a
// building or changes a layout's furniture moves it (the nav cache's zone key folds it, kenshi-k16.7.67).
std::uint64_t areaDigest(const AreaGeometry& area);

// One alt-town version the bake covers (kenshi-k16.7.572): the town's `override town` variant, the placements whose populate template it changes
// and the zones those buildings' shapes (intact and ruined) reach. The zones are what is baked once more for the variant; the base bake stays.
struct TownVariant
{
	std::string root; // the town's default record
	std::string sid; // the variant's record
	std::vector<std::pair<std::size_t, std::string>> templates; // placement index (the gatherer's World order) -> townTemplate in this version
	std::vector<ZoneCell> zones; // sorted by zone index
};

// Loads the game data once and gathers any number of zone rectangles from it
// (a world bake gathers one per region). gather() calls may run in parallel with each other;
// addPlacement and dropCaches wait for them (kenshi-k16.24.14).
class AreaGatherer
{
public:
	AreaGatherer(std::string_view dataDir, const Heightmap& terrain);
	// As above, but reading the caller's game data (the sim's, which it loaded anyway) instead of loading another copy. The
	// caller's GameData must outlive the gatherer.
	AreaGatherer(std::string_view dataDir, const Heightmap& terrain, const kdata::GameData& gameData);
	~AreaGatherer();
	// A made world (ksim/dev/made_town.hpp): no zone placements, foliage or map features, no town populate; only the placements addPlacement gives
	// it. The game data (BUILDING records, collision meshes, interior layouts) is still read from `dataDir`. `terrain` may be an in-memory map.
	static AreaGatherer made(std::string_view dataDir, const Heightmap& terrain, const kdata::GameData& gameData);

	// Every building placed in, and foliage generated for, the zone cells
	// min..max inclusive. Buildings and foliage one cell outside are added
	// too, so shapes overhanging the edge are seen and a tile on the edge
	// bakes the same as it would inside a bigger rectangle.
	// `variant`: the same gather with one alt-town version's templates over the placements (null: the fresh world's).
	AreaGeometry gather(ZoneCell min, ZoneCell max, const TownVariant* variant = nullptr);

	// The complete list of alt-town versions whose populate differs from the fresh world's (townpopulate.hpp applyTownTemplates), with their zones.
	const std::vector<TownVariant>& townVariants() const;

	// Dev / test only, off by default (kenshi-k16.7.664, docs/NAV_BLANK_SHELLS.md): gather the buildings with no interior layout children, as a
	// blank-shell world bake would. Call before the first gather (it forgets the buildings built so far).
	void omitLayoutChildren(bool omit);

	// The collision shapes of `building`'s interior layout children (world frame, the layout's own pieces only: no shell, no seats / markers / lamps,
	// which addBuilding makes Ignore). Empty when it has no layout. What the runtime furniture cutter takes (knav/furniture_cut.hpp).
	std::vector<WorldShape> layoutChildShapes(const PlacedInstance& building);

	// A placement the zone files do not carry (a save's own building, a player construction): later gathers of its zone see it.
	void addPlacement(const PlacedInstance& placed);

	// Forgets the per-cell foliage scatter a sweep of gathers kept (a gather regenerates what it needs): after a world-wide pass.
	void dropCaches();

	// What the gatherer loaded; the references live as long as it does (terrain is the caller's).
	AreaSources sources() const;

	// The model files every gather so far has read (sorted, as found under the data dir): the nav cache manifest hashes them.
	std::vector<std::string> usedModelFiles() const;

private:
	struct State;
	explicit AreaGatherer(std::unique_ptr<State> state);
	std::unique_ptr<State> state_;
};

// One-shot gather for a single rectangle.
AreaGeometry gatherArea(std::string_view dataDir, const Heightmap& terrain,
	ZoneCell min, ZoneCell max);

} // namespace kworld
