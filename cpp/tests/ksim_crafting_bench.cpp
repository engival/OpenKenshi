// The crafting bench, sim half (CRAFTING_SLICE 4-6; kenshi-k16.6.955): the queue, the progressive input draw and its two stalls, the time per
// skill, the quality per skill, the crafting XP, and a save mid-craft. Driven through Simulation::craft* only (no wire). A bare dt27 world.

#include "dt27_rig.hpp"

#include "ksim/core/clock.hpp"
#include "ksim/economy/crafting.hpp"
#include "ksim/economy/inventory_grid.hpp"
#include "ksim/economy/producers.hpp"
#include "ksim/economy/recipes.hpp"

#include <cmath>
#include <sstream>

namespace {

using namespace ksim;
using namespace dt27;

struct Pick
{
	const kdata::Record* building = nullptr;
	const kdata::Record* function = nullptr;
	recipes::Craftable what;
	double hours = 0.0;
};

std::uint64_t factionId(Rig& rig)
{
	std::uint64_t id = 0;
	ecsOf(rig.sim).each([&](const state::Id& key, const state::PlayerFaction&) { id = key.value; });
	return id;
}

// Every RESEARCH is done, so the benches list everything they can make.
void unlockAll(Rig& rig)
{
	ecsOf(rig.sim).each([&](flecs::entity entity, const state::PlayerFaction&)
	{
		state::PlayerFaction faction = *entity.get<state::PlayerFaction>();
		for (const kdata::Record* record : rig.gd->byType(kworld::itemTypeByName("RESEARCH")))
			if (!record->boolOr("REMOVED", false) && std::find(faction.research.begin(), faction.research.end(), record->stringID) == faction.research.end())
				faction.research.push_back(record->stringID);
		entity.set<state::PlayerFaction>(std::move(faction));
	});
}

std::uint64_t standBench(Rig& rig, const std::string& record)
{
	state::PlayerBuilding b;
	b.recordSid = record;
	b.ownerFaction = factionId(rig);
	b.x = kX + 10.0;
	b.z = kZ;
	b.y = 1647.0;
	b.built = true;
	b.hp = b.maxHp = 100.0;
	flecs::entity entity = state::createInstance(ecsOf(rig.sim));
	const std::uint64_t id = entity.get<state::Id>()->value;
	entity.set<state::PlayerBuilding>(std::move(b));
	return id;
}

// The craftable ITEM of a one-operator, skilled bench with the shortest time and at least one ingredient (`kindWanted`: crafting.hpp kinds).
Pick pick(Rig& rig, std::uint8_t kindWanted, double maxHours)
{
	Pick best;
	const double k = crafting::productionSpeedK(*rig.gd);
	for (const kdata::Record* building : rig.gd->byType(kworld::itemTypeByName("BUILDING")))
	{
		const kdata::Record* function = crafting::benchFunctionality(*rig.gd, *building);
		if (function == nullptr || building->boolOr("REMOVED", false))
			continue;
		const crafting::Rate rate = crafting::rateOf(*building, *function);
		if (rate.automatic || rate.maxOperators != 1 || crafting::skillRef(const_cast<state::Fighter&>(rig.fighterOf(rig.leader)).skills, rate.statUsed) == nullptr)
			continue;
		for (const recipes::Craftable& c : recipes::craftable(*rig.gd, *function, rig.sim.researchState()))
		{
			state::CraftEntry entry{1, 0, c.sid, c.grade, 0.0};
			entry.kind = c.kind == research::Kind::Armour ? crafting::kArmour : c.kind == research::Kind::Crossbow ? crafting::kCrossbow
				: c.kind == research::Kind::WeaponType ? crafting::kWeapon : c.kind == research::Kind::Item ? crafting::kItem : 99;
			if (entry.kind != kindWanted)
				continue;
			const double hours = crafting::workHours(*rig.gd, entry, k);
			if (std::getenv("CRAFT_VERBOSE") != nullptr)
				std::cout << "  " << building->name << " / " << rig.gd->find(c.sid)->name << " kind " << int(entry.kind) << " T " << hours << " cap " << grid::Rules(*rig.gd).stackCap(c.sid, nullptr) << " slots " << crafting::slotsOf(*rig.gd, *function, entry).size() << "\n";
			if (hours >= 1.0 && hours <= maxHours && !crafting::slotsOf(*rig.gd, *function, entry).empty() && (best.building == nullptr || hours < best.hours))
				best = {building, function, c, hours};
		}
	}
	test::require(best.building != nullptr, "the data has no bench with such a recipe");
	return best;
}

state::FighterSkills& skillsOf(Rig& rig, std::uint64_t who) { return rig.fighterOf(who).skills; }

double statOf(Rig& rig, std::uint64_t who, std::int32_t stat) { return *crafting::skillRef(skillsOf(rig, who), stat); }

void stock(Rig& rig, std::uint64_t bench, const Pick& p, std::uint8_t kind, std::uint32_t extra)
{
	state::CraftEntry entry{1, kind, p.what.sid, p.what.grade, 0.0};
	for (const crafting::Slot& slot : crafting::slotsOf(*rig.gd, *p.function, entry))
	{
		const std::uint32_t whole = static_cast<std::uint32_t>(std::ceil(slot.units)) + extra;
		test::require(rig.sim.craftAddInput(bench, slot.item, whole).empty(), "craftAddInput " + slot.item);
	}
}

const state::CraftBench& benchOf(Rig& rig, std::uint64_t id)
{
	static std::optional<state::CraftBench> held;
	held = rig.sim.craftBench(id);
	test::require(held.has_value(), "no bench component");
	return *held;
}

std::uint32_t made(Rig& rig, std::uint64_t id, const std::string& item) { return benchOf(rig, id).out.carried(item); }

// The progress one tick adds at `skill` (5.1, powerHp 1, ps 1).
double dpAt(Rig& rig, const Pick& p, std::uint8_t kind, double skill)
{
	const double k = crafting::productionSpeedK(*rig.gd);
	const crafting::Rate rate = crafting::rateOf(*p.building, *p.function);
	const state::CraftEntry entry{1, kind, p.what.sid, p.what.grade, 0.0};
	return rate.rate14 * k * producers::skillMult(skill) * kTickSeconds / (crafting::workHours(*rig.gd, entry, k) * kGameHourSeconds);
}

} // namespace

