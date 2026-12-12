// ksim_navcache_bake: fills the native nav cache tree (docs/formats/NAVMESH_CACHE.md "Patch cache") for a range of world regions.
//   ksim_navcache_bake [--jobs N] [--no-image] CACHEDIR [RX0 RZ0 RX1 RZ1]      (default: the whole world, one job)
// A whole-world run writes the manifest, then the tree's resident.knimg (the build round, NAVMESH_CACHE.md); --no-image skips the image.
// --jobs N: N processes, each baking every Nth region of the range (a region's bake runs mostly on one core; an entry is written under a
// temp name of its process and renamed, so the jobs share CACHEDIR). A heavy region holds several GB: size N to the memory (kenshi-k16.7.212).
// One region per open (its 16 zones), so each zone is read from CACHEDIR or baked and written there (kenshi-k16.7.190). Prints
// every line the loader logs plus a per-region wall time; a zone that throws is reported and the run goes on (exit 1 at the end).
#include "kworld/loadorder.hpp"
#include "kworld/gamedata.hpp"
#include "knav/native_tiles.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/nav/world_fill.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <map>
#include <sstream>
#include <iostream>
#include <string>
#include <vector>

#include "tool_args.hpp"
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

int main(int argc, char** argv)
{
	tool_args(argc, argv, "ksim_navcache_bake [--jobs N] [--no-image] [CACHEDIR]", { "--jobs", "--no-image" });
	int jobs = 1;
	bool writeImage = true;
	while (argc >= 2 && std::string(argv[1]).rfind("--", 0) == 0)
	{
		if (std::string(argv[1]) == "--no-image")
		{
			writeImage = false;
			argv += 1;
			argc -= 1;
		} else if (std::string(argv[1]) == "--jobs" && argc >= 3) {
			jobs = std::max(1, std::atoi(argv[2]));
			argv += 2;
			argc -= 2;
		} else {
			break;
		}
	}
	if (argc != 2 && argc != 6)
	{
		std::cerr << "usage: ksim_navcache_bake [--jobs N] [--no-image] CACHEDIR [RX0 RZ0 RX1 RZ1]\n";
		return 2;
	}
	const int regionsPerAxis = kworld::kZoneCellsPerAxis / knav::kRegionZones;
	int range[4] = { 0, 0, regionsPerAxis - 1, regionsPerAxis - 1 };
	for (int i = 0; i < 4 && argc == 6; ++i)
		range[i] = std::atoi(argv[2 + i]);
	int job = 0;
#ifndef _WIN32
	// the children are forked before any game data is read; each prints whole lines, so the jobs' output interleaves by line
	std::vector<pid_t> children;
	for (int k = 1; k < jobs && job == 0; ++k)
	{
		const pid_t pid = fork();
		if (pid == 0)
			job = k;
		else if (pid > 0)
			children.push_back(pid);
	}
	if (job != 0)
		children.clear();
#else
	jobs = 1;
#endif
	ksim::NativeCacheOptions cache;
	cache.dir = argv[1];
	cache.sharedDir.clear();
	cache.shareGroundWindows = std::getenv("KSIM_BAKE_ONDEMAND") == nullptr; // ONDEMAND: the single-zone path, to compare its files with the world bake (kenshi-k16.15.138)
	cache.lookupName = true; // the tree a server's shared lookup finds
	cache.worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));
	cache.keepTrees = 1000;
	cache.useManifest = false; // the bake fills the tree; the manifest is written once at the end of a whole-world run (kenshi-k16.7.599.1)
	// The reference table (kenshi-k16.7.599.8): beside the tree, `<tree>.bake_reference.tsv`; each job writes its regions' wall times to `CACHEDIR/.bake_reference_part<job>`.
	std::vector<std::string> trees;
	ksim::MeshNavigator::worldCachePresent(cache, nullptr, nullptr, &trees);
	const std::string tableBase = trees.empty() ? std::string() : trees.front() + ".bake_reference.tsv";
	const std::string partBase = std::string(argv[1]) + "/.bake_reference_part"; // not "w*": opening the tree prunes the root's other trees
	std::filesystem::create_directories(argv[1]);
	std::ofstream part(tableBase.empty() ? std::string("/dev/null") : partBase + std::to_string(job), std::ios::trunc);
	int failed = 0, index = 0;
	for (int rz = range[1]; rz <= range[3]; ++rz)
		for (int rx = range[0]; rx <= range[2]; ++rx)
		{
			if (index++ % jobs != job)
				continue;
			const std::string tag = "[" + std::to_string(rx) + "," + std::to_string(rz) + "] ";
			const auto start = std::chrono::steady_clock::now();
			try
			{
				std::vector<kworld::ZoneCell> zones;
				for (int z = 0; z < knav::kRegionZones; ++z)
					for (int x = 0; x < knav::kRegionZones; ++x)
						zones.push_back({ rx * knav::kRegionZones + x, rz * knav::kRegionZones + z });
				const auto nav = ksim::MeshNavigator::openNative(KENSHI_DATA, zones,
					[&tag](const std::string& line) { std::cout << tag + line + "\n" << std::flush; }, nullptr, cache);
			} catch (const std::exception& e) {
				++failed;
				std::cout << tag + "FAILED: " + e.what() + "\n" << std::flush;
			}
			part << rx << ' ' << rz << ' ' << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << "\n" << std::flush;
			std::cout << tag + "region wall " + std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()) + " s\n" << std::flush;
		}
	// The alt-town variants (kenshi-k16.7.572): every zone a variant's buildings touch, once per variant, each job its share. Only a whole-world run.
	if (argc == 2)
	{
		try
		{
			const auto nav = ksim::MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string& line) { std::cout << "[variants] " + line + "\n" << std::flush; }, nullptr, cache);
			const auto stats = nav->bakeTownVariants(static_cast<std::size_t>(job), static_cast<std::size_t>(jobs));
			std::cout << "[variants] job " << job << ": " << stats.variants << " variants, " << stats.zones << " zone files (" << stats.written << " baked now), "
				<< stats.bytes << " bytes\n" << std::flush;
		} catch (const std::exception& e) {
			++failed;
			std::cout << "[variants] FAILED: " << e.what() << "\n" << std::flush;
		}
	}
