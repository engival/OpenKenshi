// ksim_container_census: every container and item node of the whole world, made on the resident world mesh, counted against the old rule
// (kenshi-k16.7.399). Old: made only when a mesh point lies within 20 u of the origin on every axis. New: every one is made; its use point is the mesh point within
// kInteractReach xz / kInteractReachY vertical, none in reach = unusable. Reads the nav cache (KENSHI_NAV_CACHE / KENSHI_NAV_CACHE_SHARED), writes nothing else.
//
//   ksim_container_census
//
// Prints totals, then one TSV row per (kind, record, zone) of the things the old rule dropped: `dropped  kind  record  zone  n  nowUsable  nowUnusable`.

#include "ksim/world/interact.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/core/simulation.hpp"

#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include <array>
#include <cmath>
#include <vector>
#include <cstdio>
#include <iostream>
#include <map>
#include <string>
#include <tuple>
#include "tool_args.hpp"

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

struct Tally
{
	std::size_t total = 0, oldMade = 0, dropped = 0, droppedUsable = 0, droppedUnusable = 0, usable = 0;
	std::map<std::tuple<std::string, std::string>, std::array<std::size_t, 2>> rows; // (record, zone) -> {usable, unusable} of the dropped
	std::size_t oldMadeUnusable = 0; // made by the old rule, unusable now
	std::vector<std::string> lines; // one per old-made-now-unusable, and one per dropped-now-unusable: where the nearest mesh lies
};

template <typename Thing>
void count(Tally& tally, const MeshNavigator& nav, const Thing& thing, const std::string& record, double half)
{
	++tally.total;
	tally.usable += thing.usable() ? 1 : 0;
	const kworld::ZoneCell cell = kworld::zoneCellOf(thing.x, thing.z);
	const std::string zoneName = std::to_string(cell.x) + "," + std::to_string(cell.z);
	// The nearest mesh point at any height within 400 u xz (-1 = none): how far off the mesh an unusable one lies, beyond its footprint.
	const auto nearest = [&]() -> double
	{
		const auto spot = nav.walker().snap({thing.x, thing.y, thing.z}, 400.0, nullptr, 100000.0);
		return spot ? std::max(0.0, std::hypot(spot->x - thing.x, spot->z - thing.z) - half) : -1.0;
	};
	const bool old = nav.walker().snap({thing.x, thing.y, thing.z}, 20.0).has_value();
	if (!thing.usable())
	{
		char line[256];
		std::snprintf(line, sizeof line, "%s\t%s\t%s\txz_to_footprint_edge\t%.1f\tfootprint_half\t%.1f", old ? "oldmade_unusable" : "dropped_unusable", record.c_str(), zoneName.c_str(), nearest(), half);
		tally.lines.push_back(line);
	}
	if (old)
	{
		++tally.oldMade;
		tally.oldMadeUnusable += thing.usable() ? 0 : 1;
		return;
	}
	++tally.dropped;
	(thing.usable() ? tally.droppedUsable : tally.droppedUnusable) += 1;
	const kworld::ZoneCell zone = kworld::zoneCellOf(thing.x, thing.z);
	++tally.rows[{record, std::to_string(zone.x) + "," + std::to_string(zone.z)}][thing.usable() ? 0 : 1];
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "ksim_container_census (no arguments)");
	try
	{
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		NativeCacheOptions cache;
		cache.image = NavImageMode::Off;
		cache.worldKey = kworld::dataHash(order);
		cache.lookupName = true; // the tree name the shared cache holds
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string& line) { std::cerr << line << "\n"; }, nullptr, cache);
		nav->makeResident(MeshNavigator::worldZones());
		SpawnOptions options;
		options.seed = 1;
		options.wildernessPopulation = 0.0;
		options.nestMultiplier = 0.0;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
		sim.enableNavigation(nav);
		const kdata::Record* contents = nullptr;
		for (const kdata::Record* record : sim.gameData()->byType(kworld::itemTypeByName("VENDOR_LIST")))
			if (record->name == "house contents")
				contents = record;
		std::size_t unusableC = 0, unusableN = 0;
		const std::size_t containers = spawnMeshContainers(sim, *nav, contents, &unusableC);
		const std::size_t nodes = spawnMeshItemNodes(sim, *nav, &unusableN);
		std::printf("spawned\tcontainers\t%zu\tunusable\t%zu\n", containers, unusableC);
		std::printf("spawned\titem_nodes\t%zu\tunusable\t%zu\n", nodes, unusableN);
		Tally boxes, items;
		const flecs::world& ecs = sim.world().ecs();
		ecs.each([&](const state::Container& box)
		{
			const kdata::Record* record = sim.gameData()->find(box.recordSid);
			count(boxes, *nav, box, box.recordSid, record != nullptr ? sim.footprintHalf(*record) : 0.0);
		});
		ecs.each([&](const state::ItemNode& node) { count(items, *nav, node, node.groupSid, 0.0); });
		for (const auto& [name, tally] : {std::pair<const char*, const Tally&>{"containers", boxes}, {"item_nodes", items}})
		{
			std::printf("total\t%s\tall\t%zu\told_rule_made\t%zu\tdropped_by_old\t%zu\tnow_usable\t%zu\tnow_unusable\t%zu\tusable_overall\t%zu\told_made_now_unusable\t%zu\n", name, tally.total,
				tally.oldMade, tally.dropped, tally.droppedUsable, tally.droppedUnusable, tally.usable, tally.oldMadeUnusable);
			for (const std::string& line : tally.lines)
				std::printf("%s\t%s\n", name, line.c_str());
			for (const auto& [key, n] : tally.rows)
				std::printf("dropped\t%s\t%s\t%s\t%zu\t%zu\t%zu\n", name, std::get<0>(key).c_str(), std::get<1>(key).c_str(), n[0] + n[1], n[0], n[1]);
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_container_census: " << e.what() << "\n";
		return 1;
	}
}
