// A fighter pushed or backing off a ledge stays on its own floor (user 2026-11-11, kenshi-h2v.26 / h2v.30: "Agnu dodged backward. He teleported from the top
// ledge, down to the ramp, then back up to the ledge, and then settled on the ramp. Very ugly."). OURS, a rewrite rule (ENGAGEMENT.md 15): a backward move stays
// on walkable ground continuous with where it started: no drop off a ledge, no snap between levels, no jitter between two heights; a step that is not walkable
// is shortened or skipped. The same three set-ups as ksim_fight_wall, but at the edge of an upper floor over a lower one (the Hub's upper floor near the Bar,
// about 66 u above the floor below) instead of a wall, every tick of every fighter logged (y range per fighter, printed):
//  1. a pile of upright fighters stacked at the ledge pushes each other (and so one of them) off it for 30 s.
//  2. a real fight with one fighter's back to the ledge, attackers on the open side, 60 s.
//  3. knocked-out bodies piled at the ledge.
//  4. a fighter set 3 u past the edge at the upper floor's height (over the lower floor): `correct()` must bring it back to its own level.
//  5. a fighter set 2, 6 and 12 u past the edge of a ledge with a stair flight beside it (the Hub's, at -51094 2512: the floor y 1649.5, the stairs 7 u down at
//     the edge): it ends back on its own floor. Before kenshi-h2v.30 `correct()` snapped to the nearest mesh point and the 12 u case landed on the stairs.
// "Changed level" is: a y more than 8 u from the upper floor's, or a jump in y of more than 1.5 in one step, or an up-then-down jump of more than 1 u within 2 s
// (a flip-flop between two heights). Walking down a stair flight is not one: the stairs' top joins the floor in the mesh (a fight at it is not a test of this).
// argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "ksim/combat/combat.hpp"
#include "ksim/nav/navigator.hpp"

#include "kworld/gamedata.hpp"

#include "mesh_fixture.hpp"
#include "test_class.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

constexpr double kDt = 0.05;
// The area is an upper floor found on the loaded mesh (meshfix::upperFloors: a surface with another 60-130 u under it), not a typed spot (kenshi-k16.15.174).
constexpr double kAreaRadius = 70.0;
constexpr double kStairRadius = 250.0;
struct Area
{
	double x = 0.0;
	double z = 0.0;
	double upperY = 0.0;
};
constexpr double kMaxStep = 4.0;
// The step a fighter turns unconscious or dead is a placement, not movement (user 2026-11-22, kenshi-9zwr: "a knockout ground position is NOT movement"): the
// body is put at its rest point, kMaxStep + the knockback + the downhill slide cap (CombatArena::rollRagdoll).
constexpr double kKoPlaceStep = 4.0 + 3.0 + 8.0;
constexpr double kMaxRise = 1.5;
// The upper floor's own slope; the lower floor is 60 u or more under it.
constexpr double kLevelSlack = 8.0;
// A fighter put beside a stair flight ends within this of the ledge's height (the stairs are 7 u down).
constexpr double kStairSlack = 4.0;

struct Wall
{
	double x = 0.0; // the point where a probe from the house's middle was stopped
	double z = 0.0;
	double ux = 0.0; // unit direction from the floor toward the ledge
	double uz = 0.0;
	double y = 0.0;
};

struct Rig
{
	const kdata::GameData& gd;
	std::shared_ptr<const CombatData> data;
	std::shared_ptr<MeshNavigator> nav;
	CombatArena arena;
	const kdata::Record* servant = nullptr;
	Wall wall;
	std::uint64_t rng = 7;
	std::uint64_t nextId = 1;
	std::vector<std::uint64_t> ids;
	std::vector<state::Fighter> last;
	std::string failure;
	double slack = kLevelSlack;
	std::uint64_t corrections = 0; // this step's correct() snaps
	std::vector<bool> fromUpper; // per fighter: its steps since it was last on the upper floor were all continuous mesh surface
	double maxRise = kMaxRise; // a stair riser is allowed where the set-up has stairs
	std::vector<int> lastJumpStep; // per fighter: the step and direction of its last jump in y over 1 u, for the flip-flop check
	std::vector<int> lastJumpDir;
	double yLo = 1.0e9; // every tick of every fighter: the y range seen
	double yHi = -1.0e9;

