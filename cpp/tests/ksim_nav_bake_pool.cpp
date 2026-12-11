// The nav bake pool (docs/formats/NAVMESH_CACHE.md "Bake thread", kenshi-k16.24.1): a far walk into cold zones. The same walk runs
// twice on an empty nav cache, once Blocking (the tick converts and rebakes what it wants: today's stall) and once Background (the
// pool bakes, the tick only takes ready zones). The walker's 3 x 3 zone window moves one zone every kStepMs of wall time and the
// per-tick coverage step is the Simulation::syncNavCoverage spread rule: at most one new zone a tick, a ready one first.
//  - Background: the slowest tick stays under kBackgroundBoundMs while zones bake (Blocking's is printed beside it);
//  - the zones that were wanted and not ready are logged and join (the walk ends with the whole window resident);
//  - the mesh hash after everything joined equals Blocking's;
//  - a waiting setCoverage (offTick false) on a Background navigator gives the same mesh as well.
// Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "ksim/nav/navigator.hpp"

#include "knav/native.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using ksim::MeshNavigator;

constexpr int kStartX = 20; // the Hub's zone, then east over three region borders (24, 28, 32)
constexpr int kZ = 32;
constexpr int kSteps = 8;
constexpr int kStepMs = 1500; // one zone of walking
constexpr int kTickMs = 50;
constexpr double kBackgroundBoundMs = 40.0; // the slowest Background tick of the far walk (dev box: max 8 ms; Blocking max 832 ms, p99 499 ms)

std::uint64_t meshHash(const knav::NavMesh& mesh)
{
	std::uint64_t hash = 14695981039346656037ull;
	const auto mix = [&hash](const void* data, std::size_t size)
	{
		const auto* bytes = static_cast<const std::uint8_t*>(data);
		for (std::size_t i = 0; i < size; ++i)
		{
			hash ^= bytes[i];
			hash *= 1099511628211ull;
		}
	};
	for (const knav::BakedTile& tile : mesh.tiles())
	{
		mix(&tile.x, sizeof(tile.x));
		mix(&tile.z, sizeof(tile.z));
		mix(tile.data.data(), tile.data.size());
		for (const knav::DoorPoly& door : tile.doors)
		{
			mix(&door.poly, sizeof(door.poly));
			mix(&door.door, sizeof(door.door));
		}
	}
	return hash;
}

std::vector<kworld::ZoneCell> window(int cx)
{
	std::vector<kworld::ZoneCell> zones; // nearest first, as the sim orders its missing zones
	for (int ring = 0; ring <= 1; ++ring)
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				if (std::max(std::abs(dx), std::abs(dz)) == ring)
					zones.push_back({ cx + dx, kZ + dz });
	return zones;
}

struct Walk
{
	std::vector<double> tickMs;
	std::uint64_t hash = 0;
	std::size_t zones = 0;
	std::size_t tiles = 0;
	std::size_t waiting = 0;
	double totalS = 0.0;
	std::vector<std::string> log;
};

double percentile(std::vector<double> values, double p)
{
	std::sort(values.begin(), values.end());
	return values.empty() ? 0.0 : values[std::min(values.size() - 1, static_cast<std::size_t>(p * static_cast<double>(values.size())))];
}

// One tick of the spread rule (navcoverage.cpp): the loaded zones the window still wants stay, one missing zone is added (a ready one
// first when the pool bakes), the rest of the missing ones are queued.
void tickCoverage(MeshNavigator& nav, const std::vector<kworld::ZoneCell>& wanted, Walk& walk)
{
	const auto start = Clock::now();
	std::set<int> loaded;
	for (const kworld::ZoneCell zone : nav.coveredZones())
		loaded.insert(kworld::zoneIndexOf(zone));
	std::vector<kworld::ZoneCell> target;
	std::vector<kworld::ZoneCell> missing;
	std::set<int> wantedIndex;
	for (const kworld::ZoneCell zone : wanted)
	{
		wantedIndex.insert(kworld::zoneIndexOf(zone));
		(loaded.count(kworld::zoneIndexOf(zone)) != 0 ? target : missing).push_back(zone);
	}
	if (target.size() == loaded.size()) // no drop this tick (drops go first and alone)
	{
		if (nav.backgroundBake())
		{
			nav.requestZones(missing, true);
			std::stable_partition(missing.begin(), missing.end(), [&](kworld::ZoneCell zone) { return nav.zoneReady(zone); });
			if (!missing.empty())
				target.push_back(missing.front());
		}
		else if (!missing.empty())
			target.push_back(missing.front());
	}
	const MeshNavigator::CoverageChange change = nav.setCoverage(target, true);
	walk.waiting += change.waiting;
	walk.tickMs.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
}

