// Alt-towns (kenshi-k16.15.145): a town swaps to its `override town` variant when the variant's world state holds, but a town with a player
// character in it keeps its version until they leave; the version survives a save / load. The case is found in the data: a root whose variant is
// gated on one `NPC is` / `NPC is NOT` state that flips when that unique character is dead.

#include "ksim/core/clock.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/core/state.hpp"
#include "ksim/world/towncircle.hpp"
#include "ksim/world/world_state.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "kworld/collision.hpp"
#include "kworld/layouts.hpp"
#include "kworld/towns.hpp"
#include "kworld/townpopulate.hpp"

#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <cstdio>
#include <iostream>
#include <memory>
#include <set>
#include <unordered_map>
#include <string>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

void check(bool condition, const std::string& what)
{
	test::require(condition, what);
	std::printf("ok  %s\n", what.c_str());
}

struct Case
{
	const kdata::Record* root = nullptr;
	const kdata::Record* variant = nullptr;
	std::string npc;
};

Case findCase(const kdata::GameData& gd, const std::set<std::string>& accept)
{
	const std::int32_t townType = kworld::itemTypeByName("TOWN");
	for (const kdata::Record* root : gd.byType(townType))
	{
		const kdata::RefCategory* variants = root->findRefs("override town");
		for (std::size_t v = 0; variants != nullptr && v < variants->entries.size(); ++v)
		{
			const kdata::Record* variant = gd.find(variants->entries[v].targetID);
			const kdata::RefCategory* states = variant != nullptr ? variant->findRefs("world state") : nullptr;
			if (variant == nullptr || variant->type != townType || (!accept.empty() && accept.count(variant->stringID) == 0) || states == nullptr || states->entries.size() != 1)
				continue;
			const kdata::Record* state = gd.find(states->entries.front().targetID);
			if (state == nullptr)
				continue;
			const kdata::RefCategory* is = state->findRefs("NPC is");
			const kdata::RefCategory* isNot = state->findRefs("NPC is NOT");
			const std::size_t count = (is != nullptr ? is->entries.size() : 0) + (isNot != nullptr ? isNot->entries.size() : 0);
			if (count != 1)
				continue;
			const std::string npc = (is != nullptr && !is->entries.empty() ? is : isNot)->entries.front().targetID;
			worldstate::Facts dead;
			dead.npcStatus[npc] = worldstate::kDead;
			if (!worldstate::listHolds(gd, worldstate::Facts{}, *variant, "world state") && worldstate::listHolds(gd, dead, *variant, "world state"))
				return {root, variant, npc};
		}
	}
	return {};
}

} // namespace