	Rig(const kdata::GameData& g, std::shared_ptr<const CombatData> d, std::shared_ptr<MeshNavigator> n, const Wall& w, std::uint64_t seed)
		: gd(g)
		, data(std::move(d))
		, nav(std::move(n))
		, arena(data, CombatSettings{}, seed)
		, wall(w)
	{
		for (const kdata::Record* r : gd.byType(kworld::itemTypeByName("CHARACTER")))
		{
			if (r->name == "Escaped Servant")
				servant = r;
		}
		test::fixture(servant != nullptr, "no Escaped Servant");
		arena.setNavigation(nav);
	}

	// A fighter `back` units back from the ledge (along -u) and `side` along it.
	std::uint64_t spawn(double back, double side, int team, bool fights)
	{
		state::Fighter f = data->makeFighter(gd, servant->stringID, "", rng);
		f.ranged = state::FighterRanged{};
		f.x = wall.x - wall.ux * back - wall.uz * side;
		f.z = wall.z - wall.uz * back + wall.ux * side;
		f.y = nav->walker().snap({f.x, wall.y, f.z}, 10.0).value_or(knav::Position{f.x, wall.y, f.z}).y; // the floor under it
		f.yaw = std::atan2(-wall.ux, -wall.uz);
		f.team = team;
		f.playerControlled = !fights;
		const std::uint64_t id = nextId++;
		arena.add(id, std::move(f));
		ids.push_back(id);
		last.push_back(*arena.find(id));
		return id;
	}
	state::Fighter& me(std::uint64_t id) { return *arena.find(id); }
	// This step's separation push on a fighter: CombatArena's depenetration moves a body by up to kDepenetrateCap (10 u) in one
	// frame, no dt (s77_static.md c), so a step may exceed kMaxStep by exactly that push; a snap or level jump still trips it.
	double pushed(std::uint64_t id) const
	{
		for (const CombatArena::Member& m : arena.members())
		{
			if (m.id == id)
				return std::hypot(m.pushX, m.pushZ);
		}
		return 0.0;
	}

	static bool koStep(const state::Fighter& from, const state::Fighter& to)
	{
		return (to.unconscious && !from.unconscious) || (to.dead && !from.dead);
	}

	// A step along one continuous mesh surface is not a jump however steep it is: the mesh height at the step's midpoint lies within 0.5 u of the
	// midpoint of the two heights (the walker is on a stair or ramp polygon). Seen: Hub bar upper floor, the stair at about (-51140, 2620) (seed 6, step 831)
	// climbs 1.4 u per u (a 55 degree ramp: y 1644.2 -> 1642.6 over 1.3 u), which the furniture clearance of k16.7.89 now puts a fighter on.
	bool continuousSurface(const state::Fighter& from, const state::Fighter& to) const
	{
		const double midY = 0.5 * (from.y + to.y);
		const double tolerance = 1.0 + 0.5 * std::fabs(to.y - from.y); // a stair's joints bend the surface under a step; a void under it has none within reach
		const auto surface = nav->walker().surfaceY(0.5 * (from.x + to.x), midY, 0.5 * (from.z + to.z), tolerance + 0.5);
		return surface && std::fabs(*surface - midY) <= tolerance;
	}

	// A fighter off the upper floor's height is still on that level while every step since it left the floor was along one continuous mesh surface
	// (continuousSurface): walking down a stair that joins the upper floor is movement in a fight, a drop across a gap is not. Seen: Hub bar stair at
	// (-51139, 2620.5), seed 6, a retreat down the 55 degree stair from the upper floor (y 1647.9) to 1639.5 in continuous steps (k16.7.89).
	bool stairFromUpper(std::size_t i, const state::Fighter& from, const state::Fighter& to)
	{
		fromUpper.resize(ids.size(), true);
		if (fromUpper[i] && continuousSurface(from, to))
			return true;
		fromUpper[i] = false;
		return false;
	}

