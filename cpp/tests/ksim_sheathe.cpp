// The shared plan steps 7 UNEQUIP_WEAPON and 6 EQUIP_WEAPON (task ds/sheathe; GATES_CARRY_STATIC "peaceful tasks"):
//   - a resident that takes a bed sheathes first (USE_BED needs hasWeaponEquipped = 0), so the town sleeps with empty hands;
//   - the 275 SIT_AROUND sitter sheathes through the same step;
//   - an attacked sleeper draws again as it wakes (the plan's 6 before the fight).
// The weapon recheck of a running bed (a sleeper handed a weapon wakes) is in ksim_get_out_of_bed.

#include "ksim/ai/ai.hpp"
#include "ksim/ai/behaviours.hpp"
#include "ksim/core/clock.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/ai/goap.hpp"
#include "ksim/ai/routines.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/economy/trader.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "dt27_rig.hpp"
#include "test_util.hpp"
#include "sim_access.hpp"
#include "ksim/dev/build_paths.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

class StraightNavigator final : public Navigator
{
public:
	bool covers(double, double) const override { return true; }
	Route route(double fromX, double fromZ, double toX, double toZ) const override
	{
		Route route;
		route.found = true;
		route.points = {{fromX, fromZ}, {toX, toZ}};
		return route;
	}
};

Simulation newGame(const kworld::LoadOrder& order)
{
	SpawnOptions options;
	options.seed = 12;
	options.wildernessByDensity = false;
	return Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
}

void enable(Simulation& sim, const std::shared_ptr<const CombatData>& combat)
{
	AiSystem::Config config;
	config.registry = std::make_shared<BehaviourRegistry>(sim.world(), BehaviourRegistry::readRules(KSIM_AI_TABLE));
	config.navigator = std::make_shared<StraightNavigator>();
	sim.enableAi(std::move(config));
	CombatSettings settings;
	settings.substeps = 2;
	sim.enableCombat(combat, settings);
}

flecs::entity squadIn(Simulation& sim, std::uint64_t id)
{
	flecs::entity found;
	ecsOf(sim).each([&](flecs::entity e, const state::Id& i, const state::SquadInstance&) { found = i.value == id ? e : found; });
	test::require(found.is_valid(), "the squad exists in this sim");
	return found;
}

std::uint64_t idOf(flecs::entity e)
{
	return e.get<state::Id>()->value;
}

void runUntil(Simulation& sim, const std::function<bool()>& done, std::uint64_t maxTicks, const std::string& what)
{
	for (std::uint64_t i = 0; i < maxTicks; ++i)
	{
		if (done())
			return;
		sim.run(1);
	}
	test::require(done(), what);
}

void centreOn(Simulation& sim, const std::vector<std::array<double, 2>>& at)
{
	std::vector<state::GroundPoint> areas;
	for (const auto& p : at)
		areas.push_back({p[0], p[1]});
	sim.enqueue(Command::setPlayerAreas(areas));
	sim.run(1);
}

state::Fighter& fighterOf(Simulation& sim, std::uint64_t id)
{
	return const_cast<state::Fighter&>(*sim.combat()->find(id));
}

// A home-bound resident squad whose people can all be built.
struct Pick
{
	flecs::entity squad;
	std::uint64_t id = 0;
	double x = 0.0;
	double z = 0.0;
	std::set<std::uint16_t> tasks;
	std::size_t members = 0;
	bool leader = false; // a member spawned from the template's `leader` list (it runs the Leader list: the shop, the secure bed)
	std::string behaviour;
	std::string package;
};

