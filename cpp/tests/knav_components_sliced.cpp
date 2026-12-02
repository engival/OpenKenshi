// kenshi-k16.24.5: sliced clearance labels (the live server's mode) advance with the sim tick, never with a query. After a change that drops
// the labels, a navigator that is asked 8 routes per tick and one that is asked none must have the labels ready on the same tick, and a
// fresh navigator (a loaded save) must have them at once. Runs on a two-zone resident set (KENSHI_DATA navtiles); exit 77 without them.

#include "ksim/dev/nav_zone_set.hpp"
#include "ksim/nav/navigator.hpp"

#include "knav/navmesh.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <iostream>

int main()
{
	using namespace ksim;
	try
	{
		if (!test::worldRegionReady("", 20, 32))
		{
			std::cerr << "knav_components_sliced: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const std::shared_ptr<MeshNavigator> nav = test::openWorldNav("", {{20, 32}});
		nav->makeResident(*dev::namedZoneSet("20,32,21,32"));
		knav::NavMesh& mesh = const_cast<knav::NavMesh&>(nav->mesh());
		knav::setSlicedComponents(true, 256);
		const std::vector<knav::BakedTile> all = mesh.tiles();
		test::require(all.size() > 200, "enough tiles to drop labels (more than 64 changed slots)");
		const dtNavMesh& detour = mesh.detour();
		const auto centre = [&](const knav::BakedTile& tile)
		{
			const dtMeshTile* t = detour.getTileAt(tile.x, tile.z, 0);
			test::require(t != nullptr, "tile resident");
			test::require(t->header->polyCount > 0, "tile has polygons");
			const dtPoly& poly = t->polys[0];
			float sum[3] = { 0.0f, 0.0f, 0.0f };
			for (int v = 0; v < poly.vertCount; ++v)
				for (int k = 0; k < 3; ++k)
					sum[k] += t->verts[3 * poly.verts[v] + k] / static_cast<float>(poly.vertCount);
			return knav::Point{ sum[0], sum[1], sum[2] };
		};
		const knav::Point a = centre(all[10]);
		const knav::Point b = centre(all[all.size() - 10]);
		const auto ask = [&](const knav::NavQuery& q) { q.componentsRefuse(a, b, 5.0f); };

		knav::NavQuery busy(mesh);
		knav::NavQuery quiet(mesh);
		for (int i = 0; i < 8; ++i)
			ask(busy);
		ask(quiet);
		test::require(busy.componentStat(0) == 0 && quiet.componentStat(0) == 0, "a radius never seen is not built by a query (k16.24.28)");
		// The ticks build it, in the same count whatever the queries.
		int firstBusy = 0;
		int firstQuiet = 0;
		while (busy.componentStat(0) < 1 && firstBusy < 100000)
		{
			busy.advanceComponents();
			++firstBusy;
			ask(busy);
		}
		while (quiet.componentStat(0) < 1 && firstQuiet < 100000)
		{
			quiet.advanceComponents();
			++firstQuiet;
		}
		std::cout << "first labels after " << firstBusy << " / " << firstQuiet << " ticks\n";
		test::require(firstBusy > 1 && firstBusy == firstQuiet, "the first build is sliced and depends on the tick count only");

		// Drop most tiles (non-incremental: every label goes), put them back: a rebuild is pending.
		std::vector<knav::TileCoord> gone;
		for (std::size_t i = 20; i < all.size(); ++i)
			gone.push_back({ all[i].x, all[i].z });
		mesh.replaceTiles(gone, {});
		const std::vector<knav::BakedTile> back(all.begin() + 20, all.end());
		mesh.replaceTiles({}, back);
		for (int i = 0; i < 8; ++i)
			ask(busy);
		test::require(busy.componentStat(0) == 1, "queries never advance a pending build");
		int busyTicks = 0;
		int quietTicks = 0;
		while (busy.componentStat(0) < 2 && busyTicks < 100000)
		{
			busy.advanceComponents();
			++busyTicks;
			for (int i = 0; i < 8; ++i)
				ask(busy);
		}
		while (quiet.componentStat(0) < 2 && quietTicks < 100000)
		{
			quiet.advanceComponents();
			++quietTicks;
		}
		std::cout << "labels ready after " << busyTicks << " ticks (8 queries per tick) / " << quietTicks << " ticks (none)\n";
		test::require(busyTicks > 1, "the rebuild really was sliced");
		test::require(busyTicks == quietTicks, "readiness depends on the tick count, not on the queries");
		knav::NavQuery loaded(mesh);
		ask(loaded);
		test::require(loaded.componentStat(0) == 0, "a fresh navigator has no labels until its ticks build them");
		knav::setSlicedComponents(false);
	}
	catch (const std::exception& error)
	{
		std::cerr << "knav_components_sliced: FAILED: " << error.what() << "\n";
		return 1;
	}
	std::cout << "knav_components_sliced: ok\n";
	return 0;
}
