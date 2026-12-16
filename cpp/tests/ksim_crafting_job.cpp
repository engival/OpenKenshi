// The crafting bench on the generic job path (CRAFTING_SLICE 4.6; kenshi-k16.6.960): a Use order (Operate 87) at a player bench makes the character its
// operator, who works the queue at its own skill; job 152 (the hauler) fills the bench's inputsWanted from my storage box. Bare dt27 world.

#include "dt27_rig.hpp"

#include "ksim/ai/routines.hpp"
#include "ksim/economy/crafting.hpp"
#include "ksim/economy/recipes.hpp"
#include "ksim/world/interact.hpp"

#include <cmath>

namespace {

using namespace ksim;
using namespace dt27;

constexpr std::uint64_t kBoxId = 777201;

// A built bench record whose cheapest ITEM recipe has an ingredient; the bench of one operator that trains on `stat used`.
struct Pick
{
	const kdata::Record* building = nullptr;
	const kdata::Record* function = nullptr;
	recipes::Craftable what;
};

} // namespace

int main()
{
	try
	{
		Rig rig({{routines::task::OperateAutomaticMachinery}}, 0);
		std::uint64_t faction = 0;
		ecsOf(rig.sim).each([&](flecs::entity entity, const state::PlayerFaction&)
		{
			faction = entity.get<state::Id>()->value;
			state::PlayerFaction value = *entity.get<state::PlayerFaction>();
			for (const kdata::Record* record : rig.gd->byType(kworld::itemTypeByName("RESEARCH")))
				if (!record->boolOr("REMOVED", false))
					value.research.push_back(record->stringID);
			entity.set<state::PlayerFaction>(std::move(value));
		});
		const std::string side = rig.sim.playerFactionSid();
		state::Allegiance allegiance;
		allegiance.factionSid = side;
		for (const std::uint64_t id : {rig.leader, rig.member})
			rig.entityOf(id).set<state::Allegiance>(allegiance);

		Pick best;
		double bestHours = 1e9;
		const double k = crafting::productionSpeedK(*rig.gd);
		for (const kdata::Record* building : rig.gd->byType(kworld::itemTypeByName("BUILDING")))
		{
			const kdata::Record* function = crafting::benchFunctionality(*rig.gd, *building);
			if (function == nullptr || building->boolOr("REMOVED", false))
				continue;
			const crafting::Rate rate = crafting::rateOf(*building, *function);
			if (rate.automatic || rate.maxOperators != 1 || crafting::skillRef(rig.fighterOf(rig.leader).skills, rate.statUsed) == nullptr)
				continue;
			for (const recipes::Craftable& c : recipes::craftable(*rig.gd, *function, rig.sim.researchState()))
			{
				state::CraftEntry entry{1, crafting::kItem, c.sid, c.grade, 0.0};
				const double hours = crafting::workHours(*rig.gd, entry, k);
				if (c.kind == research::Kind::Item && hours >= 1.0 && hours < bestHours && !crafting::slotsOf(*rig.gd, *function, entry).empty())
				{
					best = {building, function, c};
					bestHours = hours;
				}
			}
		}
		test::require(best.building != nullptr, "the data has no bench with an item recipe");
		const std::int32_t stat = best.function->intOr("stat used", 0);
		*crafting::skillRef(rig.fighterOf(rig.leader).skills, stat) = 101.0;

		state::PlayerBuilding pb;
		pb.recordSid = best.building->stringID;
		pb.ownerFaction = faction;
		pb.x = kX + 10.0;
		pb.z = kZ;
		pb.y = rig.fighterOf(rig.member).y;
		pb.built = true;
		pb.hp = pb.maxHp = 100.0;
		flecs::entity entity = state::createInstance(ecsOf(rig.sim));
		const std::uint64_t bench = entity.get<state::Id>()->value;
		entity.set<state::PlayerBuilding>(std::move(pb));
		test::require(rig.sim.craftQueue(bench, best.what.sid, best.what.grade).empty(), "queue one");

		// What the bench wants: every ingredient of the queue, up to its slot cap.
		const std::vector<crafting::Want> wants = rig.sim.craftInputsWanted(bench);
		test::require(!wants.empty(), "a queued entry asks for inputs");
		state::CraftEntry entry{1, crafting::kItem, best.what.sid, best.what.grade, 0.0};
		const std::vector<crafting::Slot> slots = crafting::slotsOf(*rig.gd, *best.function, entry);
		test::require(wants.front().item == slots.front().item && wants.front().upTo >= static_cast<std::uint32_t>(std::ceil(slots.front().units)), "inputsWanted lists the front's first slot, enough for one product");
		test::require(rig.sim.craftInputsWanted(1u << 30).empty(), "no bench: nothing wanted");

		// My storage box holds what the bench wants; the hauler (the member, job 152) carries it over.
		state::Container container;
		container.ownerSid = side;
		container.x = container.useX = kX + 4.0;
		container.z = container.useZ = kZ;
		container.y = container.useY = rig.fighterOf(rig.member).y;
		state::Inventory stock;
		stock.version = 1;
		stock.gridW = 8;
		stock.gridH = 10;
		for (const crafting::Want& want : wants)
			stock.add(want.item, want.upTo);
		flecs::entity box = ecsOf(rig.sim).entity();
		box.set<state::Id>(state::Id{kBoxId});
		box.set<state::Container>(std::move(container));
		box.set<state::Inventory>(std::move(stock));

		rig.tick(1);
		rig.until(120.0, [&] { return rig.sim.craftInputsWanted(bench).empty() || rig.sim.craftBench(bench)->in.carried(wants.front().item) > 0; });
		test::require(rig.sim.craftBench(bench)->in.carried(wants.front().item) > 0, "the hauler put the wanted input into the bench");
		std::cout << "hauled: " << rig.sim.craftBench(bench)->in.carried(wants.front().item) << " x " << wants.front().item << "\n";
		test::require(rig.sim.craftBench(bench)->operatorId == 0, "nobody operates it yet");
		const double idle = rig.sim.craftBench(bench)->queue.front().progress;
		rig.tick(50);
		test::require(rig.sim.craftBench(bench)->queue.front().progress == idle, "an unoperated bench does not advance");

		// Operate 87: the leader's Use order on the bench.
		test::require(checkInteract(ecsOf(rig.sim), *rig.sim.combat(), rig.leader, findInteractTarget(ecsOf(rig.sim), rig.sim.combat(), bench, &rig.sim),
			static_cast<std::uint8_t>(InteractAction::Use), 0, rig.gd.get(), &rig.sim).empty(), "a Use order on a player bench is allowed");
		rig.entityOf(rig.leader).set<state::InteractTask>(state::InteractTask{bench, static_cast<std::uint8_t>(InteractAction::Use), 1, 0});
		rig.tick(3);
		test::require(rig.sim.craftBench(bench)->operatorId == rig.leader, "the arrival makes the leader the operator");
		const double xp = *crafting::skillRef(rig.fighterOf(rig.leader).skills, stat);
		test::require(xp == 101.0, "master skill stays");
		rig.until(bestHours * kGameHourSeconds * 1.5 + 120.0, [&] { return rig.sim.craftBench(bench)->out.carried(best.what.sid) > 0; });
		test::require(rig.sim.craftBench(bench)->out.carried(best.what.sid) == 1, "the operator crafted the queued item from the hauled inputs");
		std::cout << "crafted " << rig.gd->find(best.what.sid)->name << "\n";

		// Ending the order lets the operator go.
		rig.entityOf(rig.leader).remove<state::InteractTask>();
		rig.tick(5);
		test::require(rig.sim.craftBench(bench)->operatorId == 0, "the order ended: the bench has no operator");

		// Output side (D20): the finished item is carried out of the bench by the hauler (job 152, the member).
		rig.until(120.0, [&] { return rig.sim.craftBench(bench)->out.carried(best.what.sid) == 0; });
		test::require(rig.sim.craftBench(bench)->out.carried(best.what.sid) == 0, "the hauler carried the output out of the bench");
		const state::Inventory* packed = rig.entityOf(rig.member).get<state::Inventory>();
		test::require(packed != nullptr && packed->carried(best.what.sid) > 0, "the carried product is in the member's pack");
		std::cout << "output hauled\n";

		// Job 87 (Operating machine) with no target: the leader picks the bench by itself, the generic job path.
		test::require(rig.sim.craftQueue(bench, best.what.sid, best.what.grade).empty(), "queue another");
		for (const crafting::Want& want : rig.sim.craftInputsWanted(bench))
			test::require(rig.sim.craftAddInput(bench, want.item, want.upTo).empty(), "stock the second run");
		rig.fighterOf(rig.leader).playerControlled = true;
		JobOrder add;
		add.kind = 76;
		add.character = rig.leader;
		add.type = 87;
		test::require(rig.sim.checkJobOrder(add).empty(), "job 87 with no target is allowed: " + rig.sim.checkJobOrder(add));
		add.target = 1u << 30;
		test::require(rig.sim.checkJobOrder(add) == "bad_target", "job 87 on a non-bench is refused");
		add.target = 0;
		rig.sim.enqueue(Command::jobOrder(add));
		rig.until(60.0, [&] { return rig.sim.craftBench(bench)->operatorId == rig.leader; });
		test::require(rig.sim.craftBench(bench)->operatorId == rig.leader, "the member with the job found the bench and operates it");
		rig.until(bestHours * kGameHourSeconds * 1.5 + 120.0, [&] { return rig.sim.craftBench(bench)->out.carried(best.what.sid) > 0 || rig.sim.craftBench(bench)->queue.empty(); });
		rig.tick(60);
		test::require(rig.sim.craftBench(bench)->queue.empty() && rig.sim.craftBench(bench)->operatorId == 0, "the finished bench has no operator (the job let go)");
		std::cout << "crafting job ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
}