std::vector<Pick> residentSquads(Simulation& sim, const routines::PackageTable& packages, const CombatData& combat)
{
	const BehaviourRegistry& registry = sim.ai()->registry();
	const kdata::GameData& data = *sim.gameData();
	std::vector<Pick> found;
	ecsOf(sim).each([&](flecs::entity squad, const state::Id& id, const state::SquadInstance& instance, const state::Position& at)
	{
		if (instance.homeTown.id == 0 || instance.source != state::SpawnSource::TownResident)
			return;
		const Mapping& mapping = registry.squad(instance.templateSid);
		if (mapping.behaviour != Behaviour::ShopKeeper && mapping.behaviour != Behaviour::ResidentLife)
			return;
		const routines::CompiledPackage* package = packages.find(mapping.package);
		if (package == nullptr || std::strcmp(routines::routineStatus(*package), "modelled") != 0)
			return;
		Pick pick;
		pick.squad = squad;
		pick.id = id.value;
		pick.x = at.x;
		pick.z = at.z;
		pick.behaviour = behaviourName(mapping.behaviour);
		pick.package = mapping.package;
		for (const auto& list : package->lists)
			for (const routines::GoalRow& row : list)
				pick.tasks.insert(row.task);
		found.push_back(std::move(pick));
	});
	std::sort(found.begin(), found.end(), [](const Pick& a, const Pick& b) { return a.id < b.id; });
	std::vector<Pick> usable;
	for (Pick& candidate : found)
	{
		const std::vector<flecs::entity> members = membersOf(sim, candidate.squad);
		if (members.empty() || members.size() > 6)
			continue;
		bool buildable = true;
		for (const flecs::entity member : members)
		{
			const state::MemberRole* role = member.get<state::MemberRole>();
			candidate.leader = candidate.leader || (role != nullptr && role->list == state::kRoleLeader);
			std::uint64_t dice = 1;
			try
			{
				combat.makeFighter(data, member.get<state::CharacterInstance>()->templateSid, "", dice, candidate.squad.get<state::SquadInstance>()->templateSid);
			} catch (const std::exception&) {
				buildable = false;
			}
		}
		if (buildable)
		{
			candidate.members = members.size();
			usable.push_back(std::move(candidate));
		}
	}
	return usable;
}

bool isBed(std::uint16_t goal)
{
	return goal == routines::task::GoHomeToBed || goal == routines::task::GoHomeToBedSecure;
}

// A WEAPON record sheathed on the back (Inventory::kSheathed, k16.6.124) or carried in the pack, not in the hands.
bool carriesWeapon(Simulation& sim, flecs::entity who)
{
	const std::int32_t weaponType = kworld::itemTypeByName("WEAPON");
	const state::Inventory* pack = who.get<state::Inventory>();
	if (pack == nullptr)
		return false;
	for (const state::Inventory::Entry& entry : pack->items)
		if (entry.slot == state::Inventory::kCarried || entry.slot == state::Inventory::kSheathed)
			if (const kdata::Record* record = sim.gameData()->find(entry.itemSid); record != nullptr && record->type == weaponType)
				return true;
	return false;
}

// 1 and 3: the town sleeps with empty hands, and an attacked sleeper draws again.
void sleepers(const kworld::LoadOrder& order, const std::shared_ptr<const CombatData>& combat)
{
	Simulation sim = newGame(order);
	enable(sim, combat);
	sim.setClockTick(tickAt(2, 1, 0));
	const routines::PackageTable packages(*sim.gameData());
	const std::vector<Pick> picks = residentSquads(sim, packages, *combat);
	std::vector<const Pick*> chosen;
	for (const Pick& pick : picks)
		if ((pick.tasks.count(153) != 0 || pick.tasks.count(239) != 0) && chosen.size() < 10)
			chosen.push_back(&pick);
	test::require(chosen.size() >= 4, "resident squads with a bed goal (" + std::to_string(chosen.size()) + ")");
	std::vector<std::array<double, 2>> at;
	for (const Pick* pick : chosen)
		at.push_back({pick->x, pick->z});
	centreOn(sim, at);
	runUntil(sim, [&] { return std::all_of(chosen.begin(), chosen.end(), [&](const Pick* p) { return squadIn(sim, p->id).has<state::SquadRoutine>(); }); },
		4000, "the squads were never promoted");
	runUntil(sim, [&] {
		for (const Pick* pick : chosen)
			for (const flecs::entity member : membersOf(sim, squadIn(sim, pick->id)))
			{
				const state::Routine* r = member.get<state::Routine>();
				if (r != nullptr && fighterOf(sim, idOf(member)).asleep && isBed(r->goal))
					return true;
			}
		return false;
	}, 4000, "no resident was ever asleep in a bed");

	// ---- 1: every bed sleeper's hands are empty; the ones that were armed carry the weapon in the pack ----
	flecs::entity sheathed;
	std::size_t sleepers = 0;
	for (const Pick* pick : chosen)
		for (const flecs::entity member : membersOf(sim, squadIn(sim, pick->id)))
		{
			const state::Routine* r = member.get<state::Routine>();
			if (r == nullptr || !fighterOf(sim, idOf(member)).asleep || !isBed(r->goal))
				continue;
			++sleepers;
			test::require(!sim.weaponInHands(idOf(member)), "sleeper " + std::to_string(idOf(member)) + " lies in bed with a weapon in the hands");
			if (!sheathed.is_valid() && carriesWeapon(sim, member))
				sheathed = member;
		}
	test::require(sleepers > 0, "some residents sleep");
	test::require(sheathed.is_valid(), "a sleeper carries the weapon it sheathed for the bed");
	std::cout << "  " << sleepers << " sleepers, none with a weapon in the hands; member " << idOf(sheathed) << " carries its sheathed weapon\n";

	// ---- 3: an attack on it wakes it with the weapon back in the hands ----
	const std::uint64_t id = idOf(sheathed);
	std::uint64_t attacker = 0;
	for (const CombatArena::Member& m : sim.combat()->members())
		if (m.id != id && !m.fighter.dead && !m.fighter.asleep && !m.fighter.playerControlled)
		{
			attacker = m.id;
			break;
		}
	test::require(attacker != 0, "someone awake to attack the sleeper");
	state::Fighter& a = fighterOf(sim, attacker);
	const state::Fighter& s = fighterOf(sim, id);
	a.x = s.x + 1.0;
	a.z = s.z;
	a.y = s.y;
	a.clearRoute();
	sim.enqueue(Command::fighterAttack(state::Id{attacker}, state::Id{id}));
	runUntil(sim, [&] { return !fighterOf(sim, id).asleep; }, 400, "the attacked sleeper never woke");
	runUntil(sim, [&] { return sim.weaponInHands(id); }, 100, "the woken sleeper never drew its weapon");
	std::cout << "  attacked sleeper " << id << " woke and drew its weapon\n";
}

