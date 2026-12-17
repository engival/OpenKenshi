// The live world a scenario-file test runs in: a new game on the navworld bake with combat, navigation and the squad AI on (the window of
// regions around the file's centre), ready for newWorld() / scenario::apply(). ksim_cage_scenario, ksim_food_raid_scenario and
// ksim_raid_takeover_scenario each carried a copy; a new scenario test starts here. Needs KENSHI_DATA and KSIM_AI_TABLE.
#pragma once

#include "ksim/ai/ai.hpp"
#include "ksim/ai/behaviours.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/world/factions.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/save/scenario_file.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "knav/navmesh.hpp"
#include "kworld/coords.hpp"
#include "kworld/loadorder.hpp"
#include "nav_source.hpp"
#include "test_class.hpp"
#include "sim_access.hpp"
#include "ksim/dev/build_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <unordered_map>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace scenario_rig {

// The squad AI's navigator window in regions (rx0 rz0 rx1 rz1) and its last open() argument.
struct Window
{
	int rx0, rz0, rx1, rz1;
	int last = 8;
};

// Whether the world navigation (the runtime mesh, or the bake in `world` with KSIM_NAVWORLD_BAKE) has the region the file's centre is in.
inline bool hasRegion(const ksim::scenario::File& file, const std::string& world)
{
	const kworld::ZoneCell zone = kworld::zoneCellOf(file.centreX, file.centreZ);
	return test::worldRegionReady(world, zone.x, zone.z);
}

// The invariants every scenario test gets from its Rig (test-stall review 5.3.4), checked at the end of every tick; each failure is an
// R1 INVARIANT line. Per live character in the arena: no NaN / inf in position or velocity (every tick); standing on the mesh (every
// kMeshStride ticks, a nearestWalkable query each); a move order (a walking route) that has not moved kProgressMinutes game minutes.
// kOffMeshReach 3.0: a character stood on a shut gate leaf by design (ksim_gate_walkoff) is 2.0 u from the ground beside it.
// kProgressMinutes: the longest legitimate move order seen is a squad leg across a 3 x 3 region window at walk speed, and the walker re-paths
// after 5 s without net movement (walkStuck), so no legit walk stands still for 15 game minutes (~27 s of sim time).
inline constexpr std::uint64_t kMeshStride = 10; // ticks between the off-mesh queries (0.5 s)
inline constexpr double kProgressMinutes = 15.0;
inline constexpr double kOffMeshReach = 3.0; // a character farther than this from any walkable ground is off the mesh

struct Invariants
{
	struct Walk
	{
		double x = 0.0, z = 0.0;
		std::uint64_t since = 0;
	};
	std::unordered_map<std::uint64_t, Walk> walks;
	std::uint64_t checks = 0; // characters checked (a measure of the work)
	double seconds = 0.0; // wall time spent in the checks

	// Failure context only (a world query, never run on a passing tick): the building's template id and the characters within 3 u.
	static std::string around(const ksim::Simulation& sim, const ksim::state::Fighter& f, std::uint64_t self)
	{
		std::string out = ", slaveState " + std::to_string(f.slaveState) + " cageBuilding " + std::to_string(f.cageBuilding) + " slot " + std::to_string(f.cageSlot) +
			" yaw " + std::to_string(f.yaw) + " floor? y " + std::to_string(f.y) + ", building ";
		ecsOf(const_cast<ksim::Simulation&>(sim)).each([&](flecs::entity, const ksim::state::Id& id, const ksim::tmpl::PlacedBuilding& b)
			{ if (id.value == f.building) out += b.buildingID + "/" + b.instanceID; });
		if (const ksim::Navigator* nav = sim.navigationOwner().get())
			for (double radius : {0.0, 0.5, 1.0})
			{
				const auto n = nav->nearestWalkable(f.x, f.z, 30.0, radius);
				out += "; ground r" + std::to_string(radius) + ": " + (n ? std::to_string(std::hypot(n->x - f.x, n->z - f.z)) + " u at (" + std::to_string(n->x) + "," + std::to_string(n->z) + ")" : std::string("none"));
			}
		for (const ksim::CombatArena::Member& o : sim.combat()->members())
			if (o.id != self && !o.fighter.dead && std::hypot(o.fighter.x - f.x, o.fighter.z - f.z) < 3.0)
				out += "; near " + std::to_string(o.id) + " " + std::to_string(std::hypot(o.fighter.x - f.x, o.fighter.z - f.z)) + " u" + (o.fighter.walking() ? " walking" : "") +
					" hold " + std::to_string(o.fighter.hold) + " building " + std::to_string(o.fighter.building);
		return out;
	}

