// The Hub bar's door (a Storm House at -50612, -1158; the user's F12 2026-11-14, kenshi-k16.6.221 / .222): a character inside cannot
// leave through the door, it grinds against the frame, and the route in zig-zags. PROBE: prints routes and walks.
// argv[1]: the navworld bake directory (exit 77 without the region file).

#include "ksim/nav/navigator.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "knav/navmesh.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "nav_source.hpp"
#include "test_class.hpp"

#include <cmath>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <vector>
#include <iostream>
#include <string>
#include <string_view>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

using namespace ksim;
namespace ks = ksim::simlink;

namespace {

// The door is found in the world, the walks round it from its own frame (kenshi-k16.15.174): a Storm House door (this record) in the Hub's zones, its
// inward normal (Door::inX, inZ) giving the inside and the outside of the doorway.
constexpr std::string_view kDoorBuilding = "3392-TwoStorey.mod";

struct Rig
{
	std::shared_ptr<const kdata::GameData> gd;
	std::shared_ptr<MeshNavigator> nav;
	ks::ServerContext context;
	std::unique_ptr<Simulation> sim;
	ks::Duel duel;
	std::uint32_t seq = 0;

	Rig(const std::shared_ptr<const kdata::GameData>& g, const std::shared_ptr<const CombatData>& data, const std::shared_ptr<MeshNavigator>& n,
		const kworld::LoadOrder& order)
		: gd(g)
		, nav(n)
	{
		sim = std::make_unique<Simulation>(Simulation::load(KENSHI_DATA, 91));
		sim->setGameData(g);
		context.gameData = gd;
		context.dataHash = ks::dataHash(order);
		CombatSettings settings;
		settings.substeps = 2;
		sim->enableCombat(data, settings);
		sim->enableNavigation(nav);
		duel = ks::spawnDuel(*sim, *gd, *data, context);
		sim->removeFighter(duel.enemy);
	}
	flecs::world& ecs() { return const_cast<flecs::world&>(sim->world().ecs()); }
	state::Fighter& player() { return *const_cast<CombatArena*>(sim->combat())->find(duel.player); }
	void put(double x, double y, double z)
	{
		state::Fighter& p = player();
		p.x = x;
		p.y = y;
		p.z = z;
	}
};

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::fixture(argc == 2, "usage: ksim_storm_door NAVWORLD");
		const kworld::ZoneCell cell = { ks::kHubZoneX, ks::kHubZoneZ };
		if (!test::worldRegionReady(std::string(argv[1]), cell.x, cell.z))
		{
			std::cout << "ksim_storm_door: SKIPPED: needs the world navmesh bake\n";
			return 77;
		}
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(KENSHI_DATA));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ cell.x + dx, cell.z + dz });
		Rig rig(gd, data, test::openWorldNav(argv[1], zones), order);
		std::vector<state::Door> doorsHere;
		rig.ecs().each([&](const state::Door& d)
		{
			const kworld::ZoneCell at = kworld::zoneCellOf(d.x, d.z);
			if (d.recordSid == kDoorBuilding && std::abs(at.x - cell.x) <= 1 && std::abs(at.z - cell.z) <= 1 && std::hypot(d.inX, d.inZ) > 0.5)
				doorsHere.push_back(d);
		});
		std::sort(doorsHere.begin(), doorsHere.end(), [](const state::Door& a, const state::Door& b) { return a.x != b.x ? a.x < b.x : a.z < b.z; });
		struct Pt { double x, z; };
		// The points: on the door's normal, 4-70 u inside and 35-60 u outside, each on the door's level and on the mesh. A door with fewer than
		// three inside and one outside point on the mesh is no doorway for this test; the next door in the zones is tried.
		const state::Door* door = nullptr;
		std::vector<Pt> inside;
		std::vector<Pt> outside;
		double doorY = 0.0;
		for (const state::Door& d : doorsHere)
		{
			const auto at = [&](double along) -> std::optional<Pt>
			{
				const auto spot = rig.nav->walker().snap({ d.x + d.inX * along, d.y, d.z + d.inZ * along }, 6.0, nullptr, 8.0);
				return spot ? std::optional<Pt>(Pt{ spot->x, spot->z }) : std::nullopt;
			};
			std::vector<Pt> in, out;
			for (const double along : { 4.0, 12.0, 30.0, 45.0, 70.0 })
				if (const auto p = at(along))
					in.push_back(*p);
			for (const double along : { -35.0, -60.0 })
				if (const auto p = at(along))
					out.push_back(*p);
			if (in.size() >= 3 && !out.empty())
			{
				door = &d;
				inside = in;
				outside = out;
				doorY = d.y;
				break;
			}
		}
		test::fixture(door != nullptr, "no Storm House door in the Hub zones with ground on both sides of it");
		const double doorX = door->x;
		const double doorZ = door->z;
		const std::string doorSid = door->recordSid;
		int walks = 0;
		for (const std::uint8_t doorState : { 1, 0 })
		for (const bool leaving : { true, false })
		for (const Pt& a : inside)
		for (const Pt& b : outside)
		{
			rig.ecs().each([&](state::Door& d) { if (d.recordSid == doorSid) d.state = doorState; });
			rig.sim->run(2);
			const Pt from = leaving ? a : b;
			const Pt to = leaving ? b : a;
			const std::string what = std::string(leaving ? "out " : "in ") + std::to_string(int(from.x)) + "," + std::to_string(int(from.z)) + " -> "
				+ std::to_string(int(to.x)) + "," + std::to_string(int(to.z)) + (doorState != 0 ? " (door shut)" : " (door open)") + ": ";
			const auto spot = rig.nav->walker().snap({ from.x, doorY, from.z }, 40.0);
			test::fixture(spot.has_value(), what + "no mesh at the start");
			rig.put(from.x, spot->y, from.z);
			rig.sim->run(2);
			const state::Fighter& p = rig.player();
			const Route route = rig.nav->routeFrom({ p.x, p.y, p.z }, to.x, to.z, leaving ? std::optional<double>(doorY) : std::nullopt, false, 4.0, true);
			test::invariant(route.found, what + "no route");
			double length = 0.0;
			double middle = 1.0e9;
			double px = p.x;
			double pz = p.z;
			for (const auto& point : route.points)
			{
				const double dx = point.x - px;
				const double dz = point.z - pz;
				const double square = dx * dx + dz * dz;
				const double t = square < 1.0e-9 ? 0.0 : std::clamp(((doorX - px) * dx + (doorZ - pz) * dz) / square, 0.0, 1.0);
				middle = std::min(middle, std::hypot(doorX - (px + dx * t), doorZ - (pz + dz * t)));
				length += std::sqrt(square);
				px = point.x;
				pz = point.z;
			}
			// The original's live routes (rwh.198) cross the door plane anywhere on the leaf (z span 30 u, 2 of 20 within 1.5 u of the middle), so the
			// bound is the leaf: the route passes through the doorway, not round the building. And they walk 0.91-1.63x the straight line to the click.
			test::gameFact(middle < 15.5, what + "the route passes the door " + std::to_string(middle) + " u off its middle (outside the leaf)", "findings/rwh198_route_waypoints_live.md");
			const double straight = std::hypot(to.x - p.x, to.z - p.z);
			test::pin(length <= 1.65 * straight + 4.0, what + "the route is " + std::to_string(length) + " u for " + std::to_string(straight) + " u straight");
			rig.sim->enqueue(Command::fighterMoveTo(state::Id{ rig.duel.player }, route.points, route.heights, ++rig.seq));
			double walked = 0.0;
			double lx = p.x;
			double lz = p.z;
			int still = 0;
			int idle = 0;
			bool arrived = false;
			for (int tick = 0; tick < 1200 && !arrived; ++tick)
			{
				rig.sim->tick();
				const state::Fighter& me = rig.player();
				const bool opening = rig.ecs().count<state::DoorStep>() > 0;
				const double moved = std::hypot(me.x - lx, me.z - lz);
				walked += moved;
				lx = me.x;
				lz = me.z;
				still = me.walking() && !opening && moved < 0.1 ? still + 1 : 0;
				test::invariant(still <= 20, what + "pressed against the frame for a second at " + std::to_string(me.x) + ", " + std::to_string(me.z));
				idle = !me.walking() && !opening ? idle + 1 : 0;
				arrived = idle > 5;
			}
			test::invariant(arrived, what + "the walk never ended");
			const double left = std::hypot(rig.player().x - to.x, rig.player().z - to.z);
			// A start inside the wall's clearance steps out to where the body fits (the original's r + 0.1, design call kenshi-k16.7.550): out and back
			// is 2 r on top of the route, not a multiple of it.
			test::pin(left < 12.5, what + "ended " + std::to_string(left) + " u from the goal");
			test::pin(walked <= length + 2.0 * 4.0 + 10.0, what + "walked " + std::to_string(walked) + " u on a " + std::to_string(length) + " u route (backing off and retrying)");
			++walks;
		}
		std::cout << "ksim_storm_door: " << walks << " walks through the Hub bar's door ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << e.what() << "\n";
		return 1;
	}
}
