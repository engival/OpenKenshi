// knav_world_cut (dev tool, kenshi-k16.7.675): the furniture cut of the whole world, timed. Every zone that holds a building with layout furniture is
// baked blank (AreaGatherer::omitLayoutChildren), then every zone's blank tiles are cut by the footprints of its buildings' layouts
// (knav::cutFurnitureMesh) on a thread pool; only that second phase is timed (the load's cost; the blank tiles are what a blank-shell bake would ship).
//   knav_world_cut [THREADS] [MAX_ZONES]
// Prints per-zone lines, the world totals and wall time, and the slowest tiles and zones.
#include "knav/furniture_cut.hpp"
#include "knav/navmesh.hpp"
#include "knav/seeds.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/heightmap.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include "tool_args.hpp"

namespace
{

using Clock = std::chrono::steady_clock;

struct ZoneJob
{
	kworld::ZoneCell cell;
	knav::NavConfig config;
	std::vector<knav::BakedTile> tiles;
	std::vector<std::vector<kworld::WorldShape>> layouts; // the buildings homed in this zone
	std::size_t pieceCount = 0;
	double ms = 0.0;
	knav::FurnitureCutStats stats;
};

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_world_cut [THREADS] [MAX_ZONES]");
	const int threads = argc > 1 ? std::max(1, std::atoi(argv[1])) : 4;
	const std::size_t maxZones = argc > 2 ? static_cast<std::size_t>(std::atoll(argv[2])) : 100000;
	const std::string dataDir = KENSHI_DATA;
	const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
	kworld::AreaGatherer full(dataDir, terrain);
	kworld::AreaGatherer blank(dataDir, terrain);
	blank.omitLayoutChildren(true);
	const auto seedsDef = knav::readSeedsDef(dataDir + "/navtiles");

	// Phase 1 (untimed): which zones hold a layout building, their blank bake, their layouts.
	std::vector<ZoneJob> jobs;
	std::mutex lock;
	std::atomic<int> nextCell{ 0 };
	std::atomic<std::size_t> placements{ 0 };
	const auto began1 = Clock::now();
	std::vector<std::thread> pool;
	for (int t = 0; t < threads; ++t)
		pool.emplace_back([&]
		{
			for (int i = nextCell++; i < kworld::kZoneCount; i = nextCell++)
			{
				const kworld::ZoneCell cell = kworld::zoneCellOfIndex(i);
				ZoneJob job;
				job.cell = cell;
				try
				{
					const kworld::AreaGeometry area = full.gather(cell, cell);
					for (const kworld::AreaBuilding& b : area.buildings)
					{
						if (b.placed.positionCell.x != cell.x || b.placed.positionCell.z != cell.z)
							continue;
						std::vector<kworld::WorldShape> shapes = full.layoutChildShapes(b.placed);
						std::erase_if(shapes, [](const kworld::WorldShape& s) { return !(s.furniture && s.use == kworld::NavUse::Obstacle); });
						if (shapes.empty())
							continue;
						job.pieceCount += shapes.size();
						job.layouts.push_back(std::move(shapes));
					}
					if (job.layouts.empty())
						continue;
					{
						const std::lock_guard<std::mutex> g(lock);
						if (jobs.size() >= maxZones)
							continue;
					}
					const kworld::AreaGeometry blankArea = blank.gather(cell, cell);
					job.config = knav::configForWorldZones(cell, cell);
					const auto seeds = knav::zoneBakeSeeds(terrain, blankArea, seedsDef, cell, job.config.waterLevel);
					job.tiles = knav::bakeZone(job.config, terrain, blankArea, seeds, 1, nullptr);
				} catch (const std::exception& e)
				{
					std::fprintf(stderr, "zone %d,%d: %s\n", cell.x, cell.z, e.what());
					continue;
				}
				placements += job.layouts.size();
				const std::lock_guard<std::mutex> g(lock);
				jobs.push_back(std::move(job));
			}
		});
	for (auto& th : pool)
		th.join();
	std::printf("phase 1: %zu zones with layouts, %zu placements, %.0f s\n", jobs.size(), placements.load(), std::chrono::duration<double>(Clock::now() - began1).count());

	// Phase 2 (timed): the cut.
	std::vector<knav::NavMesh> meshes;
	meshes.reserve(jobs.size());
	std::vector<std::vector<const kworld::WorldShape*>> pieces(jobs.size());
	for (std::size_t i = 0; i < jobs.size(); ++i)
	{
		meshes.push_back(knav::NavMesh::fromTiles(jobs[i].config, jobs[i].tiles));
		for (const auto& shapes : jobs[i].layouts)
			for (const kworld::WorldShape& s : shapes)
				pieces[i].push_back(&s);
	}
	std::atomic<std::size_t> next{ 0 };
	const auto began2 = Clock::now();
	pool.clear();
	for (int t = 0; t < threads; ++t)
		pool.emplace_back([&]
		{
			for (std::size_t i = next++; i < jobs.size(); i = next++)
			{
				const auto z0 = Clock::now();
				knav::cutFurnitureMesh(meshes[i], pieces[i], &jobs[i].stats);
				jobs[i].ms = std::chrono::duration<double, std::milli>(Clock::now() - z0).count();
			}
		});
	for (auto& th : pool)
		th.join();
	const double wall = std::chrono::duration<double>(Clock::now() - began2).count();

	double cpu = 0.0;
	std::size_t pcs = 0, cut = 0, refused = 0, bld = 0;
	for (const ZoneJob& j : jobs)
	{
		cpu += j.ms;
		pcs += j.pieceCount;
		cut += j.stats.tilesCut;
		refused += j.stats.tilesRefused;
		bld += j.layouts.size();
	}
	std::printf("world cut: %zu zones, %zu buildings, %zu pieces, %zu tiles cut (%zu refused); wall %.2f s on %d threads, summed per-zone %.2f s\n", jobs.size(), bld, pcs, cut, refused, wall, threads, cpu / 1000.0);
	std::vector<const ZoneJob*> order;
	for (const ZoneJob& j : jobs)
		order.push_back(&j);
	std::sort(order.begin(), order.end(), [](const ZoneJob* a, const ZoneJob* b) { return a->ms > b->ms; });
	std::printf("slowest zones:\n");
	for (std::size_t k = 0; k < order.size() && k < 8; ++k)
		std::printf("  zone %d,%d: %.0f ms, %zu buildings, %zu pieces, %zu tiles cut, worst tile %d,%d %.1f ms\n", order[k]->cell.x, order[k]->cell.z, order[k]->ms, order[k]->layouts.size(),
			order[k]->pieceCount, order[k]->stats.tilesCut, order[k]->stats.worstTile.x, order[k]->stats.worstTile.z, order[k]->stats.msWorstTile);
	std::sort(order.begin(), order.end(), [](const ZoneJob* a, const ZoneJob* b) { return a->stats.msWorstTile > b->stats.msWorstTile; });
	std::printf("slowest tiles:\n");
	for (std::size_t k = 0; k < order.size() && k < 8; ++k)
		std::printf("  zone %d,%d tile %d,%d: %.1f ms\n", order[k]->cell.x, order[k]->cell.z, order[k]->stats.worstTile.x, order[k]->stats.worstTile.z, order[k]->stats.msWorstTile);
	return 0;
}
