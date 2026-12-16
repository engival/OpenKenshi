#include "ksim/dev/made_town.hpp"

#include "ksim/ai/routines.hpp"
#include "ksim/world/world.hpp"

#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/layouts.hpp"
#include "knav/seeds.hpp"
#include "knav/travel.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace ksim::dev
{

namespace
{

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start)
{
	return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// The window sits at the world's corner (zone 0, 0): the heightmap's grid starts at kWorldMin, so a small in-memory map covers it.
constexpr double kBase = MadeTown::kBaseHeight; // u: the field's height (over the sea plane at 100)
constexpr int kSamples = 80; // 80 x 80 samples of 18 u: 1440 u, the window and a margin (beyond it the edge sample holds)

double ramp(double value, double from, double to)
{
	return std::clamp((value - from) / (to - from), 0.0, 1.0);
}

// One baked polygon: its vertex mean, and whether it is a door's.
struct MeshPoly
{
	double x = 0.0, y = 0.0, z = 0.0;
	bool door = false;
};

std::vector<MeshPoly> meshPolys(const knav::NavMesh& navmesh)
{
	std::vector<MeshPoly> out;
	for (const knav::BakedTile& baked : navmesh.tiles())
	{
		const dtMeshTile* tile = navmesh.detour().getTileAt(baked.x, baked.z, 0);
		if (tile == nullptr)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& dp = tile->polys[p];
			MeshPoly poly;
			for (int v = 0; v < dp.vertCount; ++v)
			{
				poly.x += tile->verts[3 * dp.verts[v]] / dp.vertCount;
				poly.y += tile->verts[3 * dp.verts[v] + 1] / dp.vertCount;
				poly.z += tile->verts[3 * dp.verts[v] + 2] / dp.vertCount;
			}
			poly.door = dp.getArea() == static_cast<unsigned char>(knav::Area::DoorOpen) || dp.getArea() == static_cast<unsigned char>(knav::Area::DoorClosed);
			out.push_back(poly);
		}
	}
	return out;
}

} // namespace

double MadeTown::originX()
{
	return kworld::kWorldMin;
}

double MadeTown::originZ()
{
	return kworld::kWorldMin;
}

// A flat field; a hill across the middle band (a slope up and down, 24 u over 160 u: 8.5 degrees); a 2 u step along the building band's east half.
double MadeTown::groundHeight(double x, double z)
{
	const double u = x - originX(), v = z - originZ();
	const double alongU = ramp(u, 300.0, 460.0) - ramp(u, 640.0, 800.0);
	const double alongV = ramp(v, 330.0, 450.0) - ramp(v, 560.0, 680.0);
	double h = kBase + 24.0 * alongU * alongV;
	if (u >= 522.0 && v >= 700.0)
		h += 2.0;
	return h;
}

MadeTownPlan MadeTownPlan::standard()
{
	MadeTownPlan plan;
	// Real records, picked from the layouts' furniture (docs/RUNBOOK.md "Made test town"). u east, v south: the open field is v ~ 150 (nothing stands there).
	plan.pieces.push_back({ "house", "4092-TwoStorey.mod", "Residential Small", 200.0, 800.0, 0.0 }); // a Small Shack: interior, doors, 2 beds
	plan.pieces.push_back({ "stairs", "3384-TwoStorey.mod", "Bar", 400.0, 820.0, 0.0 }); // the Storm House: a bar (counter, beds) and a stair to its roof
	plan.pieces.push_back({ "cage", "4092-TwoStorey.mod", "Cages", 650.0, 800.0, 0.0 }); // a Small Shack with 11 cages, on the 2 u step
	return plan;
}

const kworld::PlacedInstance& MadeTown::placement(const std::string& piece) const
{
	for (std::size_t i = 0; i < pieceNames_.size(); ++i)
		if (pieceNames_[i] == piece)
			return placements_[i];
	throw std::out_of_range("made town: no piece " + piece);
}

std::shared_ptr<MeshNavigator> MadeTown::navigator() const
{
	return std::make_shared<MeshNavigator>(knav::NavMesh::fromTiles(config_, tiles_));
}

