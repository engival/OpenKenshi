// Walks up and down the Hub's stairs arrive (kenshi-k16.8.3). A survey of every stacked floor of the Hub's 3x3 zones (about 20 upper-floor
// spots, thinned to one per 60 u) walked from the street and back by a player character with the sim's walker: every walk with a route
// arrived. The survey's first "stalls" (bar floor 1, two spots) were the walker pausing at a shut door on the stair (the door step takes the route,
// opens it and gives the route back), not a stall; a walk that stands still for 20 s fails here.
// The walks below are the bar's first floor behind a door and upper floors 80-110 u over the street, both ways.
// Needs the install (KENSHI_DATA); exit 77 without it.

#include "ksim/combat/combat_data.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "knav/native.hpp"

#include "mesh_fixture.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

struct Spot
{
	const char* what;
	double x, y, z;
};

// The walks are found on the loaded mesh, not typed (kenshi-k16.15.174): the stairs are upper floors (a
// surface with another 60-130 u under it) that have a route from open ground 30-300 u off on the lower level, those whose route passes a door first (the door step on a stair).
constexpr std::size_t kMostStairs = 6;

constexpr int kLimitTicks = 20 * 60; // a minute: the longest walk (740 u at 70 u/s, plus a door) takes 15 s

} // namespace

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_stair_walks: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		std::vector<kworld::ZoneCell> hub;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				hub.push_back({ simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz });
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(KENSHI_DATA, hub);
		const kdata::GameData gd = kworld::loadMergedGameData(KENSHI_DATA);
		const std::shared_ptr<const CombatData> data = CombatData::build(gd, KENSHI_DATA);
		Simulation sim = Simulation::load(KENSHI_DATA, 77);
		CombatSettings settings;
		settings.substeps = 2;
		sim.setClockTick(tickAt(kNewGameDay, kNewGameHour, kNewGameMinute));
		sim.enableCombat(data, settings);
		sim.enableNavigation(nav);
		std::string sid;
		for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("CHARACTER")))
			if (r->name == "Escaped Servant")
				sid = r->stringID;
		std::uint64_t rng = 12345;
		const double radius = data->pathRadius(data->makeFighter(gd, sid, "", rng).raceSid);
		std::vector<std::pair<double, double>> doors;
		sim.world().ecs().each([&](const state::Door& d) { doors.push_back({ d.x, d.z }); });
		struct Candidate
		{
			Spot spot;
			Spot ground; // the surface under it
			bool viaDoor;
		};
		std::vector<Candidate> candidates;
		const std::vector<knav::Position> open = meshfix::openSpots(*nav, 600, 15.0);
		for (const meshfix::Upper& up : meshfix::upperFloors(*nav, 60, 60.0))
		{
			// The ground: the nearest open spot 30-300 u off on the surface under the upper floor (arrival is judged in xz, so not right under it).
			// Built floors only: a door (or gate) within 120 u, not a ledge of the terrain (a hillside has ground 60-130 u under a cliff top too).
			bool built = false;
			for (const auto& d : doors)
				built = built || std::hypot(d.first - up.at.x, d.second - up.at.z) < 120.0;
			if (!built)
				continue;
			const knav::Position* near = nullptr;
			for (const knav::Position& o : open)
			{
				const double d = std::hypot(o.x - up.at.x, o.z - up.at.z);
				if (d >= 30.0 && d <= 300.0 && std::fabs(o.y - up.lowerY) < 15.0 && (near == nullptr || d < std::hypot(near->x - up.at.x, near->z - up.at.z)))
					near = &o;
			}
			if (near == nullptr)
				continue;
			const Route r = nav->routeFrom({ near->x, near->y, near->z }, up.at.x, up.at.z, up.at.y, false, radius, true);
			if (!r.found || r.points.size() < 2)
				continue;
			bool viaDoor = false;
			double length = 0.0;
			for (std::size_t i = 1; i < r.points.size(); ++i)
				length += std::hypot(r.points[i].x - r.points[i - 1].x, r.points[i].z - r.points[i - 1].z);
			if (length > 700.0) // a cliff top reached by a long climb is no stair (the longest walk of the old fixture was 740 u)
				continue;
			for (std::size_t i = 1; i < r.points.size(); ++i)
			{
				const double ax = r.points[i - 1].x, az = r.points[i - 1].z, bx = r.points[i].x, bz = r.points[i].z;
				const double len2 = (bx - ax) * (bx - ax) + (bz - az) * (bz - az);
				for (const auto& d : doors)
				{
					const double t = len2 < 1.0e-9 ? 0.0 : std::clamp(((d.first - ax) * (bx - ax) + (d.second - az) * (bz - az)) / len2, 0.0, 1.0);
					viaDoor = viaDoor || std::hypot(d.first - (ax + t * (bx - ax)), d.second - (az + t * (bz - az))) < 10.0;
				}
			}
			candidates.push_back({ { "an upper floor", up.at.x, up.at.y, up.at.z }, { "open ground", near->x, near->y, near->z }, viaDoor });
		}
		std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.viaDoor && !b.viaDoor; });
		test::fixture(candidates.size() >= 2, "fewer than two upper floors with a route from the street on the Hub mesh");
		if (candidates.size() > kMostStairs)
			candidates.resize(kMostStairs);
		const auto walk = [&](const Spot& from, const Spot& to, const std::string& tag)
		{
			const auto spot = nav->walker().snap({ from.x, from.y, from.z }, 8.0);
			test::require(spot.has_value(), tag + ": the start is off the mesh");
			state::Fighter f = data->makeFighter(gd, sid, "", rng);
			f.playerControlled = true;
			f.x = spot->x;
			f.y = spot->y;
			f.z = spot->z;
			const Route route = nav->routeFrom({ f.x, f.y, f.z }, to.x, to.z, to.y, false, radius, true);
			test::require(route.found && route.points.size() >= 2, tag + ": no route");
			const std::uint64_t id = sim.spawnFighter(std::move(f)).get<state::Id>()->value;
			sim.enqueue(Command::fighterMoveTo(state::Id{id}, route.points, route.heights, 1));
			double lastX = spot->x, lastZ = spot->z;
			int still = 0;
			bool arrived = false;
			for (int tick = 0; tick < kLimitTicks && !arrived; ++tick)
			{
				sim.run(1);
				const state::Fighter& me = *sim.combat()->find(id);
				arrived = std::hypot(me.x - route.points.back().x, me.z - route.points.back().z) < 2.0;
				still = std::hypot(me.x - lastX, me.z - lastZ) < 0.02 ? still + 1 : 0;
				lastX = me.x;
				lastZ = me.z;
				test::require(still < 20 * 20, tag + ": stands still for 20 s at (" + std::to_string(me.x) + ", " + std::to_string(me.y) + ", " + std::to_string(me.z) + ")");
			}
			{
				const state::Fighter& at = *sim.combat()->find(id);
				test::require(arrived, tag + ": did not arrive in a minute (at " + std::to_string(at.x) + ", " + std::to_string(at.y) + ", " + std::to_string(at.z) + "; route end "
					+ std::to_string(route.points.back().x) + ", " + std::to_string(route.heights.back()) + ", " + std::to_string(route.points.back().z) + ", " + std::to_string(route.points.size()) + " points)");
			}
			const state::Fighter& me = *sim.combat()->find(id);
			test::require(std::fabs(me.y - to.y) < 6.0, tag + ": arrived on another floor (y " + std::to_string(me.y) + ")");
			sim.removeFighter(id); // no idle body left standing on the next walk's start: each walk is the bare walker
		};
		for (const Candidate& c : candidates)
		{
			const std::string tag = std::string(c.spot.what) + " (" + std::to_string(int(c.spot.x)) + ", " + std::to_string(int(c.spot.z)) + (c.viaDoor ? ", door" : "") + ")";
			walk(c.ground, c.spot, "up to " + tag);
			walk(c.spot, c.ground, "down from " + tag);
		}
		std::cout << "ksim_stair_walks: " << 2 * candidates.size() << " stair walks arrived\n";
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << "ksim_stair_walks: " << e.what() << "\n";
		return 1;
	}
}
