// kenshi-k16.7.631: the route sets after a tile swap. A RouteSets built, then edited through NavMesh::replaceTiles (what a building's rebake does), relabels
// a window round the changed tiles; its partition and set sizes must equal those of a fresh build, over several edit sequences (the pattern of
// knav_components_incremental). Runs on a two-zone resident set (KENSHI_DATA navtiles); exit 77 without them.

#include "ksim/dev/nav_zone_set.hpp"
#include "ksim/nav/navigator.hpp"

#include "knav/navmesh.hpp"
#include "knav/route.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <vector>

// The partition as label ids by order of first appearance, and the size of each set by those ids.
static std::pair<std::vector<std::uint32_t>, std::vector<std::uint32_t>> partition(const knav::PolyComponents& sets, const std::vector<std::uint32_t>& sizes, bool& sizesOk)
{
	std::map<std::uint32_t, std::uint32_t> canon;
	std::vector<std::uint32_t> ids;
	std::vector<std::uint32_t> counted;
	sets.forEach([&](int, int, int, std::uint32_t label)
	{
		if (label == knav::PolyComponents::kNone)
		{
			ids.push_back(label);
			return;
		}
		const std::uint32_t id = canon.emplace(label, static_cast<std::uint32_t>(canon.size())).first->second;
		ids.push_back(id);
		if (counted.size() <= id)
			counted.resize(id + 1, 0);
		++counted[id];
	});
	for (const auto& [label, id] : canon)
		sizesOk = sizesOk && label < sizes.size() && sizes[label] == counted[id];
	return { ids, counted };
}

int main()
{
	using namespace ksim;
	try
	{
		if (!test::worldRegionReady("", 20, 32))
		{
			std::cerr << "knav_route_sets_incremental: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const std::shared_ptr<MeshNavigator> nav = test::openWorldNav("", {{20, 32}});
		nav->makeResident(*dev::namedZoneSet("20,32,21,32"));
		knav::NavMesh& mesh = const_cast<knav::NavMesh&>(nav->mesh());
		knav::RouteSets live;
		live.build(mesh);
		test::require(live.updates() == 0 && live.fallbacks() == 0, "the first build is whole");
		const std::vector<knav::BakedTile> all = mesh.tiles();
		const knav::BakedTile& a = all[all.size() / 2];
		const knav::BakedTile& b = all[all.size() / 2 + 1];
		const knav::BakedTile& c = all[all.size() / 3];
		const knav::BakedTile& d = all[all.size() * 2 / 3];
		const knav::BakedTile& e = all[all.size() / 5];
		const auto check = [&](const char* what)
		{
			live.build(mesh);
			knav::RouteSets whole;
			whole.build(mesh);
			bool liveOk = true;
			bool wholeOk = true;
			const auto mine = partition(*live.components(), live.sizes(), liveOk);
			const auto fresh = partition(*whole.components(), whole.sizes(), wholeOk);
			test::require(wholeOk && liveOk, std::string("the set sizes do not match the labels: ") + what);
			test::require(mine.first == fresh.first, std::string("the incremental partition differs from a whole build: ") + what);
			test::require(mine.second == fresh.second, std::string("the incremental set sizes differ from a whole build: ") + what);
			std::cout << what << ": ok (updates " << live.updates() << ", fallbacks " << live.fallbacks() << ", sets " << fresh.second.size() << ")\n";
		};
		// A swap of tiles for themselves changes nothing: it must take the window update (updates +1, no fallback), however the sets run round the window.
		const auto swapped = [&](std::vector<knav::BakedTile> tiles, const char* what)
		{
			const unsigned updates = live.updates();
			const unsigned fallbacks = live.fallbacks();
			mesh.replaceTiles({}, std::move(tiles));
			check(what);
			test::require(live.updates() == updates + 1 && live.fallbacks() == fallbacks, std::string("a swap for themselves fell back to the full build: ") + what);
		};
		swapped({ a }, "a tile swapped for itself");
		mesh.replaceTiles({ { a.x, a.z }, { b.x, b.z } }, {});
		check("two tiles removed");
		mesh.replaceTiles({}, { a, b });
		check("the two tiles put back");
		mesh.replaceTiles({ { c.x, c.z } }, {});
		check("one tile removed");
		mesh.replaceTiles({}, { c });
		check("it put back");
		mesh.replaceTiles({ { d.x, d.z }, { e.x, e.z } }, {});
		mesh.replaceTiles({ { c.x, c.z } }, { d });
		check("two edits before the next route");
		mesh.replaceTiles({}, { e, c });
		check("the rest put back");
		const unsigned before = live.updates();
		swapped({ a, b, c, d, e }, "five tiles swapped for themselves");
		test::require(live.updates() > 0 && live.updates() >= before, "no window update ran");
		// A whole zone's tiles at once (a zone rebake, 324 tiles): the window update, its sets joined round the window by the outside flood (kenshi-k16.7.638).
		swapped(std::vector<knav::BakedTile>(all.begin(), all.begin() + std::min<std::size_t>(all.size(), 324)), "a zone's worth of tiles (324) swapped for themselves");
	}
	catch (const std::exception& error)
	{
		std::cerr << "knav_route_sets_incremental: FAILED: " << error.what() << "\n";
		return 1;
	}
	std::cout << "knav_route_sets_incremental: ok\n";
	return 0;
}