// 2: a world squad's sitter at 275 sheathes through the shared step.
void sitter()
{
	dt27::Rig rig({{routines::task::SitAround, 0, 24, 0, 0}}, 0);
	const BuildingSite* seat = nullptr;
	for (const BuildingSite& site : rig.sim.world().buildingSites())
		if (site.hasInterior && !site.ruined && (seat == nullptr
			|| std::hypot(site.cx - dt27::kX, site.cz - dt27::kZ) < std::hypot(seat->cx - dt27::kX, seat->cz - dt27::kZ)))
			seat = &site;
	test::require(seat != nullptr, "the world has an interior building");
	const dt27::Town town = dt27::makeTown(rig, 2, dt27::kX, dt27::kZ);
	test::require(std::hypot(seat->cx - town.circle.x, seat->cz - town.circle.z) <= town.circle.radius,
		"the nearest interior building is outside the town circle (" + dt27::fmt(std::hypot(seat->cx - dt27::kX, seat->cz - dt27::kZ)) + " u)");
	test::require(rig.sim.weaponInHands(rig.member), "the member starts with a weapon in the hands");
	test::require(rig.until(30.0, [&] { return rig.goalOf(rig.member) == routines::task::SitAround; }), "the member never took 275");
	test::require(rig.until(10.0, [&] { return !rig.sim.weaponInHands(rig.member); }), "the sitter kept its weapon in the hands");
	test::require(carriesWeapon(rig.sim, rig.entityOf(rig.member)), "the sheathed weapon is in the pack");
	std::cout << "  275: the sitter sheathed through the shared step\n";
}

// rwh250: hasWeaponEquipped = 0 is on task 25's pre list, not goal 58's row, so 58 plans [7, 25, 58] with a drawn weapon and [25, 58] without.
void medicPlan()
{
	struct Medic final : goap::World
	{
		bool drawn = false;
		bool holds(goap::Sym sym, std::uint64_t, double, double) const override
		{
			return sym == goap::Sym::NeedsFirstAid || (sym == goap::Sym::HasWeaponEquipped && drawn); // the wounded patient needs aid
		}
	} medic;
	const auto tasks = [](const goap::Plan& plan)
	{
		std::vector<std::uint16_t> out;
		for (const goap::Step& step : plan.steps)
			if (const goap::TaskRow* row = goap::rowOf(step.task); row == nullptr || !row->hasGoalState)
				out.push_back(step.task);
		return out;
	};
	medic.drawn = true;
	test::require(tasks(goap::plan(medic, routines::task::FirstAid, 7, 0.0, 0.0)) == std::vector<std::uint16_t>{7, 25}, "58 with a drawn weapon does not plan [7, 25]");
	medic.drawn = false;
	test::require(tasks(goap::plan(medic, routines::task::FirstAid, 7, 0.0, 0.0)) == std::vector<std::uint16_t>{25}, "58 with no weapon drawn does not plan [25]");
	std::cout << "  58: plans [7, 25] drawn, [25] unarmed\n";
}

