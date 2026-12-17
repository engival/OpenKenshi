// Walker kinematics like the original (docs/ARCHITECTURE.md "Walker kinematics", kinspect s70 and move_kinematics.md): the speed
// ramps at the race's pathfind acceleration (200 u/s^2 for a human) and brakes at the same rate, a sharp corner and the end of a
// route limit the speed, the body turns at no more than 20 rad/s, and a drive 0 in the drive hold turns in place with no
// translation (SIMLINK.md section 12). Pure functions first, then the same through the simulation on the Hub mesh.
// argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "ksim/nav/navigator.hpp"
#include "ksim/core/simulation.hpp"

#include "knav/walk.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "mesh_fixture.hpp"
#include "test_class.hpp"
#include "sim_access.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

constexpr double kDt = 0.05;
constexpr double kPi = 3.14159265358979323846;

struct Pt
{
	double x;
	double z;
};

double wrap(double a)
{
	while (a > kPi)
		a -= 2.0 * kPi;
	while (a <= -kPi)
		a += 2.0 * kPi;
	return a;
}

void pureFunctions()
{
	// Acceleration from rest: 200 u/s^2 is 10 u/s per 0.05 s tick, so 70 u/s takes 7 ticks.
	double v = 0.0;
	int ticks = 0;
	while (v < 70.0 - 1.0e-9)
	{
		const double before = v;
		v = knav::rampSpeed(v, 70.0, kDt);
		test::gameFact(std::fabs((v - before) - 10.0) < 1.0e-9, "a ramp tick did not add accel x dt", "findings/move_kinematics.md");
		test::invariant(++ticks < 100, "the ramp never reached the target");
	}
	test::gameFact(ticks == 7, "0 to 70 u/s took " + std::to_string(ticks) + " ticks, expected 7 (0.35 s)", "findings/move_kinematics.md");
	// Braking is the same rate; a race with a lower acceleration (an animal's) is slower.
	test::gameFact(std::fabs(knav::rampSpeed(70.0, 0.0, kDt) - 60.0) < 1.0e-9, "braking is not at the same rate", "findings/move_kinematics.md");
	test::gameFact(std::fabs(knav::rampSpeed(0.0, 70.0, kDt, 30.0) - 1.5) < 1.0e-9, "a race acceleration is not honoured", "findings/move_kinematics.md");

	// The turn rate is bounded per tick, takes the short way, and lands exactly when it arrives.
	double yaw = 0.0;
	for (int i = 0; i < 40; ++i)
	{
		const double next = knav::turnToward(yaw, wrap(2.9 + 0.2 * i), knav::kTurnRate, kDt);
		test::gameFact(std::fabs(wrap(next - yaw)) <= knav::kTurnRate * kDt + 1.0e-9, "a turn exceeded 20 rad/s", "findings/move_kinematics.md");
		yaw = next;
	}
	test::gameFact(std::fabs(knav::turnToward(3.0, -3.0, knav::kTurnRate, kDt) - wrap(3.0 + (2.0 * kPi - 6.0))) < 1.0e-9,
		"the turn did not take the short way over +-pi", "findings/move_kinematics.md");
	test::gameFact(std::fabs(knav::turnToward(0.0, 1.5, knav::kTurnRateCombat, kDt) - 0.2) < 1.0e-9, "the combat-ready rate is not 4 rad/s", "findings/move_kinematics.md");
	test::gameFact(knav::turnToward(0.0, 0.3, knav::kTurnRate, kDt) == 0.3, "a turn within the step did not land exactly", "findings/move_kinematics.md");

	// Speed limits along a route (a human: accel 200, corner clearance 2.6 + 5).
	const double clearance = 7.6;
	const std::vector<Pt> straight{ { 100.0, 0.0 }, { 100.0, 50.0 }, { 100.0, 200.0 } };
	test::gameFact(std::fabs(knav::Walker::speedLimit({ 100.0, 0.0, 0.0 }, straight, 1, 70.0, 200.0, clearance) - 70.0) < 1.0e-9,
		"a straight route 200 away limited the speed", "findings/move_kinematics.md");
	// The end: brakes at exactly accel, speed = sqrt(2 a d).
	const double lim = knav::Walker::speedLimit({ 100.0, 0.0, 190.0 }, straight, 2, 70.0, 200.0, clearance);
	test::gameFact(std::fabs(lim - std::sqrt(2.0 * 200.0 * 10.0)) < 1.0e-6, "the end's limit is not sqrt(2 a d): " + std::to_string(lim), "findings/move_kinematics.md");
	// A 90 degree corner slows the approach below the run speed once it is within braking reach; far off it does not.
	const std::vector<Pt> corner{ { 0.0, 100.0 }, { 100.0, 100.0 }, { 100.0, 1000.0 } };
	test::gameFact(knav::Walker::speedLimit({ 0.0, 0.0, 0.0 }, corner, 0, 70.0, 200.0, clearance) > 69.9, "a corner 100 away already limits the speed", "findings/move_kinematics.md");
	const double cornerLimit = knav::Walker::speedLimit({ 0.0, 0.0, 98.0 }, corner, 0, 70.0, 200.0, clearance);
	test::gameFact(cornerLimit < 69.0 && cornerLimit > 30.0, "a 90 degree corner 2 away limits the speed to " + std::to_string(cornerLimit), "findings/move_kinematics.md");
	const std::vector<Pt> gentle{ { 0.0, 100.0 }, { 0.0, 150.0 }, { 0.0, 1000.0 } };
	test::gameFact(knav::Walker::speedLimit({ 0.0, 0.0, 90.0 }, gentle, 0, 70.0, 200.0, clearance) > 69.9, "collinear route points limited the speed", "findings/move_kinematics.md");
	// D5, the corner's measured room (k16.8.23): a slow turner (a pack animal, accel 30) at a 90 degree corner a leg's length off. Open ground (40 u beyond
	// the vertex) keeps more speed than the footprint (4) gave; a doorway (no more room than the footprint: the caller floors it there) still brakes well under the run speed.
	const std::vector<Pt> bend{ { 0.0, 60.0 }, { 0.0, 100.0 }, { 100.0, 100.0 }, { 100.0, 1000.0 } }; // the corner is the second point (the first has the walker's own line as its leg in)
	const auto speedWith = [&](double space)
	{
		const knav::Walker::Room room = [space](double, double, double, double, double, double) { return space; };
		return knav::Walker::speedLimit({ 0.0, 0.0, 50.0 }, bend, 0, 200.0, 30.0, 4.0, true, 0.0, 1.0, 0.0, room);
	};
	const double footprintSpeed = knav::Walker::speedLimit({ 0.0, 0.0, 50.0 }, bend, 0, 200.0, 30.0, 4.0, true);
	test::gameFact(speedWith(40.0) > footprintSpeed + 5.0, "open ground did not keep more speed than the footprint: " + std::to_string(speedWith(40.0)), "findings/move_kinematics.md");
	test::gameFact(std::fabs(speedWith(4.0) - footprintSpeed) < 1.0e-9 && speedWith(4.0) < speedWith(40.0), "a doorway did not brake: " + std::to_string(speedWith(4.0)), "findings/move_kinematics.md");
	test::gameFact(knav::cornerSpeed(kPi, 200.0, clearance) < 1.0e-6, "a reversal is not a full stop", "findings/move_kinematics.md");
	test::gameFact(knav::cornerSpeed(0.5, 200.0, clearance) > knav::cornerSpeed(1.5, 200.0, clearance), "a sharper corner is not slower", "findings/move_kinematics.md");
}

