// The world-map town tooltip's data (SIMLINK.md TOWN_STATE 66; survey kenshi-k16.6.540, approved on kenshi-k16.6.610).

#include "ksim/core/simulation.hpp"
#include "ksim/world/factions.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"

#include <algorithm>
#include <unordered_map>

namespace ksim {

namespace {

constexpr std::uint8_t kFlagKnown = 1;
constexpr std::uint8_t kFlagDead = 2;
constexpr std::uint8_t kFlagTownClass = 4;
constexpr std::int32_t kTownType = 2; // the TOWN `type` of a town (UNSURE: stands for the exe's class 0xd)

constexpr std::uint16_t kLiveBits = 0x7f;

// The exe's boost 1.6 unordered_map<string, GameData*> iteration order of the FACTION sids: the order the Faction objects are created in and the
// order of the tooltip's Residents list (kenshi-rwh.372 s2).
std::uint64_t boostHash(const std::string& sid)
{
	std::uint64_t x = 0;
	for (const unsigned char c : sid)
		x ^= c + (x << 6) + (x >> 2) + 0x9e3779b9ULL;
	x = (x << 21) + ~x;
	x ^= x >> 24;
	x *= 0x109;
	x ^= x >> 14;
	x *= 0x15;
	x ^= x >> 28;
	x *= 0x80000001ULL;
	return x;
}

// `factions` in record order (first file first); returns sid -> position in the iteration.
std::unordered_map<std::string, std::size_t> factionCreationOrder(const std::vector<const kdata::Record*>& factions)
{
	struct Node
	{
		std::uint64_t hash;
		const std::string* sid;
		Node* next = nullptr;
	};
	std::vector<Node> nodes;
	nodes.reserve(factions.size());
	Node start{0, nullptr};
	std::vector<Node*> buckets(4, nullptr); // a bucket holds the node BEFORE its first node
	const auto rehash = [&](std::size_t count)
	{
		std::vector<Node*> fresh(count, nullptr);
		Node* previous = &start;
		while (previous->next != nullptr)
		{
			Node* node = previous->next;
			Node*& slot = fresh[node->hash & (count - 1)];
			if (slot == nullptr)
			{
				slot = previous;
				previous = node;
			} else {
				previous->next = node->next;
				node->next = slot->next;
				slot->next = node;
			}
		}
		buckets = std::move(fresh);
	};
	for (const kdata::Record* record : factions)
	{
		const std::size_t size = nodes.size();
		if (size + 1 > buckets.size())
		{
			std::size_t count = 4;
			while (count < std::max(size + 1, size + size / 2))
				count *= 2;
			rehash(count);
		}
		nodes.push_back(Node{boostHash(record->stringID), &record->stringID});
		Node* node = &nodes.back();
		const std::size_t mask = buckets.size() - 1;
		if (buckets[node->hash & mask] == nullptr)
		{
			node->next = start.next;
			start.next = node;
			if (node->next != nullptr)
				buckets[node->next->hash & mask] = node;
			buckets[node->hash & mask] = &start;
		} else {
			Node* before = buckets[node->hash & mask];
			node->next = before->next;
			before->next = node;
		}
	}
	std::unordered_map<std::string, std::size_t> order;
	for (const Node* node = start.next; node != nullptr; node = node->next)
		order.emplace(*node->sid, order.size());
	return order;
}

// A town's list as the original loads it (140936e60): the owner faction's entries first, then the town's own, unless `residents override`.
std::vector<const kdata::RefEntry*> townList(const kdata::GameData& data, const kdata::Record& town, std::string_view list)
{
	std::vector<const kdata::RefEntry*> out;
	const auto add = [&](const kdata::Record& record)
	{
		if (const kdata::RefCategory* refs = record.findRefs(list))
			for (const kdata::RefEntry& entry : refs->entries)
				if (!entry.opaqueEntry)
					out.push_back(&entry);
	};
	if (!town.boolOr("residents override", false))
	{
		const kdata::RefCategory* faction = town.findRefs("faction");
		if (faction != nullptr && !faction->entries.empty())
			if (const kdata::Record* record = data.find(faction->entries.front().targetID))
				add(*record);
	}
	add(town);
	return out;
}

// The stats row 1 desired of a building squad (1408fe0f0): a leader is 1, plus per `squad`, `squad2`, `animals`, `animals2` row v0, or
// (v0+v1)/2 (min 1) when v1 is neither 0 nor 100. choosefrom and random chars are not counted. UNSURE: the global rate < 1 is not applied.
std::int32_t crewOf(const kdata::Record& squad)
{
	std::int32_t crew = 0;
	if (const kdata::RefCategory* leaders = squad.findRefs("leader"); leaders != nullptr && !leaders->entries.empty())
		crew = 1;
	for (const std::string_view list : {"squad", "squad2", "animals", "animals2"})
	{
		const kdata::RefCategory* refs = squad.findRefs(list);
		if (refs == nullptr)
			continue;
		for (const kdata::RefEntry& entry : refs->entries)
			if (!entry.opaqueEntry)
				crew += entry.v1 == 0 || entry.v1 == 100 ? entry.v0 : std::max(1, (entry.v0 + entry.v1) / 2);
	}
	return crew;
}

} // namespace

std::vector<Simulation::TownStateRow> Simulation::townStates() const
{
	std::vector<TownStateRow> rows;
	const std::vector<DiscoveredPlace> places = discoveredPlaces();
	if (std::none_of(places.begin(), places.end(), [](const DiscoveredPlace& place) { return place.visited; }) || gameData_ == nullptr)
		return rows;
	const flecs::world& ecs = world_.ecs();
	std::unordered_map<std::string, std::pair<flecs::entity_t, const state::TownState*>> towns;
	ecs.each([&](flecs::entity town, const state::TownState& state)
	{
		towns.emplace(state.rootSid, std::pair{town.id(), &state});
		towns.emplace(state.activeSid, std::pair{town.id(), &state});
	});
	std::unordered_map<flecs::entity_t, const state::FactionState*> factionOf; // by entity
	std::unordered_map<std::uint64_t, flecs::entity_t> factionById; // state::Id value -> entity
	ecs.each([&](flecs::entity faction, const state::Id& id, const state::FactionState& state)
	{
		factionOf.emplace(faction.id(), &state);
		factionById.emplace(id.value, faction.id());
	});
	const std::unordered_map<std::string, std::size_t> rank = factionCreationOrder(gameData_->byType(kworld::itemTypeByName("FACTION")));
	const std::int32_t squadType = kworld::itemTypeByName("SQUAD_TEMPLATE");
	const auto sidOf = [&](flecs::entity_t faction) { const auto f = factionOf.find(faction); return f != factionOf.end() ? f->second->templateSid : std::string(); };

	struct Count
	{
		std::int32_t residents = 0;
		std::int32_t roaming = 0;
		std::int32_t roamingSquads = 0;
		std::vector<flecs::entity_t> factions;
	};
	std::unordered_map<flecs::entity_t, Count> counts;
	ecs.each([&](flecs::entity squad, const state::SquadInstance& instance)
	{
		// Bar squads are category 1 as well (kenshi-rwh.372 s3): residents.
		const bool resident = instance.source == state::SpawnSource::TownResident || instance.source == state::SpawnSource::TownDefaultResident
			|| instance.source == state::SpawnSource::TownBar;
		if (instance.homeTown.id == 0 || (!resident && instance.source != state::SpawnSource::TownRoaming))
			return;
		std::int32_t alive = 0;
		world_.eachMember(squad, [&](flecs::entity member, const state::Id& id)
		{
			// A materialised member lives in the arena; a token member has no Fighter in the ECS, only a MemberDelta when it differs from its template (neither = alive).
			const state::Fighter* fighter = combat_ != nullptr ? combat_->find(id.value) : nullptr;
			if (fighter == nullptr)
				fighter = member.get<state::Fighter>();
			const state::MemberDelta* delta = fighter == nullptr ? member.get<state::MemberDelta>() : nullptr; // a token member that died
			const bool dead = fighter != nullptr ? fighter->dead : delta != nullptr && (delta->mask & state::MemberDelta::kBody) != 0 && delta->dead;
			alive += dead ? 0 : 1;
		});
		Count& count = counts[instance.homeTown.id];
		if (resident)
		{
			count.residents += alive;
			if (alive > 0 && instance.faction.id != 0 && std::find(count.factions.begin(), count.factions.end(), instance.faction.id) == count.factions.end())
				count.factions.push_back(instance.faction.id);
		} else if (alive > 0) {
			count.roaming += alive;
			++count.roamingSquads;
		}
	});

	for (const DiscoveredPlace& place : places)
	{
		const auto found = place.visited ? towns.find(place.sid) : towns.end();
		if (found == towns.end())
			continue;
		const auto& [id, state] = found->second;
		TownStateRow row;
		row.town = place.sid;
		row.owner = sidOf(state->owner.id);
		row.flags = kFlagKnown | (state->info.ded ? kFlagDead : 0) | (place.type == kTownType ? kFlagTownClass : 0);
		row.live = kLiveBits;
		const Count& count = counts[id];
		row.residentsActual = count.residents;
		row.roamingPop = count.roaming;
		row.roamingSquads = count.roamingSquads;
		std::vector<std::string>& set = row.residentFactions;
		const auto insert = [&](const std::string& sid) { if (!sid.empty() && std::find(set.begin(), set.end(), sid) == set.end()) set.push_back(sid); };
		insert(row.owner);
		for (const flecs::entity_t faction : count.factions)
			insert(sidOf(faction));
		// What the spawn paths insert from the data, even when nothing of it lives or spawned (kenshi-rwh.372 s1): a building template's faction
		// else the town's, each `bar squads` entry's faction (inserted when its roll gave 0 squads), and the sum of the building crews.
		if (const kdata::Record* town = gameData_->find(state->activeSid))
		{
			const auto templateOf = [&](const kdata::RefEntry& entry) { const kdata::Record* squad = gameData_->find(entry.targetID); return squad != nullptr && squad->type == squadType ? squad : nullptr; };
			for (const std::string_view list : {"residents", "default resident", "bar squads"})
				for (const kdata::RefEntry* entry : townList(*gameData_, *town, list))
				{
					const kdata::Record* squad = templateOf(*entry);
					const kdata::RefCategory* faction = squad != nullptr ? squad->findRefs("faction") : nullptr;
					insert(faction != nullptr && !faction->entries.empty() ? faction->entries.front().targetID : row.owner);
				}
			for (const kdata::RefEntry* entry : townList(*gameData_, *town, "residents"))
				if (const kdata::Record* squad = templateOf(*entry))
					row.residentsMax += std::max(entry->v0, 1) * crewOf(*squad);
		}
		std::sort(row.residentFactions.begin(), row.residentFactions.end(), [&](const std::string& a, const std::string& b)
		{
			const auto ra = rank.find(a);
			const auto rb = rank.find(b);
			return (ra != rank.end() ? ra->second : rank.size()) < (rb != rank.end() ? rb->second : rank.size());
		});
		// Hostile occupiers: the factions holding the town whose relation toward the owner is below 0.
		const auto held = occupiers_.find(id);
		if (held != occupiers_.end() && state->owner.id != 0)
		{
			const flecs::entity owner(ecs.c_ptr(), state->owner.id);
			for (const std::uint64_t occupier : held->second)
			{
				const auto entity = factionById.find(occupier);
				if (entity == factionById.end() || entity->second == state->owner.id)
					continue;
				const std::string sid = sidOf(entity->second);
				if (factionRelation(*gameData_, flecs::entity(ecs.c_ptr(), entity->second), owner) < 0.0
					&& std::find(row.hostile.begin(), row.hostile.end(), sid) == row.hostile.end())
					row.hostile.push_back(sid);
			}
		}
		rows.push_back(std::move(row));
	}
	return rows;
}

} // namespace ksim