int main()
{
	try {
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(kworld::vanillaLoadOrder(KENSHI_DATA)));
		const auto data = CombatData::build(*gd, KENSHI_DATA);
		std::string servant, nameless;
		for (const kdata::Record* r : gd->byType(kworld::itemTypeByName("CHARACTER")))
			if (r->name == "Escaped Servant" && servant.empty())
				servant = r->stringID;
		for (const kdata::Record* r : gd->byType(kworld::itemTypeByName("FACTION")))
			if (r->name == "Nameless")
				nameless = r->stringID;

		CombatSettings settings;
		settings.chanceOfDeath = 0.0;
		Simulation sim = Simulation::load(KENSHI_DATA, 7);
		sim.setGameData(gd);
		sim.setClockTick(tickAt(kNewGameDay, kNewGameHour, kNewGameMinute));
		sim.enableCombat(data, settings);
		sim.createPlayerFaction(nameless);
		// The versions whose buildings differ from the fresh world's (kworld::applyTownTemplates, the bake's gather): the case is one of them.
		std::vector<kworld::TownVariantTemplates> found;
		{
			std::vector<kworld::PlacedInstance> placed = sim.world().placements();
			kworld::CollisionLibrary library(KENSHI_DATA, *gd);
			kworld::applyTownTemplates(*gd, kworld::Towns::join(*gd, KENSHI_DATA), kworld::InteriorLayouts::load(KENSHI_DATA), library, placed, &found);
		}
		std::set<std::string> accept;
		for (const kworld::TownVariantTemplates& one : found)
			accept.insert(one.sid);
		const Case c = findCase(*gd, accept);
		check(c.root != nullptr, "data: a town whose variant (with other buildings than the fresh world's) flips when one unique NPC dies");
		std::printf("    town %s -> %s, npc %s\n", c.root->stringID.c_str(), c.variant->stringID.c_str(), c.npc.c_str());
		std::vector<std::pair<std::size_t, std::string>> changes;
		for (const kworld::TownVariantTemplates& one : found)
			if (one.sid == c.variant->stringID)
				changes = one.templates;

		constexpr double kX = 3000.0, kZ = 3000.0;
		flecs::entity town = state::createInstance(const_cast<flecs::world&>(sim.world().ecs()));
		town.set<state::TownState>(state::TownState{c.root->stringID, c.root->stringID, {}, kX, kZ});
		check(sim.townVariant(state::EntityRef{town.id()}) == c.root, "the accessor names the root while the state does not hold");

		std::uint64_t rng = 7;
		const auto add = [&](const std::string& character, double x, double z, bool player)
		{
			state::Fighter f = data->makeFighter(*gd, servant, "", rng);
			f.x = x;
			f.z = z;
			f.playerControlled = player;
			flecs::entity e = sim.spawnFighter(std::move(f));
			e.set<state::Allegiance>(state::Allegiance{player ? nameless : std::string()});
			if (!character.empty())
				e.set<state::CharacterInstance>(state::CharacterInstance{character});
			return e.get<state::Id>()->value;
		};
		const auto fighter = [&](std::uint64_t id) -> state::Fighter& { return *const_cast<CombatArena*>(sim.combat())->find(id); };
		const auto tick = [&](int n) { for (int i = 0; i < n; ++i) sim.tick(); };
		const auto current = [&] { return town.get<state::TownState>()->activeSid; };

		std::printf("    the variant changes %zu buildings\n", changes.size());
		check(!changes.empty(), "the variant's populate ruins or restores at least one building");
		// The bake's base version: every town-bound placement's template, from a gather over the placements with nothing set (the fresh world).
		std::vector<std::string> base;
		{
			std::vector<kworld::PlacedInstance> placed = sim.world().placements();
			for (kworld::PlacedInstance& instance : placed)
				instance.townTemplate.clear();
			kworld::CollisionLibrary library(KENSHI_DATA, *gd);
			kworld::applyTownTemplates(*gd, kworld::Towns::join(*gd, KENSHI_DATA), kworld::InteriorLayouts::load(KENSHI_DATA), library, placed);
			for (const kworld::PlacedInstance& instance : placed)
				base.push_back(instance.townTemplate);
		}
		std::size_t templated = 0;
		for (const std::string& one : base)
			templated += one.empty() ? 0 : 1;
		std::printf("    the base version templates %zu placements\n", templated);
		check(templated > 0, "the base version has populate templates on buildings");
		// How many placements the World holds differently from `expected` (+ `overlay`): the template, the site's ruin flag, the door sites (a ruin has none).
		const auto mismatches = [&](const Simulation& at, const std::vector<std::pair<std::size_t, std::string>>& overlay)
		{
			std::vector<std::string> expected = base;
			for (const auto& change : overlay)
				expected[change.first] = change.second;
			std::unordered_map<std::uint64_t, std::size_t> doors;
			for (const DoorSite& door : at.world().doorSites())
				++doors[door.building];
			std::size_t wrong = 0, sites = 0;
			for (std::size_t i = 0; i < expected.size(); ++i)
			{
				kworld::PlacedInstance instance = at.world().placements()[i];
				if (instance.townTemplate != expected[i])
				{
					++wrong;
					continue;
				}
				const std::uint64_t key = kworld::doorKey(kworld::placementId(instance));
				const BuildingSite* site = at.world().buildingSite(key);
				if (site == nullptr || site->furnitureCage)
					continue; // a gate or a doorless furniture cage has no door sites to compare
				++sites;
				const bool ruined = kworld::placementRuined(*gd, instance);
				const auto held = doors.find(key);
				wrong += (site->ruined != ruined || ((held == doors.end() ? 0 : held->second) != 0) == ruined) ? 1 : 0;
			}
			check(sites > 1000, "the check covers the building sites (" + std::to_string(sites) + ")");
			return wrong;
		};
		check(mismatches(sim, {}) == 0, "the fresh world: every placement's ruin flag and door sites are the bake's base templates");
		const std::vector<std::pair<std::size_t, std::string>> noChange;

		const std::uint64_t player = add("", kX + 100.0, kZ, true);
		const std::uint64_t unique = add(c.npc, kX + 5000.0, kZ + 5000.0, false);
		tick(60);
		check(current() == c.root->stringID, "state false: the town keeps its version");

		fighter(unique).dead = true;
		tick(60);
		check(current() == c.root->stringID, "state holds, a player character is in the town: it holds its version");
		fighter(player).x = kX + 20000.0;
		tick(60);
		check(current() == c.variant->stringID, "the player left: the town swaps to the variant");
		check(sim.townVariant(state::EntityRef{town.id()}) == c.variant, "the accessor names the variant");
		fighter(player).x = kX;
		tick(60);
		check(current() == c.variant->stringID, "the version stays when the player comes back");
		check(mismatches(sim, changes) == 0, "after the swap: the World holds the version's buildings (the bake's variant templates)");
		check(mismatches(sim, noChange) != 0, "the swap changed the World's buildings");

		fighter(unique).dead = false;
		fighter(player).x = kX + 20000.0;
		tick(60);
		check(current() == c.root->stringID, "the state fails again: the town swaps back to its base version");
		check(mismatches(sim, noChange) == 0, "swapped back: the World holds the base version's buildings again");
		fighter(unique).dead = true;
		tick(60);
		check(current() == c.variant->stringID, "and to the variant again");
		check(mismatches(sim, changes) == 0, "swapped again: the version's buildings");

		const std::string path = std::string(KSIM_BINARY_DIR) + "/ksim_town_variants.save";
		sim.saveGame(path);
		Simulation loaded = Simulation::loadGame(KENSHI_DATA, kworld::vanillaLoadOrder(KENSHI_DATA), path);
		std::string back;
		loaded.world().ecs().each([&](const state::TownState& t) { if (t.rootSid == c.root->stringID) back = t.activeSid; });
		check(back == c.variant->stringID, "the swap survives a save / load");
		check(loaded.stateHash() == sim.stateHash(), "same state hash after the load");
		loaded.setGameData(gd);
		loaded.enableCombat(data, settings);
		for (int i = 0; i < 60; ++i)
			loaded.tick();
		check(mismatches(loaded, changes) == 0, "a load rebuilds the version's buildings from the saved version");
		check(loaded.world().doorSites().size() == sim.world().doorSites().size(), "the same door sites after the load");
		std::remove(path.c_str());
		std::printf("ksim_town_variants: ok\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_town_variants: " << e.what() << "\n";
		return 1;
	}
}
