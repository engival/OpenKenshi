// ksim_nav_image_probe: one whole-world navmesh image write and restore on the shared nav cache (kenshi-k16.7.629).
// Loads the world mesh resident, writes the image to <dir>/resident.knimg, then opens it copy-on-write, restores a mesh and the route sets and
// verifies the digest. Prints sizes and times. Writes only into <dir>.
//
//   ksim_nav_image_probe <dir>
//   ksim_nav_image_probe --edit    the edit path on the mapped whole-world start (kenshi-k16.7.637): replaceTiles of one zone, a stood building,
//                                  the first routeFrom after each, and a whole RouteSets build for the before figure. Writes nothing but the cache's image.

#include "ksim/nav/navigator.hpp"

#include "knav/nav_image.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <cstdint>
#include <iostream>
#include <map>
#include <unordered_map>
#include <vector>
#include <string>
#include "tool_args.hpp"

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

double since(std::chrono::steady_clock::time_point from)
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
}

} // namespace


// 3000 findPath queries between points of the Hub's neighbourhood (a fixed tile window, a fixed pseudo-random walk), timed; the checksum of the
// found lengths says the meshes agree.
void routeBench(const char* label, const knav::NavMesh& mesh)
{
	const knav::NavConfig& config = mesh.config();
	const knav::NavQuery query(mesh, 8192);
	std::uint64_t state = 0x9e3779b97f4a7c15ull;
	const auto next = [&state](float range) { state = state * 6364136223846793005ull + 1442695040888963407ull; return static_cast<float>((state >> 33) % 100000) / 100000.0f * range; };
	int found = 0, tried = 0;
	double sum = 0.0;
	// start points: every 400th tile of the world
	const auto t0 = std::chrono::steady_clock::now();
	std::vector<knav::Point> seeds;
	int step = 0;
	mesh.forEachTile([&](const knav::TileView& tile)
	{
		if (++step % 400 == 0)
			seeds.push_back({ static_cast<float>(config.originX + (tile.x + 0.5) * config.tileSize), 0.0f, static_cast<float>(config.originZ + (tile.z + 0.5) * config.tileSize) });
	});
	const double seedSeconds = since(t0);
	const auto t1 = std::chrono::steady_clock::now();
	for (int i = 0; i < 3000; ++i)
	{
		const knav::Point& a = seeds[static_cast<std::size_t>(next(static_cast<float>(seeds.size())))];
		knav::Point from, to;
		const knav::Point half{ 128.0f, 2000.0f, 128.0f };
		if (!query.nearestPoint(a, half, from))
			continue;
		const knav::Point goal{ a[0] + next(1200.0f) - 600.0f, 0.0f, a[2] + next(1200.0f) - 600.0f };
		if (!query.nearestPoint(goal, half, to))
			continue;
		++tried;
		const knav::PathResult result = query.findPath(from, to, half);
		if (result.found)
		{
			++found;
			sum += result.length;
		}
	}
	std::printf("route_bench\t%s\tqueries %d\tfound %d\tlength_sum %.1f\tseconds %.3f\t(seed walk %.2f s)\n", label, tried, found, sum, since(t1), seedSeconds);
}

