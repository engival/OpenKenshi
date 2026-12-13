// The stair-top hotspot on the floor labels (docs/formats/NAVMESH_CACHE.md "Floor label"; ported from kenshi-k16.7.641's cutter test onto the labels of
// kenshi-ffmi.127, kenshi-k16.7.643). Bakes real zones (the Hub's Storm House, Outpost s-IV) with knav::bakeZone, no cache, and checks each stairs part
// the area places, by its box (the part's shapes together, as one PhysX actor):
//  - every polygon flagged kStairTopFlag lies over a stairs part's box, above its 70 % line, and its floor label is the part's floor + 1;
//  - a stairs part the mesh walks (a labelled sloped polygon above the line) is counted with or without hotspot polygons; the zone needs one with;
//  - no labelled polygon (floor >= 0) over a flight spans its 70 % line; a door polygon carries no hotspot flag.
// Diagnose-only: parts the mesh does not walk (a chance roll, a destroyed stair), and walked parts without a hotspot, are printed, never failed.

#include "knav/area.hpp"
#include "knav/navmesh.hpp"
#include "knav/travel.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{

constexpr double kMaxStairs = 200.0; // u: a stairs part wider than this is a cliff-sized shape (Outpost 47,16/2134: 1250 u): it may carry hotspots, but has no flight to check
constexpr double kBoxTol = 1.0; // u: a polygon centre this far outside a part's box still counts as over it

struct StairPart
{
	int floor = 0;
	std::array<double, 3> mn{ 1e30, 1e30, 1e30 }, mx{ -1e30, -1e30, -1e30 };
	bool stairs() const { return mx[0] - mn[0] < kMaxStairs && mx[2] - mn[2] < kMaxStairs; } // a flight, not a cliff-sized stairs-flagged shape
	double flip() const { return mn[1] + 0.7 * (mx[1] - mn[1]); }
};

std::vector<StairPart> stairParts(const knav::AreaGeometry& area)
{
	std::map<std::pair<std::size_t, int>, StairPart> parts;
	for (std::size_t b = 0; b < area.buildings.size(); ++b)
	{
		if (!area.buildings[b].shapes)
			continue;
		for (const kworld::WorldShape& shape : *area.buildings[b].shapes)
		{
			if (!shape.stairPart || shape.floor < 0)
				continue;
			StairPart& part = parts[{ b, shape.partIndex }];
			part.floor = shape.floor;
			for (std::size_t i = 0; i + 2 < shape.vertices.size(); i += 3)
				for (std::size_t a = 0; a < 3; ++a)
				{
					part.mn[a] = std::min(part.mn[a], static_cast<double>(shape.vertices[i + a]));
					part.mx[a] = std::max(part.mx[a], static_cast<double>(shape.vertices[i + a]));
				}
		}
	}
	std::vector<StairPart> out;
	for (const auto& entry : parts)
		out.push_back(entry.second);
	return out;
}

struct Poly
{
	unsigned flags;
	unsigned char area;
	double lo, hi;
	std::array<double, 3> mid, mn, mx; // vertex mean, vertex bounds
};

std::vector<Poly> polygons(const knav::NavMesh& navmesh)
{
	std::vector<Poly> out;
	for (const knav::BakedTile& baked : navmesh.tiles())
	{
		const dtMeshTile* tile = navmesh.detour().getTileAt(baked.x, baked.z, 0);
		if (tile == nullptr)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& dp = tile->polys[p];
			Poly poly{ dp.flags, dp.getArea(), 1e9, -1e9, {}, { 1e30, 1e30, 1e30 }, { -1e30, -1e30, -1e30 } };
			for (int v = 0; v < dp.vertCount; ++v)
				for (std::size_t a = 0; a < 3; ++a)
				{
					const double c = tile->verts[3 * dp.verts[v] + static_cast<int>(a)];
					poly.mid[a] += c / dp.vertCount;
					poly.mn[a] = std::min(poly.mn[a], c);
					poly.mx[a] = std::max(poly.mx[a], c);
				}
			for (int v = 0; v < dp.vertCount; ++v)
			{
				poly.lo = std::min(poly.lo, static_cast<double>(tile->verts[3 * dp.verts[v] + 1]));
				poly.hi = std::max(poly.hi, static_cast<double>(tile->verts[3 * dp.verts[v] + 1]));
			}
			out.push_back(poly);
		}
	}
	return out;
}

