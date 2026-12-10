// The nav cache's whole-tree manifest (kenshi-k16.7.599.1; docs/formats/NAVMESH_CACHE.md "Manifest"):
//  1. the key, on a fake data dir: stable across a copy (other mtimes), moved by a changed data file, a changed model file, the recipe and the world key;
//     the file round trips;
//  2. on the real data (exit 77 without it), one zone: no manifest loads as before; a written one is trusted and the zone loads from the cache; a
//     changed key falls back; a planted stale zone is found by the background check, rebaked, and swapped in at the next tick.
#include "ksim/nav/nav_manifest.hpp"
#include "ksim/nav/navigator.hpp"

#include "knav/native.hpp"

#include "test_util.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace fs = std::filesystem;

namespace {

void put(const fs::path& path, const std::string& text)
{
	fs::create_directories(path.parent_path());
	std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

void keyUnit(const fs::path& scratch)
{
	const fs::path data = scratch / "data";
	put(data / "newland/leveldata/a.zone", "zone a");
	put(data / "newland/leveldata/Newwworld/b.zone", "zone b");
	put(data / "newland/land/fullmap.tif", "heights");
	put(data / "newland/land/biomemap.png", "biomes");
	put(data / "newland/land/features.dat", "features");
	put(data / "newland/land/navtiles/seeds.def", "seeds");
	put(data / "buildings/wall.mesh", "wall v1");
	const std::vector<std::string> models{ "buildings/wall.mesh" };
	const std::uint64_t base = ksim::navManifestKey(data.string(), 7, 0x1234, models);
	test::require(base == ksim::navManifestKey(data.string(), 7, 0x1234, models), "the key is not repeatable");
	fs::last_write_time(data / "buildings/wall.mesh", fs::file_time_type::clock::now() + std::chrono::hours(5));
	test::require(base == ksim::navManifestKey(data.string(), 7, 0x1234, models), "a changed mtime moved the key");
	test::require(base != ksim::navManifestKey(data.string(), 8, 0x1234, models), "the recipe is not in the key");
	test::require(base != ksim::navManifestKey(data.string(), 7, 0x1235, models), "the world key is not in the key");
	test::require(base != ksim::navManifestKey(data.string(), 7, 0x1234, {}), "the model list is not in the key");
	for (const char* changed : { "newland/leveldata/Newwworld/b.zone", "newland/land/fullmap.tif", "newland/land/biomemap.png", "newland/land/features.dat",
		"newland/land/navtiles/seeds.def", "buildings/wall.mesh" })
	{
		const std::string was = [&] { std::ifstream in(data / changed, std::ios::binary); return std::string(std::istreambuf_iterator<char>(in), {}); }();
		put(data / changed, was + "x");
		test::require(base != ksim::navManifestKey(data.string(), 7, 0x1234, models), std::string("a changed ") + changed + " left the key");
		put(data / changed, was);
		test::require(base == ksim::navManifestKey(data.string(), 7, 0x1234, models), std::string("restoring ") + changed + " did not restore the key");
	}
	put(data / "newland/leveldata/c.zone", "a new zone file");
	test::require(base != ksim::navManifestKey(data.string(), 7, 0x1234, models), "a new zone file left the key");
	ksim::NavManifest manifest;
	manifest.key = base;
	manifest.models = models;
	manifest.zones.assign(4096, 0);
	manifest.zones[5] = 0xfeedfaceull;
	test::require(ksim::writeNavManifest((scratch / "m.knm").string(), manifest), "cannot write the manifest");
	const auto back = ksim::readNavManifest((scratch / "m.knm").string());
	test::require(back && back->key == base && back->models == models && back->zones == manifest.zones, "the manifest did not round trip");
	test::require(!ksim::readNavManifest((scratch / "none.knm").string()), "a missing manifest read");
	put(scratch / "bad.knm", "not a manifest");
	test::require(!ksim::readNavManifest((scratch / "bad.knm").string()), "a bad manifest read");
}

std::shared_ptr<ksim::MeshNavigator> open(const std::string& dir, std::vector<std::string>* lines, bool manifest = true)
{
	ksim::NativeCacheOptions cache;
	cache.dir = dir;
	cache.worldKey = 0x599;
	cache.keepTrees = 1000;
	cache.useManifest = manifest;
	return ksim::MeshNavigator::openNative(KENSHI_DATA, {}, [lines](const std::string& line) { lines->push_back(line); }, nullptr, cache);
}

bool saw(const std::vector<std::string>& lines, const std::string& text)
{
	for (const std::string& line : lines)
		if (line.find(text) != std::string::npos)
			return true;
	return false;
}

void realData(const fs::path& scratch)
{
	const kworld::ZoneCell hub{ 20, 32 };
	const std::vector<kworld::ZoneCell> zones{ hub };
	const std::string dir = (scratch / "cache").string();
	std::vector<std::string> lines;
	std::string tree, manifestFile;
	{
		const auto nav = open(dir, &lines);
		test::require(nav->manifestState() == ksim::MeshNavigator::ManifestState::Missing, "a tree with no manifest is not Missing");
		nav->makeResident(zones); // baked and written: the per-zone path
		test::require(nav->nativeCacheStats().zoneMisses == 1, "the first load did not bake");
		tree = nav->nativeCacheDir();
		manifestFile = tree + "/manifest.knm";
		test::require(!fs::exists(manifestFile), "a partial resident load wrote a manifest");
		test::require(nav->writeManifest(zones), "the manifest was not written");
		test::require(fs::exists(manifestFile), "no manifest file");
	}
	{
		lines.clear();
		const auto nav = open(dir, &lines);
		test::require(nav->manifestState() == ksim::MeshNavigator::ManifestState::Trusted, "the written manifest is not trusted");
		nav->makeResident(zones);
		test::require(nav->nativeCacheStats().zoneHits == 1 && nav->nativeCacheStats().zoneMisses == 0, "a trusted load did not read the cache");
		nav->startRecheck(zones);
		nav->waitRecheck();
		const auto stats = nav->recheckStats();
		test::require(stats.done && stats.checked == 1 && stats.stale == 0, "a clean tree's recheck found a stale zone");
	}
	{
		// a changed key (the data moved): the manifest is missed and the zone key is computed
		auto manifest = ksim::readNavManifest(manifestFile);
		test::require(manifest.has_value(), "cannot read back");
		const ksim::NavManifest good = *manifest;
		manifest->key ^= 1;
		test::require(ksim::writeNavManifest(manifestFile, *manifest), "cannot rewrite");
		lines.clear();
		const auto nav = open(dir, &lines);
		test::require(nav->manifestState() == ksim::MeshNavigator::ManifestState::Mismatch, "a changed key was trusted");
		nav->makeResident(zones);
		test::require(nav->nativeCacheStats().zoneHits == 1, "the fallback did not find the entry by its computed key");
		nav->startRecheck(zones); // not trusted: nothing runs
		test::require(!nav->recheckStats().done, "the recheck ran on a mismatched manifest");
		// the stale zone: the manifest holds another key for the zone, whose entry file is a copy of the real one
		const std::size_t index = static_cast<std::size_t>(kworld::zoneIndexOf(hub));
		const std::uint64_t real = good.zones[index];
		char name[64];
		std::snprintf(name, sizeof name, "zone_%d_%d_%016llx.knav", hub.x, hub.z, static_cast<unsigned long long>(real));
		ksim::NavManifest planted = good;
		planted.zones[index] = real ^ 0x5a5a;
		std::snprintf(name, sizeof name, "zone_%d_%d_%016llx.knav", hub.x, hub.z, static_cast<unsigned long long>(planted.zones[index]));
		fs::copy_file(tree + "/zone_" + std::to_string(hub.x) + "_" + std::to_string(hub.z) + "_" + [&] { char k[20]; std::snprintf(k, sizeof k, "%016llx", static_cast<unsigned long long>(real)); return std::string(k); }() + ".knav",
			tree + "/" + name);
		test::require(ksim::writeNavManifest(manifestFile, planted), "cannot plant");
	}
	{
		lines.clear();
		const auto nav = open(dir, &lines);
		test::require(nav->manifestState() == ksim::MeshNavigator::ManifestState::Trusted, "the planted manifest is not trusted");
		nav->makeResident(zones);
		const std::size_t before = nav->mesh().tiles().size();
		test::require(before != 0, "the planted zone loaded no tiles");
		nav->startRecheck(zones);
		nav->waitRecheck();
		const auto stats = nav->recheckStats();
		test::require(stats.done && stats.stale == 1, "the background check did not find the planted stale zone");
		test::require(saw(lines, "key moved"), "the stale zone was not logged");
		const std::uint64_t epoch = nav->tileEpoch();
		nav->applyRecheckSwaps();
		test::require(nav->tileEpoch() == epoch + 1, "the rebaked zone was not swapped in");
		test::require(nav->mesh().tiles().size() == before, "the swap changed the tile count");
		const auto rewritten = ksim::readNavManifest(manifestFile);
		test::require(rewritten.has_value() && rewritten->zones[static_cast<std::size_t>(kworld::zoneIndexOf(hub))] != 0, "the manifest was not rewritten after the rebake");
	}
	{
		lines.clear();
		const auto nav = open(dir, &lines);
		test::require(nav->manifestState() == ksim::MeshNavigator::ManifestState::Trusted, "the rewritten manifest is not trusted");
		nav->makeResident(zones);
		nav->startRecheck(zones);
		nav->waitRecheck();
		test::require(nav->recheckStats().stale == 0, "the rewritten manifest still has a stale zone");
	}
}

} // namespace

int main()
{
	const fs::path scratch = fs::current_path() / "ksim_nav_manifest_scratch";
	try
	{
		fs::remove_all(scratch);
		keyUnit(scratch);
		if (!fs::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			fs::remove_all(scratch);
			std::cerr << "ksim_nav_manifest: key checks passed; SKIPPED the real-data part: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		realData(scratch);
		fs::remove_all(scratch);
		return 0;
	} catch (const std::exception& e) {
		fs::remove_all(scratch);
		std::cerr << "ksim_nav_manifest: FAILED: " << e.what() << "\n";
		return 1;
	}
}