// The edit path of a running world, timed on the image start (the mapped mesh, the restored route sets).
int editProbe()
{
	using namespace ksim;
	const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
	NativeCacheOptions cache;
	cache.worldKey = kworld::dataHash(order);
	cache.lookupName = true;
	const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string& line) { std::cerr << line << "\n"; }, nullptr, cache);
	auto t0 = std::chrono::steady_clock::now();
	nav->makeResident(MeshNavigator::worldZones());
	const MeshNavigator::ImageStart& start = nav->imageStart();
	std::printf("start_s\t%.2f\timage_used\t%d\twritten\t%d\trestore_ms\t%.0f\ttiles\t%zu\n", since(t0), start.used ? 1 : 0, start.written ? 1 : 0, start.restoreMs, nav->mesh().tileCount());
	const knav::NavMesh& mesh = nav->mesh();
	const knav::NavConfig& config = mesh.config();
	const auto sets = [&](const char* label) { std::printf("sets\t%s\tupdates %u\tfallbacks %u\n", label, nav->routeSets().updates(), nav->routeSets().fallbacks()); };
	const auto route = [&](const char* label, double x, double y, double z)
	{
		const auto t = std::chrono::steady_clock::now();
		const Route r = nav->routeFrom({x - 80.0, y, z}, x + 80.0, z, y);
		std::printf("route\t%s\tfound %d\tpoints %zu\tms %.2f\n", label, r.found ? 1 : 0, r.points.size(), since(t) * 1000.0);
		sets(label);
	};

	kworld::PlacedInstance placed; // the Storm House at the Longhouse pose of knav_stand_deferred
	placed.instanceID = "save/longhouse";
	placed.buildingID = "4028-TwoStorey.mod";
	placed.x = 29990.818;
	placed.y = 1016.181;
	placed.z = -83488.695;
	placed.qw = 0.5578;
	placed.qx = -0.0169;
	placed.qy = 0.8295;
	placed.qz = -0.0214;
	const kworld::ZoneCell standZone = kworld::zoneCellOf(placed.x, placed.z);
	route("first", placed.x, placed.y, placed.z);
	route("second", placed.x, placed.y, placed.z);

	// (a) replaceTiles of the zone with the busiest tile count, with its own tiles (the mesh work of a rebake; the bake itself is not in it)
	std::map<int, std::vector<knav::TileCoord>> byZone;
	mesh.forEachTile([&](const knav::TileView& tile)
	{
		byZone[kworld::zoneIndexOf(kworld::zoneCellOf(config.originX + (tile.x + 0.5) * config.tileSize, config.originZ + (tile.z + 0.5) * config.tileSize))].push_back({ tile.x, tile.z });
	});
	int busiest = byZone.begin()->first;
	for (const auto& [index, tiles] : byZone)
		if (tiles.size() > byZone[busiest].size())
			busiest = index;
	for (const int index : { busiest, kworld::zoneIndexOf(standZone) })
	{
		const std::vector<knav::TileCoord>& removed = byZone[index];
		std::vector<knav::BakedTile> added;
		for (const knav::TileCoord& c : removed)
			if (const auto view = mesh.tileView(c.x, c.z))
				added.push_back(view->copy());
		const kworld::ZoneCell zone = kworld::zoneCellOfIndex(index);
		t0 = std::chrono::steady_clock::now();
		nav->replaceTiles(removed, std::move(added));
		std::printf("replaceTiles\tzone %d,%d\ttiles %zu\tms %.1f\n", zone.x, zone.z, removed.size(), since(t0) * 1000.0);
		const kworld::ZoneCell at = index == busiest ? zone : standZone;
		const double cx = (at.x + 0.5) * 1000.0, cz = (at.z + 0.5) * 1000.0; // only a probe point: the route may be off-mesh, its time still counts
		route(index == busiest ? "after_replace_busiest" : "after_replace_stand_zone", index == busiest ? cx : placed.x, placed.y, index == busiest ? cz : placed.z);
	}

	// (b) a stood building: the bake and the replace, then the first route
	std::size_t navTiles = 0;
	t0 = std::chrono::steady_clock::now();
	const bool stood = nav->standBuilding(placed, &navTiles);
	std::printf("standBuilding\tok %d\ttiles %zu\tms %.1f\n", stood ? 1 : 0, navTiles, since(t0) * 1000.0);
	route("after_stand", placed.x, placed.y, placed.z);
	route("after_stand_second", placed.x, placed.y, placed.z);

	// (c) the before figure: a whole RouteSets build on the edited mesh, what the first route paid before k16.7.631
	knav::RouteSets whole;
	t0 = std::chrono::steady_clock::now();
	whole.build(mesh);
	std::printf("whole_sets_build_ms\t%.0f\tupdates %u\tfallbacks %u\n", since(t0) * 1000.0, whole.updates(), whole.fallbacks());
	// the live (updated) partition against the whole build: same grouping of polygons, by order of first appearance
	const auto grouping = [](const knav::RouteSets& built)
	{
		std::unordered_map<std::uint32_t, std::uint32_t> canon;
		std::vector<std::uint32_t> ids;
		built.components()->forEach([&](int, int, int, std::uint32_t label)
		{
			ids.push_back(label == knav::PolyComponents::kNone ? label : canon.emplace(label, static_cast<std::uint32_t>(canon.size())).first->second);
		});
		return ids;
	};
	std::printf("partition_equals_whole\t%d\n", grouping(nav->routeSets()) == grouping(whole) ? 1 : 0);
	return stood ? 0 : 1;
}