MadeTown MadeTown::build(const std::string& dataDir, const kdata::GameData& gameData, const MadeTownPlan& plan)
{
	const auto start = Clock::now();
	MadeTown town;
	std::vector<std::uint16_t> samples(static_cast<std::size_t>(kSamples) * kSamples);
	for (int row = 0; row < kSamples; ++row)
		for (int col = 0; col < kSamples; ++col)
			samples[static_cast<std::size_t>(row) * kSamples + col] = static_cast<std::uint16_t>(std::lround(
				groundHeight(originX() + col * kworld::kHeightmapSpacing, originZ() + row * kworld::kHeightmapSpacing) / kworld::kHeightScale));
	town.terrain_ = std::make_unique<kworld::Heightmap>(kworld::Heightmap::fromSamples(kSamples, kSamples, std::move(samples)));

	kworld::AreaGatherer gatherer = kworld::AreaGatherer::made(dataDir, *town.terrain_, gameData);
	for (const MadePiece& piece : plan.pieces)
	{
		if (gameData.find(piece.buildingSid) == nullptr)
			throw std::runtime_error("made town: no BUILDING record " + piece.buildingSid + " for " + piece.name);
		kworld::PlacedInstance placed;
		placed.instanceID = "made/" + piece.name;
		placed.buildingID = piece.buildingSid;
		placed.interiorLayout = piece.layout;
		placed.x = originX() + piece.u;
		placed.z = originZ() + piece.v;
		placed.y = town.terrain_->terrainHeight(placed.x, placed.z);
		const double half = piece.yawDegrees * std::numbers::pi / 360.0;
		placed.qw = std::cos(half);
		placed.qy = std::sin(half);
		placed.cell = placed.positionCell = kworld::zoneCellOf(placed.x, placed.z);
		placed.scale = gameData.find(piece.buildingSid)->floatOr("scale", 1.0f);
		placed.hasScale = true;
		gatherer.addPlacement(placed);
		town.placements_.push_back(placed);
		town.pieceNames_.push_back(piece.name);
	}

	const kworld::ZoneCell zone{ 0, 0 };
	const kworld::AreaGeometry area = gatherer.gather(zone, zone);
	town.config_ = knav::configForWorldZones(zone, zone);
	town.config_.window = { 0, 0, 3, 3 }; // 4 x 4 tiles of 256 u
	std::vector<std::array<double, 2>> seeds{ { originX() + 80.0, originZ() + 150.0 }, { originX() + 700.0, originZ() + 150.0 } };
	for (const knav::Point& origin : knav::buildingSeeds(area))
		seeds.push_back({ origin[0], origin[2] });
	const auto bakeStart = Clock::now();
	town.tiles_ = knav::bakeZone(town.config_, *town.terrain_, area, seeds, 4, &town.report_);
	town.bakeMs_ = msSince(bakeStart);
	if (town.report_.buildingsFailed != 0)
	{
		std::string failed;
		for (std::size_t i = 0; i < town.report_.failedIds.size(); ++i)
			failed += " " + town.report_.failedIds[i] + " (" + (i < town.report_.failedWhy.size() ? town.report_.failedWhy[i] : std::string()) + ")";
		throw std::runtime_error("made town: the generator refused" + failed);
	}
	if (town.tiles_.empty())
		throw std::runtime_error("made town: the bake left no tiles");
	town.buildMs_ = msSince(start);
	return town;
}

const MadePoint& MadeWorld::point(const std::string& name) const
{
	const auto found = points.find(name);
	if (found == points.end())
		throw std::out_of_range("made town: no fixture point " + name);
	return found->second;
}

