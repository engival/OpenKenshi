// ksim_bake_world: the whole-world pass of the nav bake pool (docs/formats/NAVMESH_CACHE.md "Bake thread", kenshi-k16.24.2) as a measurement.
//   ksim_bake_world CACHEDIR [--threads N|auto] [--max-gb G] [--at ZX ZZ] [--window]
// Opens a Background navigator on CACHEDIR (the tree is kept; run it twice for cold, then warm), queues every zone in interest order around
// the zone --at (default the Hub), waits for the pool and prints the wall time, the progress, the tree's disk use, the peak RSS and the
// key checks' gather share. --window (a warm cache, no world pass; kenshi-k16.24.12): the 5 x 5 zones round --at join the mesh one by one
// through setCoverage; prints per zone the read and replaceTiles time and the resident tile bytes, and the process RSS before and after.
#include "kworld/loadorder.hpp"
#include "ksim/nav/navigator.hpp"

#ifndef _WIN32
#include <sys/resource.h> // peak RSS (getrusage); Windows prints none (GitHub CI, kenshi-k16.24.17)
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include "tool_args.hpp"

namespace
{

long currentRssMb()
{
	std::ifstream status("/proc/self/status");
	std::string key;
	long kb = 0;
	while (status >> key)
	{
		if (key == "VmRSS:")
			status >> kb;
		status.ignore(1 << 10, '\n');
	}
	return kb / 1024;
}

std::uint64_t residentTileBytes(const ksim::MeshNavigator& nav)
{
	std::uint64_t bytes = 0;
	for (const knav::BakedTile& tile : nav.mesh().tiles())
		bytes += tile.data.size();
	return bytes;
}

double percentile(std::vector<double> values, double q)
{
	if (values.empty())
		return 0;
	std::sort(values.begin(), values.end());
	return values[std::min(values.size() - 1, static_cast<std::size_t>(q * values.size()))];
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "ksim_bake_world [--threads N] [--max-gb N] [--window ...] [--at X Z]", { "--at", "--max-gb", "--threads", "--window" });
	if (argc < 2)
	{
		std::cerr << "usage: ksim_bake_world CACHEDIR [--threads N|auto] [--max-gb G] [--at ZX ZZ]\n";
		return 2;
	}
	ksim::NativeCacheOptions cache;
	cache.dir = argv[1];
	cache.bakeMode = ksim::NavBakeMode::Background;
	cache.lookupName = true;
	cache.keepTrees = 1000;
	cache.worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));
	kworld::ZoneCell at{ 20, 32 };
	bool window = false;
	for (int i = 2; i < argc; ++i)
	{
		const std::string arg = argv[i];
		if (arg == "--threads" && i + 1 < argc)
			cache.bakeThreads = std::string(argv[++i]) == "auto" ? 0 : std::atoi(argv[i]);
		else if (arg == "--max-gb" && i + 1 < argc)
			cache.maxBytes = static_cast<std::uint64_t>(std::atof(argv[++i]) * (1ull << 30));
		else if (arg == "--window")
			window = true;
		else if (arg == "--at" && i + 2 < argc)
			at = { std::atoi(argv[i + 1]), std::atoi(argv[i + 2]) }, i += 2;
	}
	using Clock = std::chrono::steady_clock;
	const auto start = Clock::now();
	const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
	const auto nav = ksim::MeshNavigator::openNative(KENSHI_DATA, { at },
		[](const std::string& line) { std::cout << line << "\n" << std::flush; }, nullptr, cache);
	const double opened = seconds();
	if (window)
	{
		const long rssBefore = currentRssMb();
		const std::uint64_t bytesBefore = residentTileBytes(*nav);
		std::vector<kworld::ZoneCell> wanted{ at };
		std::vector<double> read, apply, zoneBytes;
		std::uint64_t last = bytesBefore;
		for (int dz = -2; dz <= 2; ++dz)
			for (int dx = -2; dx <= 2; ++dx)
				if (dx != 0 || dz != 0)
					wanted.push_back({ at.x + dx, at.z + dz });
		for (std::size_t n = 2; n <= wanted.size(); ++n)
		{
			nav->requestZones({ wanted.begin(), wanted.begin() + n }, true);
			nav->waitBakeIdle();
			const auto change = nav->setCoverage({ wanted.begin(), wanted.begin() + n });
			const std::uint64_t now = residentTileBytes(*nav);
			std::cout << "zone " << wanted[n - 1].x << "," << wanted[n - 1].z << ": +" << change.added << " zones, " << change.tilesAdded << " tiles, "
					  << now - last << " B, read " << change.readMs << " ms, replaceTiles " << change.applyMs << " ms\n";
			if (change.added != 0)
				read.push_back(change.readMs), apply.push_back(change.applyMs), zoneBytes.push_back(static_cast<double>(now - last));
			last = now;
		}
		double sum = 0, longest = 0;
		for (const double b : zoneBytes)
			sum += b, longest = std::max(longest, b);
		double readSum = 0, applySum = 0;
		for (const double r : read)
			readSum += r;
		for (const double a : apply)
			applySum += a;
		const std::size_t n = std::max<std::size_t>(1, zoneBytes.size());
		std::cout << "WINDOW zones " << nav->coveredZones().size() << ", tile bytes " << last << " (mean/zone " << sum / n << ", max " << longest << "), read mean " << readSum / n
				  << " ms p95 " << percentile(read, 0.95) << " ms, replaceTiles mean " << applySum / n << " ms p95 " << percentile(apply, 0.95)
				  << " ms, RSS " << rssBefore << " -> " << currentRssMb() << " MB (open " << opened << " s, tiles before " << bytesBefore << " B)\n";
		return 0;
	}
	const double px = kworld::kWorldMin + (at.x + 0.5) * kworld::kZoneSize, pz = kworld::kWorldMin + (at.z + 0.5) * kworld::kZoneSize;
	std::vector<kworld::ZoneCell> area;
	for (int dz = -1; dz <= 1; ++dz)
		for (int dx = -1; dx <= 1; ++dx)
			area.push_back({ at.x + dx, at.z + dz });
	nav->queueWorld(ksim::MeshNavigator::worldInterestOrder(area, {}, { { px, pz } }));
	std::thread progress([&] {
		while (nav->bakeBacklog() != 0)
		{
			const auto p = nav->worldProgress();
			std::cout << "world pass " << seconds() << " s: " << p.done << " / " << p.queued << " zones, backlog " << nav->bakeBacklog() << "\n" << std::flush;
			std::this_thread::sleep_for(std::chrono::seconds(30));
		}
	});
	nav->waitBakeIdle();
	const double total = seconds();
	progress.join();
	const auto p = nav->worldProgress();
	std::uint64_t bytes = 0, files = 0;
	std::error_code error;
#if KSIM_DEV
	const auto& stats = nav->nativeCacheStats();
	std::cout << "KEYCHECK " << stats.zoneKeys << " keys, " << stats.zoneKeySeconds << " s in zoneCacheKey (thread-summed), gather "
			  << stats.zoneGatherSeconds << " s = " << (stats.zoneKeySeconds > 0 ? 100 * stats.zoneGatherSeconds / stats.zoneKeySeconds : 0) << " %\n";
#endif
	for (const auto& entry : std::filesystem::recursive_directory_iterator(cache.dir, error))
		if (entry.is_regular_file(error))
			bytes += entry.file_size(error), ++files;
	long peakRssMb = -1;
#ifndef _WIN32
	rusage usage{};
	getrusage(RUSAGE_SELF, &usage);
	peakRssMb = usage.ru_maxrss / 1024;
#endif
	std::cout << "RESULT open " << opened << " s, world pass total " << total << " s, " << p.done << " / " << p.queued << " zones done, " << p.failed
			  << " failed, cache " << files << " files " << bytes << " B, peak RSS " << peakRssMb << " MB\n";
	return p.failed == 0 ? 0 : 1;
}
