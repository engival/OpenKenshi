// The crafting bench in the simulation (CRAFTING_SLICE 4, 5, 6, 11; kenshi-k16.6.955): the queue API and the per-tick step.

#include "ksim/economy/crafting.hpp"

#include "ksim/combat/combat.hpp"
#include "ksim/core/clock.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/economy/inventory_grid.hpp"
#include "ksim/economy/producers.hpp"
#include "ksim/economy/recipes.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <iostream>

namespace ksim {

namespace {

using namespace crafting;

std::uint8_t kindOfCraftable(research::Kind kind) noexcept
{
	switch (kind)
	{
	case research::Kind::Armour: return kArmour;
	case research::Kind::Crossbow: return kCrossbow;
	case research::Kind::Robotics: return kLimb;
	case research::Kind::WeaponType: return kWeapon;
	case research::Kind::Backpack: return kBackpack;
	default: return kItem;
	}
}

double& partialOf(state::CraftBench& bench, const std::string& item)
{
	for (state::CraftPartial& p : bench.partials)
		if (p.itemSid == item)
			return p.value;
	bench.partials.push_back({item, 0.0});
	return bench.partials.back().value;
}

// The front entry is made of what the grid holds when the output check passes (CRAFTING_SLICE 4.3): no other item in the slot, and fewer than a stack.
bool outputFull(const state::CraftBench& bench, const state::CraftEntry& entry, const grid::Rules& rules)
{
	std::uint32_t held = 0;
	for (const state::InventoryEntry& e : bench.out.items)
	{
		if (e.itemSid != entry.recordSid)
			return true;
		held += e.count;
	}
	return held >= static_cast<std::uint32_t>(rules.stackCap(entry.recordSid, nullptr));
}

} // namespace

std::optional<state::CraftBench> Simulation::craftBench(std::uint64_t building) const
{
	std::optional<state::CraftBench> found;
	const_cast<flecs::world&>(world_.ecs()).each([&](const state::Id& id, const state::CraftBench& bench)
	{
		if (id.value == building)
			found = bench;
	});
	return found;
}

namespace {

// The PlayerBuilding entity of an Id with a bench: made when the building is a built `function` 10 one. Invalid when it is not.
flecs::entity benchBuilding(flecs::world& ecs, const kdata::GameData* data, std::uint64_t building)
{
	flecs::entity found;
	ecs.each([&](flecs::entity entity, const state::Id& id, const state::PlayerBuilding&)
	{
		if (id.value == building)
			found = entity;
	});
	if (!found.is_valid() || data == nullptr)
		return {};
	const state::PlayerBuilding& pb = *found.get<state::PlayerBuilding>();
	const kdata::Record* record = data->find(pb.recordSid);
	if (!pb.built || record == nullptr || benchFunctionality(*data, *record) == nullptr)
		return {};
	return found;
}

struct BenchChecked {}; // a built building already looked at for a bench (not saved)

// An empty bench: empty queue, no operator, the grid sized from the record.
void attachBench(flecs::entity found, const kdata::GameData& data)
{
	state::CraftBench bench;
	const grid::Size size = grid::Rules(data).buildingSize(found.get<state::PlayerBuilding>()->recordSid);
	for (state::Inventory* inv : {&bench.in, &bench.out})
	{
		if (size.w > 0 && size.h > 0)
		{
			inv->gridW = static_cast<std::uint8_t>(std::min(size.w, 255));
			inv->gridH = static_cast<std::uint8_t>(std::min(size.h, 255));
		}
	}
	found.set<state::CraftBench>(std::move(bench));
}

flecs::entity benchEntity(flecs::world& ecs, const kdata::GameData* data, std::uint64_t building, bool create)
{
	flecs::entity found = benchBuilding(ecs, data, building);
	if (!found.is_valid())
		return {};
	if (found.get<state::CraftBench>() == nullptr)
	{
		if (!create)
			return {};
		attachBench(found, *data);
	}
	return found;
}

} // namespace

std::string Simulation::craftQueue(std::uint64_t building, const std::string& recordSid, const std::string& gradeSid)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, true);
	if (!entity.is_valid())
		return "bad_target";
	const kdata::Record* function = benchFunctionality(*gameData_, *gameData_->find(entity.get<state::PlayerBuilding>()->recordSid));
	std::uint8_t kind = 255;
	for (const recipes::Craftable& c : recipes::craftable(*gameData_, *function, researchState()))
	{
		if (c.sid == recordSid && c.grade == gradeSid)
			kind = kindOfCraftable(c.kind);
	}
	if (kind == 255)
		return "not_allowed";
	state::CraftBench bench = *entity.get<state::CraftBench>();
	if (bench.queue.size() >= kMaxQueue)
		return "queue_full";
	bench.queue.push_back({bench.nextUid++, kind, recordSid, gradeSid, 0.0});
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
	return {};
}

