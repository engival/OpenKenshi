// The walked path across the 1601-Newwworld / 1886-Newww Fixes fork (kenshi-k16.6.718; user 2026-11-22 on k16.6.715, kenshi-e9s9.17: what counts is the
// walked path, not the plan). The game data stacks 1601 #15..#18 on 1886F #3..#0 and the two share only junction 2044 at 46403.5,-23984.8, so a road route
// from 1601 north of the fork to 1886F south of it walks out to 2044 and back (kenshi-rwh.305). With the generated fixups (data/fixups/roads_normalized.tsv)
// the roads meet at the fork (49108.2, -20364.6) and the far order from 1601 #14 (49084, -20077) to 1886F #6 (48744.7, -23829.6) is WALKED through the fork:
// the per-tick trail (t, x, z) is recorded to ksim_road_normalized_walk_trail.tsv in the working directory and checked: it passes the fork, never goes west
// of x 48000 (2044 is at 46403), has no reversal, and arrives. The same walk on the plain network (whose out-and-back fails the use test, so it walks the navmesh plan, as the live original did, rwh.306) is recorded beside it. Needs the install's shipped navtiles (exit 77 without).

#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/nav/navigator.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "kworld/roadfixups.hpp"
#include "kworld/roads.hpp"

#include "knav/native.hpp"

#include "nav_source.hpp"
#include "sim_access.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;
using kworld::RoadNetwork;

constexpr double kForkX = 49108.2, kForkZ = -20364.6;
constexpr double kFromX = 49084.0, kFromZ = -20077.0; // 1601 #14
constexpr double kToX = 48744.7, kToZ = -23829.6;     // 1886F #6

struct Trail
{
	std::vector<std::array<double, 3>> samples;
	double factor = 0.0; // t, x, z
	bool arrived = false;
	bool heldFork = false; // the far order's marker list passed the fork
	double minX = 1.0e18;
	double nearestFork = 1.0e18;
	std::size_t reversals = 0;
	double walked = 0.0;
};

