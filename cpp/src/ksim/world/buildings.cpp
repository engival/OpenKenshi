#include "ksim/world/buildings.hpp"

#include "kworld/townpopulate.hpp"

#include "ksim/core/clock.hpp"
#include "ksim/nav/door_plan.hpp"
#include "ksim/combat/combat.hpp"
#include "ksim/economy/inventory_grid.hpp"
#include "ksim/economy/producers.hpp"
#include "ksim/world/interact.hpp"
#include "ksim/world/prospect.hpp"
#include "ksim/ai/routines.hpp"
#include "ksim/core/simulation.hpp"

#include "kdata/format.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/collision.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "ksim/save/save.hpp"
#include <fstream>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>
#include <sstream>

namespace ksim::buildings {

namespace {

constexpr double kEps = 1e-9;

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept
{
	h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
	return h;
}

bool hasRefs(const kdata::Record& record, std::string_view category) noexcept
{
	const kdata::RefCategory* refs = record.findRefs(category);
	return refs != nullptr && !refs->entries.empty();
}

} // namespace

// ---- the records ----

std::vector<state::BuildMaterial> buildingCost(const kdata::Record& building)
{
	std::vector<state::BuildMaterial> mats;
	if (const kdata::RefCategory* construction = building.findRefs("construction"))
	{
		for (const kdata::RefEntry& entry : construction->entries)
		{
			if (!entry.opaqueEntry && entry.v0 > 0 && !entry.targetID.empty())
				mats.push_back({entry.targetID, static_cast<std::uint32_t>(entry.v0), 0});
		}
	}
	if (mats.empty())
	{
		const std::int32_t legacy = building.intOr("build materials", 1);
		if (legacy > 0)
			mats.push_back({kBuildingMaterialItem, static_cast<std::uint32_t>(legacy), 0});
	}
	return mats;
}

std::uint32_t totalMaterials(const std::vector<state::BuildMaterial>& mats) noexcept
{
	std::uint32_t total = 0;
	for (const state::BuildMaterial& row : mats)
		total += row.need;
	return total;
}

double maxHp(const kdata::Record& building) noexcept
{
	return doorMaxHealth(building);
}

double buildHours(std::uint32_t total, double buildSpeedMult, double ka, double kb) noexcept
{
	const double speed = buildSpeedMult * ka * kb;
	return total == 0 || speed <= 0.0 ? 0.0 : static_cast<double>(total) / speed;
}

int estimatedHours(std::uint32_t total, double buildSpeedMult, double ka, double kb) noexcept
{
	return static_cast<int>(std::floor(buildHours(total, buildSpeedMult, ka, kb) + 0.5));
}

const char* siteSupport(const kdata::Record& building, const kdata::Record* functionality) noexcept
{
	// Each of these has a placement test the slice has not built (BUILDINGS_SLICE.md section 3, the "status" column): no silent pass.
	if (functionality != nullptr && functionality->intOr("world resource mining", 0) != 0)
		return "unsupported_site"; // a mine: no_resource
	if (hasRefs(building, "farm data"))
		return "unsupported_site"; // a farm: wont_grow
	if (hasRefs(building, "snaps to") || hasRefs(building, "wall subsections") || building.boolOr("links together", false)
		|| building.boolOr("is wall gate", false) || building.boolOr("is gateway", false) || building.boolOr("is door", false))
		return "unsupported_site"; // walls, gates, snapping pieces: needs_node
	if (building.boolOr("ceiling placement", false))
		return "unsupported_site"; // a ceiling piece: its own placement test is not built
	if (building.boolOr("is node", false))
		return "unsupported_site"; // a node piece: needs_node, its own item
	const bool furniture = building.boolOr("is interior furniture", false) || building.boolOr("is exterior furniture", false);
	if (!furniture && (building.boolOr("is feature", false) || building.boolOr("is foliage", false)))
		return "unsupported_site"; // world objects, not buildable pieces (`is feature` is also set on furniture such as the Camp Bed)
	return "";
}

// ---- construction ----

double progressOf(const state::PlayerBuilding& b) noexcept
{
	if (b.built)
		return 1.0;
	return b.maxHp > 0.0 ? std::clamp(b.hp / b.maxHp, 0.0, 1.0) : 1.0;
}

double materialCap(const state::PlayerBuilding& b) noexcept
{
	std::uint64_t need = 0;
	std::uint64_t have = 0;
	for (const state::BuildMaterial& row : b.mats)
	{
		need += row.need;
		have += std::min(row.have, row.need);
	}
	if (need == 0)
		return b.maxHp;
	return std::min(b.maxHp, static_cast<double>(have)); // Q8: HP may reach Σ min(required, delivered); units are fungible across items
}

double hpPerTick(double maxHp, double buildHours, double builders) noexcept
{
	if (buildHours <= 0.0 || builders <= 0.0)
		return 0.0;
	return maxHp / buildHours / static_cast<double>(kTicksPerGameHour) * builders;
}

bool working(const state::PlayerBuilding& b) noexcept
{
	return !b.built && !b.paused && !b.broken && b.workers > 0 && b.hp < materialCap(b) - kEps;
}

double rateOf(const state::PlayerBuilding& b, double hours) noexcept
{
	if (!working(b) || b.maxHp <= 0.0)
		return 0.0;
	return hpPerTick(b.maxHp, hours, builderFactor(b.workers)) / b.maxHp / kTickSeconds;
}

bool buildable(const state::PlayerBuilding& b) noexcept
{
	if (b.dismantled)
		return false;
	if (b.ruin)
		return true;
	if (b.built && !b.broken)
		return false;
	return materialCap(b) > b.hp + kEps || b.hp >= b.maxHp - kEps; // at max HP only the completion is left
}

bool whole(const state::PlayerBuilding& b) noexcept
{
	return b.built && !b.broken && !b.ruin && !b.dismantled;
}

std::vector<std::size_t> missingRows(const state::PlayerBuilding& b)
{
	std::vector<std::size_t> rows;
	for (std::size_t i = 0; i < b.mats.size(); ++i)
		if (b.mats[i].have < b.mats[i].need)
			rows.push_back(i);
	return rows;
}

bool removeHp(state::PlayerBuilding& b, double damage, double rate) noexcept
{
	if (b.dismantled)
		return false;
	if (b.built && !b.ruin)
	{
		if (b.hp >= b.maxHp)
			b.hp = b.maxHp - 1.0;
		b.built = false;
		b.broken = true;
	}
	b.hp -= damage * rate;
	if (b.hp > 0.0)
		return false;
	b.hp = 0.0;
	b.built = false;
	b.dismantled = true;
	return true;
}

bool stepSite(state::PlayerBuilding& b, double hours, double builders) noexcept
{
	if (b.built || b.paused || b.ruin || b.dismantled)
		return false;
	bool changed = false;
	const double cap = materialCap(b);
	if (builders > 0.0 && b.hp < cap - kEps)
	{
		b.hp = std::min({b.hp + hpPerTick(b.maxHp, hours, builders), cap, b.maxHp});
		changed = true;
	}
	if (b.hp >= b.maxHp - kEps && cap >= b.maxHp - kEps)
	{
		for (const state::BuildMaterial& row : b.mats)
		{
			if (row.have < row.need)
				return changed;
		}
		b.built = true;
		b.broken = false;
		b.hp = b.maxHp;
		b.paused = false;
		changed = true;
	}
	return changed;
}

std::uint32_t accepts(const state::PlayerBuilding& b, const std::string& item) noexcept
{
	if (b.built)
		return 0;
	for (const state::BuildMaterial& row : b.mats)
	{
		if (row.itemSid == item)
			return row.need > row.have ? row.need - row.have : 0;
	}
	return 0;
}

std::uint8_t statusOf(const state::PlayerBuilding& b) noexcept
{
	if (b.broken)
		return kBroken;
	if (b.built)
		return kWorking;
	// The doc's table lists Paused after UnderConstruction, which would make it unreachable: a paused site shows Paused first.
	if (b.paused)
		return kPaused;
	return b.hp >= materialCap(b) - kEps ? kNeedsMaterials : kUnderConstruction;
}

std::uint32_t flagsOf(const state::PlayerBuilding& b) noexcept
{
	return (b.built ? 1u : 0u) | (b.paused ? 2u : 0u) | (b.broken ? 4u : 0u) | (b.switchedOn ? 8u : 0u) | (b.runOffBattery ? 16u : 0u)
		| (b.repairWanted ? 32u : 0u) | (b.dismantling ? 64u : 0u);
}

std::uint64_t signatureOf(const state::PlayerBuilding& b) noexcept
{
	std::uint64_t h = mix(0, b.status);
	h = mix(h, flagsOf(b));
	h = mix(h, b.workers);
	for (const state::BuildMaterial& row : b.mats)
		h = mix(h, row.have);
	return h;
}

bool navActive(double progress, double buildThresholdPercent) noexcept
{
	return progress * 100.0 >= buildThresholdPercent;
}

// ---- the town and the ground ----

double townBaseRadius(int type) noexcept
{
	return kworld::townBaseRadius(type);
}

double townRadius(int type, double radiusMult) noexcept
{
	return kworld::townRadius(type, radiusMult);
}

bool townBlocks(int type, double radius, double distance, bool createsPlayerTown) noexcept
{
	if (type == kTownTypeMarker)
		return false;
	const double k = type == kTownTypeRuins || type == kTownTypePoi ? 1.0 : kTownK;
	if (!(distance < radius * k || distance < kTownFloor))
		return false;
	return createsPlayerTown || distance < radius;
}

TownShape playerTownShape(const std::vector<std::pair<double, double>>& buildings) noexcept
{
	TownShape shape;
	if (buildings.empty())
		return shape;
	for (const auto& [x, z] : buildings)
	{
		shape.x += x;
		shape.z += z;
	}
	shape.x /= static_cast<double>(buildings.size());
	shape.z /= static_cast<double>(buildings.size());
	double radius = 0.0;
	for (const auto& [x, z] : buildings)
		radius = std::max(radius, std::hypot(x - shape.x, z - shape.z) + kPlayerTownMargin);
	shape.radius = std::clamp(radius, kPlayerTownMin, kPlayerTownMax);
	return shape;
}

void countTownBuilding(const kdata::GameData& data, const kdata::Record& record, TownCounters& counters)
{
	bool gate = false;
	if (const kdata::RefCategory* refs = record.findRefs("functionality"))
	{
		for (const kdata::RefEntry& entry : refs->entries)
		{
			const kdata::Record* functionality = entry.opaqueEntry ? nullptr : data.find(entry.targetID);
			if (functionality == nullptr)
				continue;
			switch (functionality->intOr("function", 0))
			{
			case kFunctionResearch: counters.research = std::max<int>(counters.research, static_cast<int>(functionality->intOr("tech level", 0))); break;
			case kFunctionTurret: ++counters.turrets; break;
			case kFunctionGate: gate = true; break;
			default: break;
			}
		}
	}
	// G: a gate is `function` 21 or, as no shipped BUILDING carries that function, a record with `is wall gate` (UNSURE: the exe's id comes from the building's
	// class, +0x158; `is gateway` ramps are shells-excluded but not counted).
	if (gate || record.boolOr("is wall gate", false))
	{
		++counters.gates;
		gate = true;
	}
	// The shell test: an interior, and neither a WallBuilding nor a GatewayBuilding (UNSURE which BUILDING flags make those classes: `links together`
	// for walls; `is wall gate` / `is gateway` for gates).
	const kdata::RefCategory* interior = record.findRefs("interior");
	if (interior != nullptr && !interior->entries.empty() && !gate && !record.boolOr("links together", false)
		&& !record.boolOr("is wall gate", false) && !record.boolOr("is gateway", false))
		++counters.shells;
}

int townLevelOf(const TownCounters& c) noexcept
{
	int level = 0;
	if (c.research >= 2 || c.shells >= 2 || c.gates >= 1 || c.turrets >= 4)
		level = 1;
	if (c.gates >= 1)
	{
		if (c.research >= 4 || c.shells >= 5 || c.turrets >= 5)
			level = 2;
		if (c.research >= 4 && c.shells >= 5 && c.turrets >= 7)
			level = 3;
	}
	return level;
}

int townLevel(const kdata::GameData& data, const std::vector<const state::PlayerBuilding*>& members)
{
	TownCounters counters;
	for (const state::PlayerBuilding* member : members)
	{
		const kdata::Record* record = member->built && !member->ruin && !member->dismantled ? data.find(member->recordSid) : nullptr;
		if (record != nullptr)
			countTownBuilding(data, *record, counters);
	}
	return townLevelOf(counters);
}

bool groundBlocked(int groundType, double centreY) noexcept
{
	return groundType == kGroundTypeLand && centreY < kLandMinY;
}

bool slopeBlocked(const double h[4], double halfA, double halfB, bool matchSlope, double maxSlopeDeg) noexcept
{
	// Corners (-a, -b), (+a, -b), (+a, +b), (-a, +b); the diagonals are corner 2 - corner 0 and corner 3 - corner 1.
	const double d1[3] = {2.0 * halfA, h[2] - h[0], 2.0 * halfB};
	const double d2[3] = {-2.0 * halfA, h[3] - h[1], 2.0 * halfB};
	double n[3] = {d1[1] * d2[2] - d1[2] * d2[1], d1[2] * d2[0] - d1[0] * d2[2], d1[0] * d2[1] - d1[1] * d2[0]};
	const double length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
	if (length < 1e-9)
		return false; // a point footprint is level
	const double ny = std::fabs(n[1]) / length;
	if (ny < kMinNormalY)
		return true;
	return matchSlope && std::acos(std::min(ny, 1.0)) * 180.0 / 3.14159265358979323846 > maxSlopeDeg;
}

HeadroomWindow headroomWindow(const std::vector<HeadroomPart>& parts, const double origin[3], const double rot[3][3], const std::function<double(double, double)>& groundAt, double scale, double tolerance)
{
	HeadroomWindow window;
	if (parts.empty())
		return window;
	// How far the corner (x, localY, z) of a part lies below the ground under it: g - cornerY, the altitude offset that puts it on the ground.
	const auto relief = [&](double x, double localY, double z)
	{
		const double wx = origin[0] + rot[0][0] * x + rot[0][1] * localY + rot[0][2] * z;
		const double wy = origin[1] + rot[1][0] * x + rot[1][1] * localY + rot[1][2] * z;
		const double wz = origin[2] + rot[2][0] * x + rot[2][1] * localY + rot[2][2] * z;
		return groundAt(wx, wz) - wy;
	};
	bool haveAbove = false;
	bool haveBelow = false;
	for (const HeadroomPart& part : parts)
	{
		const double localY = part.footprintVertical * scale;
		for (int c = 0; c < 4; ++c)
		{
			const double r = relief(c == 0 || c == 3 ? part.minX : part.maxX, localY, c < 2 ? part.minZ : part.maxZ);
			if (part.above)
				window.lower = std::max(window.lower, r);
			else
				window.upper = std::min(window.upper, r);
		}
		haveAbove = haveAbove || part.above;
		haveBelow = haveBelow || !part.above;
	}
	// The tolerance reads the first footprint only, and only for the side no part limits.
	if (std::fabs(tolerance) > 0.0)
	{
		const HeadroomPart& first = parts.front();
		for (int c = 0; c < 4; ++c)
		{
			const double x = c == 0 || c == 3 ? first.minX : first.maxX;
			const double z = c < 2 ? first.minZ : first.maxZ;
			if (!haveAbove)
				window.lower = std::max(window.lower, relief(x, tolerance * scale, z));
			if (!haveBelow)
				window.upper = std::min(window.upper, relief(x, -std::fabs(tolerance) * scale, z));
		}
	}
	return window;
}

bool headroomBlocked(const HeadroomWindow& window) noexcept
{
	return window.lower > window.upper;
}

double builderFactor(unsigned builders) noexcept
{
	double sum = 0.0;
	double term = 1.0;
	for (unsigned k = 0; k < std::min(builders, kBuilderMax); ++k)
	{
		sum += term;
		term *= kBuilderDamping;
	}
	return sum;
}

double skillMult(double stat) noexcept
{
	return 0.3 + 1.7 * std::clamp(stat, 0.0, 100.0) / 100.0;
}

double builderSum(const std::vector<double>& stats) noexcept
{
	double sum = 0.0;
	double damping = 1.0;
	for (std::size_t k = 0; k < std::min<std::size_t>(stats.size(), kBuilderMax); ++k)
	{
		sum += skillMult(stats[k]) * damping;
		damping *= kBuilderDamping;
	}
	return sum;
}

// ---- placement geometry ----

void yawAxis(double qw, double qx, double qy, double qz, double& ax, double& az) noexcept
{
	const double x = 1.0 - 2.0 * (qy * qy + qz * qz);
	const double z = 2.0 * (qx * qz - qw * qy);
	const double length = std::hypot(x, z);
	if (length < 1e-9)
	{
		ax = 1.0;
		az = 0.0;
		return;
	}
	ax = x / length;
	az = z / length;
}

Box placeBox(const Footprint& footprint, double x, double y, double z, double qw, double qx, double qy, double qz) noexcept
{
	Box box;
	yawAxis(qw, qx, qy, qz, box.ax, box.az);
	const double bx = -box.az;
	const double bz = box.ax;
	if (footprint.valid)
	{
		const double lx = (footprint.minX + footprint.maxX) / 2.0;
		const double lz = (footprint.minZ + footprint.maxZ) / 2.0;
		box.cx = x + lx * box.ax + lz * bx;
		box.cz = z + lx * box.az + lz * bz;
		box.halfA = (footprint.maxX - footprint.minX) / 2.0;
		box.halfB = (footprint.maxZ - footprint.minZ) / 2.0;
		box.minY = y + footprint.minY;
		box.maxY = y + footprint.maxY;
	} else {
		box.cx = x;
		box.cz = z;
		box.halfA = kNoFootprintHalf;
		box.halfB = kNoFootprintHalf;
		box.minY = y - kNoFootprintHalf;
		box.maxY = y + 2.0 * kNoFootprintHalf;
	}
	return box;
}

bool boxesOverlap(const Box& a, const Box& b) noexcept
{
	if (a.maxY <= b.minY + kEps || b.maxY <= a.minY + kEps)
		return false;
	const double dx = b.cx - a.cx;
	const double dz = b.cz - a.cz;
	const double axes[4][2] = {{a.ax, a.az}, {-a.az, a.ax}, {b.ax, b.az}, {-b.az, b.ax}};
	for (const auto& axis : axes)
	{
		const double distance = std::fabs(dx * axis[0] + dz * axis[1]);
		const double reachA = a.halfA * std::fabs(a.ax * axis[0] + a.az * axis[1]) + a.halfB * std::fabs(-a.az * axis[0] + a.ax * axis[1]);
		const double reachB = b.halfA * std::fabs(b.ax * axis[0] + b.az * axis[1]) + b.halfB * std::fabs(-b.az * axis[0] + b.ax * axis[1]);
		if (distance >= reachA + reachB - kEps)
			return false;
	}
	return true;
}

bool pointInBox(const Box& box, double x, double y, double z) noexcept
{
	if (y < box.minY || y > box.maxY)
		return false;
	const double dx = x - box.cx;
	const double dz = z - box.cz;
	return std::fabs(dx * box.ax + dz * box.az) <= box.halfA && std::fabs(-dx * box.az + dz * box.ax) <= box.halfB;
}

} // namespace ksim::buildings

