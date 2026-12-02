// kenshi-k16.7.397 (ARCHITECTURE "Positions", rule 9): a character contained in a cage or a bed holds the object as its place; the one reference point
// the sim keeps for it is the object's slot point from data (sight, shots). A cage / bed on an upper floor (a data height far above the carrier's
// level) puts the occupant at that height, and a character let out of the cage stands there, not at the terrain / carrier level. The cage as an
// interact target takes the cage's data height. Needs the world navmesh bake (argv[1]; exit 77 without the Heft region).
#include "ksim/core/simulation.hpp"
#include "ksim/world/interact.hpp"

#include "scenario_rig.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <cmath>
#include <iostream>

using namespace ksim;

int main(int argc, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/cage_prisoner.kscen"));
		const std::string world = argc > 1 ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_contained_place: SKIPPED: needs the world navmesh bake with the Heft region (pass its directory)\n";
			return 77;
		}
		scenario_rig::Rig rig(file, world, scenario_rig::Window{4, 7, 6, 9, 4});
		Simulation& sim = rig.sim;
		sim.newWorld();
		sim.run(1);
		const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 3);
		const std::uint64_t prisoner = placed.idOf.at(2);
		const std::uint64_t carrier = placed.idOf.at(1);
		const std::uint64_t key = sim.combat()->find(prisoner)->cageBuilding;
		test::require(key != 0, "the prisoner starts caged");
		const routines::SiteEntry* real = sim.cageOf(key);
		test::require(real != nullptr, "the cage site");
		sim.leaveCage(prisoner, 0, false);
		// An upper-floor cage: the same site with a layout floor 400 u above where the carrier stands.
		routines::SiteEntry upper = *real;
		upper.hasY = true;
		upper.y = sim.combat()->find(carrier)->y + 400.0;
		sim.imprison(carrier, prisoner, upper);
		const state::Fighter* in = sim.combat()->find(prisoner);
		test::require(in->cageBuilding == key, "put in the cage");
		test::require(std::fabs(in->y - upper.y) < 0.01, "contained: the place is the cage's slot point from data, not the carrier's level");
		sim.leaveCage(prisoner, 0, false);
		test::require(std::fabs(sim.combat()->find(prisoner)->y - upper.y) < 0.01, "let out: stands on the cage's floor, not the terrain level");
		// Sight and shots reach the slot point (the amendment): an attacker 8 u beside the contained character on the same level sees it, and a
		// shot from its muzzle is not blocked; the level is the object's, so no floor lies between them.
		{
			sim.imprison(carrier, prisoner, upper);
			const perception::Environment& env = sim.combat()->environment();
			state::Fighter shooter = *sim.combat()->find(carrier);
			const state::Fighter* held = sim.combat()->find(prisoner);
			shooter.x = held->x + 8.0;
			shooter.y = held->y;
			shooter.z = held->z;
			if (env.lineOfSight)
				test::require(env.lineOfSight(carrier, shooter, prisoner, *held), "a ranged attacker sees the character contained in the upper-floor cage");
			if (env.shotBlocker)
				test::require(env.shotBlocker({shooter.x, shooter.y + 20.0, shooter.z}, *held) < 0.0, "a shot reaches the character in the upper-floor cage");
			sim.leaveCage(prisoner, 0, false);
		}
		// The same in a bed on an upper floor: a hand-built bed site at the cage's spot, 400 u over the carrier.
		{
			routines::SiteEntry bed = upper;
			bed.hasNodeY = true;
			bed.nodeY = upper.y + 3.0;
			bed.nodes.clear();
			sim.putInBed(carrier, prisoner, bed);
			const state::Fighter* asleep = sim.combat()->find(prisoner);
			test::require(asleep->asleep && asleep->machineUse.in(), "the sleeper is in the bed machine");
			test::require(std::fabs(asleep->y - bed.nodeY) < 0.01, "contained in the bed: its place is the slot point from data (upper floor)");
			const double x0 = asleep->x, y0 = asleep->y, z0 = asleep->z;
			sim.run(40);
			asleep = sim.combat()->find(prisoner);
			test::require(asleep->x == x0 && asleep->y == y0 && asleep->z == z0, "the combat position correction leaves a sleeper in a bed alone");
			const perception::Environment& env = sim.combat()->environment();
			state::Fighter shooter = *sim.combat()->find(carrier);
			shooter.x = x0 + 8.0;
			shooter.y = y0;
			shooter.z = z0;
			if (env.lineOfSight)
				test::require(env.lineOfSight(carrier, shooter, prisoner, *asleep), "a ranged attacker sees the character asleep in the upper-floor bed");
			if (env.shotBlocker)
				test::require(env.shotBlocker({shooter.x, shooter.y + 20.0, shooter.z}, *asleep) < 0.0, "a shot reaches the sleeper in the upper-floor bed");
			// From outside: an attacker 400 u below on the ground level (the carrier's), the floor between, does not see the upper-floor sleeper.
			if (env.lineOfSight)
			{
				state::Fighter below = *sim.combat()->find(carrier);
				below.x = x0 + 8.0;
				below.y = y0 - 400.0;
				below.z = z0;
				test::require(!env.lineOfSight(carrier, below, prisoner, *asleep), "an attacker on the level below, the floor between, does not see the upper-floor sleeper");
			}
		}
		// Waking by a stealth KO order leaves the bed through the one snap (rule 3, kenshi-k16.7.401): a bed 12 u over the carrier's level, off the
		// mesh by that much, puts the woken sleeper back on the mesh, not at the bed's slot point.
		{
			routines::SiteEntry low = *real;
			low.hasY = true;
			low.y = sim.combat()->find(carrier)->y + 12.0;
			low.hasNodeY = true;
			low.nodeY = low.y;
			low.nodes.clear();
			sim.putInBed(carrier, prisoner, low);
			const state::Fighter* slept = sim.combat()->find(prisoner);
			test::require(slept->machineUse.in() && std::fabs(slept->y - low.nodeY) < 0.01, "a low bed holds its slot point");
			const std::string refused = sim.orderStealthKo(prisoner, carrier);
			test::require(refused.empty(), "the sleeper may order a stealth KO (refused: " + refused + ")");
			{
				const state::Fighter* woke = sim.combat()->find(prisoner);
				test::require(!woke->machineUse.in() && !woke->asleep, "the stealth KO order wakes the sleeper out of the bed");
				test::require(std::fabs(woke->y - low.nodeY) > 0.5, "it left the bed's slot point through the snap, onto the mesh");
				test::require(sim.navigation()->walker().snap({woke->x, woke->y, woke->z}, 0.5).has_value(), "it stands on the mesh");
			}
		}
		// The real Heft cage site (layout y 1174.32): its floor lies under the world heightfield (no hole in it), so a terrain test hid the whole
		// interior and a sleeper in a bed at ground level was seen from no point (k16.7.412). The building's hulls alone decide there.
		{
			routines::SiteEntry bed = *real;
			bed.hasNodeY = true;
			bed.nodeY = real->hasY ? real->y : sim.combat()->find(carrier)->y;
			bed.nodes.clear();
			sim.putInBed(carrier, prisoner, bed);
			const state::Fighter* asleep = sim.combat()->find(prisoner);
			const perception::Environment& env = sim.combat()->environment();
			int seen = 0, shot = 0;
			for (double r : {3.0, 20.0, 60.0})
				for (int d = 0; d < 24; ++d)
				{
					state::Fighter watcher = *sim.combat()->find(carrier);
					const double a = d * 0.2617994;
					watcher.x = asleep->x + r * std::cos(a);
					watcher.y = asleep->y;
					watcher.z = asleep->z + r * std::sin(a);
					if (env.lineOfSight && env.lineOfSight(carrier, watcher, prisoner, *asleep))
						++seen;
					if (env.shotBlocker && env.shotBlocker({watcher.x, watcher.y + 20.0, watcher.z}, *asleep) < 0.0)
						++shot;
				}
			test::require(seen > 0, "a sleeper in a bed at the real cage site is seen from somewhere around it");
			test::require(shot > 0, "a sleeper in a bed at the real cage site can be shot from somewhere around it");
			sim.leaveCage(prisoner, 0, false);
		}
		// Open ground keeps the terrain test: two characters either side of a hill, one with its feet 0.5 u under the heightfield, do not see
		// each other (the sunk-interior rule needs more than the mesh / heightmap mismatch).
		{
			const LineOfSight* los = sim.lineOfSight();
			test::require(los != nullptr, "line of sight is on");
			const state::Fighter* site = sim.combat()->find(prisoner);
			// The heightfield at x,z: the highest y a tiny segment is blocked by terrain (a point more than the sunk margin under is skipped, so
			// scan down from above for the first terrain block, then bisect).
			auto ground = [&](double x, double z) -> double
			{
				auto blocked = [&](double y)
				{
					const LineOfSight::Hit h = los->trace({x, y, z}, {x + 0.25, y, z});
					return h.blocked && !h.hull;
				};
				for (double y = site->y + 800.0; y > site->y - 200.0; y -= 1.0)
					if (blocked(y))
					{
						double lo = y, hi = y + 1.0;
						for (int i = 0; i < 20; ++i)
						{
							const double mid = 0.5 * (lo + hi);
							(blocked(mid) ? lo : hi) = mid;
						}
						return lo;
					}
				return -1e9;
			};
			bool found = false;
			
			for (double ox = -400.0; ox <= 400.0 && !found; ox += 40.0)
				for (double oz = -400.0; oz <= 400.0 && !found; oz += 40.0)
				{
					const double ax = site->x + ox, az = site->z + oz, bx = ax + 120.0, bz = az;
					const double ya = ground(ax, az), yb = ground(bx, bz);
					if (ya < -1e8 || yb < -1e8)
						continue;
					const std::array<double, 3> ea{ax, ya - 0.5 + LineOfSight::kEyeHeight, az}, eb{bx, yb - 0.5 + LineOfSight::kEyeHeight, bz};
					const LineOfSight::Hit hit = los->trace(ea, eb);
					if (!hit.blocked || hit.hull)
						continue; // not a terrain-blocked pair
					found = true;
					state::Fighter a = *sim.combat()->find(carrier), b = a;
					a.x = ax; a.y = ya - 0.5; a.z = az;
					b.x = bx; b.y = yb - 0.5; b.z = bz;
					test::require(!los->visible(carrier, a, prisoner, b), "across a hill, a character 0.5 u under the heightfield is not seen");
					test::require(los->shotBlocked({ax, ya - 0.5 + 20.0, az}, b), "across a hill, a shot at it is blocked");
				}
			test::require(found, "found a hill pair near the Heft cage site");
		}
		// G11: the cage as an interact target is never at height 0 (this cage has a layout floor: its data height).
		const InteractTarget target = findInteractTarget(sim.world().ecs(), sim.combat(), key, &sim);
		test::require(target.kind == InteractKind::Cage, "the cage is an interact target");
		test::require(real->hasY ? std::fabs(target.y - real->y) < 0.01 : target.y == sim.world().buildingSite(key)->originY, "the cage target height is data, never 0");
		std::cout << "ksim_contained_place ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "error: " << e.what() << "\n";
		return 1;
	}
}
