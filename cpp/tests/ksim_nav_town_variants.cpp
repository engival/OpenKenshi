// Alt-town navmesh variants (kenshi-k16.7.572; docs/formats/NAVMESH_CACHE.md "Alt-town variants"): every zone a variant's buildings touch is baked
// once per variant into its own cache file; swapping a town puts the navigator on the variant's tile, swapping back restores the base tile; a zone that
// loads after the swap loads the version the town is in; the base zone file is not touched by any of it. A private cache dir in the build tree.
// Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "ksim/nav/navigator.hpp"
#include "knav/native.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/loadorder.hpp"
#include "test_util.hpp"
#include "test_env.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;

namespace
{
void check(bool condition, const std::string& what)
{
	test::require(condition, what);
	std::printf("ok  %s\n", what.c_str());
}

std::size_t countFiles(const std::string& dir, const std::string& prefix)
{
	std::size_t count = 0;
	std::error_code error;
	for (std::filesystem::recursive_directory_iterator it(dir, error), end; !error && it != end; it.increment(error))
		count += it->is_regular_file(error) && it->path().filename().string().rfind(prefix, 0) == 0 ? 1 : 0;
	return count;
}
}

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_nav_town_variants: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		// The ctest environment may name a shared tree (KSIM_NAV_CACHE_SHARED) that already holds the variant zone: the swap would read it
		// there and write no private zonevar_ file. This test is about the private cache, so it runs without one.
		unsetenv("KENSHI_NAV_CACHE_SHARED");
		const std::string dir = std::string(KSIM_BINARY_DIR) + "/navcache_town_variants";
		std::filesystem::remove_all(dir);
		NativeCacheOptions cache;
		cache.dir = dir;
		cache.sharedDir.clear();
		cache.worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));
		cache.keepTrees = 1;
		const auto probe = MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string&) {}, nullptr, cache);
		const std::vector<kworld::TownVariant>& all = probe->townVariants();
		check(!all.empty(), "the world has alt-town variants whose populate differs from the fresh world's");
		const kworld::TownVariant* variant = nullptr;
		for (const kworld::TownVariant& one : all)
			if (variant == nullptr && !one.zones.empty())
				variant = &one;
		check(variant != nullptr, "a variant touches at least one zone");
		std::printf("variant %s of %s, %zu zones\n", variant->sid.c_str(), variant->root.c_str(), variant->zones.size());

		const auto nav = MeshNavigator::openNative(KENSHI_DATA, variant->zones, [](const std::string&) {}, nullptr, cache);
		std::vector<std::uint64_t> baseDigests;
		for (const kworld::ZoneCell cell : variant->zones)
			baseDigests.push_back(nav->residentZoneDigest(cell));
		check(baseDigests.front() != 0, "the zones are resident on their base tiles");
		check(countFiles(dir, "zonevar_") == 0, "no variant file before the swap");
		const std::size_t baseFiles = countFiles(dir, "zone_");

		check(nav->swapTownVariant(variant->root, variant->sid), "the swap is accepted");
		std::size_t changedAt = variant->zones.size();
		for (std::size_t i = 0; i < variant->zones.size(); ++i)
			if (nav->residentZoneDigest(variant->zones[i]) != baseDigests[i])
				changedAt = i;
		check(changedAt < variant->zones.size(), "some variant zone now holds tiles that differ from the base's");
		const kworld::ZoneCell zone = variant->zones[changedAt];
		const std::uint64_t base = baseDigests[changedAt];
		const std::uint64_t swapped = nav->residentZoneDigest(zone);
		check(swapped != 0 && swapped != base, "after the swap the navigator holds the variant's tile, not the base");
		check(nav->townVersion(variant->root) == variant->sid, "the town's version is the variant");
		check(countFiles(dir, "zonevar_") >= 1, "the variant zone is its own cache file");
		check(countFiles(dir, "zone_") == baseFiles, "no base zone file was added or replaced");

		const auto later = MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string&) {}, nullptr, cache);
		check(later->swapTownVariant(variant->root, variant->sid), "a navigator swapped before the zone loads");
		later->setCoverage({zone});
		check(later->residentZoneDigest(zone) == swapped, "a zone that loads after the swap loads the variant's tile");

		check(nav->swapTownVariant(variant->root, ""), "the swap back is accepted");
		check(nav->residentZoneDigest(zone) == base, "after the swap back the navigator holds the base tile again, byte for byte");
		check(!nav->swapTownVariant("NO_SUCH_TOWN", variant->sid), "a root with no variants is refused");

		// the world bake's pass writes every variant zone: the second run finds them all
		std::size_t total = 0;
		for (const kworld::TownVariant& one : all)
			total += one.zones.size();
		const MeshNavigator::VariantBakeStats first = probe->bakeTownVariants();
		check(first.zones == total, "the variant pass covers every variant zone (" + std::to_string(total) + ")");
		const MeshNavigator::VariantBakeStats again = probe->bakeTownVariants();
		check(again.written == 0 && again.zones == total, "a second pass bakes nothing: all cached");
		std::printf("variants %zu, zone files %zu, %llu bytes\n", first.variants, first.zones, static_cast<unsigned long long>(again.bytes));
		std::filesystem::remove_all(dir);
		std::printf("PASS\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
}
