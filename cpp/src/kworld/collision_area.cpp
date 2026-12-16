#include "kworld/collision_area.hpp"

#include "kworld/coords.hpp"
#include "kworld/features.hpp"
#include "kworld/foliage.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/townpopulate.hpp"
#include "kworld/towns.hpp"
#include "kworld/zones.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>

namespace kworld {

namespace {
void addCoverage(CollisionCoverage& to, const CollisionCoverage& from)
{
	static_assert(sizeof(CollisionCoverage) == 25 * sizeof(std::size_t), "CollisionCoverage gained a field: add it here");
	to.placements += from.placements;
	to.placementsWithCollision += from.placementsWithCollision;
	to.placementsRenderOnly += from.placementsRenderOnly;
	to.placementsNoGeometry += from.placementsNoGeometry;
	to.placementsMissingTarget += from.placementsMissingTarget;
	to.parts += from.parts;
	to.partsWithCollision += from.partsWithCollision;
	to.partsRenderOnly += from.partsRenderOnly;
	to.partsNoGeometry += from.partsNoGeometry;
	to.partsFlagged += from.partsFlagged;
	to.partsRuinRemoved += from.partsRuinRemoved;
	to.partsFileUnreadable += from.partsFileUnreadable;
	for (std::size_t i = 0; i < to.pathModes.size(); ++i)
		to.pathModes[i] += from.pathModes[i];
	to.gatewayPlacements += from.gatewayPlacements;
	to.doors += from.doors;
	to.doorsWithoutCollision += from.doorsWithoutCollision;
	to.foliageInstances += from.foliageInstances;
	to.foliageWithCollision += from.foliageWithCollision;
	to.foliageWalkable += from.foliageWalkable;
	to.foliageCutters += from.foliageCutters;
	to.furniture += from.furniture;
	to.furnitureWithCollision += from.furnitureWithCollision;
}
} // namespace

std::vector<WorldShape> AreaGeometry::flatShapes() const
{
	std::vector<const AreaBuilding*> sorted;
	for (const AreaBuilding& building : buildings)
		sorted.push_back(&building);
	std::sort(sorted.begin(), sorted.end(), [](const AreaBuilding* a, const AreaBuilding* b) { return a->id < b->id; });
	std::vector<WorldShape> all;
	for (const AreaBuilding* building : sorted)
		if (PathMode::Ignore != building->nav.pathMode)
			all.insert(all.end(), building->shapes->begin(), building->shapes->end());
	all.insert(all.end(), foliage->begin(), foliage->end());
	return all;
}

struct AreaGatherer::State
{
	std::string root;
	const Heightmap& terrain;
	std::unique_ptr<kdata::GameData> ownedGameData; // null when the caller's game data is shared
	const kdata::GameData& gameData;
	CollisionLibrary library;
	std::vector<PlacedInstance> placed;
	BiomeMap biomes;
	Features features;
	Towns towns;
	InteriorLayouts layouts;
	bool madeWorld = false; // AreaGatherer::made: gather adds no foliage and no map features
	bool omitLayouts = false; // dev / test: gather blank shells (omitLayoutChildren)
	const InteriorLayout* layoutOf(const PlacedInstance& placed) const { return omitLayouts ? nullptr : layouts.of(placed); }
	// generateFoliage per cell, newest last: a gather of one zone generates its 3 x 3 cells, so a sweep over zones generates every cell nine times
	// (the 4096-zone resident load: 76 % of the gather time, kenshi-k16.7.331). The scatter is a pure function of the cell, so a bounded cache is safe.
	std::deque<std::pair<int, std::shared_ptr<const std::vector<FoliageInstance>>>> foliageCache;
	// Gathers run in parallel (kenshi-k16.24.14): they hold `world` shared; addPlacement and dropCaches hold it exclusive. cacheMutex guards the two
	// caches (a miss builds outside it: two threads may build one entry, the result is the same).
	std::shared_mutex world;
	std::mutex cacheMutex;
	static constexpr std::size_t kFoliageCacheCells = 160;

