// The whole-world bake queue (docs/formats/NAVMESH_CACHE.md "Bake thread", kenshi-k16.24.2):
//  - worldInterestOrder: areas first, then the goals of far orders, the next ring, the rest by distance to the players; each zone once;
//  - pruneEntries: over the cap the least recently used zone entries go, never a resident zone's; a tree under the cap is left alone;
//  - the pool (against the install, exit 77 without the navtiles): zones queued far-last finish in queue order (a zone near the
//    player is ready before a far one), and a re-sort that puts a far order's goal zone first lets it overtake the rest still queued.

#include "ksim/nav/navigator.hpp"

#include "knav/native.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"
#include "test_env.hpp"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

namespace fs = std::filesystem;
using ksim::MeshNavigator;
using kworld::ZoneCell;

int position(const std::vector<ZoneCell>& order, ZoneCell zone)
{
	return static_cast<int>(std::find_if(order.begin(), order.end(), [&](ZoneCell z) { return z.x == zone.x && z.z == zone.z; }) - order.begin());
}

void testOrder()
{
	const std::vector<ZoneCell> area{ {20, 32}, {21, 32}, {20, 33} };
	const std::vector<ZoneCell> goals{ {40, 10}, {30, 20} };
	const double px = kworld::kWorldMin + 20.5 * kworld::kZoneSize, pz = kworld::kWorldMin + 32.5 * kworld::kZoneSize;
	const std::vector<ZoneCell> order = MeshNavigator::worldInterestOrder(area, goals, { {px, pz} });
	test::require(order.size() == 4096, "the order does not hold every zone once");
	std::set<int> seen;
	for (const ZoneCell zone : order)
		seen.insert(kworld::zoneIndexOf(zone));
	test::require(seen.size() == 4096, "a zone is in the order twice");
	test::require(position(order, area[0]) == 0 && position(order, area[2]) == 2, "the area is not first");
	test::require(position(order, goals[0]) == 3 && position(order, goals[1]) == 4, "the far order's goal zones do not follow the area");
	// The next ring (around area and goals) before any other zone: (19,31) neighbours the area, (10,10) is far from everything.
	test::require(position(order, {19, 31}) < position(order, {10, 10}), "the next ring is not ahead of the far zones");
	test::require(position(order, {25, 32}) < position(order, {50, 32}), "the rest is not by distance to the player");
}

void testPrune()
{
	const fs::path tree = fs::path(KSIM_BINARY_DIR) / "bake_queue_prune";
	std::error_code error;
	fs::remove_all(tree, error);
	fs::create_directories(tree);
	const auto now = fs::file_time_type::clock::now();
	for (int i = 0; i < 6; ++i) // zone_i_0: i = 0 the oldest, 1 KB each
	{
		const fs::path path = tree / ("zone_" + std::to_string(i) + "_0_00ff.knav");
		std::ofstream(path, std::ios::binary) << std::string(1000, 'x');
		fs::last_write_time(path, now - std::chrono::hours(10 - i));
	}
	std::ofstream(tree / "zone_0_0_00ff.knav.tmp.1") << std::string(5000, 'x'); // a write in flight is never counted or deleted
	std::uint64_t left = 0;
	test::require(MeshNavigator::pruneEntries(tree.string(), 10000, {}, {}, &left) == 0 && left == 6000, "a tree under the cap was pruned");
	const std::uint64_t freed = MeshNavigator::pruneEntries(tree.string(), 3500, { kworld::zoneIndexOf({0, 0}) }, {}, &left);
	test::require(freed == 3000 && left == 3000, "the prune did not stop at the cap (freed " + std::to_string(freed) + ")");
	test::require(fs::exists(tree / "zone_0_0_00ff.knav"), "a resident zone's entry was pruned");
	test::require(!fs::exists(tree / "zone_1_0_00ff.knav") && !fs::exists(tree / "zone_3_0_00ff.knav"), "the least recently used entries stayed");
	test::require(fs::exists(tree / "zone_4_0_00ff.knav") && fs::exists(tree / "zone_5_0_00ff.knav"), "the most recent entries went");
	test::require(fs::exists(tree / "zone_0_0_00ff.knav.tmp.1"), "a temp file was deleted");
}

std::vector<ZoneCell> zonesAlong(int count)
{
	std::vector<ZoneCell> zones; // one zone in each of `count` regions along a row (every job converts a region: seconds, so one job at a time stays ordered)
	for (int i = 0; i < count; ++i)
		zones.push_back({ 8 + 4 * i, 32 });
	return zones;
}

