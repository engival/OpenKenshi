// Alt-towns (kenshi-k16.15.147): a swapped town's populate follows its version. On a real new game: (1) spawn's SquadBuilder::worldStateHolds and the
// stepper's worldstate::listHolds give the same version for every town of a fresh world (the unsure point of k16.15.145); (2) the data case
// (a town whose variant flips when one unique NPC dies) keeps its people while a player character is in it; when the player leaves, the old
// version's resident squads are gone and the new version's spawn (the templates kworld::assignTownSites gives it); (3) the swap survives a
// save / load with the same state hash, and the navigator of the loaded game stands on the town's version like the straight run's.

#include "ksim/combat/combat_data.hpp"
#include "ksim/core/clock.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/core/state.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/world/world.hpp"
#include "ksim/world/world_state.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "kworld/townpopulate.hpp"
#include "kworld/towns.hpp"
#include "knav/native.hpp"

#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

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

// A root whose variant is gated on one `NPC is` / `NPC is NOT` state that flips when that unique character is dead; the kenshi 1076 town first.
std::vector<Case> findCases(const kdata::GameData& gd)
{
	std::vector<Case> cases;
	const std::int32_t townType = kworld::itemTypeByName("TOWN");
	for (const kdata::Record* root : gd.byType(townType))
	{
		const kdata::RefCategory* variants = root->findRefs("override town");
		for (std::size_t v = 0; variants != nullptr && v < variants->entries.size(); ++v)
		{
			const kdata::Record* variant = gd.find(variants->entries[v].targetID);
			const kdata::RefCategory* states = variant != nullptr ? variant->findRefs("world state") : nullptr;
			if (variant == nullptr || variant->type != townType || states == nullptr || states->entries.size() != 1)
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
				cases.push_back({root, variant, npc});
		}
	}
	std::stable_sort(cases.begin(), cases.end(), [](const Case& a, const Case& b)
	{
		return (a.root->stringID.rfind("1076-", 0) == 0) > (b.root->stringID.rfind("1076-", 0) == 0);
	});
	return cases;
}

struct Squads
{
	std::set<std::uint64_t> ids;
	std::multiset<std::string> templates;
};

Squads squadsOf(const Simulation& sim, flecs::entity_t town)
{
	Squads out;
	sim.world().ecs().each([&](const state::Id& id, const state::SquadInstance& squad)
	{
		using state::SpawnSource;
		const bool townSource = squad.source == SpawnSource::TownResident || squad.source == SpawnSource::TownBar
			|| squad.source == SpawnSource::TownDefaultResident || squad.source == SpawnSource::TownRoaming;
		if (squad.homeTown.id == town && townSource)
		{
			out.ids.insert(id.value);
			out.templates.insert(squad.templateSid);
		}
	});
	return out;
}

} // namespace