	std::shared_ptr<const std::vector<FoliageInstance>> foliageOf(ZoneCell cell)
	{
		const int key = cell.z * kZoneCellsPerAxis + cell.x;
		{
			const std::lock_guard<std::mutex> lock(cacheMutex);
			for (const auto& [at, trees] : foliageCache)
				if (at == key)
					return trees;
		}
		auto trees = std::make_shared<const std::vector<FoliageInstance>>(generateFoliage(cell, terrain, biomes, gameData, features, towns));
		const std::lock_guard<std::mutex> lock(cacheMutex);
		foliageCache.emplace_back(key, trees);
		if (foliageCache.size() > kFoliageCacheCells)
			foliageCache.pop_front();
		return trees;
	}

	struct BuiltBuilding
	{
		std::optional<AreaBuilding> building; // none when the placement has no nav (no collision, or ignored)
		CollisionCoverage coverage; // what building it added to a gather's coverage
	};
	std::unordered_map<std::size_t, BuiltBuilding> buildingCache; // by index in `placed`
	// The world's made walls (docs/MADE_WALL.md), derived from `placed` at the first gather; a placement added later is not seen.
	std::once_flag madeWallsOnce;
	std::unique_ptr<MadeWalls> madeWalls;
	static constexpr std::size_t kBuildingCacheMax = 4000;

	BuiltBuilding buildBuilding(const PlacedInstance& placed)
	{
		BuiltBuilding out;
		CollisionCoverage& coverage = out.coverage;
		std::vector<WorldShape> shapes;
		const auto nav = library.addBuilding(placed, shapes, coverage);
		// The furniture belongs to the building: its shapes go and come with it (a runtime removal, a destroyed building).
		if (const InteriorLayout* layout = nav ? layoutOf(placed) : nullptr)
			library.addFurniture(placed, *layout, shapes, coverage);
		if (nav)
		{
			std::shared_ptr<const std::vector<WorldShape>> maskShapes, localShapes, localMask, maskMesh;
			if (nav->pathMode == PathMode::Walkable && !nav->interiorTerrain && !shapes.empty())
			{
				std::vector<WorldShape> mask;
				if (library.addInteriorMask(placed, mask) && !mask.empty())
				{
					maskShapes = std::make_shared<const std::vector<WorldShape>>(std::move(mask));
					if (std::vector<WorldShape> mesh; library.addInteriorMaskMesh(placed, mesh))
						maskMesh = std::make_shared<const std::vector<WorldShape>>(std::move(mesh));
					PlacedInstance local = placed;
					local.x = local.y = local.z = 0.0;
					local.qw = 1.0;
					local.qx = local.qy = local.qz = 0.0;
					CollisionCoverage unused;
					std::vector<WorldShape> ls, lm;
					library.addBuilding(local, ls, unused);
					if (const InteriorLayout* layout = layoutOf(placed))
						library.addFurniture(local, *layout, ls, unused);
					library.addInteriorMask(local, lm);
					localShapes = std::make_shared<const std::vector<WorldShape>>(std::move(ls));
					localMask = std::make_shared<const std::vector<WorldShape>>(std::move(lm));
				}
			}
			out.building = AreaBuilding{ placementId(placed), placed, *nav,
				std::make_shared<const std::vector<WorldShape>>(std::move(shapes)), std::move(maskShapes), std::move(localShapes), std::move(localMask), std::move(maskMesh) };
		}
		return out;
	}

	std::vector<TownVariant> variants;

	// The zones a variant's changed buildings reach: the cells under the shape bounds of the building in both its versions.
	void fillVariantZones(TownVariant& variant)
	{
		std::set<int> cells;
		for (const auto& [index, townTemplate] : variant.templates)
		{
			PlacedInstance other = placed[index];
			other.townTemplate = townTemplate;
			for (const PlacedInstance* one : { &placed[index], &other })
			{
				BuiltBuilding built = buildBuilding(*one);
				if (!built.building)
				{
					cells.insert(zoneIndexOf(one->positionCell));
					continue;
				}
				double lo[2] = { 1e30, 1e30 }, hi[2] = { -1e30, -1e30 };
				for (const WorldShape& shape : *built.building->shapes)
				{
					lo[0] = std::min<double>(lo[0], shape.min[0]);
					hi[0] = std::max<double>(hi[0], shape.max[0]);
					lo[1] = std::min<double>(lo[1], shape.min[2]);
					hi[1] = std::max<double>(hi[1], shape.max[2]);
				}
				if (lo[0] > hi[0])
				{
					cells.insert(zoneIndexOf(one->positionCell));
					continue;
				}
				const ZoneCell a = zoneCellOf(lo[0], lo[1]), b = zoneCellOf(hi[0], hi[1]);
				for (int z = a.z; z <= b.z; ++z)
					for (int x = a.x; x <= b.x; ++x)
						cells.insert(zoneIndexOf({ x, z }));
			}
		}
		for (const int index : cells)
			variant.zones.push_back(zoneCellOfIndex(index));
	}