	static std::string at(std::uint64_t tick, std::uint64_t id) { return "tick " + std::to_string(tick) + " character " + std::to_string(id) + ": "; }

	void tick(const ksim::Simulation& sim)
	{
		const auto began = std::chrono::steady_clock::now();
		struct Timer
		{
			double& into;
			std::chrono::steady_clock::time_point began;
			~Timer() { into += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); }
		} timer{seconds, began};
		const ksim::CombatArena* arena = sim.combat();
		if (arena == nullptr)
			return;
		const std::uint64_t now = sim.clockTick();
		const bool meshTick = now % kMeshStride == 0;
		const ksim::Navigator* nav = sim.navigationOwner().get();
		const std::uint64_t window = static_cast<std::uint64_t>(kProgressMinutes * ksim::kTicksPerGameMinute);
		for (const ksim::CombatArena::Member& m : arena->members())
		{
			const ksim::state::Fighter& f = m.fighter;
			++checks;
			test::invariant(std::isfinite(f.x) && std::isfinite(f.y) && std::isfinite(f.z) && std::isfinite(f.velX) && std::isfinite(f.velZ),
				at(now, m.id) + "NaN or inf in position or velocity (" + std::to_string(f.x) + " " + std::to_string(f.y) + " " + std::to_string(f.z) + ")");
			if (f.dead)
			{
				walks.erase(m.id);
				continue;
			}
			if (meshTick && nav != nullptr && nav->covers(f.x, f.z) && f.cageBuilding == 0)
				test::invariant(nav->nearestWalkable(f.x, f.z, kOffMeshReach).has_value(),
					at(now, m.id) + "off the mesh at (" + std::to_string(f.x) + ", " + std::to_string(f.z) + ") y " + std::to_string(f.y) + " building " +
					std::to_string(f.building) + around(sim, f, m.id) + ", nearest ground " + [&] { const auto n = nav->nearestWalkable(f.x, f.z, 60.0); return n ? std::to_string(std::hypot(n->x - f.x, n->z - f.z)) + " u" : std::string("none within 60 u"); }());
			if (!f.walking() || f.unconscious || f.down)
			{
				walks.erase(m.id);
				continue;
			}
			Walk& w = walks[m.id];
			if (w.since == 0 || std::hypot(f.x - w.x, f.z - w.z) >= 0.5)
			{
				w = {f.x, f.z, now};
				continue;
			}
			test::invariant(now - w.since < window,
				at(now, m.id) + "a move order without progress for " + std::to_string(kProgressMinutes) + " game minutes, standing at (" + std::to_string(f.x) +
				", " + std::to_string(f.z) + "), route point " + std::to_string(f.routeNext) + " of " + std::to_string(f.route.size()) +
				", ends (" + std::to_string(f.route.back().x) + ", " + std::to_string(f.route.back().z) + "), building " + std::to_string(f.building) +
				around(sim, f, m.id) + ", walkStuck " + std::to_string(f.walkStuck) + ", offPath " + std::to_string(f.offPath) + ", hold " + std::to_string(f.hold) + ", target " + std::to_string(f.target) + ", levelHold " + std::to_string(f.levelHold) + ", next point " +
				std::to_string(std::hypot(f.route[f.routeNext].x - f.x, f.route[f.routeNext].z - f.z)) + " u away, fwd " + std::to_string(f.forwardSpeed) + ", moveMode " +
				std::to_string(static_cast<int>(f.moveMode)) + ", routeChase " + std::to_string(f.routeChase) + ", followTarget " + std::to_string(f.followTarget));
		}
	}
};

struct Rig
{
	ksim::Simulation sim;
	std::shared_ptr<const kdata::GameData> gameData;
	std::shared_ptr<const ksim::CombatData> combatData;
	ksim::simlink::ServerContext context;
	Invariants invariants;