	// One step, then the checks on everybody; the first failure is kept with who, when and how.
	void step(int n)
	{
		const std::uint64_t corrected = arena.positionCorrections();
		arena.step(kDt);
		corrections = arena.positionCorrections() - corrected;
		for (std::size_t i = 0; i < ids.size() && failure.empty(); ++i)
		{
			const state::Fighter& f = me(ids[i]);
			const state::Fighter& was = last[i];
			yLo = std::min(yLo, f.y);
			yHi = std::max(yHi, f.y);
			const double moved = std::hypot(f.x - was.x, f.z - was.z);
			std::string what;
			fromUpper.resize(ids.size(), true);
			if (std::fabs(f.y - wall.y) <= slack)
				fromUpper[i] = true;
			if (!nav->walker().onMesh({f.x, f.y, f.z}))
				what = "off the mesh";
			else if (std::fabs(f.y - wall.y) > slack && !stairFromUpper(i, was, f))
				what = "on another level (y " + std::to_string(f.y) + ", the upper floor is " + std::to_string(wall.y) + ")";
			else if (moved > (koStep(was, f) ? kKoPlaceStep : kMaxStep + pushed(ids[i])))
				what = "teleported " + std::to_string(moved) + " u in one step";
			else if (std::fabs(f.y - was.y) > maxRise && !continuousSurface(was, f))
				what = "jumped " + std::to_string(f.y - was.y) + " in height in one step";
			// A step along one continuous mesh surface is walking, not a jump: the Hub bar stair is 55 degrees, and a fighter running it at 31 u/s changes y by
			// 1.3 per step both ways (seed 5: down it at steps 1060-1072, up it again from 1089, each step on the stair's surface). The flip-flop is the user's
			// teleport between the ledge and the ramp (kenshi-h2v.26): discontinuous steps.
			if (what.empty() && std::fabs(f.y - was.y) > 1.0 && !continuousSurface(was, f))
			{
				// the user's shot: down the ramp and back up to the ledge within moments is a flip-flop, whatever each step's size
				lastJumpStep.resize(ids.size(), -1000);
				lastJumpDir.resize(ids.size(), 0);
				const int dir = f.y > was.y ? 1 : -1;
				if (lastJumpDir[i] == -dir && n - lastJumpStep[i] < 40)
					what = "flip-flopped between two heights (y " + std::to_string(was.y) + " -> " + std::to_string(f.y) + ", the opposite jump " + std::to_string(n - lastJumpStep[i]) + " steps ago)";
				lastJumpStep[i] = n;
				lastJumpDir[i] = dir;
			}
			if (!what.empty())
			{
				what += " [corrections " + std::to_string(corrections) + " state " + std::to_string(static_cast<int>(f.state)) + " drive " + std::to_string(static_cast<int>(f.drive)) + " fwd " + std::to_string(f.forwardSpeed) + " lat " + std::to_string(f.lateralSpeed) + " at " + std::to_string(f.x) + " " + std::to_string(f.z) + " y " + std::to_string(f.y) + ", before " + std::to_string(was.x) + " " + std::to_string(was.z) + " y " + std::to_string(was.y) + "]";
			}
			if (!what.empty())
				failure = "fighter " + std::to_string(ids[i]) + " at step " + std::to_string(n) + ": " + what;
			last[i] = f;
		}
	}
	void run(int steps)
	{
		for (int i = 0; i < steps && failure.empty(); ++i)
			step(i);
	}
};

// The ledge with the most upper floor behind it: a flat straight edge (probes 10 u to each side stop at the same distance), a lower floor under the far
// side of it, and at least 40 u of upper floor behind the edge point. The returned wall point is the edge; y is the upper floor's.
std::optional<Wall> findLedge(const MeshNavigator& nav, const Area& area)
{
	Wall best;
	double bestRoom = 0.0;
	for (double z = area.z - kAreaRadius; z <= area.z + kAreaRadius; z += 3.0)
	{
		for (double x = area.x - kAreaRadius; x <= area.x + kAreaRadius; x += 3.0)
		{
			const auto up = nav.walker().surfaceY(x, area.upperY, z, 3.0);
			if (!up || *up < area.upperY - 8.0 || *up > area.upperY + 8.0)
				continue;
			for (int k = 0; k < 24; ++k)
			{
				const double angle = k * 0.26179938779914946;
				const double ux = std::sin(angle);
				const double uz = std::cos(angle);
				const auto probe = [&](double side, double dir)
				{
					return nav.walker().step({x - uz * side, *up, z + ux * side}, dir * ux * 400.0, dir * uz * 400.0);
				};
				const knav::StepResult mid = probe(0.0, 1.0);
				const knav::StepResult left = probe(10.0, 1.0);
				const knav::StepResult right = probe(-10.0, 1.0);
				if (!mid.blocked || !left.blocked || !right.blocked || mid.moved > 12.0)
					continue;
				if (std::fabs(left.moved - mid.moved) > 2.0 || std::fabs(right.moved - mid.moved) > 2.0 || std::fabs(mid.at.y - *up) > 3.0)
					continue;
				const double ex = mid.at.x;
				const double ez = mid.at.z;
				const auto below = nav.walker().surfaceY(ex + ux * 6.0, 1580.0, ez + uz * 6.0, 14.0);
				if (!below || *below > *up - 30.0)
					continue;
				const knav::StepResult back = nav.walker().step({ex, mid.at.y, ez}, -ux * 400.0, -uz * 400.0);
				if (back.moved > bestRoom)
				{
					bestRoom = back.moved;
					best = {ex, ez, ux, uz, mid.at.y};
				}
			}
		}
	}
	if (bestRoom < 40.0)
		return std::nullopt;
	return best;
}