int main(int argc, char** argv)
{
	if (argc == 2 && std::string(argv[1]) == "--edit")
	{
		try { return editProbe(); } catch (const std::exception& e) { std::cerr << "ksim_nav_image_probe: " << e.what() << "\n"; return 1; }
	}
	tool_args(argc, argv, "ksim_nav_image_probe <dir>");
	if (argc < 2)
	{
		std::cerr << "usage: ksim_nav_image_probe <dir>\n";
		return 2;
	}
	try
	{
		using namespace ksim;
		const std::string path = std::string(argv[1]) + "/resident.knimg";
		std::filesystem::create_directories(argv[1]);
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		NativeCacheOptions cache;
		cache.worldKey = kworld::dataHash(order);
		cache.lookupName = true;
		cache.image = NavImageMode::Off; // the probe writes its own
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string& line) { std::cerr << line << "\n"; }, nullptr, cache);
		auto t0 = std::chrono::steady_clock::now();
		nav->makeResident(MeshNavigator::worldZones());
		std::printf("classic_load_s\t%.2f\n", since(t0));
		const knav::NavMesh& mesh = nav->mesh();
		std::printf("tiles\t%zu\n", mesh.tileCount());

		knav::RouteSets sets;
		knav::NavImageInfo info;
		info.recipe = 0;
		info.worldKey = cache.worldKey;
		std::string err;
		t0 = std::chrono::steady_clock::now();
		if (!knav::writeNavImage(path, mesh, sets, info, err))
		{
			std::cerr << "write refused: " << err << "\n";
			return 1;
		}
		std::printf("write_s\t%.2f\nimage_bytes\t%ju\n", since(t0), static_cast<std::uintmax_t>(std::filesystem::file_size(path)));

		t0 = std::chrono::steady_clock::now();
		const auto image = knav::NavImage::open(path, {info.recipe, info.worldKey}, kutil::ImageFile::Mode::CopyOnWrite, err);
		if (!image)
		{
			std::cerr << "open refused: " << err << "\n";
			return 1;
		}
		knav::NavMesh restored = knav::NavMesh::fromImage(image);
		knav::RouteSets restoredSets;
		const bool setsOk = knav::restoreRouteSets(restoredSets, restored);
		std::printf("restore_s\t%.3f\ntiles_restored\t%zu\nsets_ok\t%d\n", since(t0), restored.tileCount(), setsOk ? 1 : 0);

		t0 = std::chrono::steady_clock::now();
		const bool digest = image->verifyDigest(err);
		std::printf("verify_digest_s\t%.2f\tok\t%d\t%s\n", since(t0), digest ? 1 : 0, err.c_str());
		routeBench("classic", mesh);
		routeBench("mapped", restored);
		const auto readImage = knav::NavImage::open(path, {info.recipe, info.worldKey}, kutil::ImageFile::Mode::Read, err);
		if (!readImage)
		{
			std::cerr << "read open refused: " << err << "\n";
			return 1;
		}
		const knav::NavMesh readMesh = knav::NavMesh::fromImage(readImage);
		routeBench("read", readMesh);
		return digest && setsOk ? 0 : 1;
	} catch (const std::exception& e) {
		std::cerr << "ksim_nav_image_probe: " << e.what() << "\n";
		return 1;
	}
}