struct Rig
{
	Simulation sim;
	std::uint64_t id = 0;

	Rig(const std::shared_ptr<const CombatData>& data, const kdata::GameData& gd, const std::shared_ptr<MeshNavigator>& nav, const knav::Position& spot)
		: sim(Simulation::load(KENSHI_DATA, 77))
	{
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(data, settings);
		sim.enableNavigation(nav);
		std::uint64_t rng = 12345;
		std::string sid;
		for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("CHARACTER")))
		{
			if (r->name == "Escaped Servant")
				sid = r->stringID;
		}
		state::Fighter f = data->makeFighter(gd, sid, "", rng);
		f.team = 0;
		f.playerControlled = true;
		f.x = spot.x;
		f.y = spot.y;
		f.z = spot.z;
		id = sim.spawnFighter(std::move(f)).get<state::Id>()->value;
	}

	const state::Fighter& fighter() const { return *sim.combat()->find(id); }
};

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::fixture(argc == 2, "usage: ksim_walk_kinematics HUB.knav");
		pureFunctions();

		const kdata::GameData gd = kworld::loadMergedGameData(KENSHI_DATA);
		const std::shared_ptr<const CombatData> data = CombatData::build(gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);
		// Where the walks start: the middle of the largest polygon of the loaded mesh (open ground; the corner walks search their own starts).
		const std::vector<knav::Position> spots = meshfix::openSpots(*nav, 40, 100.0);
		test::fixture(!spots.empty(), "no open ground on the mesh");
		const knav::Position start = spots.front();

		// ---- a long walk: ramps at 10 u/s per tick, brakes into the end at no more than accel, the yaw turns no faster than 20 rad/s ----
		{
			Rig rig(data, gd, nav, start);
			const state::Fighter& f0 = rig.fighter();
			Route route;
			for (const double d : { 400.0, 300.0, 220.0, 160.0 })
			{
				for (int k = 0; k < 8 && !route.found; ++k)
				{
					const Route r = nav->routeFrom({ f0.x, f0.y, f0.z }, f0.x + std::sin(k * 0.785398) * d, f0.z + std::cos(k * 0.785398) * d);
					if (r.found && r.points.size() >= 2)
					{
						double length = 0.0;
						for (std::size_t i = 1; i < r.points.size(); ++i)
							length += std::hypot(r.points[i].x - r.points[i - 1].x, r.points[i].z - r.points[i - 1].z);
						if (length > 150.0)
							route = r;
					}
				}
				if (route.found)
					break;
			}
			test::fixture(route.found, "no routable walk of 150+ units from the largest open ground");
			const double endX = route.points.back().x;
			const double endZ = route.points.back().z;
			rig.sim.enqueue(Command::fighterMoveTo(state::Id{ rig.id }, std::move(route.points), std::move(route.heights), 3));
			double prev = 0.0;
			double top = 0.0;
			double worstBrake = 0.0;
			double worstTurn = 0.0;
			double yaw = rig.fighter().yaw;
			int rampTicks = 0;
			int n = 0;
			for (; n < 4000; ++n)
			{
				rig.sim.tick();
				const state::Fighter& f = rig.fighter();
				if (n == 0)
					test::gameFact(std::fabs(f.forwardSpeed - 10.0) < 1.0e-6, "the first walking tick is not accel x dt: " + std::to_string(f.forwardSpeed), "findings/move_kinematics.md");
				worstTurn = std::max(worstTurn, std::fabs(wrap(f.yaw - yaw)));
				yaw = f.yaw;
				worstBrake = std::max(worstBrake, (prev - f.forwardSpeed) / kDt); // the arrival tick too: no snap to 0 from speed (kenshi-k16.8.9)
				if (f.forwardSpeed > top + 1.0e-9)
					rampTicks = n + 1;
				top = std::max(top, f.forwardSpeed);
				prev = f.forwardSpeed;
				if (!f.walking())
					break;
			}
			const state::Fighter& f = rig.fighter();
			test::invariant(!f.walking() && n < 4000, "the walk did not finish");
			test::gameFact(std::hypot(f.x - endX, f.z - endZ) <= 1.0, "did not end on the route's last waypoint", "findings/move_kinematics.md"); // the arrival reach (bq16_deadlocks.md Q2)
			test::gameFact(worstTurn <= knav::kTurnRate * kDt + 1.0e-9, "the yaw turned faster than 20 rad/s in a tick", "findings/move_kinematics.md");
			test::gameFact(worstBrake <= 200.0 + 1.0e-6, "braked harder than the acceleration: " + std::to_string(worstBrake), "findings/move_kinematics.md");
			test::gameFact(top > 60.0 && rampTicks >= 6 && rampTicks <= 10, "the ramp to the run speed took " + std::to_string(rampTicks)
				+ " ticks (top " + std::to_string(top) + ")", "findings/move_kinematics.md");
			std::cout << "walk: top " << top << " u/s after " << rampTicks << " ticks, worst brake " << worstBrake << " u/s^2, worst turn "
				<< worstTurn << " rad/tick, " << n << " ticks\n";
		}

		// ---- the live numbers (move_kinematics.md, msmove): standstill to run speed, the stop distance, a 90-degree corner as an arc ----
		{
			Rig rig(data, gd, nav, start);
			const state::Fighter& f0 = rig.fighter();
			// A straight route: the walk the long-walk block found, or any two-point route of 200+ units.
			Route straight;
			for (int k = 0; k < 16 && !straight.found; ++k)
			{
				const double a = k * 0.392699;
				const Route r = nav->routeFrom({ f0.x, f0.y, f0.z }, f0.x + std::sin(a) * 260.0, f0.z + std::cos(a) * 260.0);
				if (r.found && r.points.size() == 2 && std::hypot(r.points[1].x - f0.x, r.points[1].z - f0.z) > 200.0)
					straight = r;
			}
			test::fixture(straight.found, "no straight 200+ unit route from the largest open ground");
			const double sx = f0.x;
			const double sz = f0.z;
			const double endX = straight.points.back().x;
			const double endZ = straight.points.back().z;
			rig.sim.enqueue(Command::fighterMoveTo(state::Id{ rig.id }, std::move(straight.points), std::move(straight.heights), 5));
			double runTime = -1.0;
			double runDistance = 0.0;
			double brakeStart = -1.0; // the distance to the end where the speed first fell below the run speed
			for (int n = 0; n < 400; ++n)
			{
				rig.sim.tick();
				const state::Fighter& f = rig.fighter();
				const double speed = std::hypot(f.velX, f.velZ);
				if (runTime < 0.0 && speed >= 70.0 - 0.5)
				{
					runTime = (n + 1) * kDt;
					runDistance = std::hypot(f.x - sx, f.z - sz);
				}
				if (runTime >= 0.0 && brakeStart < 0.0 && speed < 70.0 - 0.5)
					brakeStart = std::hypot(endX - f.x, endZ - f.z);
				if (!f.walking())
					break;
			}
			// 0 -> 68 in 0.33-0.36 s (5 live runs); v^2 / 2a = 12.25 u (5 x 10 u/s steps of the 20 Hz tick make 14).
			test::gameFact(runTime > 0.29 && runTime < 0.41, "standstill to the run speed took " + std::to_string(runTime) + " s (live 0.33-0.36)", "findings/move_kinematics.md");
			test::gameFact(runDistance > 10.0 && runDistance < 16.0, "the run-up covered " + std::to_string(runDistance) + " u (v^2/2a = 12.25)", "findings/move_kinematics.md");
			// The stop starts ~10-11 u before the goal (v^2/2a, minus the last glide frame); 7 u of margin each way.
			test::gameFact(brakeStart > 8.0 && brakeStart < 16.0, "the stop began " + std::to_string(brakeStart) + " u before the end (live 10-12)", "findings/move_kinematics.md");
		}
		{
			// Two run-speed corners, each walked from rest by the corridor walker (kenshi-e9s9.23). The speeds are per-tick displacement / dt.
			// The corners are found on the loaded mesh, not typed (kenshi-k16.15.174; the typed pairs were re-pinned at every ground recipe): from the
			// open spots, goals on a 20 u grid whose route has 3 points, 90+ u legs and a bend of 0.8-1.2 rad (46-69 degrees); the speed bounds are
			// rwh.308's exe numbers (min speed 46-94 % of run, never more than 6.73 u/s lost in a tick), applied to these corners.
			struct Corner
			{
				Pt start;
				double startY;
				Pt goal;
				Pt vertex;
				double bend;
			};
			std::vector<Corner> corners;
			for (const knav::Position& s0 : spots)
			{
				for (double gz = -320.0; gz <= 320.0 && corners.size() < 2; gz += 20.0)
				{
					for (double gx = -320.0; gx <= 320.0 && corners.size() < 2; gx += 20.0)
					{
						const Route r = nav->routeFrom({ s0.x, s0.y, s0.z }, s0.x + gx, s0.z + gz);
						if (!r.found || r.approach || r.points.size() != 3)
							continue;
						const double ax = r.points[1].x - s0.x, az = r.points[1].z - s0.z;
						const double bx = r.points[2].x - r.points[1].x, bz = r.points[2].z - r.points[1].z;
						const double la = std::hypot(ax, az), lb = std::hypot(bx, bz);
						if (la < 90.0 || lb < 90.0)
							continue;
						const double bend = std::acos(std::clamp((ax * bx + az * bz) / (la * lb), -1.0, 1.0));
						if (bend < 0.8 || bend > 1.2)
							continue;
						bool distinct = true;
						for (const Corner& c : corners)
							distinct = distinct && std::hypot(c.vertex.x - r.points[1].x, c.vertex.z - r.points[1].z) >= 40.0;
						if (distinct)
							corners.push_back({ { s0.x, s0.z }, s0.y, { r.points[2].x, r.points[2].z }, { r.points[1].x, r.points[1].z }, bend });
					}
				}
				if (corners.size() >= 2)
					break;
			}
			test::fixture(corners.size() >= 2, "no two corners (3-point routes with 90+ u legs and a 0.8-1.2 rad bend) on the mesh");
			struct CornerRun
			{
				double minSpeed = 1.0e9; // while more than 60 u from the goal and after the run speed was reached
				double closest = 1.0e9;  // body centre to the vertex
				double worstLoss = 0.0;  // largest single-tick speed loss, same window
				double top = 0.0;
				int ticks = 0;
			};
			const auto cornerRun = [&](const Corner& corner, bool vertexIsWall = false)
			{
				Rig rig(data, gd, nav, { corner.start.x, corner.startY, corner.start.z });
				state::Fighter* mover = fighterOf(rig.sim, rig.id);
				const double goalX = corner.goal.x;
				const double goalZ = corner.goal.z;
				const double vertexX = corner.vertex.x;
				const double vertexZ = corner.vertex.z;
				Route route;
				{
					const Route r = nav->routeFrom({ mover->x, mover->y, mover->z }, goalX, goalZ);
					test::fixture(r.found && r.points.size() == 3, "the corner's route is not the 3-point route it was found with");
					route = r;
				}
				if (std::getenv("WALK_TRACE") != nullptr)
					for (const state::GroundPoint& gp : route.points)
						std::cout << "route " << gp.x << " " << gp.z << "\n";
				rig.sim.enqueue(Command::fighterMoveTo(state::Id{ rig.id }, std::move(route.points), std::move(route.heights), 6));
				CornerRun out;
				double px = mover->x, pz = mover->z, prev = 0.0;
				bool atSpeed = false;
				std::vector<Pt> walls;
				if (vertexIsWall)
					walls.push_back({ vertexX, vertexZ });
				for (int n = 0; n < 900; ++n)
				{
					rig.sim.tick();
					const state::Fighter& f = rig.fighter();
					if (n == 0)
						for (const state::RoutePortal& pt : f.portals)
						{
							// The corridor's wall vertices: a portal end with a wall within the push range (9 u = r + 5), measured at plan time.
							if (!pt.isPoint() && pt.clearLeft < 9.0f)
								walls.push_back({ pt.lx, pt.lz });
							if (!pt.isPoint() && pt.clearRight < 9.0f)
								walls.push_back({ pt.rx, pt.rz });
						}
					if (n == 0 && std::getenv("WALK_TRACE") != nullptr)
						for (const state::RoutePortal& pt : f.portals)
							std::cout << "portal L " << pt.lx << " " << pt.lz << " R " << pt.rx << " " << pt.rz << " clr " << pt.clearLeft << " " << pt.clearRight << " pt " << pt.point << "\n";
					const double speed = std::hypot(f.x - px, f.z - pz) / kDt;
					px = f.x;
					pz = f.z;
					out.top = std::max(out.top, speed);
					for (const Pt& wall : walls)
						out.closest = std::min(out.closest, std::hypot(f.x - wall.x, f.z - wall.z));
					if (std::getenv("WALK_TRACE") != nullptr)
						std::cout << "t" << n << " v " << speed << " fwd " << f.forwardSpeed << " pos " << f.x << " " << f.z << " dVertex " << std::hypot(f.x - vertexX, f.z - vertexZ) << "\n";
					atSpeed = atSpeed || speed > 69.0;
					if (atSpeed && std::hypot(f.x - goalX, f.z - goalZ) > 60.0)
					{
						out.minSpeed = std::min(out.minSpeed, speed);
						out.worstLoss = std::max(out.worstLoss, prev - speed);
					}
					prev = speed;
					out.ticks = n + 1;
					if (!f.walking())
						break;
				}
				return out;
			};
			const CornerRun first = cornerRun(corners[0]);
			std::cout << "corner A (bend " << corners[0].bend << " rad): min " << first.minSpeed << " u/s, closest " << first.closest << " u, worst loss " << first.worstLoss << " u/s per tick, " << first.ticks << " ticks\n";
			test::gameFact(first.minSpeed >= 0.4 * 70.0, "corner A slowed to " + std::to_string(first.minSpeed) + " u/s (exe 46-94 % of run, rwh.308)", "findings/move_kinematics.md");
			test::gameFact(first.closest >= 5.0, "corner A's closest approach was " + std::to_string(first.closest) + " u (exe 5.4-7.0)", "findings/move_kinematics.md");
			test::gameFact(first.worstLoss <= 200.0 * kDt + 1.0, "corner A lost " + std::to_string(first.worstLoss) + " u/s in a tick (exe max 6.73)", "findings/move_kinematics.md");
			const CornerRun second = cornerRun(corners[1]);
			std::cout << "corner B (bend " << corners[1].bend << " rad): min " << second.minSpeed << " u/s, closest " << second.closest << " u, " << second.ticks << " ticks\n";
			// Pinned: no stop (a corner passes close to a wall vertex).
			test::pin(second.minSpeed > 5.0, "corner B stopped the walker (" + std::to_string(second.minSpeed) + " u/s)");
			test::gameFact(second.closest >= 5.0, "corner B passed " + std::to_string(second.closest) + " u from a wall vertex (exe holds 5.4)", "findings/move_kinematics.md");
		}

		// ---- turn in place: drive 0 in the drive hold turns towards the heading with no translation ----
		{
			Rig rig(data, gd, nav, start);
			rig.sim.enqueue(Command::fighterDrive(state::Id{ rig.id }, 1, 0.0, 1));
			rig.sim.run(10);
			test::invariant(rig.fighter().forwardSpeed > 30.0 && rig.fighter().hold, "the drive did not start");
			rig.sim.enqueue(Command::fighterDrive(state::Id{ rig.id }, 0, 0.0, 2)); // a plain stop at the current heading: a no-op turn
			rig.sim.tick();
			test::invariant(rig.fighter().forwardSpeed == 0.0, "a drive 0 did not stop the character");
			const double x = rig.fighter().x;
			const double z = rig.fighter().z;
			const double heading = 2.4; // 2.4 rad takes 3 ticks at 1 rad per tick
			rig.sim.enqueue(Command::fighterDrive(state::Id{ rig.id }, 0, heading, 3));
			double yaw = rig.fighter().yaw;
			double worst = 0.0;
			int turned = 0;
			for (int t = 0; t < 30; ++t)
			{
				rig.sim.tick();
				const state::Fighter& f = rig.fighter();
				worst = std::max(worst, std::fabs(wrap(f.yaw - yaw)));
				yaw = f.yaw;
				test::gameFact(f.x == x && f.z == z && f.forwardSpeed == 0.0, "a turn in place translated", "findings/move_kinematics.md");
				if (std::fabs(wrap(f.yaw - heading)) < 1.0e-9 && turned == 0)
					turned = t + 1;
			}
			test::gameFact(turned >= 1 && turned <= 4, "the turn to the heading took " + std::to_string(turned) + " ticks", "findings/move_kinematics.md");
			test::gameFact(worst <= knav::kTurnRate * kDt + 1.0e-9 && worst > 0.5, "the turn per tick was " + std::to_string(worst), "findings/move_kinematics.md");
			test::gameFact(rig.fighter().hold && rig.fighter().x == x, "the turn left the hold or moved", "findings/move_kinematics.md");
			// Held A/D at 2 rad/s: a heading step of 0.1 rad each tick is followed exactly, still without translation.
			double h = heading;
			for (int t = 0; t < 20; ++t)
			{
				h = wrap(h + 0.1);
				rig.sim.enqueue(Command::fighterDrive(state::Id{ rig.id }, 0, h, 4 + t));
				rig.sim.tick();
				test::gameFact(std::fabs(wrap(rig.fighter().yaw - h)) < 1.0e-9 && rig.fighter().x == x && rig.fighter().z == z,
					"a held-key heading step was not followed in place", "findings/move_kinematics.md");
			}
			// A character that is not in the hold ignores a drive 0's heading (a plain stop is as before).
			Rig free(data, gd, nav, start);
			const double before = free.fighter().yaw;
			free.sim.enqueue(Command::fighterDrive(state::Id{ free.id }, 0, 2.0, 1));
			free.sim.run(5);
			test::gameFact(free.fighter().yaw == before, "a drive 0 turned a character that was not in the drive hold", "findings/move_kinematics.md");
		}

		std::cout << "ksim_walk_kinematics ok\n";
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << "\n";
		return 1;
	}
	return 0;
}
