// The navmesh image in the start flow (kenshi-k16.7.622; docs/formats/NAVMESH_CACHE.md "Linked navmesh image" "Edits after the load", "Key and invalidation"): on a forced small zone
// set the first start loads classically and writes resident.knimg, the second maps it and holds, per zone, the same tiles byte for byte; a zone whose
// manifest key moved loads as an edit; a save's plan (a stood building, a town version) runs after the base and gives ksim_nav_load_plan's tiles whether the
// base came from the image or from the load that wrote it; a truncated, zero-headed or bit-flipped image falls back (or is deleted by the background digest)
// and is rewritten. Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "ksim/core/simulation.hpp"
#include "ksim/core/command.hpp"
#include "ksim/dev/nav_zone_set.hpp"
#include "ksim/nav/nav_manifest.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "knav/native.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "build_altitude.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif
#ifndef KSIM_BINARY_DIR
#error KSIM_BINARY_DIR must be defined
#endif

using namespace ksim;
namespace fs = std::filesystem;

namespace
{
void check(bool condition, const std::string& what)
{
	test::require(condition, what);
	std::printf("ok  %s\n", what.c_str());
}

struct Lines
{
	std::vector<std::string> all;
	bool saw(const std::string& text) const
	{
		for (const std::string& line : all)
			if (line.find(text) != std::string::npos)
				return true;
		return false;
	}
};

NativeCacheOptions options(const std::string& dir, std::uint64_t worldKey)
{
	NativeCacheOptions cache;
	cache.dir = dir;
	cache.sharedDir.clear();
	cache.worldKey = worldKey;
	cache.keepTrees = 1000;
	cache.imageAnyZones = true; // a forced small zone set: the keys are computed, the manifest is not needed
	return cache;
}

std::shared_ptr<MeshNavigator> open(const NativeCacheOptions& cache, Lines& lines, const kdata::GameData* data = nullptr)
{
	return MeshNavigator::openNative(KENSHI_DATA, {}, [&lines](const std::string& line) { lines.all.push_back(line); }, data, cache);
}

std::vector<std::uint64_t> digests(const MeshNavigator& nav, const std::vector<kworld::ZoneCell>& zones)
{
	std::vector<std::uint64_t> out;
	for (const kworld::ZoneCell zone : zones)
		out.push_back(nav.residentZoneDigest(zone));
	return out;
}

// The mesh's shape, blind to link order: each tile's coordinates, counts and vertices (a replaced tile re-links, its links come in another order).
std::uint64_t shape(const MeshNavigator& nav)
{
	std::uint64_t hash = 14695981039346656037ull;
	const auto mix = [&hash](const void* bytes, std::size_t size)
	{
		for (std::size_t i = 0; i < size; ++i)
			hash = (hash ^ static_cast<const std::uint8_t*>(bytes)[i]) * 1099511628211ull;
	};
	nav.mesh().forEachTile([&](const knav::TileView& tile)
	{
		dtMeshHeader header;
		std::memcpy(&header, tile.data.data(), sizeof header);
		const int counts[4] = { tile.x, tile.z, header.polyCount, header.vertCount };
		mix(counts, sizeof counts);
		mix(tile.data.data() + sizeof header, static_cast<std::size_t>(header.vertCount) * 3 * sizeof(float));
	});
	return hash;
}

std::string slurp(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), {});
}

void spit(const std::string& path, const std::string& bytes)
{
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// The first tile block of the image: Detour's header magic past the container's first section (a block is 8-byte aligned in DATA).
std::size_t firstTile(const std::string& bytes)
{
	const int magic = DT_NAVMESH_MAGIC;
	for (std::size_t at = 64 * 1024; at + 4 <= bytes.size(); at += 8)
		if (std::memcmp(bytes.data() + at, &magic, 4) == 0)
			return at;
	return std::string::npos;
}

constexpr std::size_t dtAlign4(std::size_t size) { return (size + 3) & ~static_cast<std::size_t>(3); }
}