std::string Simulation::craftUnqueue(std::uint64_t building, std::uint32_t uid)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, false);
	if (!entity.is_valid())
		return "bad_target";
	state::CraftBench bench = *entity.get<state::CraftBench>();
	const auto at = std::find_if(bench.queue.begin(), bench.queue.end(), [&](const state::CraftEntry& e) { return e.uid == uid; });
	if (at == bench.queue.end())
		return "bad_target";
	if (at == bench.queue.begin())
		bench.critState = 2; // the next front rolls its own; what the front drew is not refunded
	bench.queue.erase(at);
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
	return {};
}

std::string Simulation::craftMove(std::uint64_t building, std::uint32_t uid, std::size_t index)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, false);
	if (!entity.is_valid())
		return "bad_target";
	state::CraftBench bench = *entity.get<state::CraftBench>();
	const auto at = std::find_if(bench.queue.begin(), bench.queue.end(), [&](const state::CraftEntry& e) { return e.uid == uid; });
	if (at == bench.queue.end())
		return "bad_target";
	const std::uint32_t front = bench.queue.front().uid;
	state::CraftEntry moved = std::move(*at);
	bench.queue.erase(at);
	bench.queue.insert(bench.queue.begin() + static_cast<std::ptrdiff_t>(std::min(index, bench.queue.size())), std::move(moved));
	if (bench.queue.front().uid != front)
		bench.critState = 2;
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
	return {};
}

std::string Simulation::craftRepeat(std::uint64_t building, bool on)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, true);
	if (!entity.is_valid())
		return "bad_target";
	state::CraftBench bench = *entity.get<state::CraftBench>();
	bench.repeat = on;
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
	return {};
}

std::string Simulation::setCraftOperator(std::uint64_t building, std::uint64_t character)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, true);
	if (!entity.is_valid())
		return "bad_target";
	if (character != 0 && (combat_ == nullptr || combat_->find(character) == nullptr))
		return "bad_value";
	state::CraftBench bench = *entity.get<state::CraftBench>();
	bench.operatorId = character;
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
	return {};
}

namespace {

// What craftAddInput does to `bench`: "" when `count` units of the item went into the input grid, else the reason (bad_value, not_allowed).
std::string putInput(const kdata::GameData& data, const kdata::Record& function, state::CraftBench& bench, const std::string& itemSid, std::uint32_t count)
{
	if (count == 0 || data.find(itemSid) == nullptr)
		return "bad_value";
	// A slot holds at most `consumes` v0 whole units of its item (4.2).
	if (const kdata::RefCategory* consumes = function.findRefs("consumes"))
		for (const kdata::RefEntry& slot : consumes->entries)
			if (slot.targetID == itemSid && slot.v0 != kdata::kReferenceRemoved && bench.in.carried(itemSid) + count > static_cast<std::uint32_t>(std::max(slot.v0, 0)))
				return "not_allowed";
	state::InventoryEntry entry;
	entry.itemSid = itemSid;
	entry.count = count;
	if (grid::autoplace(bench.in, grid::Rules(data), entry) != 0)
		return "not_allowed";
	++bench.in.version;
	++bench.version;
	return {};
}

} // namespace

std::string Simulation::craftAddInput(std::uint64_t building, const std::string& itemSid, std::uint32_t count)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, true);
	if (!entity.is_valid())
		return "bad_target";
	const kdata::Record* function = benchFunctionality(*gameData_, *gameData_->find(entity.get<state::PlayerBuilding>()->recordSid));
	state::CraftBench bench = *entity.get<state::CraftBench>();
	const std::string reason = putInput(*gameData_, *function, bench, itemSid, count);
	if (reason.empty())
		entity.set<state::CraftBench>(std::move(bench));
	return reason;
}

std::uint32_t Simulation::craftTakeOutput(std::uint64_t building, const std::string& itemSid, std::uint32_t count)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, false);
	if (!entity.is_valid())
		return 0;
	state::CraftBench bench = *entity.get<state::CraftBench>();
	std::uint32_t units = 0;
	for (const state::InventoryEntry& piece : bench.out.takeCarried(itemSid, std::min(count, bench.out.carried(itemSid))))
		units += piece.count;
	if (units > 0)
	{
		++bench.version;
		entity.set<state::CraftBench>(std::move(bench));
	}
	return units;
}