// =====================================================================================================================
// The Simulation side
// =====================================================================================================================

namespace ksim {

using namespace buildings;

// The collision library and the footprints derived from it (never saved).
struct BuildingGeometry
{
	BuildingGeometry(const std::string& dataDir, std::shared_ptr<const kdata::GameData> data)
		: gameData(std::move(data))
		, library(dataDir, *gameData)
	{
	}
	std::shared_ptr<const kdata::GameData> gameData;
	kworld::CollisionLibrary library;
	std::map<std::string, Footprint> footprints;
	// The world placements' collision for the build overlap test (row 9), found by cell and kept per placement (cleared when it grows past a bound).
	static constexpr double kCell = 1024.0;
	std::unordered_map<std::int64_t, std::vector<std::uint32_t>> cells;
	bool cellsBuilt = false;
	std::map<std::uint32_t, std::vector<kworld::WorldShape>> placementShapes;

	static std::int64_t cellKey(double x, double z)
	{
		return (static_cast<std::int64_t>(std::floor(x / kCell)) << 32) ^ (static_cast<std::int64_t>(std::floor(z / kCell)) & 0xffffffffLL);
	}
	const std::vector<kworld::WorldShape>& shapesOf(const std::vector<kworld::PlacedInstance>& placements, std::uint32_t index)
	{
		const auto found = placementShapes.find(index);
		if (found != placementShapes.end())
			return found->second;
		if (placementShapes.size() > 512)
			placementShapes.clear();
		std::vector<kworld::WorldShape> shapes;
		kworld::CollisionCoverage coverage;
		library.addBuilding(placements[index], shapes, coverage);
		std::erase_if(shapes, [](const kworld::WorldShape& shape) { return shape.use == kworld::NavUse::Door || shape.foliage; });
		return placementShapes.emplace(index, std::move(shapes)).first->second;
	}