int main()
{
	try
	{
		if (!fs::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_nav_image_start: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const std::string root = std::string(KSIM_BINARY_DIR) + "/navimage_start";
		fs::remove_all(root);
		const std::uint64_t worldKey = 0x622;
		const auto zoneSet = dev::namedZoneSet("20,32,21,32");
		test::require(zoneSet.has_value(), "the zone set");
		const std::vector<kworld::ZoneCell> zones = *zoneSet;

		// 1. The first start loads classically and writes the image; the second maps it.
		const std::string dir = root + "/cache";
		std::vector<std::uint64_t> classic;
		std::string tree, imageFile;
		std::size_t classicTiles = 0, classicPolys = 0;
		std::uint64_t classicShape = 0;
		{
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			nav->makeResident(zones);
			tree = nav->nativeCacheDir();
			imageFile = tree + "/resident.knimg";
			check(nav->imageStart().tried && !nav->imageStart().used && nav->imageStart().written, "the first start loads classically and writes the image");
			check(fs::is_regular_file(imageFile) && !fs::exists(imageFile + ".tmp"), "the image is in the private tree");
			check(lines.saw("nav image: written"), "the write is logged");
			classic = digests(*nav, zones);
			classicShape = shape(*nav);
			classicTiles = nav->mesh().tileCount();
			classicPolys = nav->mesh().polyCount();
			check(classicTiles > 0 && classic[0] != 0 && classic[1] != 0, "both zones have tiles");
		}
		std::string imageBytes = slurp(imageFile);
		{
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			nav->makeResident(zones);
			const auto& start = nav->imageStart();
			check(start.used && !start.written && start.editZones == 0, "the second start uses the image with no edit (" + std::to_string(start.restoreMs) + " ms)");
			check(nav->nativeCacheStats().zoneHits == 0 && nav->nativeCacheStats().zoneMisses == 0, "no zone entry was read");
			check(lines.saw("restored in") && lines.saw("from the nav image"), "the log lines");
			check(nav->mesh().image() != nullptr, "the mesh is over the image");
			check(digests(*nav, zones) == classic, "equal per-zone mesh digests");
			check(nav->mesh().tileCount() == classicTiles && nav->mesh().polyCount() == classicPolys, "equal tile and polygon counts");
			check(nav->residentLoad().zones == zones.size(), "the resident load counts the zones");
			nav->startRecheck(zones);
			nav->waitRecheck();
			check(nav->imageDigestOk() && lines.saw("digest ok"), "the background digest check passes");
		}
		check(slurp(imageFile) == imageBytes, "the image file is unchanged by a start");
		{
			NativeCacheOptions read = options(dir, worldKey);
			read.image = NavImageMode::Read;
			Lines lines;
			const auto nav = open(read, lines);
			nav->makeResident(zones);
			check(nav->imageStart().used && digests(*nav, zones) == classic, "--nav-image read gives the same mesh");
		}
		{
			NativeCacheOptions off = options(dir, worldKey);
			off.image = NavImageMode::Off;
			Lines lines;
			const auto nav = open(off, lines);
			nav->makeResident(zones);
			check(!nav->imageStart().tried && nav->mesh().image() == nullptr && digests(*nav, zones) == classic, "--nav-image off is the classic load, the same mesh");
			check(slurp(imageFile) == imageBytes, "off leaves the image alone");
		}

		// 1b. The bake's build round (ksim_navcache_bake): an empty tree, bakeImage leaves an image that a start accepts with no rewrite.
		{
			Lines lines;
			MeshNavigator::ImageStart start;
			NativeCacheOptions bake = options(root + "/bake", worldKey);
			check(MeshNavigator::bakeImage(KENSHI_DATA, bake, zones, [&lines](const std::string& line) { lines.all.push_back(line); }, &start) && start.written, "the build round writes the image");
			const auto nav = open(bake, lines);
			const std::string baked = nav->nativeCacheDir() + "/resident.knimg";
			const std::string before = slurp(baked);
			check(!before.empty(), "the baked tree holds resident.knimg");
			nav->makeResident(zones);
			check(nav->imageStart().used && !nav->imageStart().written && nav->imageStart().editZones == 0, "a start accepts the baked image with no rewrite");
			check(slurp(baked) == before && digests(*nav, zones) == classic, "the image is unchanged and the mesh equals the classic load");
			MeshNavigator::ImageStart again;
			check(MeshNavigator::bakeImage(KENSHI_DATA, bake, zones, nullptr, &again) && again.used && !again.written, "a second build round accepts the image already there");
		}

		// 2. A changed zone key is an edit: the manifest of the small set, one key moved.
		{
			Lines lines;
			const auto writer = open(options(dir, worldKey), lines);
			check(writer->writeManifest(zones), "a manifest for the small set");
		}
		const std::string manifestFile = tree + "/manifest.knm";
		auto manifest = readNavManifest(manifestFile);
		test::require(manifest.has_value(), "the manifest reads back");
		const int moved = kworld::zoneIndexOf(zones[1]);
		const std::uint64_t realKey = manifest->zones[static_cast<std::size_t>(moved)];
		manifest->zones[static_cast<std::size_t>(moved)] = realKey ^ 0x5a5a;
		check(writeNavManifest(manifestFile, *manifest), "one zone key moved in the manifest");
		{
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			check(nav->manifestState() == MeshNavigator::ManifestState::Trusted, "the edited manifest is trusted");
			nav->makeResident(zones);
			const auto& start = nav->imageStart();
			check(start.used && start.editZones == 1, "the image is used and the zone whose key moved loads as an edit");
			check(nav->nativeCacheStats().zoneHits + nav->nativeCacheStats().zoneMisses == 1, "one zone went through the cache");
			check(lines.saw("1 of 2 zone keys differ"), "the count is logged");
			check(shape(*nav) == classicShape, "the edit's zone is the same shape (the data did not change; its links are re-made)");
			check(nav->mesh().tileCount() == classicTiles && nav->mesh().polyCount() == classicPolys, "equal counts after the edit");
		}
		manifest->zones[static_cast<std::size_t>(moved)] = realKey;
		writeNavManifest(manifestFile, *manifest);

		// 3. A damaged image falls back and is rewritten.
		{
			spit(imageFile, imageBytes.substr(0, imageBytes.size() / 2));
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			nav->makeResident(zones);
			check(!nav->imageStart().used && nav->imageStart().written && digests(*nav, zones) == classic, "a truncated image falls back to the classic load and is rewritten");
			check(lines.saw("nav image: ") && fs::file_size(imageFile) == imageBytes.size(), "the refusal is logged and the new file is whole");
		}
		{
			std::string zeroed = imageBytes;
			const std::size_t tile = firstTile(zeroed);
			test::require(tile != std::string::npos, "a tile header in the image");
			std::memset(zeroed.data() + tile, 0, 4);
			spit(imageFile, zeroed);
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			nav->makeResident(zones);
			check(!nav->imageStart().used && nav->imageStart().written && digests(*nav, zones) == classic, "a zeroed tile header falls back and the image is rewritten");
			check(lines.saw("restore refused"), "the restore's refusal is logged");
		}
		{
			std::string flipped = imageBytes;
			const std::size_t tile = firstTile(flipped);
			flipped[tile + dtAlign4(sizeof(dtMeshHeader))] ^= 0x40; // a vertex: every check of the restore passes, the digest does not
			spit(imageFile, flipped);
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			nav->makeResident(zones);
			check(nav->imageStart().used, "a flipped vertex passes the restore's checks");
			nav->startRecheck(zones);
			nav->waitRecheck();
			check(!nav->imageDigestOk() && lines.saw("DAMAGED") && !fs::exists(imageFile), "the background digest finds it and deletes the image");
		}
		{
			Lines lines;
			const auto nav = open(options(dir, worldKey), lines);
			nav->makeResident(zones);
			check(!nav->imageStart().used && nav->imageStart().written && fs::is_regular_file(imageFile), "the next start loads classically and writes a good one");
		}

		// 4. A plan on the base: the same tiles as ksim_nav_load_plan's old path (base, stand, swap), whether the base is the image's or the writer's.
		{
			const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, {});
			SpawnOptions spawn;
			spawn.seed = 1;
			const double bx = 29990.818, bz = -83488.695;
			const kworld::ZoneCell home = kworld::zoneCellOf(bx, bz);
			const std::string save = root + "/plan.ksav";
			Simulation game = Simulation::newGame(KENSHI_DATA, order, spawn);
			const auto gameData = game.gameData();
			game.setGameData(gameData);
			const kdata::Record* faction = nullptr;
			for (const kdata::Record* record : gameData->byType(kworld::itemTypeByName("FACTION")))
				if (record->name == "Nameless")
					faction = record;
			test::require(faction != nullptr, "the Nameless faction record");
			game.createPlayerFaction(faction->stringID);
			game.enableNavigation(MeshNavigator::openNative(KENSHI_DATA, {home}, {}, gameData.get(), NativeCacheOptions{}));
			BuildOrder build;
			for (const std::string& sid : game.unlockedBuildings(game.completedResearch()))
			{
				const kdata::Record* record = gameData->find(sid);
				if (record != nullptr && record->findRefs("doors") != nullptr && !record->findRefs("doors")->entries.empty())
				{
					build.record = sid;
					break;
				}
			}
			test::require(!build.record.empty(), "an unlocked building with doors");
			build.x = bx;
			build.z = bz;
			build.y = game.groundHeight(bx, bz).value_or(0.0);
			test::require(test::settleBuildAltitude(game, build).empty(), "the order is placeable at an altitude inside the window");
			game.enqueue(Command::buildPlace(build));
			game.run(3);
			game.saveGame(save);
			MeshNavigator::GamePlan plan = Simulation::gamePlanOfSave(save, *gameData, game.world().loadOrder());
			check(plan.placed.size() == 1, "the plan read from the save holds the player building");

			const std::string planDir = root + "/plancache";
			Lines quiet;
			NativeCacheOptions planOptions = options(planDir, worldKey);
			const auto probe = open(planOptions, quiet, gameData.get());
			const kworld::TownVariant* variant = nullptr;
			for (const kworld::TownVariant& one : probe->townVariants())
			{
				bool near = false;
				for (const kworld::ZoneCell zone : one.zones)
					near = near || (std::abs(zone.x - home.x) <= 1 && std::abs(zone.z - home.z) <= 1);
				if (variant == nullptr && !one.zones.empty() && !near)
					variant = &one;
			}
			check(variant != nullptr, "a variant town with zones away from the building");
			plan.townVersions[variant->root] = variant->sid;
			std::set<int> wanted;
			for (int dz = -1; dz <= 1; ++dz)
				for (int dx = -1; dx <= 1; ++dx)
					wanted.insert(kworld::zoneIndexOf({home.x + dx, home.z + dz}));
			for (const kworld::ZoneCell zone : variant->zones)
				wanted.insert(kworld::zoneIndexOf(zone));
			std::vector<kworld::ZoneCell> planZones;
			for (const int index : wanted)
				planZones.push_back(kworld::zoneCellOfIndex(index));

			// The old path, with no image in play (this also fills the cache).
			NativeCacheOptions offOptions = planOptions;
			offOptions.image = NavImageMode::Off;
			const auto old = open(offOptions, quiet, gameData.get());
			old->makeResident(planZones);
			old->standBuildings(plan.placed);
			old->swapTownVariant(variant->root, variant->sid);
			check(old->stoodBuildings() > 0, "the old path stood the building");
			const std::vector<std::uint64_t> expected = digests(*old, planZones);

			// The plan with the writing start: base, image, then the plan's edits.
			{
				Lines lines;
				const auto writer = open(planOptions, lines, gameData.get());
				writer->planGame(plan);
				writer->makeResident(planZones);
				check(writer->imageStart().written && !writer->imageStart().used, "the planned start with no image loads the base classically and writes it");
				check(writer->stoodBuildings() > 0 && writer->townVersion(variant->root) == variant->sid, "the plan stood the building and swapped the version");
				check(digests(*writer, planZones) == expected, "the writing start's tiles equal ksim_nav_load_plan's old path");
				writer->standBuildings(plan.placed);
				check(writer->stoodBuildings() == old->stoodBuildings(), "the later stand added nothing");
			}
			// The plan on the mapped base.
			{
				Lines lines;
				const auto mapped = open(planOptions, lines, gameData.get());
				mapped->planGame(plan);
				mapped->makeResident(planZones);
				check(mapped->imageStart().used && mapped->imageStart().editZones == 0, "the planned start maps the image");
				check(mapped->stoodBuildings() > 0 && mapped->townVersion(variant->root) == variant->sid, "the plan stood the building and swapped the version on the base");
				check(digests(*mapped, planZones) == expected, "the mapped start's tiles equal ksim_nav_load_plan's old path");
				check(mapped->mesh().polyCount() == old->mesh().polyCount() && mapped->mesh().tileCount() == old->mesh().tileCount(), "the same tile and polygon counts");
				mapped->standBuildings(plan.placed);
				check(mapped->swapTownVariant(variant->root, variant->sid), "the swap after the load does nothing");
				check(mapped->stoodBuildings() == old->stoodBuildings(), "the restand added nothing");
			}
			fs::remove(save);
			fs::remove(save + ".knavz");
		}
		fs::remove_all(root);
		std::printf("PASS\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_nav_image_start: " << e.what() << "\n";
		return 1;
	}
}