double Simulation::craftHoursOf(std::uint64_t building) const
{
	const std::optional<state::CraftBench> bench = craftBench(building);
	if (!bench || bench->queue.empty() || gameData_ == nullptr || combat_ == nullptr)
		return 0.0;
	flecs::entity entity = benchEntity(const_cast<flecs::world&>(world_.ecs()), gameData_.get(), building, false);
	if (!entity.is_valid())
		return 0.0;
	const kdata::Record& record = *gameData_->find(entity.get<state::PlayerBuilding>()->recordSid);
	const kdata::Record& function = *benchFunctionality(*gameData_, record);
	const Rate rate = rateOf(record, function);
	const double k = productionSpeedK(*gameData_);
	double skillMult = 1.0;
	if (!rate.automatic)
	{
		const state::Fighter* who = combat_->find(bench->operatorId);
		double* stat = who != nullptr ? skillRef(const_cast<state::Fighter*>(who)->skills, rate.statUsed) : nullptr;
		if (stat == nullptr)
			return 0.0;
		skillMult = producers::skillMult(*stat);
	}
	const double hours = workHours(*gameData_, bench->queue.front(), k);
	return hours / (rate.rate14 * k * skillMult * producers::kProductionSpeedOption);
}

namespace {

// The first (lowest Id) player faction's Id; 0 when there is none.
std::uint64_t firstPlayerFaction(const flecs::world& ecs)
{
	std::uint64_t lowest = 0;
	ecs.each([&](const state::Id& id, const state::PlayerFaction&)
	{
		if (lowest == 0 || id.value < lowest)
			lowest = id.value;
	});
	return lowest;
}

// A bench is used from this far (UNSURE: the building's origin, not a use point; order 63's 16 for a box, widened for a building's size).
constexpr double kBenchReach = 24.0;

} // namespace

bool Simulation::isCraftBench(std::uint64_t building) const
{
	return gameData_ != nullptr && benchBuilding(const_cast<flecs::world&>(world_.ecs()), gameData_.get(), building).is_valid();
}

std::string Simulation::checkCraftOrder(const CraftOrder& order) const
{
	if (gameData_ == nullptr)
		return "bad_target";
	flecs::world& ecs = const_cast<flecs::world&>(world_.ecs());
	const flecs::entity entity = benchBuilding(ecs, gameData_.get(), order.building);
	if (!entity.is_valid())
		return "bad_target"; // no such building, not built, or no bench
	const state::PlayerBuilding& pb = *entity.get<state::PlayerBuilding>();
	if (pb.ownerFaction != firstPlayerFaction(ecs))
		return "not_allowed";
	const state::CraftBench* held = entity.get<state::CraftBench>();
	const std::size_t queued = held != nullptr ? held->queue.size() : 0;
	const auto find = [&](std::uint32_t uid) { return held != nullptr && std::any_of(held->queue.begin(), held->queue.end(), [&](const state::CraftEntry& e) { return e.uid == uid; }); };
	const kdata::Record& function = *benchFunctionality(*gameData_, *gameData_->find(pb.recordSid));
	switch (order.kind)
	{
	case 100:
	{
		if (order.count == 0 || order.count > kMaxQueue || order.recipe.empty() || order.recipe.size() > 128 || order.grade.size() > 128)
			return "bad_value";
		bool known = false;
		for (const recipes::Craftable& c : recipes::craftable(*gameData_, function, researchState()))
			known = known || (c.sid == order.recipe && c.grade == order.grade);
		if (!known)
			return "not_allowed";
		return queued + order.count > kMaxQueue ? "queue_full" : "";
	}
	case 101:
		return find(order.uid) ? "" : "bad_target";
	case 102:
		if (!find(order.uid))
			return "bad_target";
		return order.index != CraftOrder::kLast && order.index >= queued ? "bad_value" : "";
	case 103:
		return order.flag > 1 ? "bad_value" : "";
	case 63:
	{
		const state::Fighter* who = combat_ != nullptr ? combat_->find(order.actor) : nullptr;
		if (who == nullptr)
			return "bad_target";
		if (order.flag > 1 || order.count == 0 || order.recipe.empty() || order.recipe.size() > 128)
			return "bad_value";
		if (who->dead || who->unconscious)
			return "not_allowed";
		if (std::hypot(who->x - pb.x, who->z - pb.z) > kBenchReach)
			return "out_of_reach";
		const flecs::entity actor = fighterEntity(order.actor);
		const state::Inventory* pack = actor.get<state::Inventory>();
		if (pack == nullptr)
			return "not_allowed";
		state::CraftBench bench = held != nullptr ? *held : state::CraftBench{};
		if (order.flag == 0)
		{
			// Into the input: only what the queue still wants (4.6), from what the actor carries.
			if (pack->carried(order.recipe) < order.count)
				return "not_allowed";
			if (held == nullptr)
				return "not_allowed"; // no queue, nothing wanted
			bool wanted = false;
			for (const crafting::Want& w : inputsWanted(*gameData_, function, bench))
				wanted = wanted || (w.item == order.recipe && w.upTo >= order.count);
			if (!wanted)
				return "not_allowed";
			const grid::Size size = grid::Rules(*gameData_).buildingSize(pb.recordSid);
			if (bench.in.gridW == 0 && size.w > 0 && size.h > 0)
			{
				bench.in.gridW = static_cast<std::uint8_t>(std::min(size.w, 255));
				bench.in.gridH = static_cast<std::uint8_t>(std::min(size.h, 255));
			}
			return putInput(*gameData_, function, bench, order.recipe, order.count);
		}
		if (bench.out.carried(order.recipe) < order.count)
			return "not_allowed";
		state::Inventory dest = *pack;
		grid::settle(dest, grid::Rules(*gameData_), order.actor);
		for (state::Inventory::Entry& piece : bench.out.takeCarried(order.recipe, order.count))
		{
			piece.slot = state::Inventory::kCarried;
			piece.section = state::Inventory::Entry::kUnplaced;
			const std::string why = const_cast<Simulation*>(this)->quickMoveInto(dest, std::move(piece), order.actor, false);
			if (!why.empty())
				return why;
		}
		return {};
	}
	default:
		return "bad_value";
	}
}

