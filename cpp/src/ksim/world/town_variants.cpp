// Alt-towns: a town swaps to its `override town` variant when the variant's world state holds (kenshi-k16.15.145, ffmi.58). One rule picks the
// version, kworld::activeTownVariant, with the live facts (the spawn's default-state pick and the bake use the same call). The user's rule: a town
// with a player character in it keeps its current version and swaps only when nobody of the player is in it. The version is TownState::activeSid,
// which the save already holds.

#include "ksim/core/simulation.hpp"
#include "ksim/ai/routines.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/world/towncircle.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/townpopulate.hpp"
#include "kworld/towns.hpp"
#include "ksim/world/buildings.hpp"
#include "ksim/core/rng.hpp"
#include "ksim/world/spawn.hpp"
#include "ksim/world/interact.hpp"
#include "kworld/collision.hpp"

#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace ksim {

const kdata::Record* Simulation::townVariant(state::EntityRef town) const
{
	const state::TownState* state = world_.ecs().entity(town.id).get<state::TownState>();
	if (state == nullptr || gameData_ == nullptr)
		return nullptr;
	return gameData_->find(state->activeSid.empty() ? state->rootSid : state->activeSid);
}

void Simulation::repopulateTown(flecs::entity town)
{
	flecs::world& ecs = ecsMutable();
	// What stays: the player's squads, and the squad of anyone who carries a player character, holds one (a cage of its building, or the faction
	// that chained it).
	std::set<flecs::entity_t> kept;
	std::set<std::uint64_t> cages;
	std::set<std::string> captors;
	const auto keepSquadOf = [&](flecs::entity member)
	{
		const flecs::entity squad = member.is_valid() ? member.target<state::MemberOf>() : flecs::entity{};
		if (squad.is_valid())
			kept.insert(squad.id());
	};
	for (std::size_t i = 0; combat_ != nullptr && i < combat_->members().size() && i < combatEntities_.size(); ++i)
	{
		const state::Fighter& f = combat_->members()[i].fighter;
		const state::Fighter* carried = f.carrying != 0 ? combat_->find(f.carrying) : nullptr;
		if (f.playerControlled || (carried != nullptr && carried->playerControlled))
			keepSquadOf(ecs.entity(combatEntities_[i]));
		if (!f.playerControlled)
			continue;
		if (f.carriedBy != 0 && combat_->find(f.carriedBy) != nullptr)
			keepSquadOf(fighterEntity(f.carriedBy));
		if (f.cageBuilding != 0)
			cages.insert(f.cageBuilding);
		if (f.slaveState != 0 && !f.captorSid.empty())
			captors.insert(f.captorSid);
	}
	std::vector<flecs::entity> doomed;
	ecs.each([&](flecs::entity squad, const state::SquadInstance& instance)
	{
		using state::SpawnSource;
		if (instance.homeTown.id != town.id() || (instance.source != SpawnSource::TownResident && instance.source != SpawnSource::TownBar
			&& instance.source != SpawnSource::TownDefaultResident && instance.source != SpawnSource::TownRoaming))
			return;
		const flecs::entity faction = instance.faction.id != 0 ? ecs.entity(instance.faction.id) : flecs::entity{};
		const state::FactionState* owner = faction.is_valid() ? faction.get<state::FactionState>() : nullptr;
		if (kept.count(squad.id()) != 0 || (instance.homeBuilding != 0 && cages.count(instance.homeBuilding) != 0)
			|| (faction.is_valid() && faction.get<state::PlayerFaction>() != nullptr) || (owner != nullptr && captors.count(owner->templateSid) != 0))
			return;
		doomed.push_back(squad);
	});
	for (const flecs::entity squad : doomed)
	{
		removeSquad(squad); // the dead stay as bodies
	}
	if (towns_ == nullptr)
		towns_ = std::make_shared<const kworld::Towns>(kworld::Towns::join(*gameData_, world_.dataDir()));
	const std::uint64_t seed = splitMix64(streamSeed(seed_, kSpawnStream) ^ (town.get<state::Id>() != nullptr ? town.get<state::Id>()->value : 0) ^ (clockTick() * 0x9e3779b97f4a7c15ull));
	respawnTownPopulation(ecs, *gameData_, *towns_, seed, gameHoursIn(clockTick()), &world_.gateSites(), &world_.buildingSites(), town);
	instancesChanged();
}

