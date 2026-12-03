// World-state gates of the wilderness are judged at each pick (kenshi-k16.6.549, rwh.236): a fact that changes in a running game
// changes the next refill, a reloaded save agrees with the running game, and a load spawns nothing a new game's creation would.
// Uses a nest TOWN whose `world state` an unique NPC's death flips (west hive queen / Fog Deathyard Invasion in vanilla).
#include "ksim/core/simulation.hpp"
#include "ksim/world/nest_sources.hpp"
#include "ksim/world/world_state.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "test_util.hpp"

#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

using Cluster = std::set<std::string>; // the template sids of one nest instance

// The nests created since `firstNest`, by slot group.
std::vector<std::pair<std::string, Cluster>> newNests(const Simulation& sim, std::uint32_t firstNest)
{
	std::map<std::pair<std::int32_t, std::uint32_t>, Cluster> found;
	sim.world().ecs().each([&](const state::SquadInstance& squad)
	{
		if (squad.nest >= firstNest && squad.slot >= 0)
			found[{squad.slot, squad.nest}].insert(squad.templateSid);
	});
	const std::vector<WildernessSlotCount> counts = sim.wilderness()->counts(sim.world().ecs());
	std::vector<std::pair<std::string, Cluster>> result;
	for (const auto& [key, cluster] : found)
		result.emplace_back(counts[static_cast<std::size_t>(key.first)].group, cluster);
	return result;
}

// Many holes at once, then the due ones: a pass at `now` queues, a pass 300 game-hours later spawns.
std::size_t refill(Simulation& sim, WildernessSpawner& spawner, std::uint64_t now, double multiplier)
{
	flecs::world& ecs = const_cast<flecs::world&>(sim.world().ecs());
	ecs.get_mut<state::WildernessState>()->nests = multiplier;
	spawner.step(ecs, now);
	return spawner.step(ecs, now + 300 * kTicksPerGameHour).nests;
}

// The same with the homeless population multiplier.
std::size_t refillHomeless(Simulation& sim, WildernessSpawner& spawner, std::uint64_t now, double population)
{
	flecs::world& ecs = const_cast<flecs::world&>(sim.world().ecs());
	ecs.get_mut<state::WildernessState>()->population = population;
	spawner.step(ecs, now);
	return spawner.step(ecs, now + 300 * kTicksPerGameHour).homelessSquads;
}

std::size_t liveOf(const Simulation& sim, const std::string& templateSid)
{
	std::size_t count = 0;
	sim.world().ecs().each([&](const state::SquadInstance& squad) { count += squad.slot >= 0 && squad.nest == 0 && squad.templateSid == templateSid; });
	return count;
}

} // namespace