std::string Simulation::runCraftOrder(const CraftOrder& order)
{
	const std::string reason = checkCraftOrder(order);
	if (!reason.empty())
		return reason;
	switch (order.kind)
	{
	case 100:
		for (std::uint16_t i = 0; i < order.count; ++i)
			if (const std::string why = craftQueue(order.building, order.recipe, order.grade); !why.empty())
				return why;
		return {};
	case 101: return craftUnqueue(order.building, order.uid);
	case 102: return craftMove(order.building, order.uid, order.index == CraftOrder::kLast ? std::numeric_limits<std::size_t>::max() : order.index);
	case 103: return craftRepeat(order.building, order.flag != 0);
	default: break;
	}
	// 63: the units cross between the actor's pack and the bench's grids (all or nothing; judged by the check above).
	flecs::entity actor = fighterEntity(order.actor);
	state::Inventory mine = *actor.get<state::Inventory>();
	const grid::Rules rules(*gameData_);
	std::vector<state::Inventory::Entry> overflow = grid::settle(mine, rules, order.actor);
	if (order.flag == 0)
	{
		std::string why = craftAddInput(order.building, order.recipe, order.count);
		if (!why.empty())
			return why;
		mine.takeCarried(order.recipe, order.count);
		++mine.version;
		storeInventory(actor, order.actor, std::move(mine), std::move(overflow));
		return {};
	}
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), order.building, false);
	state::CraftBench bench = *entity.get<state::CraftBench>();
	for (state::Inventory::Entry& piece : bench.out.takeCarried(order.recipe, order.count))
	{
		piece.slot = state::Inventory::kCarried;
		piece.section = state::Inventory::Entry::kUnplaced;
		quickMoveInto(mine, std::move(piece), order.actor, true);
	}
	++bench.out.version;
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
	++mine.version;
	storeInventory(actor, order.actor, std::move(mine), std::move(overflow));
	return {};
}

std::vector<recipes::Craftable> Simulation::craftableOf(const std::string& buildingRecord) const
{
	const kdata::Record* record = gameData_ != nullptr ? gameData_->find(buildingRecord) : nullptr;
	const kdata::Record* function = record != nullptr ? benchFunctionality(*gameData_, *record) : nullptr;
	return function != nullptr ? recipes::craftable(*gameData_, *function, researchState()) : std::vector<recipes::Craftable>{};
}