Walk run(const std::string& cacheDir, std::uint64_t worldKey, ksim::NavBakeMode mode)
{
	Walk walk;
	ksim::NativeCacheOptions cache;
	cache.dir = cacheDir;
	cache.worldKey = worldKey;
	cache.bakeMode = mode;
	const auto begin = Clock::now();
	const auto nav = MeshNavigator::openNative(KENSHI_DATA, window(kStartX), [&walk](const std::string& line) { walk.log.push_back(line); },
		nullptr, cache);
	auto next = Clock::now();
	for (int step = 0; step <= kSteps; ++step)
	{
		const std::vector<kworld::ZoneCell> wanted = window(kStartX + step);
		test::petWatchdog();
		const auto until = Clock::now() + std::chrono::milliseconds(kStepMs);
		while (Clock::now() < until)
		{
			tickCoverage(*nav, wanted, walk);
			next += std::chrono::milliseconds(kTickMs);
			std::this_thread::sleep_until(std::max(next, Clock::now()));
		}
	}
	// Arrived: tick until the whole window is in (bounded).
	const std::vector<kworld::ZoneCell> final = window(kStartX + kSteps);
	const auto deadline = Clock::now() + std::chrono::minutes(10);
	while (Clock::now() < deadline && nav->coveredZones().size() != final.size())
	{
		tickCoverage(*nav, final, walk);
		std::this_thread::sleep_for(std::chrono::milliseconds(kTickMs));
	}
	nav->waitBakeIdle();
	walk.totalS = std::chrono::duration<double>(Clock::now() - begin).count();
	walk.zones = nav->coveredZones().size();
	walk.tiles = nav->mesh().tiles().size();
	walk.hash = meshHash(nav->mesh());
	return walk;
}

void report(const char* name, const Walk& walk)
{
	std::cout << name << ": " << walk.tickMs.size() << " ticks, tick wall ms p50 " << percentile(walk.tickMs, 0.5) << " p99 "
			  << percentile(walk.tickMs, 0.99) << " max " << percentile(walk.tickMs, 1.0) << ", " << walk.zones << " zones " << walk.tiles
			  << " tiles, hash " << walk.hash << ", " << walk.waiting << " zone waits, " << walk.totalS << " s\n";
}

} // namespace

int main()
{
	test::Watchdog watchdog("ksim_nav_bake_pool", 780);
	try
	{
		if (!fs::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_nav_bake_pool: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const fs::path scratch = fs::path(KSIM_BINARY_DIR) / "nav_bake_pool_test";
		std::error_code error;
		fs::remove_all(scratch, error);
		fs::create_directories(scratch);
		const std::uint64_t worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));

		const Walk blocking = run((scratch / "blocking").string(), worldKey, ksim::NavBakeMode::Blocking);
		report("blocking  ", blocking);
		const Walk background = run((scratch / "background").string(), worldKey, ksim::NavBakeMode::Background);
		report("background", background);

		test::require(blocking.zones == 9 && background.zones == 9, "a walk did not end with its 3 x 3 window resident");
		test::require(background.waiting > 0, "the Background walk never waited on a zone: the zones were not cold");
		test::require(percentile(background.tickMs, 1.0) < kBackgroundBoundMs,
			"a Background tick took " + std::to_string(percentile(background.tickMs, 1.0)) + " ms (bound " + std::to_string(kBackgroundBoundMs) + ")");
		bool waitLogged = false;
		bool joinLogged = false;
		for (const std::string& line : background.log)
		{
			waitLogged = waitLogged || line.find("wanted, not ready") != std::string::npos;
			joinLogged = joinLogged || line.find("in the bake queue") != std::string::npos;
		}
		test::require(waitLogged && joinLogged, "the zone waits were not logged");
		test::require(background.tiles == blocking.tiles && background.hash == blocking.hash,
			"the Background mesh differs from the Blocking mesh after everything joined");

		// A Background navigator whose coverage call waits (a teleport, a load) gives the same mesh, now from the warm cache.
		ksim::NativeCacheOptions cache;
		cache.dir = (scratch / "background").string();
		cache.worldKey = worldKey;
		cache.bakeMode = ksim::NavBakeMode::Background;
		const auto nav = MeshNavigator::openNative(KENSHI_DATA, window(kStartX), {}, nullptr, cache);
		const MeshNavigator::CoverageChange jump = nav->setCoverage(window(kStartX + kSteps));
		test::require(jump.waiting == 0 && nav->coveredZones().size() == 9, "a waiting coverage call did not load its window");
		test::require(meshHash(nav->mesh()) == blocking.hash, "a waiting Background coverage differs from the Blocking mesh");
		std::cout << "ksim_nav_bake_pool ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_nav_bake_pool: " << e.what() << "\n";
		return 1;
	}
}