	// The union box of the record's collision shapes at the origin, yaw 0. The instance id feeds the part roll (select_parts), so it is
	// the record's own sid: the same footprint every time, from the record alone.
	const Footprint& of(const kdata::Record& record)
	{
		const auto found = footprints.find(record.stringID);
		if (found != footprints.end())
			return found->second;
		Footprint footprint;
		std::vector<const kdata::Record*> partOf; // footprint.parts[i]'s record
		kworld::PlacedInstance placed;
		placed.instanceID = "player/" + record.stringID;
		placed.buildingID = record.stringID;
		placed.scale = record.floatOr("scale", 1.0f);
		placed.hasScale = true;
		std::vector<kworld::WorldShape> shapes;
		kworld::CollisionCoverage coverage;
		library.addBuilding(placed, shapes, coverage);
		for (const kworld::WorldShape& shape : shapes)
		{
			if (shape.use == kworld::NavUse::Door)
				continue;
			// Each `affects footprint` part's own box (the exe's one Footprint per such part, 1407e5f80), in the order its shapes come.
			if (shape.part != nullptr && shape.part->boolOr("affects footprint", false))
			{
				std::size_t at = 0;
				while (at < partOf.size() && partOf[at] != shape.part)
					++at;
				if (at == partOf.size())
				{
					partOf.push_back(shape.part);
					footprint.parts.push_back({shape.part->boolOr("above ground", false), static_cast<double>(shape.part->floatOr("footprint vertical", 0.0f)), shape.part->intOr("ground type", 0),
						shape.min[0], shape.max[0], shape.min[1], shape.max[1], shape.min[2], shape.max[2]});
				} else {
					HeadroomPart& box = footprint.parts[at];
					box.minX = std::min<double>(box.minX, shape.min[0]);
					box.maxX = std::max<double>(box.maxX, shape.max[0]);
					box.minY = std::min<double>(box.minY, shape.min[1]);
					box.maxY = std::max<double>(box.maxY, shape.max[1]);
					box.minZ = std::min<double>(box.minZ, shape.min[2]);
					box.maxZ = std::max<double>(box.maxZ, shape.max[2]);
				}
			}
			if (!footprint.valid)
			{
				footprint.valid = true;
				footprint.minX = shape.min[0];
				footprint.maxX = shape.max[0];
				footprint.minZ = shape.min[2];
				footprint.maxZ = shape.max[2];
				footprint.minY = shape.min[1];
				footprint.maxY = shape.max[1];
				continue;
			}
			footprint.minX = std::min<double>(footprint.minX, shape.min[0]);
			footprint.maxX = std::max<double>(footprint.maxX, shape.max[0]);
			footprint.minZ = std::min<double>(footprint.minZ, shape.min[2]);
			footprint.maxZ = std::max<double>(footprint.maxZ, shape.max[2]);
			footprint.minY = std::min<double>(footprint.minY, shape.min[1]);
			footprint.maxY = std::max<double>(footprint.maxY, shape.max[1]);
		}
		return footprints.emplace(record.stringID, footprint).first->second;
	}
};

namespace {

// A triangle against the box |p| <= h (separating axes: 3 box faces, the triangle's normal, 9 edge cross products), touching not counted.
bool triangleHitsBox(const double v[3][3], const double h[3]) noexcept
{
	for (int axis = 0; axis < 3; ++axis)
	{
		const double lo = std::min({v[0][axis], v[1][axis], v[2][axis]}), hi = std::max({v[0][axis], v[1][axis], v[2][axis]});
		if (lo >= h[axis] || hi <= -h[axis])
			return false;
	}
	double e[3][3];
	for (int i = 0; i < 3; ++i)
		for (int k = 0; k < 3; ++k)
			e[i][k] = v[(i + 1) % 3][k] - v[i][k];
	const double n[3] = {e[0][1] * e[1][2] - e[0][2] * e[1][1], e[0][2] * e[1][0] - e[0][0] * e[1][2], e[0][0] * e[1][1] - e[0][1] * e[1][0]};
	const double nd = n[0] * v[0][0] + n[1] * v[0][1] + n[2] * v[0][2];
	if (std::fabs(nd) >= std::fabs(n[0]) * h[0] + std::fabs(n[1]) * h[1] + std::fabs(n[2]) * h[2])
		return false;
	for (int i = 0; i < 3; ++i)
	{
		for (int axis = 0; axis < 3; ++axis)
		{
			// axis = e_i x unit(axis)
			const int p = (axis + 1) % 3, q = (axis + 2) % 3;
			double a[3] = {0, 0, 0};
			a[p] = e[i][q];
			a[q] = -e[i][p];
			double lo = 1e300, hi = -1e300;
			for (int j = 0; j < 3; ++j)
			{
				const double d = a[0] * v[j][0] + a[1] * v[j][1] + a[2] * v[j][2];
				lo = std::min(lo, d);
				hi = std::max(hi, d);
			}
			const double r = std::fabs(a[0]) * h[0] + std::fabs(a[1]) * h[1] + std::fabs(a[2]) * h[2];
			if (lo >= r || hi <= -r)
				return false;
		}
	}
	return true;
}

constexpr double kTouch = 0.01; // a part box flush against a wall does not overlap it

// Whether any triangle of the shape enters the oriented box.
bool shapeHitsBox(const kworld::WorldShape& shape, const Box& box) noexcept
{
	const double halfY = 0.5 * (box.maxY - box.minY) - kTouch;
	const double midY = 0.5 * (box.maxY + box.minY);
	const double h[3] = {box.halfA - kTouch, halfY, box.halfB - kTouch};
	if (h[0] <= 0.0 || h[1] <= 0.0 || h[2] <= 0.0)
		return false;
	const double reach = std::hypot(box.halfA, box.halfB);
	if (shape.max[0] < box.cx - reach || shape.min[0] > box.cx + reach || shape.max[2] < box.cz - reach || shape.min[2] > box.cz + reach
		|| shape.max[1] <= box.minY || shape.min[1] >= box.maxY)
		return false;
	const auto local = [&](std::uint32_t i, double out[3])
	{
		const double dx = shape.vertices[3 * i] - box.cx, dz = shape.vertices[3 * i + 2] - box.cz;
		out[0] = dx * box.ax + dz * box.az;
		out[1] = shape.vertices[3 * i + 1] - midY;
		out[2] = -dx * box.az + dz * box.ax;
	};
	double v[3][3];
	for (std::size_t t = 0; t + 2 < shape.indices.size(); t += 3)
	{
		for (int k = 0; k < 3; ++k)
			local(shape.indices[t + k], v[k]);
		if (triangleHitsBox(v, h))
			return true;
	}
	return false;
}

} // namespace

namespace {

// The first (lowest Id) player faction's Id; 0 when there is none.
std::uint64_t playerFactionId(const flecs::world& ecs)
{
	std::uint64_t lowest = 0;
	ecs.each([&](const state::Id& id, const state::PlayerFaction&)
	{
		if (lowest == 0 || id.value < lowest)
			lowest = id.value;
	});
	return lowest;
}

std::uint64_t playerFactionId(const World& world)
{
	std::uint64_t lowest = 0;
	world.each([&](const state::Id& id, const state::PlayerFaction&)
	{
		if (lowest == 0 || id.value < lowest)
			lowest = id.value;
	});
	return lowest;
}

// The flecs id of the first player faction's entity (0 when none); TownState::owner holds one.
flecs::entity_t playerFactionEntity(const flecs::world& ecs)
{
	std::uint64_t lowest = 0;
	flecs::entity_t entity = 0;
	ecs.each([&](flecs::entity e, const state::Id& id, const state::PlayerFaction&)
	{
		if (lowest == 0 || id.value < lowest)
		{
			lowest = id.value;
			entity = e.id();
		}
	});
	return entity;
}

flecs::entity findBuilding(const flecs::world& ecs, std::uint64_t id)
{
	flecs::entity found{};
	ecs.each([&](flecs::entity entity, const state::Id& i, const state::PlayerBuilding&)
	{
		if (i.value == id)
			found = entity;
	});
	return found;
}

const kdata::Record* functionalityOf(const kdata::GameData& data, const kdata::Record& building)
{
	const kdata::RefCategory* refs = building.findRefs("functionality");
	if (refs == nullptr || refs->entries.empty() || refs->entries.front().opaqueEntry)
		return nullptr;
	return data.find(refs->entries.front().targetID);
}

} // namespace

// What a judged placement found.
struct BuildJudge
{
	const kdata::Record* record = nullptr;
	Box box;
	std::uint64_t faction = 0;
	// The host judgeLocation found for an inside piece (one building under every footprint point): the overlap test skips it, the floor test reads it.
	bool hasHost = false;
	std::uint64_t hostSite = 0; // the BuildingSite key, 0 = none
	std::uint64_t hostPlayer = 0; // the PlayerBuilding Id, 0 = none
	int hostFloor = 0; // the floor the order's y is on in the host
};

std::shared_ptr<BuildingGeometry> Simulation::buildingGeometry() const
{
	if (buildingGeometry_ == nullptr && gameData_ != nullptr)
		buildingGeometry_ = std::make_shared<BuildingGeometry>(world_.dataDir(), gameData_);
	return buildingGeometry_;
}

double Simulation::footprintHalf(const kdata::Record& record) const
{
	const std::shared_ptr<BuildingGeometry> geometry = buildingGeometry();
	if (geometry == nullptr)
		return 0.0;
	const Footprint& footprint = geometry->of(record);
	return footprint.valid ? 0.5 * std::max(footprint.maxX - footprint.minX, footprint.maxZ - footprint.minZ) : 0.0;
}

std::vector<HeadroomPart> Simulation::footprintParts(const kdata::Record& record) const
{
	const std::shared_ptr<BuildingGeometry> geometry = buildingGeometry();
	return geometry != nullptr ? geometry->of(record).parts : std::vector<HeadroomPart>{};
}

void Simulation::setGameSpeed(double speed) noexcept
{
	gameSpeed_ = speed;
	cadence_ = speed >= 3.0 ? 3u : speed >= 2.0 ? 2u : 1u;
}

void Simulation::setBuildSpeed(double ka) noexcept
{
	buildSpeed_ = std::clamp(ka, kKaMin, kKaMax);
}

std::string Simulation::townBlocker(double x, double z, bool createsPlayerTown, std::uint64_t faction) const
{
	// T is the nearest town by centre distance (every TOWN record but NEST_MARKER, and every player town); the faction's own never blocks.
	double best = 0.0;
	std::string blocker;
	bool found = false;
	bool blocks = false;
	world_.ecs().each([&](const state::TownState& town)
	{
		const kdata::Record* record = gameData_ != nullptr ? gameData_->find(town.activeSid) : nullptr;
		if (record == nullptr)
			return;
		const int type = record->intOr("type", 2);
		if (type == kTownTypeMarker)
			return;
		const double d = std::hypot(town.x - x, town.z - z);
		if (found && d >= best)
			return;
		found = true;
		best = d;
		blocker = town.activeSid;
		const double radius = townRadius(type, record->floatOr("town radius mult", 1.0f));
		blocks = townBlocks(type, radius, d, createsPlayerTown) && !(faction != 0 && town.owner.id != 0 && playerFactionEntity(world_.ecs()) == town.owner.id);
	});
	world_.ecs().each([&](const state::Id& id, const state::PlayerTown& town)
	{
		const double d = std::hypot(town.x - x, town.z - z);
		if (found && d >= best)
			return;
		found = true;
		best = d;
		blocker = "player:" + std::to_string(id.value);
		blocks = town.owner != faction && townBlocks(2, town.radius > 1.0 ? town.radius : kPlayerTownDefault, d, createsPlayerTown);
	});
	return found && blocks ? blocker : std::string();
}

namespace {

constexpr double kHostHeightSlack = 3.0; // as Simulation::buildingAt's height tolerance
constexpr int kRainCollectorFunction = 0x1a; // BUILDING `function` BF_RAIN_COLLECTOR: the rule's "+0x7c" (rwh.416 section 3)

// A building under a footprint point: a player's own (state::PlayerBuilding) or a world placement (BuildingSite).
struct HostRef
{
	std::uint64_t site = 0; // BuildingSite key
	std::uint64_t player = 0; // PlayerBuilding Id
	bool operator==(const HostRef& other) const noexcept { return site == other.site && player == other.player; }
};

} // namespace

std::string Simulation::judgeLocation(const kdata::Record& record, const BuildOrder& order, BuildJudge& judge) const
{
	// The original's location rule (FUN_1404d69c0, kenshi-rwh.416 port summary), from the BUILDING record's own flags.
	const bool createsTown = record.boolOr("creates player town", true);
	const bool node = record.boolOr("is node", false);
	const bool active = record.boolOr("is interior furniture", false) || node;
	const bool outdoor = record.boolOr("is exterior furniture", false) || node;
	std::string town = townBlocker(order.x, order.z, createsTown, judge.faction);
	if (!active)
		return town.empty() ? std::string() : std::string("too_close_town"); // a piece with no inside flag is never location-tested
	const std::shared_ptr<BuildingGeometry> geometry = buildingGeometry();
	const Box box = placeBox(geometry != nullptr ? geometry->of(record) : Footprint{}, order.x, order.y, order.z, order.qw, order.qx, order.qy, order.qz);
	const flecs::world& ecs = world_.ecs();
	std::set<std::uint64_t> playerSiteKeys; // the sites of the player's own stood buildings are judged as the PlayerBuilding, never as a world placement
	ecs.each([&](const state::PlayerBuilding& other)
	{
		if (!other.placement.empty())
		{
			kworld::PlacedInstance placed;
			placed.instanceID = other.placement;
			placed.cell = kworld::zoneCellOf(other.x, other.z);
			playerSiteKeys.insert(kworld::doorKey(kworld::placementId(placed)));
		}
	});
	const auto hostAt = [&](double x, double z, HostRef& found) -> bool
	{
		double smallest = 1.0e30;
		bool any = false;
		ecs.each([&](const state::Id& id, const state::PlayerBuilding& other)
		{
			const kdata::Record* otherRecord = geometry != nullptr ? gameData_->find(other.recordSid) : nullptr;
			if (otherRecord == nullptr)
				return;
			Box over = placeBox(geometry->of(*otherRecord), other.x, other.y, other.z, other.qw, other.qx, other.qy, other.qz);
			over.minY -= kHostHeightSlack;
			over.maxY += kHostHeightSlack;
			if (pointInBox(over, x, order.y, z) && over.halfA * over.halfB < smallest)
			{
				smallest = over.halfA * over.halfB;
				found = HostRef{0, id.value};
				any = true;
			}
		});
		for (const BuildingSite& site : world_.buildingSites())
		{
			const double halfA = site.hull ? site.hullHalfA : site.halfA;
			const double halfB = site.hull ? site.hullHalfB : site.halfB;
			if (halfA * halfB >= smallest || playerSiteKeys.count(site.key) != 0)
				continue;
			const double dx = x - (site.hull ? site.hullCx : site.cx);
			const double dz = z - (site.hull ? site.hullCz : site.cz);
			const double minY = site.hull ? site.hullMinY : site.minY;
			const double maxY = site.hull ? site.hullMaxY : site.maxY;
			if (std::fabs(dx * site.axisX + dz * site.axisZ) > halfA || std::fabs(-dx * site.axisZ + dz * site.axisX) > halfB
				|| order.y < minY - kHostHeightSlack || order.y > maxY + kHostHeightSlack)
				continue;
			smallest = halfA * halfB;
			found = HostRef{site.key, 0};
			any = true;
		}
		return any;
	};
	// Each footprint corner resolves to a building: the same one everywhere is the host; a null corner or two buildings is no host (rwh.416 section 2).
	const double cu[4] = {-1.0, 1.0, 1.0, -1.0};
	const double cv[4] = {-1.0, -1.0, 1.0, 1.0};
	HostRef host;
	bool allIn = true;
	bool haveHost = false;
	for (int i = 0; i < 4 && allIn; ++i)
	{
		HostRef at;
		const double px = box.cx + cu[i] * box.halfA * box.ax - cv[i] * box.halfB * box.az;
		const double pz = box.cz + cu[i] * box.halfA * box.az + cv[i] * box.halfB * box.ax;
		if (!hostAt(px, pz, at))
		{
			allIn = false;
			continue;
		}
		if (!haveHost)
		{
			host = at;
			haveHost = true;
		} else if (!(host == at)) {
			haveHost = false;
			allIn = false;
			host = HostRef{};
			break;
		}
	}
	allIn = allIn && haveHost;
	// What the host is: complete, a ruin, whose, and its floor at the site.
	bool complete = true;
	bool ruin = false;
	bool owned = false;
	bool notReal = false;
	int floor = 0;
	std::uint64_t hostSite = host.site;
	if (haveHost)
	{
		std::string ownerSid;
		const BuildingSite* site = nullptr;
		if (host.player != 0)
		{
			const flecs::entity entity = findBuilding(ecs, host.player);
			const state::PlayerBuilding* b = entity.is_valid() ? entity.get<state::PlayerBuilding>() : nullptr;
			if (b != nullptr)
			{
				complete = b->built || b->ruin;
				ruin = b->ruin;
				owned = true; // a PlayerBuilding is the player faction's own
				if (!b->placement.empty())
				{
					kworld::PlacedInstance placed;
					placed.instanceID = b->placement;
					placed.cell = kworld::zoneCellOf(b->x, b->z);
					hostSite = kworld::doorKey(kworld::placementId(placed));
					site = world_.buildingSite(hostSite);
				}
			}
		} else {
			site = world_.buildingSite(host.site);
			ruin = site != nullptr && site->ruined;
			ownerSid = site != nullptr ? site->ownerFaction : std::string();
			if (ownerSid.empty() && site != nullptr)
			{
				// No owner of its own: the nearest town's faction (the exe's Building owner, else nofac).
				double best = 1.0e30;
				ecs.each([&](const state::TownState& t)
				{
					const double d = std::hypot(t.x - site->cx, t.z - site->cz);
					if (d < best && t.owner.id != 0 && gameData_->find(t.activeSid) != nullptr && gameData_->find(t.activeSid)->intOr("type", 2) != kTownTypeMarker)
					{
						best = d;
						const state::FactionState* f = ecs.entity(t.owner.id).get<state::FactionState>();
						ownerSid = f != nullptr ? f->templateSid : std::string();
					}
				});
			}
			const kdata::Record* owner = ownerSid.empty() ? nullptr : gameData_->find(ownerSid);
			owned = !ownerSid.empty() && ownerSid == playerFactionSid();
			notReal = owner == nullptr || owner->boolOr("not real", false);
		}
		floor = site != nullptr ? site->floorAt(order.y) : 0;
	}
	// Branch A (every corner in one building) or B (open ground, straddling): rwh.416 section 2.
	bool ok;
	if (allIn)
		ok = owned || (!createsTown && (ruin || notReal));
	else if (town.empty())
		ok = outdoor;
	else
	{
		// A foreign town holds the site: free outside only when that town's faction is not a real one and the piece does not found a town.
		bool townNotReal = false;
		if (town.rfind("player:", 0) != 0)
		{
			ecs.each([&](const state::TownState& t)
			{
				const state::FactionState* f = t.activeSid == town && t.owner.id != 0 ? ecs.entity(t.owner.id).get<state::FactionState>() : nullptr;
				const kdata::Record* r = f != nullptr ? gameData_->find(f->templateSid) : nullptr;
				townNotReal = townNotReal || (f != nullptr && (r == nullptr || r->boolOr("not real", false)));
			});
		}
		ok = townNotReal && !createsTown && outdoor;
	}
	const bool incomplete = haveHost && !complete;
	if (incomplete)
	{
		ok = false;
		town.clear(); // the original clears the town for an unfinished host, then says so (row 7)
	}
	// A rain collector inside an intact building: refused as "outside or on a roof" (M: the exe's up-ray is taken as the roof of the host above the site).
	bool rain = false;
	if (ok && haveHost && !ruin && record.intOr("function", 0) == kRainCollectorFunction)
	{
		const BuildingSite* site = host.player != 0 ? nullptr : world_.buildingSite(host.site);
		rain = site != nullptr && site->maxY > order.y + kHostHeightSlack;
		ok = !rain;
	}
	if (ok)
	{
		judge.hasHost = haveHost;
		judge.hostSite = hostSite;
		judge.hostPlayer = host.player;
		judge.hostFloor = floor;
		return std::string(); // the town is dropped for a valid inside piece
	}
	if (!town.empty())
		return haveHost ? "not_your_building" : "too_close_town";
	if (incomplete)
		return "incomplete_building";
	return rain ? "must_be_outside" : "must_be_inside";
}

std::string Simulation::judgeBuild(const BuildOrder& order, BuildJudge& judge) const
{
	if (gameData_ == nullptr)
		return "unsupported";
	judge.faction = playerFactionId(world_.ecs());
	if (judge.faction == 0)
		return "no_faction"; // checked before `locked`: without a faction the unlocked set is empty, which would hide it
	const std::vector<std::string> unlocked = unlockedBuildings(completedResearch());
	if (!order.scenario && std::find(unlocked.begin(), unlocked.end(), order.record) == unlocked.end())
		return "locked";
	const double qNorm = std::sqrt(order.qw * order.qw + order.qx * order.qx + order.qy * order.qy + order.qz * order.qz);
	if (!std::isfinite(order.x + order.y + order.z + qNorm) || order.floor > kMaxFloor || std::fabs(qNorm - 1.0) > kQuatTolerance
		|| std::fabs(order.x) > kworld::kWorldExtent || std::fabs(order.z) > kworld::kWorldExtent)
		return "bad_value";
	judge.record = gameData_->find(order.record);
	if (judge.record == nullptr)
		return "locked";
	const kdata::Record& record = *judge.record;
	if (!(order.scenario && order.stand) && *siteSupport(record, functionalityOf(*gameData_, record)) != '\0') // a `stand=1` scenario line stands a furniture piece (a pole) whose placement test is unbuilt
		return "unsupported_site";
	// The town test (Q2, Q3) and the location rule (rwh.416): the nearest town, unless it is the faction's own; an inside piece in a valid spot skips it.
	if (!order.scenario)
	{
		const std::string location = judgeLocation(record, order, judge);
		if (!location.empty())
			return location;
	}
	const std::optional<double> ground = groundHeight(order.x, order.z);
	const std::shared_ptr<BuildingGeometry> geometry = buildingGeometry();
	if (!ground || geometry == nullptr)
		return "unsupported"; // no heightmap
	// build20 Q6: the terrain-height test is for a piece on the ground; a piece on a host's floor is judged by that floor (bad_floor below),
	// and a ruin's raised floor lies far above the terrain under it (kenshi-00zbd.30).
	if (!judge.hasHost && std::fabs(order.y - *ground) > kHeightTolerance)
		return "bad_value";
	judge.box = placeBox(geometry->of(record), order.x, order.y, order.z, order.qw, order.qx, order.qy, order.qz);
	const Box& box = judge.box;
	// characters_in_way (11): any living fighter in the footprint.
	if (combat_ != nullptr && !order.scenario)
	{
		Box reach = box;
		reach.minY -= 5.0;
		bool inWay = false;
		world_.ecs().each([&](const state::Id& id, const state::Fighter&)
		{
			const state::Fighter* f = combat_->find(id.value);
			inWay = inWay || (f != nullptr && !f->dead && pointInBox(reach, f->x, f->y, f->z));
		});
		if (inWay)
			return "characters_in_way";
	}
	// invalid_ground (Q4, build_place_tests_static section 4): each LAND footprint part needs its placed box centre's world Y at 98 or more (the exe's
	// footprint +0x60: the ghost origin plus the rotated centre of the part's own box); ANY and WATER parts are not tested.
	const Footprint& fp = geometry->of(record);
	const double qs = 1.0 / qNorm;
	const double qw = order.qw * qs, qx = order.qx * qs, qy = order.qy * qs, qz = order.qz * qs;
	const double rot[3][3] = {{1.0 - 2.0 * (qy * qy + qz * qz), 2.0 * (qx * qy - qw * qz), 2.0 * (qx * qz + qw * qy)},
		{2.0 * (qx * qy + qw * qz), 1.0 - 2.0 * (qx * qx + qz * qz), 2.0 * (qy * qz - qw * qx)},
		{2.0 * (qx * qz - qw * qy), 2.0 * (qy * qz + qw * qx), 1.0 - 2.0 * (qx * qx + qy * qy)}};
	for (const HeadroomPart& part : fp.parts)
	{
		const double cx = 0.5 * (part.minX + part.maxX), cy = 0.5 * (part.minY + part.maxY), cz = 0.5 * (part.minZ + part.maxZ);
		if (groundBlocked(part.groundType, order.y + rot[1][0] * cx + rot[1][1] * cy + rot[1][2] * cz))
			return "invalid_ground";
	}
	if (judge.hasHost && order.floor != judge.hostFloor)
		return "bad_floor"; // row 14: the order's floor is not the host's floor at the site
	// not_level (Q5): the terrain normal from the footprint's four corner heights; the slope factor is the exe's default 1.0.
	double corners[4];
	const double cu[4] = {-1.0, 1.0, 1.0, -1.0};
	const double cv[4] = {-1.0, -1.0, 1.0, 1.0};
	for (int i = 0; i < 4; ++i)
	{
		const double u = cu[i] * box.halfA;
		const double v = cv[i] * box.halfB;
		const std::optional<double> h = groundHeight(box.cx + u * box.ax - v * box.az, box.cz + u * box.az + v * box.ax);
		if (!h)
			return "bad_value";
		corners[i] = *h;
	}
	if (slopeBlocked(corners, box.halfA, box.halfB, record.boolOr("match slope", false), record.floatOr("max slope", 45.0f)))
		return "not_level";
	// Headroom (kenshi-l40al): each footprint part's own corners, the ghost plane at the order's tilt. A scenario line stands an existing building, not a player ghost.
	// A piece on a host's floor is snapped (the exe runs the window only when ghost +0x48 == 0): its altitude is the floor's, not the terrain's.
	if (!order.scenario && !judge.hasHost && !fp.parts.empty())
	{
		bool noHeight = false;
		const double origin[3] = {order.x, order.y, order.z};
		const HeadroomWindow window = headroomWindow(fp.parts, origin, rot, [&](double x, double z)
		{
			const std::optional<double> h = groundHeight(x, z);
			noHeight = noHeight || !h;
			return std::max(100.0, h.value_or(0.0));
		}, record.floatOr("scale", 1.0f), record.floatOr("vertical position tolerance", 0.0f));
		if (noHeight)
			return "bad_value";
		if (headroomBlocked(window))
			return "not_level";
		// The client pulls the ghost into [L, U] (altitude offset 0 is the order's y): an order outside it is not one a client sends (kenshi-00zbd.34).
		if (window.lower > kWindowSlack || window.upper < -kWindowSlack)
			return "bad_value";
	}
	// overlap: the footprint boxes of other player buildings and of the placed buildings that have doors (not for a scenario order: collision only), then every world building's collision
	// (below). UNSURE: foliage, rocks and map features are not tested (the findings name building collision only).
	const bool testOverlap = !order.scenario || order.checkOverlap;
	bool overlaps = false;
	world_.ecs().each([&](const state::Id& otherId, const state::PlayerBuilding& other)
	{
		if (overlaps || order.scenario || otherId.value == judge.hostPlayer)
			return;
		const kdata::Record* otherRecord = gameData_->find(other.recordSid);
		if (otherRecord == nullptr)
			return;
		overlaps = boxesOverlap(box, placeBox(geometry->of(*otherRecord), other.x, other.y, other.z, other.qw, other.qx, other.qy, other.qz));
	});
	for (const BuildingSite& site : world_.buildingSites())
	{
		if (!overlaps && !order.scenario && site.key != judge.hostSite)
			overlaps = boxesOverlap(box, Box{site.cx, site.cz, site.axisX, site.axisZ, site.halfA, site.halfB, site.minY, site.maxY});
	}
	// The original's PhysX overlap (Footprint::vf2): each `affects footprint` part's box against every world building's collision, doorless ones
	// included (kenshi-00zbd.40). The shapes are the collision library's, kept per placement near the footprint.
	if (!overlaps && testOverlap)
	{
		const std::vector<kworld::PlacedInstance>& placements = world_.placements();
		if (!geometry->cellsBuilt)
		{
			for (std::uint32_t i = 0; i < placements.size(); ++i)
				geometry->cells[BuildingGeometry::cellKey(placements[i].x, placements[i].z)].push_back(i);
			geometry->cellsBuilt = true;
		}
		std::vector<Box> partBoxes;
		for (const HeadroomPart& part : fp.parts)
		{
			const double cx = 0.5 * (part.minX + part.maxX), cz = 0.5 * (part.minZ + part.maxZ);
			Box partBox = box;
			partBox.cx = order.x + cx * box.ax - cz * box.az;
			partBox.cz = order.z + cx * box.az + cz * box.ax;
			partBox.halfA = 0.5 * (part.maxX - part.minX);
			partBox.halfB = 0.5 * (part.maxZ - part.minZ);
			partBox.minY = order.y + part.minY;
			partBox.maxY = order.y + part.maxY;
			partBoxes.push_back(partBox);
		}
		if (partBoxes.empty())
			partBoxes.push_back(box);
		const BuildingSite* host = nullptr;
		for (const BuildingSite& site : world_.buildingSites())
			if (site.key == judge.hostSite)
				host = &site;
		for (int dz = -1; dz <= 1 && !overlaps; ++dz)
		{
			for (int dx = -1; dx <= 1 && !overlaps; ++dx)
			{
				const auto found = geometry->cells.find(BuildingGeometry::cellKey(box.cx + dx * BuildingGeometry::kCell, box.cz + dz * BuildingGeometry::kCell));
				if (found == geometry->cells.end())
					continue;
				for (const std::uint32_t index : found->second)
				{
					if (host != nullptr && host->originX == placements[index].x && host->originZ == placements[index].z)
						continue;
					for (const kworld::WorldShape& shape : geometry->shapesOf(placements, index))
					{
						for (const Box& partBox : partBoxes)
							overlaps = overlaps || shapeHitsBox(shape, partBox);
						if (overlaps)
							break;
					}
					if (overlaps)
						break;
				}
			}
		}
	}
	// A wild deposit (foliage with a `building type`) is a Building in the original too: the xz bounds of its collision, as foliageProducers
	// keeps them per zone cell (no second copy of the shapes; a cached lookup per judge call, the first call of a cell generates its foliage).
	// The deposit's bound is one xz box with no height: tested against the union footprint, over the footprint's own height.
	if (!overlaps && testOverlap)
	{
		const double reach = box.halfA + box.halfB + 100.0; // the box's radius and a deposit's own extent
		const kworld::ZoneCell lo = kworld::zoneCellOf(box.cx - reach, box.cz - reach), hi = kworld::zoneCellOf(box.cx + reach, box.cz + reach);
		for (int cz = lo.z; cz <= hi.z && !overlaps; ++cz)
		{
			for (int cx = lo.x; cx <= hi.x && !overlaps; ++cx)
			{
				for (const ProducerSite& wild : foliageProducers(cx, cz))
				{
					if (wild.boxMaxX <= wild.boxMinX)
						continue;
					const Box deposit{0.5 * (wild.boxMinX + wild.boxMaxX), 0.5 * (wild.boxMinZ + wild.boxMaxZ), 1.0, 0.0,
						0.5 * (wild.boxMaxX - wild.boxMinX), 0.5 * (wild.boxMaxZ - wild.boxMinZ), box.minY, box.maxY};
					if (boxesOverlap(box, deposit))
					{
						overlaps = true;
						break;
					}
				}
			}
		}
	}
	if (overlaps && testOverlap)
		return "overlap";
	return "";
}

std::string Simulation::checkBuildPlace(const BuildOrder& order) const
{
	BuildJudge judge;
	return judgeBuild(order, judge);
}

bool Simulation::idClashesKey(std::uint64_t id, double x, double z) const
{
	if (world_.buildingSite(id) != nullptr)
		return true;
	kworld::PlacedInstance placed;
	placed.instanceID = "player/" + std::to_string(id);
	placed.cell = kworld::zoneCellOf(x, z);
	const std::uint64_t key = kworld::doorKey(kworld::placementId(placed));
	bool taken = false;
	world_.ecs().each([&](const state::Id& other) { taken = taken || other.value == key; });
	return taken;
}

std::string Simulation::runBuildPlace(const BuildOrder& order, bool commit)
{
	BuildJudge judge;
	std::string reason = judgeBuild(order, judge);
	if (!reason.empty() || !commit)
		return reason;
	flecs::world& ecs = ecsMutable();
	const kdata::Record& record = *judge.record;
	state::PlayerBuilding building;
	building.recordSid = record.stringID;
	building.ownerFaction = judge.faction;
	building.x = order.x;
	building.y = order.y;
	building.z = order.z;
	building.qw = order.qw;
	building.qx = order.qx;
	building.qy = order.qy;
	building.qz = order.qz;
	building.floor = order.floor;
	building.mats = buildingCost(record);
	building.maxHp = maxHp(record);
	building.placedTick = clockTick();
	if (building.mats.empty())
	{
		building.built = true; // no cost: born complete at maxHp (the door code's rule)
		building.hp = building.maxHp;
	}
	building.status = statusOf(building);

	// The town: the faction's own within reach, else a new one when the record `creates player town`.
	flecs::entity town{};
	double nearest = kOwnTownReach;
	ecs.each([&](flecs::entity entity, const state::PlayerTown& t)
	{
		const double d = std::hypot(t.x - order.x, t.z - order.z);
		if (t.owner == judge.faction && d < nearest)
		{
			nearest = d;
			town = entity;
		}
	});
	if (!town.is_valid() && record.boolOr("creates player town", true))
	{
		town = state::createInstance(ecs);
		town.set<state::PlayerTown>(state::PlayerTown{kDefaultTownName, judge.faction, order.x, order.z, kPlayerTownDefault, {}});
	}
	flecs::entity entity = state::createInstance(ecs);
	std::uint64_t id = entity.get<state::Id>()->value;
	// The BUILDING id space and the zone placement keys never meet (SIMLINK CAGES): an id that is a placement key, or whose own placement key
	// is an existing Id, is burned and the next one taken (a 64-bit hash against a small counter: it does not happen, the guard makes it a rule).
	while (idClashesKey(id, order.x, order.z))
	{
		entity.destruct();
		entity = state::createInstance(ecs);
		id = entity.get<state::Id>()->value;
	}
	if (town.is_valid())
	{
		building.town = town.get<state::Id>()->value;
		state::PlayerTown* t = town.get_mut<state::PlayerTown>();
		t->members.push_back(id);
		// Re-centre on the members and grow the radius (Town::vf75, Q3).
		std::vector<std::pair<double, double>> at{{order.x, order.z}};
		ecs.each([&](const state::PlayerBuilding& other)
		{
			if (other.town == building.town)
				at.emplace_back(other.x, other.z);
		});
		const TownShape shape = playerTownShape(at);
		t->x = shape.x;
		t->z = shape.z;
		t->radius = shape.radius;
	}
	const bool stands = !order.scenario || order.stand;
	if (stands)
		building.placement = "player/" + std::to_string(id);
	entity.set<state::PlayerBuilding>(std::move(building));
	lastPlaced_ = id;
	if (stands)
	{
		kworld::PlacedInstance placed;
		placed.instanceID = "player/" + std::to_string(id);
		placed.buildingID = record.stringID;
		placed.x = order.x;
		placed.y = order.y;
		placed.z = order.z;
		placed.qw = order.qw;
		placed.qx = order.qx;
		placed.qy = order.qy;
		placed.qz = order.qz;
		placed.ownerFaction = playerFactionSid(); // its doors are the player's (a lock order and the door menu key on the owner)
		standBuilding(std::move(placed), !order.scenario); // a player's Confirm: the zone bake runs on the pool, walkable through the site until it lands; a scenario line stands at once
		if (!order.scenario && navigation_ != nullptr && navigation_->standPending() != 0)
		{
			// The sight trees of the regions the footprint reaches (a 60 u margin) are rebuilt one a tick once the bake has landed (syncNavCoverage).
			if (los_ != nullptr)
				for (const double dx : {-60.0, 60.0})
					for (const double dz : {-60.0, 60.0})
					{
						const std::int32_t region = los_->regionOf(order.x + dx, order.z + dz);
						if (std::find(losAfterStand_.begin(), losAfterStand_.end(), region) == losAfterStand_.end())
							losAfterStand_.push_back(region);
					}
		} else
			rebuildLineOfSight();
	}
	return "";
}

std::uint64_t Simulation::placeScenarioBuilding(const std::string& recordSid, double x, double z, double yaw, bool built, const std::string& faction, std::string& reason, bool stand, bool locked)
{
	const kdata::Record* record = gameData_ != nullptr ? gameData_->find(recordSid) : nullptr;
	const std::optional<double> ground = groundHeight(x, z);
	if (record == nullptr || !ground)
	{
		reason = record == nullptr ? "no such record" : "no ground height";
		return 0;
	}
	const std::shared_ptr<const producers::Book> book = producerBook();
	if (const producers::Spec* spec = built && book != nullptr ? book->find(record->stringID) : nullptr; spec != nullptr)
	{
		// A finished producer (a mine, a machine) is the producers.hpp entity, a site of its own beside the placements and the deposits.
		static constexpr std::uint64_t kScenarioIdBase = 1ull << 41;
		ProducerSite site;
		site.id = producers::kIdBase + kScenarioIdBase + scenarioProducers_++;
		site.recordSid = record->stringID;
		site.ownerFaction = faction;
		site.x = x;
		site.y = *ground;
		site.z = z;
		double useX = x, useY = *ground, useZ = z;
		if (navigation_ != nullptr)
		{
			const auto spot = navigation_->walker().snap({x, *ground, z}, producers::kUseSnap);
			if (spot)
			{
				useX = spot->x;
				useY = spot->y;
				useZ = spot->z;
			}
		}
		spawnProducer(site, useX, useY, useZ);
		return site.id;
	}
	BuildOrder order;
	order.record = record->stringID;
	order.x = x;
	order.y = *ground;
	order.z = z;
	order.qw = std::cos(yaw * 0.5);
	order.qy = std::sin(yaw * 0.5);
	order.scenario = true;
	order.stand = stand || locked; // a locked building has doors to lock, so it stands
	std::uint64_t before = 0;
	ecsMutable().each([&](const state::Id& i, const state::PlayerBuilding&) { before = std::max(before, i.value); });
	reason = runBuildPlace(order, true);
	if (!reason.empty())
		return 0;
	std::uint64_t placed = 0;
	ecsMutable().each([&](const state::Id& i, const state::PlayerBuilding&) { placed = std::max(placed, i.value); });
	if (placed <= before)
	{
		reason = "no building made";
		return 0;
	}
	flecs::entity entity = findBuilding(world_.ecs(), placed);
	if (!entity.is_valid())
		return 0;
	state::PlayerBuilding* b = entity.get_mut<state::PlayerBuilding>();
	for (state::BuildMaterial& row : b->mats)
		row.have = row.need; // the materials are already on site: the builders only build
	if (built)
	{
		b->built = true;
		b->hp = b->maxHp;
	}
	b->status = statusOf(*b);
	++b->version;
	// A standing, finished building gets its doors' entities (shut, as a new game's); `locked` then starts them locked (state 2).
	if ((stand || locked) && built && navigation_ != nullptr && !b->placement.empty())
	{
		kworld::PlacedInstance standing;
		standing.instanceID = b->placement;
		standing.buildingID = record->stringID;
		standing.positionCell = standing.cell = kworld::zoneCellOf(order.x, order.z);
		const std::uint64_t buildingKey = kworld::doorKey(kworld::placementId(standing));
		spawnMeshDoors(*this, *navigation_);
		if (locked)
		{
			ecsMutable().each([&](state::Door& door)
			{
				if (door.building == buildingKey && door.state != 3)
				{
					door.state = 2;
					++door.version;
				}
			});
			syncDoorPaint();
		}
	}
	return placed;
}

std::string Simulation::scenarioTask(std::uint64_t actor, const std::string& task, std::uint64_t target)
{
	if (task == "shackle")
	{
		shackleTarget(actor);
		return shacklesLocked(actor) ? "" : "no_shackles";
	}
	if (task == "pick_cage" || task == "cut_cage")
		return orderLockTask(actor, task == "pick_cage" ? routines::task::PickLock : routines::task::CutLock, actor) ? "" : "refused";
	if (task == "pick_shackles" || task == "cut_shackles")
		return orderShackleAction(actor, target, task == "pick_shackles" ? kPickShacklesAction : kCutShacklesAction);
	if (task == "operate")
	{
		bool found = false;
		world_.ecs().each([&](const state::Id& i, const state::Producer&) { found = found || i.value == target; });
		if (!found)
			return "bad_target";
		cancelOrders(actor);
		beginInteract(actor, target, static_cast<std::uint8_t>(InteractAction::Use), 0, {}, false);
		return "";
	}
	if (task == "build")
		return orderConstructionTask(actor, routines::task::Build, target) ? "" : "refused";
	return "bad_value";
}

std::string Simulation::checkBuildPause(std::uint64_t building) const
{
	const flecs::entity entity = findBuilding(world_.ecs(), building);
	if (!entity.is_valid())
		return "bad_target";
	const state::PlayerBuilding* b = entity.get<state::PlayerBuilding>();
	return b->ownerFaction != playerFactionId(world_.ecs()) || b->built ? "bad_target" : "";
}

std::string Simulation::checkBuildWork(std::uint64_t id, std::uint64_t building) const
{
	const flecs::entity site = findBuilding(world_.ecs(), building);
	if (!site.is_valid())
		return "bad_target";
	const state::PlayerBuilding* b = site.get<state::PlayerBuilding>();
	if (b->ownerFaction != playerFactionId(world_.ecs()) || b->dismantled || whole(*b))
		return "bad_target";
	const state::Allegiance* own = fighterEntity(id).get<state::Allegiance>();
	const state::FactionState* faction = world_.ecs().entity(playerFactionEntity(world_.ecs())).get<state::FactionState>();
	return own == nullptr || faction == nullptr || own->factionSid != faction->templateSid ? "not_allowed" : "";
}

std::string Simulation::runBuildWork(std::uint64_t id, std::uint64_t building, bool commit)
{
	std::string reason = checkBuildWork(id, building);
	if (!reason.empty() || !commit)
		return reason;
	const state::PlayerBuilding* b = findBuilding(world_.ecs(), building).get<state::PlayerBuilding>();
	cancelOrders(id);
	return orderConstructionTask(id, b->broken && !b->ruin ? routines::task::Repair : routines::task::Build, building) ? "" : "bad_target";
}

std::string Simulation::runBuildPause(std::uint64_t building, bool paused, bool commit)
{
	std::string reason = checkBuildPause(building);
	if (!reason.empty() || !commit)
		return reason;
	state::PlayerBuilding* b = findBuilding(world_.ecs(), building).get_mut<state::PlayerBuilding>();
	const std::uint64_t before = signatureOf(*b);
	b->paused = paused;
	b->status = statusOf(*b);
	if (signatureOf(*b) != before)
		++b->version;
	return "";
}

std::uint32_t Simulation::addMaterials(std::uint64_t building, const std::string& item, std::uint32_t count)
{
	const flecs::entity entity = findBuilding(world_.ecs(), building);
	if (!entity.is_valid())
		return 0;
	state::PlayerBuilding* b = entity.get_mut<state::PlayerBuilding>();
	const std::uint32_t taken = std::min(count, accepts(*b, item));
	if (taken == 0)
		return 0;
	const std::uint64_t before = signatureOf(*b);
	for (state::BuildMaterial& row : b->mats)
	{
		if (row.itemSid == item)
			row.have += taken;
	}
	b->status = statusOf(*b);
	if (signatureOf(*b) != before)
		++b->version;
	return taken;
}

bool Simulation::setBuilders(std::uint64_t building, std::uint16_t count)
{
	const flecs::entity entity = findBuilding(world_.ecs(), building);
	if (!entity.is_valid())
		return false;
	state::PlayerBuilding* b = entity.get_mut<state::PlayerBuilding>();
	const std::uint64_t before = signatureOf(*b);
	b->workers = count;
	b->status = statusOf(*b);
	if (signatureOf(*b) != before)
		++b->version;
	return true;
}

double Simulation::buildHoursOf(std::uint64_t building) const
{
	const flecs::entity entity = findBuilding(world_.ecs(), building);
	if (!entity.is_valid() || gameData_ == nullptr)
		return 0.0;
	const state::PlayerBuilding* b = entity.get<state::PlayerBuilding>();
	const kdata::Record* record = gameData_->find(b->recordSid);
	return buildHours(totalMaterials(b->mats), record != nullptr ? record->floatOr("build speed mult", 1.0f) : 1.0, buildSpeed_);
}

void Simulation::stepConstruction()
{
	flecs::world& ecs = ecsMutable();
	// world.each() builds an uncached query that walks every table; most worlds have no player buildings.
	if (ecs.count<state::PlayerBuilding>() == 0)
		return;
	ecs.each([&](const state::Id& id, state::PlayerBuilding& b)
	{
		if (b.built)
			return;
		const std::uint64_t before = signatureOf(b);
		const bool wasBuilt = b.built;
		const kdata::Record* record = gameData_ != nullptr ? gameData_->find(b.recordSid) : nullptr;
		const double hours = buildHours(totalMaterials(b.mats), record != nullptr ? record->floatOr("build speed mult", 1.0f) : 1.0, buildSpeed_);
		// The Build tasks' power (Sum skillMult x 0.75^k over the builders of this tick) when any worked, else the scripted worker count.
		const auto power = buildPower_.find(id.value);
		stepSite(b, hours, power != buildPower_.end() ? power->second : builderFactor(b.workers));
		b.status = statusOf(b);
		if (signatureOf(b) != before)
			++b.version;
		if (b.built && !wasBuilt)
		{
			std::ostringstream line;
			line << "construction complete building " << id.value << " " << b.recordSid;
			logTask(line.str());
		}
	});
	buildPower_.clear();
	buildersOn_.clear();
}

std::vector<Simulation::BuildingView> Simulation::playerBuildings() const
{
	std::vector<BuildingView> views;
	const std::uint64_t faction = playerFactionId(world_);
	if (faction == 0)
		return views;
	world_.each([&](const state::Id& id, const state::PlayerBuilding& b)
	{
		if (b.ownerFaction != faction)
			return;
		BuildingView v;
		v.id = id.value;
		v.record = b.recordSid;
		v.owner = b.ownerFaction;
		v.town = b.town;
		v.x = b.x;
		v.y = b.y;
		v.z = b.z;
		v.qw = b.qw;
		v.qx = b.qx;
		v.qy = b.qy;
		v.qz = b.qz;
		v.floor = b.floor;
		v.status = b.status;
		v.flags = flagsOf(b);
		v.progress = progressOf(b);
		v.hp = b.hp;
		v.maxHp = b.maxHp;
		v.version = b.version;
		if (!b.built)
		{
			v.mats = b.mats;
			const kdata::Record* record = gameData_ != nullptr ? gameData_->find(b.recordSid) : nullptr;
			v.rate = rateOf(b, buildHours(totalMaterials(b.mats), record != nullptr ? record->floatOr("build speed mult", 1.0f) : 1.0, buildSpeed_));
		}
		views.push_back(std::move(v));
	});
	std::sort(views.begin(), views.end(), [](const BuildingView& a, const BuildingView& b) { return a.id < b.id; });
	return views;
}

namespace {

// Reach of the build tasks: Task_Build has no distance test (a separate MOVE step brings the character, b50c Q6); a building has no
// footprint here, so the actor works from within this of its centre. UNSURE: ours.
constexpr double kConstructionReach = 40.0;
// 156 / 200: how near the interior point (156) or the exit point (200) the walk must end. UNSURE: ours (the exe's point is the interior
// object's position / the exit object's extrapolated point, dt24_enterleave section 2).
constexpr double kEnterReach = 8.0;
constexpr double kConstructionGiveUpSeconds = 30.0;
// Where a dismantle's refund lies: scattered within this of the centre (the exe picks points inside the AABB, FUN_14029dc10; UNSURE).
constexpr double kRefundScatter = 10.0;
// 97 trains the skill at the producers' operator rate (producers.hpp kXpPerSecond) up to the building's `output rate` level (the "Training
// max: lvl 6" of build21 section 5). UNSURE: Task_UseTrainingDummy's body is unread; the skill is melee attack for every dummy.
constexpr double kTrainingXpPerSecond = 0.02 * 0.75 * 0.5;

// A deterministic U(0, 1) from a seed (splitmix64).
double unit(std::uint64_t seed)
{
	seed += 0x9E3779B97F4A7C15ull;
	seed = (seed ^ (seed >> 30)) * 0xBF58476D1CE4E5B9ull;
	seed = (seed ^ (seed >> 27)) * 0x94D049BB133111EBull;
	seed ^= seed >> 31;
	return static_cast<double>(seed >> 11) / 9007199254740992.0;
}

} // namespace

bool Simulation::orderConstructionTask(std::uint64_t id, std::uint16_t task, std::uint64_t building)
{
	if (!routines::task::isConstructionTask(task) || combat_ == nullptr || combat_->find(id) == nullptr || gameData_ == nullptr)
		return false;
	const flecs::entity site = findBuilding(world_.ecs(), building);
	const std::uint64_t player = playerFactionId(world_.ecs());
	if (!site.is_valid() || player == 0)
		return false;
	const state::PlayerBuilding* b = site.get<state::PlayerBuilding>();
	const state::Allegiance* own = fighterEntity(id).get<state::Allegiance>();
	const state::FactionState* faction = world_.ecs().entity(playerFactionEntity(world_.ecs())).get<state::FactionState>();
	if (b->ownerFaction != player || b->dismantled || own == nullptr || faction == nullptr || own->factionSid != faction->templateSid)
		return false;
	if (task == routines::task::UseTrainingDummy)
	{
		const kdata::Record* record = gameData_->find(b->recordSid);
		bool dummy = false;
		if (record != nullptr)
			for (const std::int32_t function : routines::buildingFunctions(*gameData_, *record))
				dummy = dummy || function == routines::kFunctionTraining;
		if (!dummy || !b->built)
			return false;
	}
	buildOrders_[id] = ConstructionOrder{task, building, clockTick(), 0.0};
	return true;
}

// 125 JOB_BUILDER (dt24_101 section 3): the resolver is BuildingFinderForEngineers - a construction site near the town point - and the goal's
// isBuildingComplete is the finish test. The finder checks nothing about materials; the task on top is OURS (the coordinator's design,
// "the way the Medic job picks a patient"): the nearest player building with work left within kJobEngineerRange; materials missing and one
// of them in the pack -> 71, a site (or ruin) the delivered materials still let it build -> 2, a built-but-damaged one -> 95. A site with
// nothing in the pack and nothing buildable is skipped (the hauling that fetches materials is not modelled, UNSURE).
std::pair<std::uint16_t, std::uint64_t> Simulation::planEngineer(std::uint64_t id) const
{
	const state::Fighter* f = combat_ != nullptr ? combat_->find(id) : nullptr;
	const std::uint64_t player = playerFactionId(world_.ecs());
	if (f == nullptr || player == 0)
		return {};
	const state::Inventory* pack = fighterEntity(id).get<state::Inventory>();
	std::pair<std::uint16_t, std::uint64_t> best{};
	double bestD = 0.0;
	world_.ecs().each([&](const state::Id& buildingId, const state::PlayerBuilding& b)
	{
		if (b.ownerFaction != player || b.dismantled || whole(b))
			return;
		const double d = std::hypot(f->x - b.x, f->z - b.z);
		if (d > kJobEngineerRange || (best.second != 0 && (d > bestD || (d == bestD && buildingId.value > best.second))))
			return;
		std::uint16_t task = 0;
		bool carried = false;
		if (pack != nullptr)
			for (const std::size_t row : missingRows(b))
				for (const state::Inventory::Entry& entry : pack->items)
					carried = carried || (entry.slot == state::Inventory::kCarried && entry.count > 0 && entry.itemSid == b.mats[row].itemSid);
		if (carried)
			task = routines::task::AddMaterials;
		else if (buildable(b))
			task = b.broken && !b.ruin ? routines::task::Repair : routines::task::Build; // `broken` = a damaged building that was built
		if (task == 0)
			return;
		best = {task, buildingId.value};
		bestD = d;
	});
	return best;
}

void Simulation::dropRefund(const state::PlayerBuilding& b, std::uint64_t buildingId)
{
	const std::uint64_t now = clockTick();
	std::uint64_t salt = 0;
	const auto draw = [&]() { return unit(buildingId * 0x1000193ull + now * 31 + ++salt); };
	for (const state::BuildMaterial& row : refundOf(b, kMinDismantleFraction, draw))
	{
		state::GroundItem item;
		item.itemSid = row.itemSid;
		item.count = row.have;
		item.x = b.x + (draw() * 2.0 - 1.0) * kRefundScatter;
		item.z = b.z + (draw() * 2.0 - 1.0) * kRefundScatter;
		item.y = b.y;
		item.useX = item.x;
		item.useY = item.y;
		item.useZ = item.z;
		spawnGroundItem(std::move(item));
		std::ostringstream line;
		line << "dismantle refund building " << buildingId << ": " << row.have << " x " << row.itemSid;
		logTask(line.str());
	}
}

Simulation::ConstructionStep Simulation::stepConstructionTask(std::uint64_t id, ConstructionOrder& order, const std::function<bool(double, double)>& walk)
{
	state::Fighter* f = combat_ != nullptr ? combat_->find(id) : nullptr;
	if (f == nullptr || f->dead || f->unconscious || f->down || f->carriedBy != 0)
		return ConstructionStep::Refused;
	const flecs::entity site = findBuilding(world_.ecs(), order.building);
	if (!site.is_valid())
		return ConstructionStep::Refused;
	state::PlayerBuilding* b = site.get_mut<state::PlayerBuilding>();
	if (b->dismantled)
		return ConstructionStep::Refused;
	const std::uint16_t task = order.task;
	const bool doors = task == routines::task::EnterBuilding || task == routines::task::LeaveBuilding;
	const auto logLine = [&](const std::string& what)
	{
		std::ostringstream line;
		line << "build " << task << " member " << id << " building " << order.building << " " << what;
		logTask(line.str());
	};
	// The goals that are already met end the task before any walk (156 / 200: the interior state; 2 / 95: nothing to build).
	if (task == routines::task::EnterBuilding && f->building == order.building)
		return ConstructionStep::Done;
	if (task == routines::task::LeaveBuilding && f->building != order.building)
		return ConstructionStep::Done;
	if ((task == routines::task::Build || task == routines::task::Repair) && whole(*b))
		return ConstructionStep::Done;
	if (task == routines::task::AddMaterials && missingRows(*b).empty() && !b->ruin)
		return ConstructionStep::Done;
	if (task == routines::task::Dismantle)
	{
		// Task_Dismantle refuses over furniture or mounted buildings (b50c Q18: the barks "I have to dismantle the furniture first." / "I have to
		// unmount the buildings first.").
		if (b->mounted != 0)
		{
			logLine("refused: unmount the buildings first");
			return ConstructionStep::Refused;
		}
		if (b->furniture != 0)
		{
			logLine("refused: dismantle the furniture first");
			return ConstructionStep::Refused;
		}
	}
	const double reach = doors ? kEnterReach : kConstructionReach;
	if (std::hypot(f->x - b->x, f->z - b->z) > reach)
	{
		if (!f->walking())
		{
			if (static_cast<double>(ticksSince(clockTick(), order.since)) * kTickSeconds > kConstructionGiveUpSeconds)
				return ConstructionStep::Refused;
			if (clockTick() % kSquadIntervalTicks == 0)
				walk(b->x, b->z);
		}
		return ConstructionStep::Working;
	}
	if (order.reached == 0)
		order.reached = clockTick();
	f->clearRoute();
	f->forwardSpeed = 0.0;
	f->lateralSpeed = 0.0;
	const std::uint64_t before = signatureOf(*b);
	const kdata::Record* record = gameData_ != nullptr ? gameData_->find(b->recordSid) : nullptr;
	const double mult = record != nullptr ? record->floatOr("build speed mult", 1.0f) : 1.0;
	ConstructionStep result = ConstructionStep::Working;
	// A player's BUILD on a site with no deliverable work left (kenshi-00zbd.19): the builder first adds what its pack holds of the missing
	// materials (the AddMaterials step, Q7: inventory first), then builds. UNSURE: the original's BUILD order may run the add as its own task.
	bool feeding = false;
	if (task == routines::task::Build && !b->ruin && !buildable(*b))
	{
		const state::Inventory* pack = fighterEntity(id).get<state::Inventory>();
		if (pack != nullptr)
			for (const std::size_t row : missingRows(*b))
				for (const state::Inventory::Entry& entry : pack->items)
					feeding = feeding || (entry.slot == state::Inventory::kCarried && entry.count > 0 && entry.itemSid == b->mats[row].itemSid);
	}
	const auto revive = [&]()
	{
		std::uint64_t salt = 0;
		buildings::revive(*b, [&]() { return unit(order.building * 7919ull + clockTick() + ++salt); });
		logLine("revived the ruin");
	};

	if (task == routines::task::EnterBuilding)
	{
		f->building = order.building;
		logLine("entered");
		result = ConstructionStep::Done;
	} else if (task == routines::task::LeaveBuilding) {
		f->building = 0;
		logLine("left");
		result = ConstructionStep::Done;
	} else if (task == routines::task::UseTrainingDummy) {
		const double cap = record != nullptr ? record->floatOr("output rate", 0.0f) : 0.0;
		if (cap > 0.0 && f->skills.attack >= cap)
			return ConstructionStep::Done;
		combat_->rules().addXp(f->skills.attack, kTrainingXpPerSecond * kTickSeconds);
	} else if (task == routines::task::AddMaterials || feeding) {
		order.elapsed += kTickSeconds * kAddMaterialsWarmup;
		if (order.elapsed < 1.0)
			return ConstructionStep::Working;
		const std::vector<std::size_t> missing = missingRows(*b);
		flecs::entity actor = fighterEntity(id);
		state::Inventory mine;
		if (const state::Inventory* packed = actor.get<state::Inventory>())
			mine = *packed;
		const grid::Rules rules(*gameData_);
		std::vector<state::Inventory::Entry> overflow = grid::settle(mine, rules, id);
		std::uint32_t put = 0;
		for (const std::size_t row : missing)
		{
			// One unit per missing key per tick (Q7); the actor's pack first (the building-material container fallback is not modelled).
			for (std::size_t at = 0; at < mine.items.size(); ++at)
			{
				state::Inventory::Entry& entry = mine.items[at];
				if (entry.slot != state::Inventory::kCarried || entry.count == 0 || entry.itemSid != b->mats[row].itemSid)
					continue;
				if (--entry.count == 0)
					mine.items.erase(mine.items.begin() + static_cast<std::ptrdiff_t>(at));
				++b->mats[row].have;
				++put;
				break;
			}
		}
		if (put == 0)
		{
			logLine("refused: no material of a missing kind in the pack");
			return ConstructionStep::Refused; // CharBody::vf5 "impossible"
		}
		++mine.version;
		storeInventory(actor, id, std::move(mine), std::move(overflow));
		if (b->ruin)
			revive();
		logLine("added " + std::to_string(put) + " units");
		if (feeding)
			order.elapsed = 0.0; // the next delivery warms up again; the Build step works once something is delivered
		else if (missingRows(*b).empty())
			result = ConstructionStep::Done;
	} else if (task == routines::task::Dismantle) {
		// Task_Dismantle (Q18): HP falls by dt x lerp(stat / 100, 0.05, 4.0) x 4.0 x rate, no Ka / Kb.
		const double stat = std::clamp(f->skills.engineer, 0.0, 100.0) * 0.01;
		const double work = kTickSeconds * (kDismantleLow + (kDismantleHigh - kDismantleLow) * stat) * kDismantleScale;
		b->dismantling = true;
		combat_->rules().addXp(f->skills.engineer, producers::kXpPerSecond * kTickSeconds);
		if (removeHp(*b, work, mult / kRateDivisor))
		{
			b->dismantling = false;
			dropRefund(*b, order.building);
			logLine("dismantled");
			result = ConstructionStep::Done;
		}
	} else {
		// 2 BUILD / 95 REPAIR: Task_Build. A ruin revives on its first call; the materials delivered cap the HP (Q8: the task is impossible
		// once HP reaches the cap and the AI fetches more).
		if (b->ruin)
			revive();
		if (!buildable(*b))
		{
			logLine("refused: the delivered materials are all built in");
			return ConstructionStep::Refused;
		}
		const unsigned k = buildersOn_[order.building]++;
		buildPower_[order.building] += skillMult(f->skills.engineer) * std::pow(kBuilderDamping, std::min(k, kBuilderMax - 1));
		combat_->rules().addXp(f->skills.engineer, producers::kXpPerSecond * kTickSeconds);
	}
	b->status = statusOf(*b);
	if (signatureOf(*b) != before)
		++b->version;
	return result;
}

bool Simulation::constructionProgress(std::uint64_t id, TaskProgressRow& row) const
{
	const auto order = buildOrders_.find(id);
	const state::Fighter* f = combat_ != nullptr ? combat_->find(id) : nullptr;
	if (order == buildOrders_.end() || f == nullptr)
		return false;
	const flecs::entity site = findBuilding(world_.ecs(), order->second.building);
	const state::PlayerBuilding* b = site.is_valid() ? site.get<state::PlayerBuilding>() : nullptr;
	if (b == nullptr || b->dismantled || std::hypot(f->x - b->x, f->z - b->z) > kConstructionReach)
		return false; // still walking: the bar starts at the site
	row.id = id;
	row.target = order->second.building;
	const float hp = static_cast<float>(std::clamp(b->hp / b->maxHp, 0.0, 1.0));
	switch (order->second.task)
	{
	case routines::task::AddMaterials:
		row.kind = 5;
		row.progress = static_cast<float>(std::min(order->second.elapsed, 1.0));
		row.rate = order->second.elapsed < 1.0 ? static_cast<float>(kAddMaterialsWarmup) : 0.0f; // the warm-up runs 0.2 per game second
		row.flags = kProgressOriginal;
		return true;
	case routines::task::Build:
	case routines::task::Repair:
		row.kind = order->second.task == routines::task::Build ? 11 : 12;
		row.progress = hp; // the rate is not constant (builders' damping, the delivered materials), so the session's tolerance paces the frames
		return !whole(*b);
	case routines::task::Dismantle:
		row.kind = 13;
		row.progress = 1.0f - hp;
		return b->dismantling;
	default:
		return false;
	}
}

std::optional<Simulation::CaptureAction> Simulation::buildAction(std::uint64_t id) const
{
	const auto order = buildOrders_.find(id);
	const state::Fighter* f = combat_ != nullptr ? combat_->find(id) : nullptr;
	if (order == buildOrders_.end() || f == nullptr || order->second.reached == 0)
		return std::nullopt;
	const std::uint16_t task = order->second.task;
	if (task != routines::task::Build && task != routines::task::AddMaterials && task != routines::task::Repair)
		return std::nullopt;
	const flecs::entity site = findBuilding(world_.ecs(), order->second.building);
	const state::PlayerBuilding* b = site.is_valid() ? site.get<state::PlayerBuilding>() : nullptr;
	if (b == nullptr || b->dismantled || std::hypot(f->x - b->x, f->z - b->z) > kConstructionReach)
		return std::nullopt;
	if (task != routines::task::AddMaterials && whole(*b))
		return std::nullopt;
	return CaptureAction{"medic", order->second.reached, true};
}

void Simulation::stepConstructionOrders(const std::function<bool(std::uint64_t, double, double)>& walk)
{
	for (auto it = buildOrders_.begin(); it != buildOrders_.end();)
	{
		const std::uint64_t actor = it->first;
		const ConstructionStep step = stepConstructionTask(actor, it->second, [&](double x, double z) { return walk(actor, x, z); });
		it = step == ConstructionStep::Working ? std::next(it) : buildOrders_.erase(it);
	}
}

namespace
{
// The player buildings of a world's state as placements (a save's PlayerBuilding rows); `have` = placement ids to leave out.
std::vector<kworld::PlacedInstance> standingOf(flecs::world& ecs, const kdata::GameData& gameData, const std::set<std::string>* have)
{
	std::vector<kworld::PlacedInstance> standing;
	ecs.each([&](const state::PlayerBuilding& building)
	{
		if (building.placement.empty() || (have != nullptr && have->count(building.placement) != 0))
			return;
		kworld::PlacedInstance placed;
		placed.instanceID = building.placement;
		placed.buildingID = building.recordSid;
		placed.x = building.x;
		placed.y = building.y;
		placed.z = building.z;
		placed.qw = building.qw;
		placed.qx = building.qx;
		placed.qy = building.qy;
		placed.qz = building.qz;
		placed.relativeY = building.relativeY;
		placed.interiorLayout = building.interiorLayout;
		placed.label = building.label;
		placed.townHand = building.townHand;
		ecs.each([&](const state::Id& id, const state::FactionState& faction)
		{
			if (id.value == building.ownerFaction)
				placed.ownerFaction = faction.templateSid;
		});
		if (gameData.find(placed.buildingID) != nullptr) // as standBuildings skips an unknown record
			standing.push_back(std::move(placed));
	});
	return standing;
}

// The cell and scale as Simulation::standBuildings fills them.
void fillStandingCells(std::vector<kworld::PlacedInstance>& standing, const kdata::GameData& gameData)
{
	for (kworld::PlacedInstance& one : standing)
	{
		one.positionCell = one.cell = kworld::zoneCellOf(one.x, one.z);
		one.scale = gameData.find(one.buildingID)->floatOr("scale", 1.0f);
		one.hasScale = true;
	}
}
}

MeshNavigator::GamePlan Simulation::gamePlanOfSave(const std::string& path, const kdata::GameData& gameData, const std::vector<std::string>& order)
{
	MeshNavigator::GamePlan plan;
	std::ifstream in(path, std::ios::binary);
	if (!in)
		return plan;
	flecs::world scratch;
	try
	{
		readSave(in, scratch, order, false);
	} catch (const std::exception&) {
		return {}; // the load itself reports it
	}
	plan.placed = standingOf(scratch, gameData, nullptr);
	fillStandingCells(plan.placed, gameData);
	plan.sidecar = path + ".knavz";
	scratch.each([&](const state::TownState& town)
	{
		if (!town.activeSid.empty() && town.activeSid != town.rootSid)
			plan.townVersions[town.rootSid] = town.activeSid;
	});
	return plan;
}

std::size_t Simulation::restandBuildings(bool navOnly)
{
	if (gameData_ == nullptr || (navOnly && navigation_ == nullptr))
		return 0;
	std::set<std::string> have;
	for (const kworld::PlacedInstance& placed : world_.placements())
		have.insert(placed.instanceID);
	std::vector<kworld::PlacedInstance> standing = standingOf(ecsMutable(), *gameData_, navOnly ? nullptr : &have);
	if (!navOnly)
		return standBuildings(std::move(standing)).placed;
	// A new navigator over a world that already holds the placements: only the collision and the patch bake (the cell and scale as standBuildings fills them).
	fillStandingCells(standing, *gameData_);
	if (!navSidecar_.empty())
		navigation_->loadSidecar(navSidecar_);
	return navigation_->standBuildings(standing);
}

std::uint64_t Simulation::importPlayerBuilding(const kworld::PlacedInstance& placed, std::uint64_t ownerFaction, const ImportBuildingState& at)
{
	const kdata::Record* record = gameData_ != nullptr ? gameData_->find(placed.buildingID) : nullptr;
	if (record == nullptr)
		return 0;
	state::PlayerBuilding building;
	building.recordSid = record->stringID;
	building.ownerFaction = ownerFaction;
	building.x = placed.x;
	building.y = placed.y;
	building.z = placed.z;
	building.qw = placed.qw;
	building.qx = placed.qx;
	building.qy = placed.qy;
	building.qz = placed.qz;
	building.mats = buildingCost(*record);
	building.maxHp = maxHp(*record);
	building.placedTick = clockTick();
	building.placement = placed.instanceID;
	building.relativeY = placed.relativeY;
	building.interiorLayout = placed.interiorLayout;
	building.label = placed.label;
	building.townHand = placed.townHand;
	building.built = at.complete;
	building.paused = at.paused && !at.complete;
	building.broken = at.broken;
	building.switchedOn = at.powerOn;
	building.ruin = at.destroyed;
	// `construction progress` is the material count delivered (a finished building reads its full cost: Storm House 16, Defensive Wall II 2 in towntest_2), not a fraction.
	double cost = 0.0;
	for (const state::BuildMaterial& row : building.mats)
		cost += row.need;
	const double fraction = at.destroyed ? kRuinHpFraction : at.complete ? 1.0 : std::clamp(cost > 0.0 ? at.progress / cost : 0.0, 0.0, 1.0);
	building.hp = fraction * building.maxHp;
	for (state::BuildMaterial& row : building.mats)
		row.have = at.complete ? row.need : static_cast<decltype(row.have)>(row.need * fraction);
	building.status = statusOf(building);
	flecs::entity entity = state::createInstance(ecsMutable());
	entity.set<state::PlayerBuilding>(std::move(building));
	return entity.get<state::Id>()->value;
}

std::uint64_t Simulation::importPlayerTown(std::uint64_t ownerFaction, const std::string& name, const std::vector<std::uint64_t>& buildings)
{
	if (buildings.empty())
		return 0;
	flecs::world& ecs = ecsMutable();
	flecs::entity town = state::createInstance(ecs);
	const std::uint64_t townId = town.get<state::Id>()->value;
	std::vector<std::pair<double, double>> at;
	std::vector<std::uint64_t> members;
	for (const std::uint64_t id : buildings)
	{
		const flecs::entity entity = findBuilding(ecs, id);
		state::PlayerBuilding* building = entity.is_valid() ? entity.get_mut<state::PlayerBuilding>() : nullptr;
		if (building == nullptr)
			continue;
		building->town = townId;
		at.emplace_back(building->x, building->z);
		members.push_back(id);
	}
	std::sort(members.begin(), members.end());
	const TownShape shape = playerTownShape(at);
	town.set<state::PlayerTown>(state::PlayerTown{name.empty() ? std::string(kDefaultTownName) : name, ownerFaction, shape.x, shape.z, shape.radius, std::move(members)});
	return townId;
}

} // namespace ksim