int main()
{
	try
	{
		Rig rig({}, 0);
		unlockAll(rig);
		const double k = crafting::productionSpeedK(*rig.gd);

		// ---- the queue rules (4.1) ----
		const Pick item = pick(rig, crafting::kItem, 6.0);
		const std::int32_t stat = item.function->intOr("stat used", 0);
		std::cout << "bench " << item.building->name << " (stat " << stat << ") makes " << rig.gd->find(item.what.sid)->name << ": T " << item.hours << " h\n";
		const std::uint64_t benchA = standBench(rig, item.building->stringID);
		const std::uint64_t benchB = standBench(rig, item.building->stringID);
		test::require(rig.sim.craftQueue(1u << 30, item.what.sid) == "bad_target", "no such building: bad_target");
		test::require(rig.sim.craftQueue(benchA, "no-such-record") == "not_allowed", "a record the bench cannot make: not_allowed");
		test::require(rig.sim.craftQueue(benchA, item.what.sid, item.what.grade).empty(), "queue one");
		test::require(rig.sim.craftQueue(benchA, item.what.sid, item.what.grade).empty(), "queue two (no material check)");
		test::require(benchOf(rig, benchA).queue.size() == 2 && benchOf(rig, benchA).queue[0].uid == 1 && benchOf(rig, benchA).queue[1].uid == 2, "two entries, uids 1 and 2");
		test::require(rig.sim.craftMove(benchA, 2, 0).empty() && benchOf(rig, benchA).queue[0].uid == 2, "move to the front");
		test::require(rig.sim.craftUnqueue(benchA, 2).empty() && benchOf(rig, benchA).queue.size() == 1, "unqueue");
		test::require(rig.sim.craftUnqueue(benchA, 2) == "bad_target", "a stale uid: bad_target");
		for (int i = 0; i < 99; ++i)
			test::require(rig.sim.craftQueue(benchA, item.what.sid, item.what.grade).empty(), "fill the queue");
		test::require(rig.sim.craftQueue(benchA, item.what.sid, item.what.grade) == "queue_full", "queue_full at 100");
		for (std::uint32_t uid = 1; uid <= 200; ++uid)
			rig.sim.craftUnqueue(benchA, uid);
		test::require(benchOf(rig, benchA).queue.empty(), "emptied");
		std::cout << "queue rules ok\n";

		// ---- the time per skill (5.1): a skilled and an unskilled operator on the same queue ----
		// The skilled one stands at 101 (no XP past it, so the multiplier is constant); the unskilled one trains, so its progress is checked tick
		// by tick against the formula at the skill it had.
		const std::uint64_t skilled = rig.leader;
		const std::uint64_t novice = rig.member;
		*crafting::skillRef(skillsOf(rig, skilled), stat) = 101.0;
		*crafting::skillRef(skillsOf(rig, novice), stat) = 1.0;
		const int copies = 2;
		for (const std::uint64_t bench : {benchA, benchB})
		{
			for (int i = 0; i < copies; ++i)
				test::require(rig.sim.craftQueue(bench, item.what.sid, item.what.grade).empty(), "queue the pair");
			stock(rig, bench, item, crafting::kItem, copies);
		}
		test::require(rig.sim.setCraftOperator(benchA, skilled).empty() && rig.sim.setCraftOperator(benchB, novice).empty(), "operators");
		const double hoursSkilled = rig.sim.craftHoursOf(benchA);
		const double hoursNovice = rig.sim.craftHoursOf(benchB);
		test::require(std::fabs(hoursSkilled - item.hours / (crafting::rateOf(*item.building, *item.function).rate14 * k * producers::skillMult(101.0))) < 1e-9, "5.1 hours at 101");
		test::require(hoursNovice > hoursSkilled * 1.5, "the novice is slower");
		std::cout << "hours per item: skilled " << hoursSkilled << ", novice " << hoursNovice << "\n";
		double expectedNovice = 0.0; // the novice's front progress by the formula, tick by tick
		int ticksA = 0, ticksB = 0;
		std::uint32_t totalA = 0, totalB = 0; // a stack of these holds one (ITEM `stackable`), so the output is emptied after each tick, as a hauler would
		const double dpSkilled = dpAt(rig, item, crafting::kItem, 101.0);
		for (int t = 1; t <= 200000 && (ticksA == 0 || ticksB == 0); ++t)
		{
			const double before = statOf(rig, novice, stat);
			const double progressB = benchOf(rig, benchB).queue.empty() ? 0.0 : benchOf(rig, benchB).queue.front().progress;
			const std::size_t queueB = benchOf(rig, benchB).queue.size();
			rig.sim.tick();
			const state::CraftBench& b = benchOf(rig, benchB);
			if (b.queue.size() == queueB && !b.queue.empty() && ticksB == 0)
			{
				expectedNovice = dpAt(rig, item, crafting::kItem, before);
				if (std::fabs((b.queue.front().progress - progressB) - expectedNovice) >= 1e-12)
					std::cout << "tick " << t << ": got " << (b.queue.front().progress - progressB) << " want " << expectedNovice << " skill " << before << " state " << int(b.prodState) << "\n";
				test::require(std::fabs((b.queue.front().progress - progressB) - expectedNovice) < 1e-12, "the novice's tick advances by the 5.1 formula at its skill");
			}
			totalA += rig.sim.craftTakeOutput(benchA, item.what.sid, 99);
			totalB += rig.sim.craftTakeOutput(benchB, item.what.sid, 99);
			if (ticksA == 0 && benchOf(rig, benchA).queue.empty())
				ticksA = t;
			if (ticksB == 0 && benchOf(rig, benchB).queue.empty())
				ticksB = t;
		}
		// Skilled: the whole queue is `copies` x ceil(0.999 / dp) ticks (the overshoot of each is lost).
		const int perItem = static_cast<int>(std::ceil(crafting::kDoneAt / dpSkilled - 1e-9));
		std::cout << "ticks: skilled " << ticksA << " (formula " << perItem * copies << "), novice " << ticksB << "\n";
		test::require(std::abs(ticksA - perItem * copies) <= 1, "the skilled queue takes the section 5 time within a tick");
		test::require(ticksB > ticksA * 1.5, "the novice queue takes longer");
		test::require(totalA == static_cast<std::uint32_t>(copies) && totalB == static_cast<std::uint32_t>(copies), "both made the pair");
		test::require(statOf(rig, novice, stat) > 1.0 && statOf(rig, skilled, stat) == 101.0, "the novice trained, the master did not");
		test::require(benchOf(rig, benchA).prodState == crafting::kQueueEmpty, "an empty queue reads state 3");
		std::cout << "time and xp ok\n";

		// ---- a stock that runs out stalls and resumes (4.2) ----
		const std::uint64_t benchC = standBench(rig, item.building->stringID);
		*crafting::skillRef(skillsOf(rig, skilled), stat) = 101.0;
		test::require(rig.sim.setCraftOperator(benchC, skilled).empty(), "operator C");
		test::require(rig.sim.craftQueue(benchC, item.what.sid, item.what.grade).empty() && rig.sim.craftQueue(benchC, item.what.sid, item.what.grade).empty(), "queue C");
		stock(rig, benchC, item, crafting::kItem, 0); // exactly one product's worth (the second item has none)
		rig.tick(perItem + 5);
		test::require(made(rig, benchC, item.what.sid) == 1, "the first item is made from the stock");
		test::require(rig.sim.craftTakeOutput(benchC, item.what.sid, 1) == 1, "take it, so the stall is the stock's and not the output's");
		rig.tick(200);
		double frozen = benchOf(rig, benchC).queue.front().progress;
		test::require(benchOf(rig, benchC).prodState == crafting::kOutOfResources, "out of resources: state 0");
		rig.tick(100);
		test::require(benchOf(rig, benchC).queue.front().progress == frozen && frozen < 0.01, "a starved front does not advance");
		stock(rig, benchC, item, crafting::kItem, 0);
		rig.tick(perItem + 5);
		test::require(made(rig, benchC, item.what.sid) == 1 && benchOf(rig, benchC).queue.empty(), "the stock resumes it and the second item is made");
		std::cout << "stall and resume ok\n";

		// ---- a full output stops (4.3) ----
		const std::uint64_t benchD = standBench(rig, item.building->stringID);
		test::require(rig.sim.setCraftOperator(benchD, skilled).empty() && rig.sim.craftRepeat(benchD, true).empty(), "operator D, repeat");
		test::require(rig.sim.craftQueue(benchD, item.what.sid, item.what.grade).empty(), "queue D");
		const std::uint32_t cap = static_cast<std::uint32_t>(grid::Rules(*rig.gd).stackCap(item.what.sid, nullptr));
		state::CraftEntry probe{1, crafting::kItem, item.what.sid, item.what.grade, 0.0};
		for (const crafting::Slot& slot : crafting::slotsOf(*rig.gd, *item.function, probe))
		{
			// feed in slot-cap batches until a full output's worth is covered
			std::uint32_t need = static_cast<std::uint32_t>(std::ceil(slot.units * (cap + 2)));
			while (need > 0)
			{
				const std::uint32_t batch = slot.cap > 0 ? std::min(need, slot.cap) : need;
				if (!rig.sim.craftAddInput(benchD, slot.item, batch).empty())
					break;
				need -= batch;
				rig.tick(1);
			}
		}
		const int budget = static_cast<int>((cap + 1) * perItem * 1.1) + 100;
		rig.tick(budget);
		std::cout << "output cap " << cap << ", made " << made(rig, benchD, item.what.sid) << "\n";
		test::require(made(rig, benchD, item.what.sid) == cap, "the output stops at the stack cap");
		test::require(benchOf(rig, benchD).prodState == crafting::kOutputFull, "output full: state 1");
		const double held = benchOf(rig, benchD).queue.front().progress;
		rig.tick(100);
		test::require(benchOf(rig, benchD).queue.front().progress == held, "a full output does not advance");
		test::require(rig.sim.craftTakeOutput(benchD, item.what.sid, cap) == cap, "take the output");
		rig.tick(perItem + 2);
		test::require(made(rig, benchD, item.what.sid) >= 1, "emptied: it resumes");
		std::cout << "output full ok\n";

		// ---- the quality follows the skill (5.3), and the weapon grade rule ----
		const Pick armour = pick(rig, crafting::kArmour, 6.0);
		const std::int32_t armourStat = armour.function->intOr("stat used", 0);
		const std::uint64_t benchE = standBench(rig, armour.building->stringID);
		const std::uint64_t benchF = standBench(rig, armour.building->stringID);
		*crafting::skillRef(skillsOf(rig, skilled), armourStat) = 90.0;
		*crafting::skillRef(skillsOf(rig, novice), armourStat) = 1.0;
		for (const auto& [bench, who] : {std::pair{benchE, skilled}, std::pair{benchF, novice}})
		{
			test::require(rig.sim.setCraftOperator(bench, who).empty(), "armour operator");
			test::require(rig.sim.craftQueue(bench, armour.what.sid, armour.what.grade).empty(), "queue armour");
			state::CraftEntry entry{1, crafting::kArmour, armour.what.sid, armour.what.grade, 0.0};
			for (const crafting::Slot& slot : crafting::slotsOf(*rig.gd, *armour.function, entry))
			{
				std::uint32_t need = static_cast<std::uint32_t>(std::ceil(slot.units)) + 1;
				while (need > 0)
				{
					const std::uint32_t batch = slot.cap > 0 ? std::min(need, slot.cap) : need;
					test::require(rig.sim.craftAddInput(bench, slot.item, batch).empty(), "armour input");
					need -= batch;
				}
			}
		}
		rig.until(3000.0, [&] { return made(rig, benchE, armour.what.sid) > 0 && made(rig, benchF, armour.what.sid) > 0; });
		const auto levelOf = [&](std::uint64_t bench)
		{
			const state::CraftBench& b = benchOf(rig, bench);
			test::require(!b.out.items.empty(), "the armour was made");
			return b.out.items.front().quality;
		};
		const state::ItemQuality qs = levelOf(benchE), qn = levelOf(benchF);
		std::cout << "armour level: skill 90 -> " << qs.level << " (grade " << int(qs.grade) << "), skill 1 -> " << qn.level << " (grade " << int(qn.grade) << ")\n";
		test::require(qs.level >= 0.80 - 1e-9 && qn.level <= 0.20 + 1e-9 && qs.level > qn.level, "armour level 80+ at skill 90, 20 or less at skill 1");
		test::require(qs.set() && qs.grade == state::ItemQuality::gradeOf(qs.level), "the grade is the level's band");
		test::require(crafting::tierOf(10.0, false) == 0 && crafting::tierOf(19.9, false) == 0 && crafting::tierOf(20.0, false) == 1 && crafting::tierOf(79.0, false) == 3
			&& crafting::tierOf(80.0, false) == 4 && crafting::tierOf(80.0, true) == 5 && crafting::tierOf(0.0, true) == 1, "the tier bands");
		test::require(crafting::critChance(crafting::kArmour, 70.0, 0) == 0.2 && crafting::critChance(crafting::kItem, 70.0, 0) == 0.0 && crafting::critChance(crafting::kWeapon, 70.0, 60) == 0.2, "crit chances");
		// The weapon grades, pure: one above the skill drops to the best the skill allows; a crit rises past it.
		{
			const std::string maker = crafting::playerMaker(*rig.gd);
			test::require(!maker.empty(), "PLAYER_WEAPONS exists");
			std::vector<std::string> grades;
			for (const kdata::RefEntry& e : rig.gd->find(maker)->findRefs("weapon models")->entries)
				grades.push_back(e.targetID);
			std::sort(grades.begin(), grades.end(), [&](const std::string& a, const std::string& b) { return crafting::gradeLevel(*rig.gd, a) < crafting::gradeLevel(*rig.gd, b); });
			test::require(grades.size() >= 2, "two weapon grades");
			const std::string low = grades.front(), high = grades.back();
			const int lowLevel = crafting::gradeLevel(*rig.gd, low), highLevel = crafting::gradeLevel(*rig.gd, high);
			test::require(lowLevel < highLevel, "the grades differ in level");
			test::require(crafting::weaponGrade(*rig.gd, high, grades, highLevel, false) == high, "a skill at the level keeps the queued grade");
			test::require(crafting::weaponGrade(*rig.gd, high, grades, lowLevel, false) == low, "a skill below the level drops to the best allowed");
			test::require(crafting::weaponGrade(*rig.gd, high, grades, 1.0, false) == low, "no grade low enough: the lowest");
			test::require(crafting::gradeLevel(*rig.gd, crafting::weaponGrade(*rig.gd, low, grades, highLevel, true)) > lowLevel, "a crit rises above the queued grade");
		}
		std::cout << "quality ok\n";

		// ---- save mid-craft resumes the same progress ----
		{
			const auto run = [&](bool saved)
			{
				Rig r({}, 0);
				unlockAll(r);
				*crafting::skillRef(skillsOf(r, r.leader), stat) = 50.0;
				const std::uint64_t bench = standBench(r, item.building->stringID);
				test::require(r.sim.setCraftOperator(bench, r.leader).empty(), "save: operator");
				test::require(r.sim.craftQueue(bench, item.what.sid, item.what.grade).empty() && r.sim.craftQueue(bench, item.what.sid, item.what.grade).empty(), "save: queue");
				stock(r, bench, item, crafting::kItem, 0);
				r.tick(perItem / 2); // mid-craft of the first item, a partial in hand
				if (saved)
				{
					std::ostringstream out;
					r.sim.save(out);
					r.tick(300); // the world moves on, then the load puts it back
					std::istringstream in(out.str());
					r.sim.reload(in);
					r.squad = r.entityOf(r.member).target<state::MemberOf>();
					r.squad.set<Detail>(Detail{DetailLevel::Full}); // the load puts the bare squad back at token detail (as ksim_save_mid_order)
				}
				const state::CraftBench mid = *r.sim.craftBench(bench);
				std::cout << "  " << (saved ? "reloaded" : "straight") << " mid " << mid.queue.front().progress << " state " << int(mid.prodState) << " exists " << r.exists(r.leader) << "\n";
				test::require(r.exists(r.leader), "the operator is in the world");
				r.tick(perItem);
				std::cout << "  after: state " << int(r.sim.craftBench(bench)->prodState) << " skill " << statOf(r, r.leader, stat) << " dead " << r.fighterOf(r.leader).dead << " ko " << r.fighterOf(r.leader).unconscious << "\n";
				return std::pair{mid, *r.sim.craftBench(bench)};
			};
			const auto straight = run(false);
			const auto reloaded = run(true);
			test::require(!straight.first.queue.empty() && straight.first.queue.front().progress > 0.2 && straight.first.queue.front().progress < 0.9, "the save falls mid-craft");
			test::require(reloaded.first.queue.front().progress == straight.first.queue.front().progress && reloaded.first.partials.size() == straight.first.partials.size()
				&& reloaded.first.partials.front().value == straight.first.partials.front().value, "the load restores the mid-craft progress and the drawn float");
			std::cout << "straight: queue " << straight.second.queue.size() << " out " << straight.second.out.carried(item.what.sid) << " prog " << (straight.second.queue.empty() ? -1.0 : straight.second.queue.front().progress)
				<< " | reloaded: queue " << reloaded.second.queue.size() << " out " << reloaded.second.out.carried(item.what.sid) << " prog " << (reloaded.second.queue.empty() ? -1.0 : reloaded.second.queue.front().progress) << "\n";
			test::require(reloaded.second.queue.size() == straight.second.queue.size() && reloaded.second.out.carried(item.what.sid) == straight.second.out.carried(item.what.sid)
				&& (reloaded.second.queue.empty() || reloaded.second.queue.front().progress == straight.second.queue.front().progress), "continuing from the load equals the straight run");
			std::cout << "save ok: progress " << reloaded.first.queue.front().progress << " restored\n";
		}
		std::cout << "ksim_crafting_bench ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
}