#ifndef _WIN32
	for (const pid_t pid : children)
	{
		int status = 0;
		if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
			++failed;
	}
#endif
	part.close();
	if (job == 0 && !tableBase.empty())
	{
		ksim::WorldFillReference table;
		table.recipe = ksim::MeshNavigator::nativeCacheRecipe();
		// Entry sizes are read now, the writes having finished; a region's wall time is split over its zones by them (a zone is not timed alone).
		std::map<int, std::uint64_t> bytesOf;
		std::error_code error;
		for (std::filesystem::directory_iterator it(trees.front(), error), end; !error && it != end; it.increment(error))
		{
			int x = 0, z = 0;
			const std::string name = it->path().filename().string();
			if (name.rfind("zone_", 0) == 0 && std::sscanf(name.c_str() + 5, "%d_%d_", &x, &z) == 2)
				bytesOf[kworld::zoneIndexOf({ x, z })] += it->file_size(error);
		}
		for (int k = 0; k < jobs; ++k)
		{
			const std::string partName = partBase + std::to_string(k);
			std::ifstream in(partName);
			int rx = 0, rz = 0;
			double wall = 0;
			while (in >> rx >> rz >> wall)
			{
				std::uint64_t total = 0;
				for (int i = 0; i < knav::kRegionZones * knav::kRegionZones; ++i)
					total += bytesOf[kworld::zoneIndexOf({ rx * knav::kRegionZones + i % knav::kRegionZones, rz * knav::kRegionZones + i / knav::kRegionZones })];
				for (int i = 0; i < knav::kRegionZones * knav::kRegionZones; ++i)
				{
					const int index = kworld::zoneIndexOf({ rx * knav::kRegionZones + i % knav::kRegionZones, rz * knav::kRegionZones + i / knav::kRegionZones });
					if (bytesOf[index] == 0)
						continue;
					table.zoneSeconds[index] = std::max(wall * static_cast<double>(bytesOf[index]) / static_cast<double>(total), 0.001);
					table.zoneBytes[index] = bytesOf[index];
				}
			}
			in.close();
			std::filesystem::remove(partName, error);
		}
		error.clear();
		for (std::filesystem::recursive_directory_iterator it(trees.front(), error), end; !error && it != end; it.increment(error))
			if (it->is_regular_file(error))
				table.treeBytes += it->file_size(error);
		const std::string what = argc == 2 ? "whole world" : "regions " + std::to_string(range[0]) + "," + std::to_string(range[1]) + " to " + std::to_string(range[2]) + "," + std::to_string(range[3]);
		if (ksim::writeWorldFillReference(tableBase, table, "written by ksim_navcache_bake (" + what + ", " + std::to_string(jobs) + " job(s)); copy with tools/navcache_reference.sh. Seconds are per-region wall time split over its zones by entry size: bake from a COLD tree."))
			std::cout << "[reference] " << table.zoneSeconds.size() << " zones, " << table.treeBytes << " bytes -> " << tableBase << "\n" << std::flush;
		else
			std::cout << "[reference] cannot write " << tableBase << "\n" << std::flush;
	}
	// The tree's manifest (NAVMESH_CACHE.md "Manifest"): one key over the bake's inputs and every zone's key, so a server start checks one key.
	if (argc == 2 && job == 0 && failed == 0)
	{
		try
		{
			const auto nav = ksim::MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string& line) { std::cout << "[manifest] " + line + "\n" << std::flush; }, nullptr, cache);
			const auto start = std::chrono::steady_clock::now();
			if (!nav->writeManifest(ksim::MeshNavigator::worldZones(), 8))
				++failed;
			std::cout << "[manifest] " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s\n" << std::flush;
		} catch (const std::exception& e) {
			++failed;
			std::cout << "[manifest] FAILED: " << e.what() << "\n" << std::flush;
		}
		// The image (NAVMESH_CACHE.md "The build round"): a resident base load of the tree just baked, written beside the manifest.
		if (writeImage && failed == 0)
		{
			try
			{
				const auto start = std::chrono::steady_clock::now();
				if (!ksim::MeshNavigator::bakeImage(KENSHI_DATA, cache, ksim::MeshNavigator::worldZones(), [](const std::string& line) { std::cout << "[image] " + line + "\n" << std::flush; }))
					++failed;
				std::cout << "[image] " << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s\n" << std::flush;
			} catch (const std::exception& e) {
				++failed;
				std::cout << "[image] FAILED: " << e.what() << "\n" << std::flush;
			}
		}
	}
	return failed != 0 ? 1 : 0;
}