int main()
{
	try
	{
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		SpawnOptions options;
		options.seed = 1;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
		const kdata::GameData& data = *sim.gameData();
		const std::int32_t groupType = kworld::itemTypeByName("BIOME_GROUP");
		const std::int32_t townType = kworld::itemTypeByName("TOWN");
		flecs::world& ecs = const_cast<flecs::world&>(sim.world().ecs());

		worldstate::Facts defaults;
		worldstate::collectStatuses(ecs, defaults);

		// A nest TOWN that is off at the defaults and on once one NPC is dead (the invasion), found in the data.
		std::string npc, onGroup, onNest;
		for (const kdata::Record* group : data.byType(groupType))
		{
			forEachNestSource(data, townType, *group, [&](const kdata::Record& nest, const kdata::RefEntry&)
			{
				if (!npc.empty() || worldstate::listHolds(data, defaults, nest))
					return;
				const kdata::RefCategory* states = nest.findRefs("world state");
				for (const kdata::RefEntry& stateRef : states != nullptr ? states->entries : std::vector<kdata::RefEntry>{})
				{
					const kdata::Record* state = data.find(stateRef.targetID);
					for (const char* category : {"NPC is", "NPC is NOT"})
					{
						const kdata::RefCategory* npcs = state != nullptr ? state->findRefs(category) : nullptr;
						for (const kdata::RefEntry& entry : npcs != nullptr ? npcs->entries : std::vector<kdata::RefEntry>{})
						{
							worldstate::Facts trial = defaults;
							trial.npcStatus[entry.targetID] = worldstate::kDead;
							if (npc.empty() && worldstate::listHolds(data, trial, nest))
							{
								npc = entry.targetID;
								onGroup = group->stringID;
								onNest = nest.stringID;
							}
						}
					}
				}
			});
		}
		test::require(!npc.empty(), "no nest TOWN that an NPC's death turns on");
		std::cout << "nest " << onNest << " of " << onGroup << " turns on when " << npc << " is dead\n";
		const kdata::Record& nestRecord = *data.find(onNest);
		Cluster onSet;
		for (const std::string_view list : kNestSquadLists)
		{
			const kdata::RefCategory* refs = nestRecord.findRefs(list);
			for (const kdata::RefEntry& entry : refs != nullptr ? refs->entries : std::vector<kdata::RefEntry>{})
			{
				const kdata::Record* squad = data.find(entry.targetID);
				if (squad != nullptr && worldstate::listHolds(data, defaults, *squad) && !entry.opaqueEntry)
					onSet.insert(entry.targetID);
			}
		}
		test::require(!onSet.empty(), "the nest has no squads");

		// The slot set no longer depends on the facts: the old build-time gating (a slot with no usable homeless entry and no live
		// nest with a usable squad was dropped) would keep exactly the same slots on a fresh new game's facts.
		{
			const std::int32_t squadType = kworld::itemTypeByName("SQUAD_TEMPLATE");
			const auto usable = [&](const std::string& sid)
			{
				const kdata::Record* record = data.find(sid);
				return record != nullptr && record->type == squadType && worldstate::listHolds(data, defaults, *record);
			};
			std::size_t oldCount = 0;
			const std::vector<WildernessSlotCount> slots = sim.wilderness()->counts(ecs);
			for (const WildernessSlotCount& slot : slots)
			{
				const kdata::Record& group = *data.find(slot.group);
				bool kept = false;
				const kdata::RefCategory* homeless = group.findRefs("homeless spawns");
				for (const kdata::RefEntry& entry : homeless != nullptr ? homeless->entries : std::vector<kdata::RefEntry>{})
					kept = kept || (!entry.opaqueEntry && entry.v0 > 0 && usable(entry.targetID));
				forEachLiveNest(data, defaults, townType, group, [&](const kdata::Record& nest, const kdata::RefEntry&)
				{
					for (const std::string_view list : kNestSquadLists)
					{
						const kdata::RefCategory* refs = nest.findRefs(list);
						for (const kdata::RefEntry& member : refs != nullptr ? refs->entries : std::vector<kdata::RefEntry>{})
							kept = kept || (!member.opaqueEntry && usable(member.targetID));
					}
				});
				oldCount += kept ? 1 : 0;
			}
			std::cout << "slots: build-time gated " << oldCount << ", ungated " << slots.size() << "\n";
			test::require(oldCount == slots.size(), "the ungated slot set differs from the gated one: saves need a slot map");
		}

		// A homeless squad template that an NPC's death turns off.
		std::string offNpc, offSquad;
		for (const kdata::Record* group : data.byType(groupType))
		{
			const kdata::RefCategory* homeless = group->findRefs("homeless spawns");
			for (const kdata::RefEntry& entry : homeless != nullptr ? homeless->entries : std::vector<kdata::RefEntry>{})
			{
				const kdata::Record* squad = data.find(entry.targetID);
				if (!offSquad.empty() || entry.opaqueEntry || entry.v0 <= 0 || squad == nullptr || !worldstate::listHolds(data, defaults, *squad))
					continue;
				const kdata::RefCategory* states = squad->findRefs("world state");
				for (const kdata::RefEntry& stateRef : states != nullptr ? states->entries : std::vector<kdata::RefEntry>{})
				{
					const kdata::Record* state = data.find(stateRef.targetID);
					for (const char* category : {"NPC is", "NPC is NOT"})
					{
						const kdata::RefCategory* npcs = state != nullptr ? state->findRefs(category) : nullptr;
						for (const kdata::RefEntry& who : npcs != nullptr ? npcs->entries : std::vector<kdata::RefEntry>{})
						{
							worldstate::Facts trial = defaults;
							trial.npcStatus[who.targetID] = worldstate::kDead;
							if (offSquad.empty() && !worldstate::listHolds(data, trial, *squad))
							{
								offSquad = squad->stringID;
								offNpc = who.targetID;
							}
						}
					}
				}
			}
		}
		test::require(!offSquad.empty(), "no homeless squad template that an NPC's death turns off");
		std::cout << "squad " << offSquad << " goes off when " << offNpc << " is dead\n";

		WildernessSpawner& spawner = const_cast<WildernessSpawner&>(*sim.wilderness());
		const std::uint64_t now = ecs.get<state::Clock>()->tick;
		const auto hasNest = [&](const std::vector<std::pair<std::string, Cluster>>& nests)
		{
			for (const auto& [group, cluster] : nests)
			{
				if (group == onGroup && cluster == onSet)
					return true;
			}
			return false;
		};

		// 1. load re-runs no creation: counts before the save == after the load, and a pass at the same tick spawns nothing.
		const std::filesystem::path dir = std::filesystem::temp_directory_path();
		const std::string path = "ksim_wilderness_gates.sav";
		const auto total = [](const WildernessSpawner& wild, const flecs::world& world)
		{
			std::int64_t homeless = 0, nests = 0, pending = 0;
			for (const WildernessSlotCount& slot : wild.counts(world))
			{
				homeless += slot.homeless;
				nests += slot.nests;
				pending += slot.homelessPending + slot.nestsPending;
			}
			return std::vector<std::int64_t>{homeless, nests, pending};
		};
		const std::vector<std::int64_t> before = total(spawner, ecs);
		sim.saveGame(path);
		{
			Simulation loaded = Simulation::loadGame(KENSHI_DATA, order, path);
			test::require(loaded.wilderness() != nullptr, "the load has no wilderness spawner");
			test::require(total(*loaded.wilderness(), loaded.world().ecs()) == before, "the counts changed over save + load");
			const WildernessReport idle = const_cast<WildernessSpawner*>(loaded.wilderness())->step(const_cast<flecs::world&>(loaded.world().ecs()), now);
			test::require(idle.squads == 0, "a pass right after the load spawned " + std::to_string(idle.squads) + " squads");
		}
		std::cout << "load: homeless " << before[0] << " nests " << before[1] << " pending " << before[2] << ", a pass spawns nothing\n";

		// 1b. the template is drawn while its gate holds (so the later absence means something)
		const std::size_t offBefore = liveOf(sim, offSquad);
		refillHomeless(sim, spawner, now + 1500 * kTicksPerGameHour, 30.0);
		const std::size_t offGrown = liveOf(sim, offSquad);
		test::require(offGrown > offBefore, "the gated template was never drawn while its state held");

		// 2. the invasion nest is no source while the NPC lives, in a running game ...
		const std::uint32_t first = ecs.get<state::WildernessState>()->nextNest;
		std::size_t spawned = refill(sim, spawner, now, 30.0);
		test::require(spawned > 0, "the refill spawned no nests (the check below would prove nothing)");
		test::require(!hasNest(newNests(sim, first)), "the nest is a source while its NPC lives");

		// 3. ... and a source from the next refill once the NPC is dead, with no rebuild of the spawner.
		state::WorldEventState events;
		if (const state::WorldEventState* existing = ecs.get<state::WorldEventState>())
			events = *existing;
		events.dead.push_back(npc);
		ecs.set<state::WorldEventState>(events);
		const std::uint32_t second = ecs.get<state::WildernessState>()->nextNest;
		const std::uint64_t later = now + 700 * kTicksPerGameHour;
		spawned = refill(sim, spawner, later, 60.0);
		test::require(spawned > 0, "the second refill spawned no nests");
		test::require(hasNest(newNests(sim, second)), "the nest is no source after its NPC died, in a running game");
		std::cout << "running: " << spawned << " nests after the death, the invasion nest among them\n";

		// 3b. the template's state stops holding: no further copy at the next refill, in the running game ...
		events.dead.push_back(offNpc);
		ecs.set<state::WorldEventState>(events);
		refillHomeless(sim, spawner, now + 2500 * kTicksPerGameHour, 60.0);
		test::require(liveOf(sim, offSquad) == offGrown, "the template is still drawn after its state stopped holding");
		std::cout << "running: " << offSquad << " stays at " << offGrown << " after " << offNpc << " died\n";

		// 4. the same after save + reload: the reloaded game's refill agrees.
		sim.saveGame(path);
		Simulation loaded = Simulation::loadGame(KENSHI_DATA, order, path);
		flecs::world& lecs = const_cast<flecs::world&>(loaded.world().ecs());
		const std::uint32_t third = lecs.get<state::WildernessState>()->nextNest;
		spawned = refill(loaded, *const_cast<WildernessSpawner*>(loaded.wilderness()), later + 700 * kTicksPerGameHour, 90.0);
		test::require(spawned > 0, "the reloaded refill spawned no nests");
		test::require(hasNest(newNests(loaded, third)), "the nest is no source after save + reload");
		// ... and after the reload; and a state with fewer slots than the data loads and runs a pass.
		const std::size_t offLoaded = liveOf(loaded, offSquad);
		refillHomeless(loaded, *const_cast<WildernessSpawner*>(loaded.wilderness()), now + 3500 * kTicksPerGameHour, 90.0);
		test::require(liveOf(loaded, offSquad) == offLoaded, "the template is drawn after save + reload");
		state::WildernessState* trimmed = lecs.get_mut<state::WildernessState>();
		const std::size_t slotCount = trimmed->slots.size();
		trimmed->slots.resize(slotCount - 5);
		const_cast<WildernessSpawner*>(loaded.wilderness())->step(lecs, now + 4000 * kTicksPerGameHour);
		test::require(lecs.get<state::WildernessState>()->slots.size() == slotCount, "the missing slots were not restored empty");
		std::cout << "reload: the template stays off; a state with " << slotCount - 5 << " of " << slotCount << " slots runs a pass\n";
		std::filesystem::remove(path);
		std::cout << "reload: the invasion nest is a source too\nksim_wilderness_gates: ok\n";
		return 0;
	}
	catch (const std::exception& error)
	{
		std::cerr << "ksim_wilderness_gates: FAILED: " << error.what() << "\n";
		return 1;
	}
}