Trail walk(const std::shared_ptr<const RoadNetwork>& roads, const std::shared_ptr<MeshNavigator>& nav, const kdata::GameData& gd, const std::shared_ptr<const kdata::GameData>& shared,
	const std::shared_ptr<const CombatData>& data, const std::string& trailFile)
{
	Simulation sim = Simulation::load(KENSHI_DATA, 77);
	sim.setRoadLookahead(0.0);
	sim.setClockTick(tickAt(kNewGameDay, kNewGameHour, kNewGameMinute));
	sim.setGameData(shared);
	sim.enableCombat(data, CombatSettings{});
	sim.enableNavigation(nav);
	sim.setRoadNetwork(roads);
	std::string sid;
	for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("CHARACTER")))
		if (r->name == "Escaped Servant")
			sid = r->stringID;
	std::uint64_t rng = 12345;
	state::Fighter f = data->makeFighter(gd, sid, "", rng);
	const auto spot = nav->walker().snap({kFromX, 997.0, kFromZ}, 60.0);
	test::require(spot.has_value(), "1601 #14 is off the mesh");
	f.x = spot->x;
	f.y = spot->y;
	f.z = spot->z;
	const flecs::entity entity = sim.spawnFighter(std::move(f));
	const std::uint64_t id = entity.get<state::Id>()->value;
	sim.run(40);
	sim.enqueue(Command::fighterMoveTo(state::Id{id}, {{kToX, kToZ}}, {0.0}, 5));
	Trail trail;
	trail.factor = sim.roadFactor(id);
	double lastX = fighterOf(sim, id)->x, lastZ = fighterOf(sim, id)->z, lastYaw = 0.0;
	bool haveYaw = false;
	for (int t = 0; t < 20 * 600; ++t)
	{
		sim.run(1);
		const state::Fighter* w = sim.combat()->find(id);
		if (t % 4 == 0)
			trail.samples.push_back({t * kTickSeconds, w->x, w->z});
		trail.minX = std::min(trail.minX, w->x);
		trail.nearestFork = std::min(trail.nearestFork, std::hypot(w->x - kForkX, w->z - kForkZ));
		trail.walked += std::hypot(w->x - lastX, w->z - lastZ);
		if (const auto* held = sim.farOrder(id))
			for (const auto& m : held->markers)
				trail.heldFork = trail.heldFork || std::hypot(m.x - kForkX, m.z - kForkZ) < 1.0;
		if (std::hypot(w->x - lastX, w->z - lastZ) > 0.5)
		{
			const double yaw = std::atan2(w->z - lastZ, w->x - lastX);
			if (haveYaw)
			{
				double d = std::fabs(yaw - lastYaw);
				d = std::min(d, 2.0 * 3.14159265358979 - d);
				trail.reversals += d > 3.14159265358979 * 0.75;
			}
			lastYaw = yaw;
			haveYaw = true;
			lastX = w->x;
			lastZ = w->z;
		}
		if (std::hypot(kToX - w->x, kToZ - w->z) < 30.0)
		{
			trail.arrived = true;
			break;
		}
	}
	std::ofstream out(trailFile);
	out << "t\tx\tz\n";
	for (const auto& s : trail.samples)
		out << s[0] << '\t' << s[1] << '\t' << s[2] << '\n';
	return trail;
}

} // namespace

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_road_normalized_walk: skipped: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		const std::string normalized = kworld::defaultRoadNormalizedPath();
		test::require(!normalized.empty(), "data/fixups/roads_normalized.tsv not found");
		std::vector<kworld::ZoneCell> zones;
		for (const auto& [x, z] : {std::pair{kFromX, kFromZ}, std::pair{kToX, kToZ}, std::pair{kForkX, kForkZ}})
		{
			const kworld::ZoneCell c = kworld::zoneCellOf(x, z);
			for (int dz = -1; dz <= 1; ++dz)
				for (int dx = -1; dx <= 1; ++dx)
					if (std::none_of(zones.begin(), zones.end(), [&](const kworld::ZoneCell& o) { return o.x == c.x + dx && o.z == c.z + dz; }))
						zones.push_back({c.x + dx, c.z + dz});
		}
		const std::shared_ptr<MeshNavigator> nav = test::openWorldNav("", zones);
		const kdata::GameData gd = kworld::loadMergedGameData(KENSHI_DATA);
		const auto shared = std::make_shared<const kdata::GameData>(gd);
		const std::shared_ptr<const CombatData> data = CombatData::build(gd, KENSHI_DATA);
		const auto plain = std::make_shared<const RoadNetwork>(RoadNetwork::load(KENSHI_DATA));
		const auto fixed = std::make_shared<const RoadNetwork>(RoadNetwork::load(KENSHI_DATA, "", normalized));

		// The walker's own faction factor. On the plain network the out-and-back fails the use test (no road route: the navmesh plan is walked), which is the
		// route test's case (kworld_road_fixups_v2); here the walked trail of both is recorded and the normalized one is checked.
		const Trail before = walk(plain, nav, gd, shared, data, "ksim_road_normalized_walk_plain.tsv");
		const Trail after = walk(fixed, nav, gd, shared, data, "ksim_road_normalized_walk_trail.tsv");
		const double straight = std::hypot(kToX - kFromX, kToZ - kFromZ);
		std::cout << "ksim_road_normalized_walk: plain network: arrived " << before.arrived << ", walked " << before.walked << " u (" << before.walked / straight << "x straight), lowest x " << before.minX
			<< ", nearest the fork " << before.nearestFork << " u, reversals " << before.reversals << "\n";
		std::cout << "ksim_road_normalized_walk: normalized: arrived " << after.arrived << ", walked " << after.walked << " u (" << after.walked / straight << "x straight), lowest x " << after.minX
			<< ", nearest the fork " << after.nearestFork << " u, reversals " << after.reversals << ", road route held the fork marker " << after.heldFork << ", road factor " << after.factor << "\n";
		test::require(!before.heldFork, "the plain network's road route holds no fork marker (it has no junction there)");
		test::require(after.arrived, "the normalized walk did not arrive at 1886F #6");
		test::require(after.heldFork && after.nearestFork < 120.0, "the far order's road route did not run through the fork (nearest " + std::to_string(after.nearestFork) + " u)");
		test::require(after.minX > 48000.0, "the walk went west of x 48000 (lowest " + std::to_string(after.minX) + "): out toward junction 2044 at 46403");
		test::require(after.reversals == 0, std::to_string(after.reversals) + " reversals on the walk: an out-and-back");
		test::require(after.walked < 1.4 * straight, "the walk is " + std::to_string(after.walked / straight) + "x the straight line");
		std::cout << "ksim_road_normalized_walk: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_road_normalized_walk: " << e.what() << "\n";
		return 1;
	}
}