std::vector<Simulation::CraftView> Simulation::craftViews() const
{
	std::vector<CraftView> views;
	flecs::world& ecs = const_cast<flecs::world&>(world_.ecs());
	if (gameData_ == nullptr || combat_ == nullptr || ecs.count<state::CraftBench>() == 0)
		return views;
	const std::uint64_t faction = firstPlayerFaction(ecs);
	if (faction == 0)
		return views;
	const kdata::GameData& data = *gameData_;
	const double k = productionSpeedK(data);
	ecs.each([&](const state::Id& id, const state::PlayerBuilding& pb, const state::CraftBench& bench)
	{
		const kdata::Record* record = data.find(pb.recordSid);
		const kdata::Record* function = record != nullptr ? benchFunctionality(data, *record) : nullptr;
		// A bench of a dismantled, destroyed or captured building drops out of the set (SIMLINK CRAFTING).
		if (function == nullptr || pb.ownerFaction != faction || !pb.built || pb.dismantled || pb.ruin)
			return;
		CraftView v;
		v.building = id.value;
		v.record = pb.recordSid;
		v.prodState = bench.prodState;
		v.repeat = bench.repeat;
		v.operatorId = bench.operatorId;
		v.version = bench.version;
		const Rate rate = rateOf(*record, *function);
		const state::Fighter* who = rate.automatic ? nullptr : combat_->find(bench.operatorId);
		double* stat = who != nullptr && !who->dead && !who->unconscious ? skillRef(const_cast<state::Fighter*>(who)->skills, rate.statUsed) : nullptr;
		v.skill = stat != nullptr ? *stat : 0.0;
		const bool runnable = !pb.broken && !pb.dismantling && pb.switchedOn && (rate.automatic || stat != nullptr);
		const double skillMult = rate.automatic ? 1.0 : (stat != nullptr ? producers::skillMult(*stat) : 0.0);
		const double speed = rate.rate14 * k * skillMult * producers::kProductionSpeedOption;
		for (std::size_t i = 0; i < bench.queue.size(); ++i)
		{
			const state::CraftEntry& e = bench.queue[i];
			CraftView::Entry row;
			row.uid = e.uid;
			row.recipe = e.recordSid;
			row.grade = e.gradeSid;
			row.progress = e.progress;
			row.hours = speed > 0.0 ? workHours(data, e, k) / speed : 0.0;
			row.flags = i == 0 ? 1 : 0;
			v.queue.push_back(std::move(row));
		}
		if (!bench.queue.empty())
		{
			for (const Slot& slot : slotsOf(data, *function, bench.queue.front()))
			{
				CraftView::Input in;
				in.item = slot.item;
				in.held = bench.in.carried(slot.item);
				for (const state::CraftPartial& p : bench.partials)
					if (p.itemSid == slot.item)
						in.partial = p.value;
				in.unitsPerProduct = slot.units;
				v.inputs.push_back(std::move(in));
			}
			// The front advances only while working and run by someone; dp / tick -> per sim-second (stepCraftBenches).
			if (runnable && bench.prodState == kWorking && v.queue.front().hours > 0.0)
			{
				const double hp = pb.maxHp > 0.0 ? std::clamp(pb.hp / pb.maxHp, 0.0, 1.0) : 1.0;
				v.rate = hp / (v.queue.front().hours * kGameHourSeconds);
			}
		}
		for (const state::InventoryEntry& e : bench.out.items)
		{
			if (v.outItem.empty() || v.outItem == e.itemSid)
			{
				v.outItem = e.itemSid;
				v.outCount += e.count;
			}
		}
		views.push_back(std::move(v));
	});
	std::sort(views.begin(), views.end(), [](const CraftView& a, const CraftView& b) { return a.building < b.building; });
	return views;
}

std::uint64_t Simulation::haulBoxFor(std::uint64_t member, std::uint64_t bench) const
{
	const state::Fighter* self = combat_ != nullptr ? combat_->find(member) : nullptr;
	const flecs::entity who = fighterEntity(member);
	const state::Allegiance* mine = who.is_valid() ? who.get<state::Allegiance>() : nullptr;
	const std::vector<crafting::Want> wants = craftInputsWanted(bench);
	if (self == nullptr || mine == nullptr || wants.empty())
		return 0;
	std::uint64_t best = 0;
	double bestDist = 0.0;
	world_.ecs().each([&](flecs::entity entity, const state::Id& id, const state::Container& box)
	{
		const state::Inventory* stock = entity.get<state::Inventory>();
		if (stock == nullptr || box.ownerSid != mine->factionSid || box.locked || !box.usable())
			return;
		for (const crafting::Want& want : wants)
		{
			if (stock->carried(want.item) == 0)
				continue;
			const double dist = std::hypot(box.useX - self->x, box.useZ - self->z);
			if (best == 0 || dist < bestDist || (dist == bestDist && id.value < best))
			{
				best = id.value;
				bestDist = dist;
			}
			return;
		}
	});
	return best;
}