// the polygon's bounds touch the part's box (a long ramp piece has its centre off the box; the labels read it per face centre)
bool over(const StairPart& part, const Poly& poly)
{
	for (std::size_t a = 0; a < 3; ++a)
		if (poly.mx[a] < part.mn[a] - kBoxTol || poly.mn[a] > part.mx[a] + kBoxTol)
			return false;
	return true;
}

// one zone: returns the number of stairs parts that carry hotspots
std::size_t checkZone(const std::string& name, double x, double z, const std::string& dataDir, const kworld::Heightmap& terrain)
{
	const kworld::ZoneCell cell = kworld::zoneCellOf(x, z);
	const knav::AreaGeometry area = knav::gatherArea(dataDir, terrain, cell, cell);
	const knav::NavConfig config = knav::configForWorldZones(cell, cell);
	const knav::NavMesh navmesh = knav::NavMesh::fromTiles(config, knav::bakeZone(config, terrain, area,
		knav::zoneBakeSeeds(terrain, area, knav::readSeedsDef(dataDir + "/navtiles"), cell, config.waterLevel), 4));
	const std::vector<StairPart> parts = stairParts(area);
	const std::vector<Poly> polys = polygons(navmesh);
	std::size_t hotPolys = 0, walked = 0, withHot = 0, bare = 0;
	for (const Poly& poly : polys)
	{
		const bool hot = (poly.flags & knav::kStairTopFlag) != 0;
		hotPolys += hot;
		if (hot)
			test::require(poly.area != static_cast<unsigned>(knav::Area::DoorOpen) && poly.area != static_cast<unsigned>(knav::Area::DoorClosed), name + ": a door polygon carries no hotspot flag");
		bool onPart = false, spans = false;
		for (const StairPart& part : parts)
		{
			if (!over(part, poly))
				continue;
			spans = spans || (part.stairs() && knav::floorOfFlags(poly.flags) >= 0 && poly.lo < part.flip() - 0.5 && poly.hi > part.flip() + 0.5 && poly.hi - poly.lo > 1.0);
			if (hot && poly.lo > part.flip() - 0.5 && knav::floorOfFlags(poly.flags) == part.floor + 1)
				onPart = true;
		}
		test::require(!spans, name + ": no labelled polygon spans a stairs part's 70 % line");
		test::require(!hot || onPart, name + ": a hotspot polygon lies over a stairs part, above its 70 % line, labelled floor + 1");
	}
	for (const StairPart& part : parts)
	{
		if (!part.stairs())
			continue;
		bool sloped = false, hot = false;
		for (const Poly& poly : polys)
			if (over(part, poly) && knav::floorOfFlags(poly.flags) >= 0 && poly.lo > part.flip() - 0.5 && poly.hi - poly.lo > 1.0)
			{
				sloped = true;
				hot = hot || (poly.flags & knav::kStairTopFlag) != 0;
			}
		walked += sloped;
		withHot += sloped && hot;
		if (sloped && !hot)
		{
			++bare; // diagnose-only (kenshi-k16.7.643): the label put no hotspot on this walked part, the item reports it
			std::cerr << name << ": walked stairs part without a hotspot: floor " << part.floor << " x " << part.mn[0] << ".." << part.mx[0] << " y " << part.mn[1] << ".." << part.mx[1]
				<< " z " << part.mn[2] << ".." << part.mx[2] << "\n";
		}
	}
	std::cout << name << ": " << parts.size() << " stairs parts, " << walked << " walked, " << withHot << " with a hotspot, " << hotPolys << " hotspot polygons, " << bare << " walked without\n";
	return withHot;
}

} // namespace

int main()
{
	test::Watchdog watchdog("knav_stair_top", 300);
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		// the Hub's Storm House (building 7814 at -51181, 2639) and Outpost s-IV (kenshi-k16.7.51's zone)
		test::require(checkZone("Storm House zone", -51181.0, 2639.0, dataDir, terrain) >= 1, "the Storm House zone has a stair top");
		test::require(checkZone("Outpost s-IV zone", 67772.7, -71427.9, dataDir, terrain) >= 1, "the Outpost zone has a stair top");
		std::cout << "knav_stair_top: ok\n";
	} catch (const std::exception& e) {
		std::cerr << "knav_stair_top: FAIL: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