MadeWorld MadeWorld::open(const std::string& dataDir, const MadeTownPlan& plan)
{
	MadeWorld world;
	world.gameData = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(dataDir));
	world.town = std::make_unique<MadeTown>(MadeTown::build(dataDir, *world.gameData, plan));
	world.buildMs = world.town->buildMs();
	world.bakeMs = world.town->bakeMs();
	world.combatData = CombatData::build(*world.gameData, dataDir);
	world.sim = std::make_unique<Simulation>(World::unplaced(*world.gameData, dataDir), 91);
	world.sim->setGameData(world.gameData);
	CombatSettings settings;
	settings.substeps = 2;
	world.sim->enableCombat(world.combatData, settings);
	world.navigation = world.town->navigator();
	world.sim->enableNavigation(world.navigation);
	world.sim->standBuildings(world.town->placements());

	// The fixture points: each looked up from what was built, then put on the mesh.
	const knav::NavMesh mesh = knav::NavMesh::fromTiles(world.town->config(), world.town->tiles());
	std::vector<MeshPoly> polys = meshPolys(mesh);
	const kworld::InteriorLayouts layouts = kworld::InteriorLayouts::load(dataDir);
	const auto setPoint = [&](const std::string& name, double x, double z, double reach, double hintY)
	{
		const auto ground = world.navigation->nearestWalkable(x, z, reach);
		if (!ground)
			throw std::runtime_error("made town: no walkable ground within " + std::to_string(reach) + " u of " + name);
		double y = 0.0, best = 1e30; // the polygon over the point nearest to it in the plane
		for (const MeshPoly& poly : polys)
		{
			const double d = std::hypot(poly.x - ground->x, poly.z - ground->z) + std::abs(poly.y - hintY); // the floor the piece is on, not the one over it
			if (d < best) { best = d; y = poly.y; }
		}
		world.points[name] = { ground->x, y, ground->z };
	};
	setPoint("field_w", MadeTown::originX() + 80.0, MadeTown::originZ() + 150.0, 40.0, MadeTown::kBaseHeight);
	setPoint("field_e", MadeTown::originX() + 700.0, MadeTown::originZ() + 150.0, 40.0, MadeTown::kBaseHeight);

	for (const MadePiece& piece : plan.pieces)
	{
		const kworld::PlacedInstance& placed = world.town->placement(piece.name);
		const BuildingSite* site = nullptr;
		for (const BuildingSite& candidate : world.sim->world().buildingSites())
			if (std::hypot(candidate.originX - placed.x, candidate.originZ - placed.z) < 1.0) { site = &candidate; break; }
		if (const kworld::InteriorLayout* layout = layouts.of(placed); layout != nullptr)
			for (const kworld::LayoutItem& item : layout->items)
			{
				const kdata::Record* record = world.gameData->find(item.target);
				if (record == nullptr)
					continue;
				const std::string name = [&]() -> std::string
				{
					switch (routines::classifyPiece(*world.gameData, *record))
					{
						case routines::SiteKind::Bed: return piece.name + "_bed";
						case routines::SiteKind::Counter: return piece.name + "_counter";
						case routines::SiteKind::Cage: return piece.name + "_cage";
						default: return std::string();
					}
				}();
				if (name.empty() || world.points.count(name) != 0)
					continue;
				const kworld::PlacedInstance furniture = kworld::placeFurniture(placed, item, *world.gameData);
				setPoint(name, furniture.x, furniture.z, 60.0, furniture.y);
			}
		if (site == nullptr)
			continue;
		// The building's doors: the mesh's door polygons over its footprint; outside is away from the building's centre.
		const MeshPoly* door = nullptr;
		double nearest = 1e30;
		for (const MeshPoly& poly : polys)
		{
			if (!poly.door || std::abs(poly.x - site->cx) > site->halfA + 60.0 || std::abs(poly.z - site->cz) > site->halfA + 60.0)
				continue;
			const double d = std::hypot(poly.x - site->cx, poly.z - site->cz);
			if (d < nearest) { nearest = d; door = &poly; }
		}
		if (door != nullptr)
		{
			const double dx = door->x - site->cx, dz = door->z - site->cz, length = std::max(std::hypot(dx, dz), 1e-6);
			setPoint(piece.name + "_door_outside", door->x + 40.0 * dx / length, door->z + 40.0 * dz / length, 30.0, door->y);
			setPoint(piece.name + "_door_inside", door->x - 40.0 * dx / length, door->z - 40.0 * dz / length, 30.0, door->y);
		}
		// The roof: the highest polygon over the footprint.
		const MeshPoly* roof = nullptr;
		for (const MeshPoly& poly : polys)
			if (!poly.door && std::hypot(poly.x - site->cx, poly.z - site->cz) <= site->halfA + site->halfB && (roof == nullptr || poly.y > roof->y))
				roof = &poly;
		if (roof != nullptr)
			world.points[piece.name + "_roof"] = { roof->x, roof->y, roof->z };
	}
	// The names the tests use.
	const auto alias = [&](const std::string& to, const std::string& from)
	{
		if (const auto found = world.points.find(from); found != world.points.end())
			world.points[to] = found->second;
	};
	alias("door_outside", "house_door_outside");
	alias("door_inside", "house_door_inside");
	alias("bed", "house_bed");
	alias("counter_front", "stairs_counter");
	alias("roof", "stairs_roof");
	alias("cage", "cage_cage");
	return world;
}

} // namespace ksim::dev