int main()
{
	try {
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		SpawnOptions options;
		options.seed = 1;
		options.settleSeconds = 0.0;
		options.wildernessByDensity = false;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{});
		const std::shared_ptr<const kdata::GameData> gd = sim.gameData();
		flecs::world& ecs = const_cast<flecs::world&>(sim.world().ecs());

		// (1) the two evaluators agree on a fresh world
		worldstate::Facts facts;
		worldstate::collectStatuses(ecs, facts);
		std::size_t towns = 0, variants = 0;
		std::string disagree;
		ecs.each([&](const state::TownState& town)
		{
			const kdata::Record* root = gd->find(town.rootSid);
			const kdata::Record* stepper = kworld::activeTownVariant(*gd, *root, [&](const kdata::Record& v) { return worldstate::listHolds(*gd, facts, v, "world state"); });
			++towns;
			variants += town.activeSid != town.rootSid ? 1 : 0;
			if (stepper->stringID != (town.activeSid.empty() ? town.rootSid : town.activeSid))
				disagree += " " + town.rootSid;
		});
		std::printf("    %zu towns, %zu on a variant at the start\n", towns, variants);
		check(towns > 100 && disagree.empty(), "spawn and the stepper pick the same version for every town of a fresh world" + disagree);

		// (2) the swap
		const std::vector<Case> cases = findCases(*gd);
		check(!cases.empty(), "data: a town whose variant flips when one unique NPC dies");
		flecs::entity town;
		const Case* c = nullptr;
		for (const Case& one : cases)
		{
			ecs.each([&](flecs::entity entity, const state::TownState& t) { if (t.rootSid == one.root->stringID && !town.is_valid()) town = entity; });
			if (town.is_valid())
			{
				c = &one;
				break;
			}
		}
		check(c != nullptr, "a case town is placed in the world");
		std::printf("    town %s -> %s, npc %s\n", c->root->stringID.c_str(), c->variant->stringID.c_str(), c->npc.c_str());
		check(town.get<state::TownState>()->activeSid == c->root->stringID, "the case town starts on its default version");

		std::string servant, nameless;
		for (const kdata::Record* r : gd->byType(kworld::itemTypeByName("CHARACTER")))
			if (r->name == "Escaped Servant" && servant.empty())
				servant = r->stringID;
		for (const kdata::Record* r : gd->byType(kworld::itemTypeByName("FACTION")))
			if (r->name == "Nameless")
				nameless = r->stringID;
		const auto data = CombatData::build(*gd, KENSHI_DATA);
		CombatSettings settings;
		settings.chanceOfDeath = 0.0;
		sim.enableCombat(data, settings);
		sim.createPlayerFaction(nameless);

		// the navigator, when the shipped navtiles are there: on a private cache
		std::shared_ptr<MeshNavigator> nav;
		const std::string cacheDir = std::string(KSIM_BINARY_DIR) + "/navcache_town_repopulate";
		NativeCacheOptions cache;
		const bool haveNav = std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA));
		std::vector<kworld::ZoneCell> zones;
		if (haveNav)
		{
			std::filesystem::remove_all(cacheDir);
			cache.dir = cacheDir;
			cache.sharedDir.clear();
			cache.worldKey = kworld::dataHash(order);
			cache.keepTrees = 1;
			const auto probe = MeshNavigator::openNative(KENSHI_DATA, {}, [](const std::string&) {}, nullptr, cache);
			for (const kworld::TownVariant& v : probe->townVariants())
				if (v.root == c->root->stringID && v.sid == c->variant->stringID)
					zones = v.zones;
			if (!zones.empty())
			{
				nav = MeshNavigator::openNative(KENSHI_DATA, zones, [](const std::string&) {}, nullptr, cache);
				sim.enableNavigation(nav);
			}
		}
		std::printf("    navigator: %s\n", nav != nullptr ? "on the variant's zones" : "skipped (no navtiles, or the case changes no zone)");

		const state::TownState& state = *town.get<state::TownState>();
		const double townX = state.x, townZ = state.z;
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
		const std::uint64_t player = add("", townX + 50.0, townZ, true);
		tick(60);
		const Squads before = squadsOf(sim, town.id());
		check(!before.ids.empty(), "the default version has its squads (" + std::to_string(before.ids.size()) + ")");

		state::WorldEventState events = ecs.has<state::WorldEventState>() ? *ecs.get<state::WorldEventState>() : state::WorldEventState{};
		events.dead.push_back(c->npc);
		ecs.set<state::WorldEventState>(events);
		tick(60);
		check(town.get<state::TownState>()->activeSid == c->root->stringID, "state holds, a player character is in the town: the version stays");
		check(squadsOf(sim, town.id()).ids == before.ids, "... and so do its squads");

		fighter(player).x = townX + 20000.0;
		tick(60);
		check(town.get<state::TownState>()->activeSid == c->variant->stringID, "the player left: the town swaps to the variant");
		const Squads after = squadsOf(sim, town.id());
		std::printf("    squads before %zu, after %zu\n", before.ids.size(), after.ids.size());
		std::set<std::uint64_t> shared;
		std::set_intersection(before.ids.begin(), before.ids.end(), after.ids.begin(), after.ids.end(), std::inserter(shared, shared.end()));
		check(shared.empty(), "the old version's squads are gone");

		// what the variant's populate gives, by the shared rule
		const kworld::Towns placed = kworld::Towns::join(*gd, KENSHI_DATA);
		std::uint64_t hand = 0;
		for (const kworld::TownRecord& record : placed.towns())
			if (record.stringID == c->root->stringID && !record.placementIndices.empty())
				hand = placed.placements()[record.placementIndices.front()].hand;
		const std::int32_t squadType = kworld::itemTypeByName("SQUAD_TEMPLATE");
		const auto recordOf = [&](const std::string& sid) { const kdata::Record* r = gd->find(sid); return r != nullptr && r->type == squadType ? r : nullptr; };
		std::vector<kworld::TownSiteIn> sites;
		for (const BuildingSite& b : sim.world().buildingSites())
			sites.push_back({b.key, false, b.cx, b.cz, b.hasInterior, b.buildingSid, b.interiorLayout, recordOf(b.squadTemplate), &b.offeredLayouts, b.handleS});
		for (const GateSite& g : sim.world().gateSites())
			sites.push_back({g.building, true, g.x, g.z, false, g.buildingSid, {}, recordOf(g.squadTemplate)});
		const auto assigned = [&](const std::string& forced)
		{
			// every town as it stands, this one at `forced`
			std::set<std::string> inForce;
			ecs.each([&](const state::TownState& t) { if (t.rootSid != c->root->stringID && t.activeSid != t.rootSid) inForce.insert(t.activeSid); });
			if (forced != c->root->stringID)
				inForce.insert(forced);
			const kworld::TownAssignment result = kworld::assignTownSites(*gd, placed, [&](const kdata::Record& v) { return inForce.count(v.stringID) != 0; }, sites);
			std::multiset<std::string> out;
			for (const kworld::TownSiteOut& site : result.sites)
				if (site.hand == hand && site.assigned != nullptr)
					out.insert(site.assigned->stringID);
			return out;
		};
		const std::multiset<std::string> wanted = assigned(c->variant->stringID), old = assigned(c->root->stringID);
		std::printf("    buildings holding a template: variant %zu, default %zu\n", wanted.size(), old.size());
		std::size_t missing = 0;
		for (const std::string& sid : std::set<std::string>(wanted.begin(), wanted.end()))
		{
			// a template with no members is no squad (an empty building's)
			const kdata::Record* record = gd->find(sid);
			bool people = false;
			for (const char* list : {"leader", "squad", "squad2", "choosefrom list", "animals", "animals2"})
			{
				const kdata::RefCategory* refs = record->findRefs(list);
				people = people || (refs != nullptr && !refs->entries.empty());
			}
			const bool lacking = people && after.templates.count(sid) < wanted.count(sid);
			missing += lacking ? 1 : 0;
			if (lacking)
				std::printf("    lacking %s: wanted %zu, have %zu\n", sid.c_str(), wanted.count(sid), after.templates.count(sid));
		}
		check(missing == 0, "every template the variant's populate assigns has its squads in the town");
		check(wanted == old || !after.templates.empty(), "the town is populated in the new version");
		fighter(player).x = townX;
		tick(60);
		check(squadsOf(sim, town.id()).ids == after.ids, "the squads stay when the player comes back");

		// (3) save / load
		const std::string path = std::string(KSIM_BINARY_DIR) + "/ksim_town_repopulate.save";
		sim.saveGame(path);
		Simulation loaded = Simulation::loadGame(KENSHI_DATA, order, path);
		check(loaded.stateHash() == sim.stateHash(), "same state hash after the load");
		std::remove(path.c_str());
		std::remove((path + ".knavz").c_str());
		if (nav != nullptr)
		{
			const auto nav2 = MeshNavigator::openNative(KENSHI_DATA, zones, [](const std::string&) {}, nullptr, cache);
			loaded.enableCombat(data, settings);
			loaded.enableNavigation(nav2);
			for (int i = 0; i < 60; ++i)
				loaded.tick();
			check(nav->townVersion(c->root->stringID) == c->variant->stringID, "the straight run's navigator is on the variant");
			check(nav2->townVersion(c->root->stringID) == c->variant->stringID, "the loaded game's navigator is on the variant");
			bool same = true;
			for (const kworld::ZoneCell zone : zones)
				same = same && nav->residentZoneDigest(zone) == nav2->residentZoneDigest(zone);
			check(same, "every variant zone's resident tiles equal the straight run's");
		}
		if (haveNav)
			std::filesystem::remove_all(cacheDir);
		std::printf("ksim_town_repopulate: ok\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_town_repopulate: " << e.what() << "\n";
		return 1;
	}
}