struct StairLedge
{
	knav::Position edge;
	double ux = 0.0; // toward the ledge
	double uz = 0.0;
	knav::Position over; // 2 u past the edge, at the edge's height
	double nearestY = 0.0; // where the plain nearest-point snap of `over` goes
};

// Ledges whose nearest-point snap from 3 u past the edge lands on another level (more than 6 u up or down) while the edge itself is 3 u away.
// No "own-height polygon within 4 u" pre-filter: two bakes of one source differ in whether that vertical-window snap finds the floor (CI's cached hub.knav
// returned none at the same ledge, kenshi-k16.7.644); the per-ledge check in section 5 (back on the edge's own floor) is what proves the floor is there.
std::vector<StairLedge> findStairLedges(const MeshNavigator& nav, const Area& area, std::size_t most)
{
	std::vector<StairLedge> found;
	for (double z = area.z - kStairRadius; z <= area.z + kStairRadius && found.size() < most; z += 3.0)
	{
		for (double x = area.x - kStairRadius; x <= area.x + kStairRadius && found.size() < most; x += 3.0)
		{
			const auto s = nav.walker().snap({x, area.upperY, z}, 30.0);
			if (!s)
				continue;
			for (int k = 0; k < 16; ++k)
			{
				const double ux = std::sin(k * 0.3926990817);
				const double uz = std::cos(k * 0.3926990817);
				const knav::StepResult r = nav.walker().step(*s, ux * 400.0, uz * 400.0);
				if (!r.blocked || r.moved > 3.0)
					continue;
				// 3 u past the edge, not 2: Detour prefers a polygon far below whose footprint is under the point (its distance is the height beyond a
				// climb) to a floor edge 2 u away once the stair is more than 7 u tall; the exact-height bake (k16.7.36) put this flight at 7.3.
				const knav::Position over{r.at.x + ux * 3.0, r.at.y, r.at.z + uz * 3.0};
				const auto nearest = nav.walker().snap(over, 256.0);
				if (!nearest || std::fabs(nearest->y - r.at.y) <= 6.0)
					continue;
				// the premise: the ledge is on the upper floor with the stairs below it (another level, or a mesh point above the edge, is not this set-up)
				if (std::fabs(r.at.y - area.upperY) > 8.0 || nearest->y >= r.at.y)
					continue;
				bool spread = true;
				for (const StairLedge& other : found)
					spread = spread && std::hypot(other.edge.x - r.at.x, other.edge.z - r.at.z) > 25.0;
				if (spread)
				{
					found.push_back({r.at, ux, uz, over, nearest->y});
					break;
				}
			}
		}
	}
	return found;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::fixture(argc == 2, "usage: ksim_fight_levels HUB.knav");
		const kdata::GameData gd = kworld::loadMergedGameData(KENSHI_DATA);
		const std::shared_ptr<const CombatData> data = CombatData::build(gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);
		test::fixture(nav != nullptr, "the Hub mesh did not load");
		// The first upper floor (largest first) with a flat ledge and 40 u of floor behind it.
		const std::vector<meshfix::Upper> uppers = meshfix::upperFloors(*nav, 12, 60.0);
		test::fixture(!uppers.empty(), "no upper floor with another surface 60-130 u under it on the mesh");
		Area area;
		std::optional<Wall> found;
		for (const meshfix::Upper& up : uppers)
		{
			area = { up.at.x, up.at.z, up.at.y };
			found = findLedge(*nav, area);
			if (found)
				break;
		}
		test::fixture(found.has_value(), "no ledge with 40 u of floor behind it on any of the " + std::to_string(uppers.size()) + " upper floors");
		const Wall wall = *found;
		std::printf("upper floor at (%.1f, %.1f) y %.1f; ledge at (%.1f, %.1f) y %.1f, toward (%.2f, %.2f)\n", area.x, area.z, area.upperY, wall.x, wall.z, wall.y, wall.ux, wall.uz);

		// ---- 1. a pile at the ledge: the depenetration push never carries anyone off it ----
		{
			Rig rig(gd, data, nav, wall, 5);
			for (int i = 0; i < 8; ++i)
				rig.spawn(2.0 + 0.3 * i, 0.4 * i - 1.5, 0, false);
			rig.run(600);
			test::invariant(rig.failure.empty(), "pile: " + rig.failure);
			std::printf("ok  pile: eight fighters stacked at the ledge for 30 s, none crossed (y %.1f..%.1f)\n", rig.yLo, rig.yHi);
		}

		// ---- 2. a fight with a back to the ledge ----
		for (std::uint64_t seed = 5; seed < 8; ++seed)
		{
			Rig rig(gd, data, nav, wall, seed);
			const std::uint64_t held = rig.spawn(3.0, 0.0, 0, true);
			rig.spawn(8.0, 3.0, 0, true);
			rig.spawn(8.0, -3.0, 0, true);
			for (int i = 0; i < 3; ++i)
				rig.spawn(16.0 + 2.0 * i, 6.0 * i - 6.0, 1, true);
			rig.run(1200);
			test::invariant(rig.failure.empty(), "fight (seed " + std::to_string(seed) + "): " + rig.failure);
			std::printf("ok  fight seed %llu: 60 s, back to the ledge, held fighter %s, nobody changed level or teleported (y %.1f..%.1f)\n",
				static_cast<unsigned long long>(seed), rig.me(held).dead ? "dead" : "alive", rig.yLo, rig.yHi);
		}

		// ---- 3. knocked out at the ledge, bodies piled on it ----
		{
			Rig rig(gd, data, nav, wall, 5);
			for (int i = 0; i < 6; ++i)
			{
				const std::uint64_t id = rig.spawn(1.5 + 0.2 * i, 0.3 * i - 1.0, 0, false);
				rig.me(id).unconscious = true;
				rig.me(id).koTimer = 1.0e6;
			}
			rig.run(600);
			test::invariant(rig.failure.empty(), "bodies: " + rig.failure);
			std::printf("ok  bodies: six knocked-out bodies piled at the ledge for 30 s, none crossed (y %.1f..%.1f)\n", rig.yLo, rig.yHi);
		}
		// ---- 4. put off the edge: correct() brings a fighter back to its own level ----
		{
			Rig rig(gd, data, nav, wall, 5);
			const std::uint64_t over = rig.spawn(0.0, 0.0, 0, false);
			rig.me(over).x = wall.x + wall.ux * 3.0; // past the edge, at the upper floor's height
			rig.me(over).z = wall.z + wall.uz * 3.0;
			rig.last[0] = rig.me(over);
			rig.run(40);
			test::invariant(rig.failure.empty(), "put off the edge: " + rig.failure);
			std::printf("ok  put off the edge: 3 u past it, back on the upper floor (y %.1f..%.1f)\n", rig.yLo, rig.yHi);
		}
		// ---- 5. beside a stair flight: the fighter goes back to its own floor, not onto the stairs ----
		{
			std::vector<StairLedge> ledges = findStairLedges(*nav, area, 3);
			for (std::size_t i = 0; i < uppers.size() && ledges.empty(); ++i)
				ledges = findStairLedges(*nav, { uppers[i].at.x, uppers[i].at.z, uppers[i].at.y }, 3);
			test::fixture(!ledges.empty(), "no stair-side ledge on an upper floor with its stairs below it on the mesh");
			for (const StairLedge& ledge : ledges)
			{
				for (const double past : {2.0, 6.0, 12.0})
				{
					Wall here = wall;
					here.y = ledge.edge.y;
					Rig rig(gd, data, nav, here, 5);
					const std::uint64_t id = rig.spawn(0.0, 0.0, 0, false);
					rig.me(id).x = ledge.edge.x + ledge.ux * past;
					rig.me(id).y = ledge.edge.y;
					rig.me(id).z = ledge.edge.z + ledge.uz * past;
					for (int i = 0; i < 20; ++i)
						rig.arena.step(kDt); // the first step's correct() is the whole move: not a walk, so not the Rig's step limits
					const state::Fighter& f = rig.me(id);
					const bool ok = nav->walker().onMesh({f.x, f.y, f.z}) && std::fabs(f.y - ledge.edge.y) <= kStairSlack;
					std::printf("%s  stair ledge (%.1f, %.1f) y %.1f, set %.0f u past the edge: now y %.1f, %.1f u back (the nearest point of the mesh at 3 u is on y %.1f)\n",
						ok ? "ok " : "BAD", ledge.edge.x, ledge.edge.z, ledge.edge.y, past, f.y, std::hypot(f.x - ledge.edge.x, f.z - ledge.edge.z), ledge.nearestY);
					test::invariant(ok, "a fighter set " + std::to_string(past) + " u past a stair-side ledge ended on y " + std::to_string(f.y) + ", not its own floor (y " + std::to_string(ledge.edge.y) + ")");
				}
			}
		}
		std::printf("ksim_fight_levels: ok\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << e.what() << "\n";
		return 1;
	}
}