void testPool(const fs::path& scratch, std::uint64_t worldKey)
{
	ksim::NativeCacheOptions cache;
	cache.dir = (scratch / "cache").string();
	cache.worldKey = worldKey;
	cache.bakeMode = ksim::NavBakeMode::Background;
	cache.bakeThreads = 2; // budget 2: one pool job at a time
	const std::vector<ZoneCell> zones = zonesAlong(6);
	{
		const auto nav = MeshNavigator::openNative(KENSHI_DATA, { {40, 20} }, nullptr, nullptr, cache);
		test::require(nav->queueWorld(zones), "the first queueWorld was refused");
		test::require(!nav->queueWorld(zones), "a second queueWorld within a second was taken");
		test::petWatchdog();
		nav->waitBakeIdle();
		const std::vector<int> done = nav->worldFinished();
		test::require(done.size() == zones.size(), "the world pass did not finish every zone");
		for (std::size_t i = 0; i < zones.size(); ++i)
			test::require(done[i] == kworld::zoneIndexOf(zones[i]), "a far zone was ready before a nearer one");
		const MeshNavigator::WorldProgress progress = nav->worldProgress();
		test::require(progress.queued == zones.size() && progress.done == zones.size() && progress.failed == 0, "the world progress is wrong");
	}
	// Warm: the same cache again. Every zone is finished by a key check; no region is converted, none read.
	{
		const auto nav = MeshNavigator::openNative(KENSHI_DATA, { {40, 20} }, nullptr, nullptr, cache);
		// The tick side (zoneReady takes bgMutex_) is polled the whole pass: a key check holding bgMutex_ would stall it for a gather.
		std::atomic<bool> stop{false};
		double longest = 0;
		std::thread tick([&] {
			while (!stop)
			{
				const auto t0 = std::chrono::steady_clock::now();
				nav->zoneReady(zones.front());
				longest = std::max(longest, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
		const auto warmStart = std::chrono::steady_clock::now();
		test::require(nav->queueWorld(zones), "the warm queueWorld was refused");
		nav->waitBakeIdle();
		const double warmSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - warmStart).count();
		stop = true;
		tick.join();
		std::cout << "warm pass " << warmSeconds << " s for " << zones.size() << " zones (key check incl. gather, budget 2 threads); longest tick-side zoneReady "
			<< longest * 1000 << " ms\n";
		test::require(longest < 0.05, "a tick-side call waited " + std::to_string(longest * 1000) + " ms behind the warm pass's key checks");
		const MeshNavigator::WorldProgress progress = nav->worldProgress();
		test::require(progress.done == zones.size() && progress.failed == 0, "the warm world pass did not finish every zone");
		test::require(progress.converted == 0 && progress.cacheSkipped == zones.size(),
			"the warm world pass converted " + std::to_string(progress.converted) + " regions, skipped " + std::to_string(progress.cacheSkipped));
	}
	// A zone of the region the open keeps resident never retires with the world pass, but it is Ready: it counts as done (kenshi-k16.24.12).
	fs::remove_all(scratch / "cache3");
	cache.dir = (scratch / "cache3").string();
	{
		const auto nav = MeshNavigator::openNative(KENSHI_DATA, { {40, 20} }, nullptr, nullptr, cache);
		test::require(nav->queueWorld({ { 41, 20 }, { 42, 21 } }), "the kept-region queueWorld was refused");
		nav->waitBakeIdle();
		const MeshNavigator::WorldProgress progress = nav->worldProgress();
		test::require(progress.queued == 2 && progress.done == 2 && progress.failed == 0,
			"a kept region's zones are not counted done (" + std::to_string(progress.done) + " / " + std::to_string(progress.queued) + ")");
	}
	// A far order's goal zone (the last one) jumps ahead of the rest of the queue; the job already running is not cancelled.
	fs::remove_all(scratch / "cache2");
	cache.dir = (scratch / "cache2").string();
	const auto nav = MeshNavigator::openNative(KENSHI_DATA, { {40, 20} }, nullptr, nullptr, cache);
	test::require(nav->queueWorld(zones), "the first queueWorld was refused");
	std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	std::vector<ZoneCell> resorted{ zones.back() };
	resorted.insert(resorted.end(), zones.begin(), zones.end() - 1);
	test::require(nav->queueWorld(resorted), "the re-sort was refused after a second");
	nav->waitBakeIdle();
	const std::vector<int> done = nav->worldFinished();
	test::require(done.size() == zones.size(), "the re-sorted pass did not finish every zone");
	const auto goal = std::find(done.begin(), done.end(), kworld::zoneIndexOf(zones.back())) - done.begin();
	test::require(goal <= 1, "the far order's goal zone finished at place " + std::to_string(goal) + ", not ahead of the queue");
}

} // namespace

int main()
{
	test::Watchdog watchdog("ksim_bake_queue", 450);
	try
	{
		testOrder();
		testPrune();
		if (!fs::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_bake_queue: order and prune ok; pool SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		setenv("KENSHI_NAV_CACHE_SHARED", "", 1); // the cold passes convert and bake: a zone the shared tree holds is a cache skip, never queued work
		const fs::path scratch = fs::path(KSIM_BINARY_DIR) / "bake_queue_test";
		std::error_code error;
		fs::remove_all(scratch, error);
		fs::create_directories(scratch);
		testPool(scratch, kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA)));
		std::cout << "ksim_bake_queue ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_bake_queue: " << e.what() << "\n";
		return 1;
	}
}