// kenshi-k16.6.654 (rwh.242): drawn fists read hasWeaponEquipped = 1 in the world read, 6 is a generic head step, 7 puts the fists away, and row
// 59 plans 6 (not 264) for an empty hand.
void fistsHolder(const kworld::LoadOrder& order)
{
	{
		struct Bare final : goap::World
		{
			bool holds(goap::Sym sym, std::uint64_t, double, double) const override { return sym == goap::Sym::HasOneWorkingArm; }
		} bare;
		const goap::Plan plan = goap::plan(bare, goap::kGetReadyForAction, 0, 0.0, 0.0);
		test::require(plan.found() && plan.steps.size() == 2 && plan.steps[0].task == goap::kEquipWeapon, "59 for an empty hand does not plan [6, 59]");
		const goap::TaskRow* crossbow = goap::rowOf(goap::kEquipCrossbow);
		test::require(crossbow != nullptr && crossbow->effCount == 0, "264 still provides a symbol (a crossbow in hand is not hasWeaponEquipped)");
	}
	dt27::Rig rig({{routines::task::SitAround, 0, 24, 0, 0}}, 0);
	dt27::makeTown(rig, 2, dt27::kX, dt27::kZ);
	const flecs::entity who = rig.entityOf(rig.member);
	state::Inventory pack = *who.get<state::Inventory>();
	pack.items.erase(std::remove_if(pack.items.begin(), pack.items.end(), [](const state::Inventory::Entry& e)
		{ return e.slot == state::Inventory::kWeapon || e.slot == state::Inventory::kSheathed || e.slot == state::Inventory::kCarried; }), pack.items.end());
	++pack.version;
	who.set<state::Inventory>(std::move(pack));
	Simulation& sim = rig.sim;
	test::require(!sim.weaponInHands(rig.member), "an unarmed member reads hasWeaponEquipped = 1 before any 6");
	test::require(sim.runWeaponDraw(rig.member, goap::kGetReadyForAction), "59 for an unarmed member ran no step 6");
	test::require(sim.weaponInHands(rig.member) && sim.fistsDrawn(rig.member), "after 6 the fists do not read hasWeaponEquipped = 1");
	test::require(!sim.runWeaponDraw(rig.member, goap::kGetReadyForAction), "6 replans with the fists already drawn");
	{
		// The drawn fists are saved state: a load continues the running game (save v144).
		const std::string path = "ksim_sheathe_fists.sav";
		sim.saveGame(path);
		Simulation restored = Simulation::loadGame(KENSHI_DATA, order, path);
		restored.setGameData(rig.gd);
		CombatSettings settings;
		settings.substeps = 2;
		restored.enableCombat(rig.data, settings); // a load has no arena until the combat is enabled over it (as ksim_board_save)
		std::remove(path.c_str());
		test::require(restored.weaponInHands(rig.member) && restored.fistsDrawn(rig.member), "after a save and load the fists read sheathed");
		test::require(restored.sheatheWeapon(rig.member) && !restored.weaponInHands(rig.member), "after the load 7 does not put the fists away");
	}
	test::require(sim.sheatheWeapon(rig.member) && !sim.weaponInHands(rig.member), "after 7 the fists-holder still reads hasWeaponEquipped = 1");
	test::require(!sim.runWeaponDraw(rig.member, routines::task::SitAround), "6 runs for a goal that needs no weapon");
	std::cout << "  6 draws the fists (reads 1, no replan), 7 puts them away (reads 0)\n";
}

} // namespace

int main()
{
	try
	{
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		Simulation sim = newGame(order);
		const std::shared_ptr<const CombatData> combat = CombatData::build(*sim.gameData(), KENSHI_DATA);
		medicPlan();
		fistsHolder(order);
		sleepers(order, combat);
		sitter();
		std::cout << "ksim_sheathe: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_sheathe: FAILED: " << e.what() << "\n";
		return 1;
	}
}
