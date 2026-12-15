// Hub Watchtower floor 3 -> ground outside (kenshi-k16.7.656, client bug kenshi-k16.7.653): the clearance-component labels (radius 4, the walker's body)
// must never refuse a pair the clearance search routes. Builds the labels the way the live server does (sliced, one slice per tick), after a few tiles
// round the tower were swapped (a rebake: replaceTiles, which relabels a window incrementally), and compares them with a fresh whole build on the same
// mesh: the partition (componentsDigest) and the answer for the two pairs. Exit 77 without the game navtiles.

#include "ksim/nav/navigator.hpp"
#include "knav/navmesh.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "knav_hub_spiral_labels: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const kworld::ZoneCell mid = kworld::zoneCellOf(-51793.0, 4851.0);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ mid.x + dx, mid.z + dz });
		const auto nav = test::openWorldNav("", zones);
		knav::NavMesh& mesh = const_cast<knav::NavMesh&>(nav->mesh());
		constexpr float kBody = 4.0f;
		const knav::Point floor3{ -51799.797f, 2065.833f, 4832.129f };
		const knav::Point ground{ -51773.0f, 1778.0f, 4841.0f };
		const knav::Point floor1a{ -51793.0f, 1907.0f, 4851.0f };

		knav::NavQuery fresh(mesh);
		const std::uint64_t whole = fresh.componentsDigest(kBody);
		const bool wholeRefuse = fresh.componentsRefuse(floor3, ground, kBody);
		std::cout << "whole build: digest " << whole << " refuse " << wholeRefuse << "\n";
		test::require(!wholeRefuse, "a whole build refuses floor 3 -> ground");

		// The labels the server holds: built (sliced) before a swap of the tiles round the tower, relabelled incrementally by it.
		knav::setSlicedComponents(true, 256);
		knav::NavQuery live(mesh);
		live.componentsRefuse(floor3, ground, kBody); // joins `wanted`
		for (int tick = 0; live.componentStat(0) < 1 && tick < 1000000; ++tick)
			live.advanceComponents();
		test::require(live.componentStat(0) >= 1, "sliced labels built");
		test::require(!live.componentsRefuse(floor3, ground, kBody), "sliced labels refuse floor 3 -> ground before any swap");
		test::require(live.componentsDigest(kBody) == whole, "sliced partition differs from the whole build");

		const dtNavMesh& detour = mesh.detour();
		for (const float reach : { 60.0f, 130.0f, 260.0f })
		{
			std::vector<knav::BakedTile> all = mesh.tiles();
			std::vector<knav::TileCoord> gone;
			std::vector<knav::BakedTile> back;
			for (const knav::BakedTile& tile : all)
			{
				const dtMeshTile* t = detour.getTileAt(tile.x, tile.z, 0);
				if (t == nullptr)
					continue;
				const float cx = 0.5f * (t->header->bmin[0] + t->header->bmax[0]);
				const float cz = 0.5f * (t->header->bmin[2] + t->header->bmax[2]);
				if (std::fabs(cx - ground[0]) < reach && std::fabs(cz - ground[2]) < reach)
				{
					gone.push_back({ tile.x, tile.z });
					back.push_back(tile);
				}
			}
			mesh.replaceTiles(gone, {});
			mesh.replaceTiles({}, back);
			for (int tick = 0; tick < 3; ++tick)
				live.advanceComponents();
			for (int tick = 0; live.componentStat(0) < 1 && tick < 1000000; ++tick)
				live.advanceComponents();
			knav::NavQuery again(mesh);
			const std::uint64_t digest = again.componentsDigest(kBody);
			const std::uint64_t liveDigest = live.componentsDigest(kBody);
			std::cout << "reach " << reach << ": " << gone.size() << " tiles swapped, fresh digest " << digest << " live " << liveDigest
				<< " refuse fresh " << again.componentsRefuse(floor3, ground, kBody) << " live " << live.componentsRefuse(floor3, ground, kBody)
				<< " floor1 live " << live.componentsRefuse(floor1a, ground, kBody) << "\n";
			test::require(!again.componentsRefuse(floor3, ground, kBody), "a fresh build after a swap refuses floor 3 -> ground");
			test::require(liveDigest == digest, "labels relabelled after a swap differ from a fresh build");
			test::require(!live.componentsRefuse(floor3, ground, kBody), "labels after a swap refuse floor 3 -> ground");
		}
		knav::setSlicedComponents(false);
		return 0;
	} catch (const std::exception& e) {
		knav::setSlicedComponents(false);
		std::cerr << "knav_hub_spiral_labels: FAILED: " << e.what() << "\n";
		return 1;
	}
}