std::uint64_t Simulation::haulBenchFor(std::uint64_t member) const
{
	const state::Fighter* self = combat_ != nullptr ? combat_->find(member) : nullptr;
	const flecs::entity who = fighterEntity(member);
	const state::Inventory* packed = who.is_valid() ? who.get<state::Inventory>() : nullptr;
	const state::Allegiance* mine = who.is_valid() ? who.get<state::Allegiance>() : nullptr;
	if (self == nullptr || mine == nullptr || mine->factionSid != playerFactionSid() || gameData_ == nullptr)
		return 0;
	std::vector<std::uint64_t> ids;
	world_.ecs().each([&](const state::Id& id, const state::PlayerBuilding& pb, const state::CraftBench&)
	{
		if (pb.built && !pb.broken && !pb.ruin && !pb.dismantling)
			ids.push_back(id.value);
	});
	std::uint64_t best = 0;
	double bestDist = 0.0;
	for (const std::uint64_t id : ids)
	{
		const std::vector<crafting::Want> wants = craftInputsWanted(id);
		const bool carrying = packed != nullptr && std::any_of(wants.begin(), wants.end(), [&](const crafting::Want& w) { return packed->carried(w.item) > 0; });
		const std::optional<state::CraftBench> held = craftBench(id);
		const bool finished = held && std::any_of(held->out.items.begin(), held->out.items.end(), [](const state::Inventory::Entry& e) { return e.slot == state::Inventory::kCarried && e.count > 0; });
		if (!finished && (wants.empty() || (!carrying && haulBoxFor(member, id) == 0)))
			continue; // nothing to bring and no finished output to carry away
		const state::PlayerBuilding* pb = nullptr;
		world_.ecs().each([&](const state::Id& key, const state::PlayerBuilding& value) { if (key.value == id) pb = &value; });
		const double dist = std::hypot(pb->x - self->x, pb->z - self->z);
		if (best == 0 || dist < bestDist || (dist == bestDist && id < best))
		{
			best = id;
			bestDist = dist;
		}
	}
	return best;
}

bool Simulation::benchWorkable(std::uint64_t who, std::uint64_t building) const
{
	const std::optional<state::CraftBench> bench = craftBench(building);
	if (!bench || bench->queue.empty() || (bench->operatorId != 0 && bench->operatorId != who))
		return false;
	if (bench->prodState != 0 && bench->prodState != 2) // output full / cannot craft: operating it achieves nothing
		return false;
	bool built = false;
	world_.ecs().each([&](const state::Id& id, const state::PlayerBuilding& pb)
	{
		if (id.value == building)
			built = pb.built && !pb.broken && !pb.ruin && !pb.dismantling;
	});
	return built;
}

std::uint64_t Simulation::jobBenchFor(std::uint64_t member, std::uint64_t named) const
{
	const state::Fighter* self = combat_ != nullptr ? combat_->find(member) : nullptr;
	if (self == nullptr || gameData_ == nullptr)
		return 0;
	std::uint64_t best = 0;
	double bestDist = 0.0;
	world_.ecs().each([&](const state::Id& id, const state::PlayerBuilding& pb, const state::CraftBench&)
	{
		if ((named != 0 && id.value != named) || !benchWorkable(member, id.value))
			return;
		const double dist = std::hypot(pb.x - self->x, pb.z - self->z);
		if (best == 0 || dist < bestDist || (dist == bestDist && id.value < best))
		{
			best = id.value;
			bestDist = dist;
		}
	});
	return best;
}

void Simulation::operateBench(std::uint64_t who, std::uint64_t building)
{
	flecs::entity entity = benchEntity(ecsMutable(), gameData_.get(), building, true);
	if (!entity.is_valid())
		return;
	benchOrdered_[building] = {who, clockTick()};
	if (entity.get<state::CraftBench>()->operatorId == who)
		return;
	state::CraftBench bench = *entity.get<state::CraftBench>();
	bench.operatorId = who;
	++bench.version;
	entity.set<state::CraftBench>(std::move(bench));
}

