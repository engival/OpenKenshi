// knav_dropin: a building dropped into an already baked zone (kenshi-k16.7.293; user 2026-11-28: the unit of a runtime rebake is the zone). The zone
// is baked with a run's shared ground windows, one building is placed, the windows it can touch are invalidated and the zone is baked again: the
// result must equal a fresh bake of the zone with the building (tiles byte for byte, and the report's counts: faces, tops, faces left out, open
// shared edges, what the world cull dropped). The zone holds floating hull tops, so the cull's flood over the neighbour windows runs in both.
#include "knav/native.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/coords.hpp"
#include "test_util.hpp"

#include <chrono>
#include <iostream>
#include <string>
#include <vector>

namespace
{

struct Bake
{
	std::vector<knav::BakedTile> tiles;
	knav::ZoneGenReport report;
	double ms = 0;
};

Bake bake(const kworld::Heightmap& terrain, kworld::AreaGatherer& gatherer, knav::GroundWindows& windows, kworld::ZoneCell zone)
{
	Bake out;
	const kworld::AreaGeometry area = gatherer.gather(zone, zone);
	const knav::NavConfig config = knav::configForWorldZones(zone, zone);
	const auto start = std::chrono::steady_clock::now();
	out.tiles = knav::bakeZone(config, terrain, area, knav::zoneBakeSeeds(terrain, area, windows.seedsDef, zone, config.waterLevel), 2, &out.report, &windows, zone);
	out.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	return out;
}

bool sameTiles(const std::vector<knav::BakedTile>& a, const std::vector<knav::BakedTile>& b)
{
	if (a.size() != b.size())
		return false;
	for (std::size_t i = 0; i < a.size(); ++i)
		if (a[i].x != b[i].x || a[i].z != b[i].z || a[i].data != b[i].data)
			return false;
	return true;
}

void print(const char* name, const Bake& b)
{
	std::cout << "  " << name << ": " << b.tiles.size() << " tiles, " << b.report.groundFaces << " faces (" << b.report.topFaces << " tops), left out " << b.report.nativeFanned
		<< ", open shared " << b.report.openShared << ", open links " << b.report.openLinks << ", cull dropped " << b.report.cullFaces << " faces (tops "
		<< b.report.cullTopArea << " u2, ground " << b.report.cullGroundArea << " u2; " << b.report.cullWindows << " windows read, " << b.report.cullCapped << " undecided), "
		<< b.ms << " ms\n";
}

} // namespace

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const std::vector<knav::Point> seedsDef = knav::readSeedsDef(knav::native::navtilesDir(dataDir));
		const kworld::ZoneCell zone{ 52, 52 };
		kworld::PlacedInstance placed;
		placed.instanceID = "player/N";
		placed.buildingID = "4028-TwoStorey.mod";
		placed.x = kworld::kWorldMin + 52.5 * kworld::kZoneSize + 40.0;
		placed.z = kworld::kWorldMin + 52.5 * kworld::kZoneSize - 25.0;
		placed.y = terrain.terrainHeight(placed.x, placed.z);
		placed.cell = placed.positionCell = kworld::zoneCellOf(placed.x, placed.z);
		test::require(placed.positionCell.x == zone.x && placed.positionCell.z == zone.z, "the placement is in the zone");

		// the run: the zone baked, then the building dropped in
		kworld::AreaGatherer running(dataDir, terrain);
		knav::GroundWindows windows;
		windows.gather = [&](kworld::ZoneCell cell) { return running.gather(cell, cell); };
		windows.seedsDef = seedsDef;
		const Bake before = bake(terrain, running, windows, zone);
		print("before", before);
		running.addPlacement(placed);
		windows.invalidate(zone);
		const Bake dropped = bake(terrain, running, windows, zone);
		print("dropped in", dropped);

		// a fresh bake of the zone with the building
		kworld::AreaGatherer fresh(dataDir, terrain);
		fresh.addPlacement(placed);
		knav::GroundWindows freshWindows;
		freshWindows.gather = [&](kworld::ZoneCell cell) { return fresh.gather(cell, cell); };
		freshWindows.seedsDef = seedsDef;
		const Bake full = bake(terrain, fresh, freshWindows, zone);
		print("fresh", full);

		test::require(!sameTiles(before.tiles, dropped.tiles), "the building changes the zone's tiles");
		test::require(dropped.report.buildings == before.report.buildings + 1, "the dropped building is generated");
		test::require(before.report.cullFaces > 0 && dropped.report.cullFaces > 0, "the world cull drops faces in this zone");
		test::require(before.report.cullCapped == 0 && dropped.report.cullCapped == 0, "no component is left undecided");
		test::require(sameTiles(dropped.tiles, full.tiles), "the rebake equals a fresh bake, tile for tile");
		const knav::ZoneGenReport& a = dropped.report;
		const knav::ZoneGenReport& b = full.report;
		test::require(a.groundFaces == b.groundFaces && a.topFaces == b.topFaces && a.nativeFanned == b.nativeFanned && a.openShared == b.openShared && a.openLinks == b.openLinks
			&& a.cullFaces == b.cullFaces && a.cullTopArea == b.cullTopArea && a.cullGroundArea == b.cullGroundArea && a.interiors.size() == b.interiors.size(),
			"the rebake's report equals the fresh bake's");
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
	std::cout << "knav_dropin ok\n";
	return 0;
}