	// `seed`: the world seed. `window` empty: the 3 x 3 regions around the file's centre (the default 4 7 6 9 window is the Hub's).
	Rig(const ksim::scenario::File& file, const std::string& world, std::optional<Window> window = std::nullopt, std::uint64_t seed = 7,
		ksim::NativeCacheOptions cache = {})
		: sim(ksim::Simulation::newGame(KENSHI_DATA, kworld::resolveLoadOrder(KENSHI_DATA, ""), spawnOptions(seed)))
	{
		const kworld::ZoneCell zone = kworld::zoneCellOf(file.centreX, file.centreZ);
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
		{
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({zone.x + dx, zone.z + dz});
		}
		sim.markPristine();
		gameData = sim.gameData();
		combatData = ksim::CombatData::build(*gameData, KENSHI_DATA);
		ksim::CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(combatData, settings);
		const std::shared_ptr<ksim::MeshNavigator> mesh = test::openWorldNav(world, zones, std::move(cache));
		sim.enableNavigation(mesh);
		ksim::AiSystem::Config ai;
		ai.registry = std::make_shared<ksim::BehaviourRegistry>(sim.world(), ksim::BehaviourRegistry::readRules(KSIM_AI_TABLE));
		const int rx = zone.x / knav::kRegionZones;
		const int rz = zone.z / knav::kRegionZones;
		const Window at = window.value_or(Window{std::max(0, rx - 1), std::max(0, rz - 1), rx + 1, rz + 1});
		// The AI plans on the mesh the fighters walk (k16.7.119): the static world bake is older than the recipe, so squad routes
		// never saw a bake change and a passage only one mesh has gave the leader a route it could not walk. The bake navigator
		// stays for a KSIM_NAVWORLD_BAKE run, where the fighters walk that same bake.
		if (test::bakeNav())
			ai.navigator = ksim::KnavNavigator::open(KENSHI_DATA, world, at.rx0, at.rz0, at.rx1, at.rz1, at.last);
		else
			ai.navigator = mesh;
		if (!test::bakeNav() && ai.navigator.get() != sim.navigationOwner().get())
			throw std::runtime_error("scenario rig: the AI's mesh is not the simulation's (stale recipe)");
		ai.factions = ksim::FactionBook::build(sim.gameData());
		sim.enableAi(std::move(ai));
		context.gameData = gameData;
		context.squadLimit = 50;
		sim.setTickObserver([this] { invariants.tick(sim); });
	}
	~Rig() { std::fprintf(stderr, "invariants: %llu character-ticks checked, %.2f s\n", static_cast<unsigned long long>(invariants.checks), invariants.seconds); }
	Rig(const Rig&) = delete;
	Rig& operator=(const Rig&) = delete;

	// Opt-in (a second 60 s run): save now, run `ticks` straight, hash; load the save back, run the same `ticks`, hash. R1 if they differ.
	void saveLoadContinue(std::uint64_t ticks = 1200)
	{
		std::stringstream saved;
		sim.save(saved);
		sim.run(ticks);
		const std::uint64_t straight = sim.stateHash();
		sim.reload(saved);
		sim.run(ticks);
		test::invariant(sim.stateHash() == straight, "save-load-continue differs from the straight run over " + std::to_string(ticks) + " ticks (hash " +
			std::to_string(sim.stateHash()) + " vs " + std::to_string(straight) + ")");
	}

private:
	static ksim::SpawnOptions spawnOptions(std::uint64_t seed)
	{
		ksim::SpawnOptions spawn;
		spawn.seed = seed;
		return spawn;
	}
};

// The scenario moved by (dx, dz) with its characters raised by dy: the file's centre, characters and containers, its towns and its raids' towns
// renamed `town`. A scenario written for one town replayed in another (Old Village -> Heft, the walled one).
inline ksim::scenario::File moveScenario(ksim::scenario::File file, double dx, double dz, double dy, const std::string& town)
{
	file.centreX += dx;
	file.centreZ += dz;
	for (ksim::scenario::Char& c : file.chars)
	{
		c.x += dx;
		c.z += dz;
		c.y += dy;
	}
	for (ksim::scenario::Container& c : file.containers)
	{
		c.x += dx;
		c.z += dz;
	}
	for (ksim::scenario::Town& t : file.towns)
		t.name = town;
	for (ksim::scenario::Raid& r : file.raids)
		r.town = town;
	return file;
}

// A scenario written for Old Village, in Heft: the file's offset between the two towns (Heft's ground is ~1170 u high, Old Village's ~1000).
inline ksim::scenario::File inHeft(const ksim::scenario::File& file)
{
	return moveScenario(file, 68773.0 - 76098.0, -71496.6 + 85826.0, 174.3, "Heft");
}

} // namespace scenario_rig