// The sim World's buildings follow the version in force (kenshi-k16.15.148): the buildings the version's populate ruins (or un-ruins) take the
// template state the bake's variant gather gives them (kworld::applyTownTemplates, one source), with their door sites and ruin flag. The previous
// version's placements go back to the base version's first (the World loads in it). The door entities follow: a ruin's go, a restored building's come from the mesh.
void Simulation::syncWorldTownVersion(const std::string& root, const std::string& version)
{
	const auto held = worldTownVersions_.find(root);
	const std::string& was = held == worldTownVersions_.end() ? std::string() : held->second;
	if (was == version)
		return;
	std::vector<std::pair<std::size_t, std::string>> changes;
	for (const kworld::TownVariantTemplates& entry : world_.townVariantTemplates())
		if (entry.root == root && entry.sid == was)
			for (const auto& placement : entry.templates)
				changes.push_back({ placement.first, world_.baseTownTemplate(placement.first) }); // back to the base version
	for (const kworld::TownVariantTemplates& entry : world_.townVariantTemplates())
		if (entry.root == root && entry.sid == version)
			changes.insert(changes.end(), entry.templates.begin(), entry.templates.end());
	worldTownVersions_[root] = version;
	if (changes.empty())
		return;
	world_.setPlacementTemplates(*gameData_, changes);
	std::set<std::uint64_t> keys;
	for (const DoorSite& site : world_.doorSites())
		keys.insert(site.key);
	std::vector<flecs::entity> gone;
	ecsMutable().each([&](flecs::entity entity, const state::Door& door)
	{
		if (keys.count(door.key) == 0)
			gone.push_back(entity);
	});
	for (const flecs::entity entity : gone)
		entity.destruct();
	if (navigation_ != nullptr)
		spawnMeshDoors(*this, *navigation_);
	syncDoorPaint();
}

void Simulation::stepTownVariants()
{
	if (gameData_ == nullptr || combat_ == nullptr || clockTick() % routines::kResidentIntervalTicks != 0)
		return;
	std::vector<flecs::entity> towns;
	std::vector<towncircle::Circle> circles;
	bool anyVariant = false;
	world_.each([&](flecs::entity entity, const state::TownState& town)
	{
		towns.push_back(entity);
		circles.push_back(towncircle::of(*gameData_, town));
		const kdata::Record* root = gameData_->find(town.rootSid);
		anyVariant = anyVariant || (root != nullptr && root->findRefs("override town") != nullptr);
	});
	if (!anyVariant)
		return;
	const worldstate::Facts facts = worldStateFacts();
	std::vector<bool> observed(towns.size(), false);
	for (const CombatArena::Member& member : combat_->members())
	{
		if (!member.fighter.playerControlled || member.fighter.dead)
			continue;
		const int at = towncircle::at(circles, member.fighter.x, member.fighter.z);
		if (at >= 0)
			observed[static_cast<std::size_t>(at)] = true;
	}
	if (navigation_.get() != navTownVersionsFor_)
	{
		navTownVersions_.clear();
		navTownVersionsFor_ = navigation_.get();
	}
	std::unordered_map<std::string, flecs::entity_t> factions;
	world_.each([&](flecs::entity entity, const state::FactionState& faction) { factions.emplace(faction.templateSid, entity.id()); });
	for (std::size_t i = 0; i < towns.size(); ++i)
	{
		state::TownState* town = towns[i].get_mut<state::TownState>();
		const kdata::Record* root = gameData_->find(town->rootSid);
		if (root == nullptr || root->findRefs("override town") == nullptr)
			continue;
		const kdata::Record* wanted = observed[i] ? nullptr : kworld::activeTownVariant(*gameData_, *root,
			[&](const kdata::Record& variant) { return worldstate::listHolds(*gameData_, facts, variant, "world state"); });
		bool swapped = false;
		if (wanted != nullptr && wanted->stringID != town->activeSid)
		{
			town->activeSid = wanted->stringID;
			const kdata::RefCategory* owners = wanted->findRefs("faction");
			if (owners == nullptr || owners->entries.empty())
				owners = root->findRefs("faction");
			if (owners != nullptr && !owners->entries.empty())
			{
				const auto owner = factions.find(owners->entries.front().targetID);
				if (owner != factions.end())
					town->owner = state::EntityRef{owner->second};
			}
			towns[i].modified<state::TownState>();
			swapped = true;
		}
		// The navigator follows the version in force: the zones the version's buildings touch take its navmesh tile (kenshi-k16.7.572). Compared
		// with what was last handed to this navigator, not with the swap above, so a load and a new game's default pick reach it too.
		if (navigation_ != nullptr)
		{
			const std::string version = town->activeSid == town->rootSid ? std::string() : town->activeSid;
			const auto synced = navTownVersions_.find(town->rootSid);
			if (synced == navTownVersions_.end() ? !version.empty() : synced->second != version)
				navigation_->swapTownVariant(town->rootSid, version);
			navTownVersions_[town->rootSid] = version;
		}
		syncWorldTownVersion(town->rootSid, town->activeSid == town->rootSid ? std::string() : town->activeSid);
		if (swapped)
			repopulateTown(towns[i]); // last: it deletes and creates entities, so `town` is not read after it
	}
}

} // namespace ksim