	struct MadeTag {};
	State(std::string_view dataDir, const Heightmap& heightmap, const kdata::GameData& shared, MadeTag);
	State(std::string_view dataDir, const Heightmap& heightmap, const kdata::GameData* shared)
		: root(dataDir), terrain(heightmap),
		ownedGameData(shared == nullptr ? std::make_unique<kdata::GameData>(loadMergedGameData(dataDir)) : nullptr),
		gameData(shared != nullptr ? *shared : *ownedGameData),
		library(dataDir, gameData), placed(Zones::load(dataDir).placeMerged(heightmap, gameData)),
		biomes(BiomeMap::load(root + "/newland/land/biomemap.png")),
		features(Features::join(gameData, dataDir)), towns(Towns::join(gameData, dataDir)),
		layouts(InteriorLayouts::load(dataDir))
	{
		// The town populate's templates, so a building the fresh world's residents ruin is a ruin here (kenshi-k16.7.571); the sim's own World keeps the static state.
		std::vector<TownVariantTemplates> found;
		applyTownTemplates(gameData, towns, layouts, library, placed, &found);
		for (TownVariantTemplates& one : found)
		{
			TownVariant variant{ std::move(one.root), std::move(one.sid), std::move(one.templates), {} };
			std::sort(variant.templates.begin(), variant.templates.end());
			fillVariantZones(variant);
			variants.push_back(std::move(variant));
		}
	}
};

// the made world: the empty sets, the real layouts and collision library
AreaGatherer::State::State(std::string_view dataDir, const Heightmap& heightmap, const kdata::GameData& shared, MadeTag)
	: root(dataDir), terrain(heightmap), gameData(shared), library(dataDir, gameData), biomes(BiomeMap::fromPixels(1, 1, { 0u })),
	layouts(InteriorLayouts::load(dataDir))
{
	madeWorld = true;
}

AreaGatherer AreaGatherer::made(std::string_view dataDir, const Heightmap& terrain, const kdata::GameData& gameData)
{
	return AreaGatherer(std::make_unique<State>(dataDir, terrain, gameData, State::MadeTag{}));
}

AreaGatherer::AreaGatherer(std::unique_ptr<State> state)
	: state_(std::move(state))
{
}

AreaGatherer::AreaGatherer(std::string_view dataDir, const Heightmap& terrain)
	: state_(std::make_unique<State>(dataDir, terrain, nullptr))
{
}

AreaGatherer::AreaGatherer(std::string_view dataDir, const Heightmap& terrain, const kdata::GameData& gameData)
	: state_(std::make_unique<State>(dataDir, terrain, &gameData))
{
}

AreaGatherer::~AreaGatherer() = default;

AreaSources AreaGatherer::sources() const
{
	const State& s = *state_;
	return { s.gameData, s.layouts, s.terrain, s.biomes, s.features, s.towns };
}

std::vector<std::string> AreaGatherer::usedModelFiles() const
{
	return state_->library.usedFiles();
}

void AreaGatherer::dropCaches()
{
	const std::unique_lock<std::shared_mutex> exclusive(state_->world);
	state_->foliageCache.clear();
	state_->buildingCache.clear();
	state_->library.dropModels();
}

void AreaGatherer::addPlacement(const PlacedInstance& placed)
{
	const std::unique_lock<std::shared_mutex> exclusive(state_->world);
	state_->placed.push_back(placed);
}

void AreaGatherer::omitLayoutChildren(bool omit)
{
	const std::unique_lock<std::shared_mutex> exclusive(state_->world);
	state_->omitLayouts = omit;
	state_->buildingCache.clear();
}

std::vector<WorldShape> AreaGatherer::layoutChildShapes(const PlacedInstance& building)
{
	std::vector<WorldShape> out;
	if (const InteriorLayout* layout = state_->layouts.of(building))
	{
		CollisionCoverage unused;
		state_->library.addFurniture(building, *layout, out, unused);
	}
	return out;
}

const std::vector<TownVariant>& AreaGatherer::townVariants() const
{
	return state_->variants;
}

AreaGeometry AreaGatherer::gather(ZoneCell min, ZoneCell max, const TownVariant* variant)
{
	State& s = *state_;
	const std::shared_lock<std::shared_mutex> shared(s.world);
	AreaGeometry area;
	for (std::size_t index = 0; index < s.placed.size(); ++index)
	{
		const PlacedInstance* shown = &s.placed[index];
		PlacedInstance versioned;
		std::size_t cacheIndex = index;
		if (variant != nullptr)
		{
			const auto found = std::lower_bound(variant->templates.begin(), variant->templates.end(), index,
				[](const std::pair<std::size_t, std::string>& entry, std::size_t at) { return entry.first < at; });
			if (found != variant->templates.end() && found->first == index)
			{
				versioned = *shown;
				versioned.townTemplate = found->second;
				shown = &versioned;
				// the variant's version of the building: a key above every placement index, one per (variant, placement)
				cacheIndex = (static_cast<std::size_t>(variant - s.variants.data()) + 1) * (std::size_t{1} << 40) + index;
			}
		}
		const PlacedInstance& placed = *shown;
		const ZoneCell cell = placed.positionCell;
		if (cell.x >= min.x - 1 && cell.x <= max.x + 1 && cell.z >= min.z - 1 && cell.z <= max.z + 1)
		{
			// A building is a pure function of its placement, and a zone's gather takes the 3 x 3 cells round it: a sweep builds each nine times.
			State::BuiltBuilding built;
			bool have = false;
			{
				const std::lock_guard<std::mutex> lock(s.cacheMutex);
				const auto cached = s.buildingCache.find(cacheIndex);
				if (cached != s.buildingCache.end())
					{ built = cached->second; have = true; }
			}
			if (!have)
			{
				built = s.buildBuilding(placed);
				const std::lock_guard<std::mutex> lock(s.cacheMutex);
				if (s.buildingCache.size() >= State::kBuildingCacheMax)
					s.buildingCache.clear();
				s.buildingCache.emplace(cacheIndex, built);
			}
			addCoverage(area.coverage, built.coverage);
			if (built.building)
				area.buildings.push_back(std::move(*built.building));
		}
	}

	std::vector<WorldShape> foliage;
	for (int z = std::max(min.z - 1, 0); z <= std::min(max.z + 1, kZoneCellsPerAxis - 1) && !s.madeWorld; ++z)
		for (int x = std::max(min.x - 1, 0); x <= std::min(max.x + 1, kZoneCellsPerAxis - 1); ++x)
			for (const FoliageInstance& tree : *s.foliageOf({ x, z }))
				s.library.addFoliage(tree, foliage, area.coverage);
	std::vector<WorldShape> featureShapes;
	for (const FeaturePlacement& feature : s.features.placements())
	{
		const ZoneCell cell = feature.positionCell;
		bool near = cell.x >= min.x - 1 && cell.x <= max.x + 1 && cell.z >= min.z - 1 && cell.z <= max.z + 1;
		if (!near)
		{
			// a long feature (a cliff block, a bridge) placed in a farther cell can still reach the window: its bound against the window box
			const double reach = s.library.featureReach(feature);
			near = reach > 0 && feature.x + reach >= zoneMinX(min.x) && feature.x - reach <= zoneMinX(max.x + 1) && feature.z + reach >= zoneMinZ(min.z)
				&& feature.z - reach <= zoneMinZ(max.z + 1);
		}
		if (near)
			s.library.addFeature(feature, featureShapes);
	}
	area.features = std::make_shared<const std::vector<WorldShape>>(std::move(featureShapes));
	area.foliage = std::make_shared<const std::vector<WorldShape>>(std::move(foliage));
	std::call_once(s.madeWallsOnce, [&] { s.madeWalls = std::make_unique<MadeWalls>(s.gameData, s.placed, s.root); });
	area.madeWalls = s.madeWalls->inCells({ min.x - 1, min.z - 1 }, { max.x + 1, max.z + 1 });
	return area;
}

bool AreaGeometry::replacedByMadeWall(const PlacedInstance& placed) const
{
	for (const auto& made : madeWalls)
		for (const kwall::Wall::Replaced& piece : made->wall.replaced)
			if (std::fabs(piece.at[0] - placed.x) < 0.5 && std::fabs(piece.at[2] - placed.z) < 0.5 && placed.buildingID == piece.record)
				return true;
	return false;
}

namespace {

struct Fnv
{
	std::uint64_t hash = 14695981039346656037ull;
	void bytes(const void* data, std::size_t size)
	{
		const auto* p = static_cast<const std::uint8_t*>(data);
		for (std::size_t i = 0; i < size; ++i)
		{
			hash ^= p[i];
			hash *= 1099511628211ull;
		}
	}
	template <class T> void value(const T& v) { bytes(&v, sizeof v); }
	template <class T> void list(const std::vector<T>& v)
	{
		value(v.size());
		bytes(v.data(), v.size() * sizeof(T));
	}
};

void foldShapes(Fnv& f, const std::vector<WorldShape>& shapes)
{
	f.value(shapes.size());
	for (const WorldShape& shape : shapes)
	{
		f.value(shape.use);
		f.value(shape.door);
		f.value(shape.closed);
		f.value(shape.solid);
		f.value(shape.foliage);
		f.value(shape.upperPart);
		f.value(shape.stairPart);
		f.value(shape.floor);
		f.value(shape.partIndex);
		f.list(shape.vertices);
		f.list(shape.indices);
		f.value(shape.min);
		f.value(shape.max);
		f.value(shape.axes);
		f.value(shape.actor);
		f.value(shape.half);
		f.value(shape.keepInside != nullptr);
		if (shape.keepInside)
			f.list(*shape.keepInside);
		f.value(shape.carveTerrain != nullptr);
		if (shape.carveTerrain)
			for (const auto& volume : *shape.carveTerrain)
				f.list(volume);
	}
}

} // namespace

std::uint64_t areaDigest(const AreaGeometry& area)
{
	Fnv f;
	f.value(area.buildings.size());
	for (const AreaBuilding& building : area.buildings)
	{
		f.bytes(building.id.data(), building.id.size());
		const PlacedInstance& p = building.placed;
		const double pose[] = { p.x, p.y, p.z, p.relativeY, p.qw, p.qx, p.qy, p.qz, static_cast<double>(p.scale) };
		f.value(pose);
		const BuildingNav& nav = building.nav;
		f.value(static_cast<int>(nav.pathMode));
		f.value(nav.buildThreshold);
		const bool flags[] = { nav.destroyedNavmesh, nav.ruined, nav.gateway, nav.enforceCeiling, nav.cavernous, nav.shelter, nav.interiorTerrain, nav.wallGate, nav.hasDoor };
		f.value(nav.firstDoor);
		f.value(nav.doorNavAxis);
		f.value(flags);
		f.list(nav.doors);
		if (building.shapes)
			foldShapes(f, *building.shapes);
	}
	if (area.foliage)
		foldShapes(f, *area.foliage);
	for (const auto& made : area.madeWalls)
	{
		for (const kwall::Wall::Replaced& piece : made->wall.replaced)
		{
			f.bytes(piece.record.data(), piece.record.size());
			f.value(piece.at);
		}
		for (const kwall::Wall::Station& station : made->wall.stations)
		{
			f.value(station.run);
			f.value(station.inner);
			f.value(station.outer);
		}
		for (const kwall::Wall::Patch& patch : made->wall.patches)
			f.value(patch.at);
		f.list(made->wall.boxes);
	}
	return f.hash;
}

AreaGeometry gatherArea(std::string_view dataDir, const Heightmap& terrain,
	ZoneCell min, ZoneCell max)
{
	return AreaGatherer(dataDir, terrain).gather(min, max);
}

} // namespace kworld