std::vector<crafting::Want> Simulation::craftInputsWanted(std::uint64_t building) const
{
	const std::optional<state::CraftBench> bench = craftBench(building);
	flecs::entity entity = bench && gameData_ != nullptr ? benchEntity(const_cast<flecs::world&>(world_.ecs()), gameData_.get(), building, false) : flecs::entity();
	if (!entity.is_valid())
		return {};
	return inputsWanted(*gameData_, *benchFunctionality(*gameData_, *gameData_->find(entity.get<state::PlayerBuilding>()->recordSid)), *bench);
}

void Simulation::stepCraftBenches()
{
	if (gameData_ == nullptr || combat_ == nullptr)
		return;
	flecs::world& ecs = ecsMutable();
	// Every built bench holds its component from the tick it is built or loaded. A built building is looked at once: BenchChecked
	// (a tag, never saved; a load re-derives it) takes it out of the cached query, so a non-bench costs nothing per tick after that.
	if (!unbenchedQuery_)
		unbenchedQuery_.emplace(ecs.query_builder<const state::Id, const state::PlayerBuilding>().without<BenchChecked>().build());
	std::vector<flecs::entity> fresh;
	unbenchedQuery_->each([&](flecs::entity entity, const state::Id&, const state::PlayerBuilding& pb) { if (pb.built) fresh.push_back(entity); });
	for (const flecs::entity entity : fresh)
	{
		const kdata::Record* record = gameData_->find(entity.get<state::PlayerBuilding>()->recordSid);
		if (record != nullptr && benchFunctionality(*gameData_, *record) != nullptr && entity.get<state::CraftBench>() == nullptr)
			attachBench(entity, *gameData_);
		entity.add<BenchChecked>();
	}
	if (ecs.count<state::CraftBench>() == 0)
		return;
	std::vector<std::pair<std::uint64_t, flecs::entity>> all;
	ecs.each([&](flecs::entity entity, const state::Id& id, const state::CraftBench&) { all.emplace_back(id.value, entity); });
	// An operator set by a Use order lets go the tick after the order stopped re-asserting (it ended, was replaced, or the character died).
	for (auto at = benchOrdered_.begin(); at != benchOrdered_.end();)
	{
		if (clockTick() <= at->second.second + 1)
		{
			++at;
			continue;
		}
		for (const auto& [id, entity] : all)
			if (id == at->first && entity.get<state::CraftBench>()->operatorId == at->second.first)
			{
				state::CraftBench bench = *entity.get<state::CraftBench>();
				bench.operatorId = 0;
				++bench.version;
				entity.set<state::CraftBench>(std::move(bench));
			}
		at = benchOrdered_.erase(at);
	}
	std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	const kdata::GameData& data = *gameData_;
	const grid::Rules rules(data);
	const double k = productionSpeedK(data);
	const std::uint64_t now = clockTick();
	for (const auto& [id, entity] : all)
	{
		const state::PlayerBuilding* pb = entity.get<state::PlayerBuilding>();
		const kdata::Record* record = pb != nullptr ? data.find(pb->recordSid) : nullptr;
		const kdata::Record* function = record != nullptr ? benchFunctionality(data, *record) : nullptr;
		if (function == nullptr)
			continue;
		state::CraftBench bench = *entity.get<state::CraftBench>();
		const std::uint8_t beforeState = bench.prodState;
		const std::size_t beforeQueue = bench.queue.size();
		bool changed = false;
		const auto finish = [&]
		{
			if (bench.prodState != beforeState || bench.queue.size() != beforeQueue || changed)
				++bench.version;
			entity.set<state::CraftBench>(std::move(bench));
		};
		if (bench.queue.empty())
		{
			bench.prodState = kQueueEmpty;
			bench.critState = 2;
			finish();
			continue;
		}
		state::CraftEntry& front = bench.queue.front();
		const Rate rate = rateOf(*record, *function);
		state::Fighter* who = rate.automatic ? nullptr : combat_->find(bench.operatorId);
		double* stat = who != nullptr && !who->dead && !who->unconscious ? skillRef(who->skills, rate.statUsed) : nullptr;
		const bool operational = pb->built && !pb->broken && !pb->ruin && !pb->dismantling && pb->switchedOn;
		const bool runnable = operational && (rate.automatic || stat != nullptr);
		const double skill = stat != nullptr ? *stat : 1.0;
		const double skillMult = rate.automatic ? 1.0 : producers::skillMult(skill);
		// The state, from the stock and the output (4.5): kept even when nobody runs the bench.
		const std::vector<Slot> slots = slotsOf(data, *function, front);
		bool starved = false;
		for (const Slot& slot : slots)
			if (slot.units > 0.0 && partialOf(bench, slot.item) + bench.in.carried(slot.item) <= 1.0e-9)
				starved = true;
		if (bench.prodState == kCannotCraft && now % producers::kIntervalTicks != 0)
		{
			finish();
			continue;
		}
		if (outputFull(bench, front, rules))
			bench.prodState = kOutputFull;
		else if (starved)
			bench.prodState = kOutOfResources;
		else
			bench.prodState = kWorking;
		if (!runnable || bench.prodState != kWorking)
		{
			finish();
			continue;
		}
		const std::uint8_t kind = front.kind;
		if (bench.critState == 2)
		{
			bool ok = false;
			std::vector<std::string> allowed;
			for (const recipes::Craftable& c : recipes::craftable(data, *function, researchState()))
			{
				ok = ok || (c.sid == front.recordSid && c.grade == front.gradeSid);
				if (c.kind == research::Kind::WeaponType && c.sid == front.recordSid)
					allowed.push_back(c.grade);
			}
			if (!ok)
			{
				bench.prodState = kCannotCraft;
				finish();
				continue;
			}
			bench.critState = critRoll(seed(), id, front.uid) < critChance(kind, skill, gradeLevel(data, front.gradeSid)) ? 1 : 0;
		}
		// dp: the progress this tick would add, capped by the stock (4.2).
		const double hours = workHours(data, front, k);
		double dp = hours <= 0.0 ? 1.0
			: rate.rate14 * k * skillMult * producers::kProductionSpeedOption * kTickSeconds / (hours * kGameHourSeconds); // powerHp = hpFrac below
		if (pb->maxHp > 0.0)
			dp *= std::clamp(pb->hp / pb->maxHp, 0.0, 1.0); // the power term is 1 until power exists (UNSURE: FEATURES power row)
		for (const Slot& slot : slots)
		{
			if (slot.units <= 0.0)
				continue;
			double& stock = partialOf(bench, slot.item);
			while (stock < slot.units * dp && bench.in.removeCarried(slot.item, 1))
				stock += 1.0;
			dp = std::min(dp, stock / slot.units);
		}
		if (dp <= 1.0e-9)
		{
			bench.prodState = kOutOfResources;
			finish();
			continue;
		}
		for (const Slot& slot : slots)
			if (slot.units > 0.0)
				partialOf(bench, slot.item) = std::max(0.0, partialOf(bench, slot.item) - slot.units * dp);
		front.progress += dp;
		changed = true;
		if (!rate.automatic)
		{
			combat_->rules().addXp(*stat, producers::kXpPerSecond * kTickSeconds);
			mirrorFighter(bench.operatorId);
		}
		if (front.progress >= kDoneAt)
		{
			state::InventoryEntry made;
			made.itemSid = front.recordSid;
			made.count = 1;
			const bool crit = bench.critState == 1;
			if (kind == kArmour || kind == kCrossbow || kind == kLimb)
			{
				const double level = kTierLevel[tierOf(skill, crit)] / 100.0;
				made.quality.level = level;
				made.quality.grade = state::ItemQuality::gradeOf(level);
			} else if (kind == kWeapon) {
				std::vector<std::string> allowed;
				for (const recipes::Craftable& c : recipes::craftable(data, *function, researchState()))
					if (c.kind == research::Kind::WeaponType && c.sid == front.recordSid)
						allowed.push_back(c.grade);
				const std::string grade = weaponGrade(data, front.gradeSid, allowed, skill, crit);
				made.quality.maker = playerMaker(data);
				made.quality.model = grade;
				made.quality.level = gradeLevel(data, grade) / 100.0;
				made.quality.grade = state::ItemQuality::gradeOf(made.quality.level);
			}
			if (grid::autoplace(bench.out, rules, made) != 0)
				std::cerr << "craft bench " << id << ": " << front.recordSid << " does not fit its output grid\n";
			++bench.out.version;
			state::CraftEntry done = std::move(front);
			bench.queue.erase(bench.queue.begin());
			if (bench.repeat && bench.queue.size() < kMaxQueue)
			{
				done.uid = bench.nextUid++;
				done.progress = 0.0;
				bench.queue.push_back(std::move(done));
			}
			bench.critState = 2;
			bench.prodState = bench.queue.empty() ? kQueueEmpty : kWorking;
		}
		finish();
	}
}

} // namespace ksim
