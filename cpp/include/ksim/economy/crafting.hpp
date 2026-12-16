#pragma once

// The crafting bench, sim half (docs/reference/CRAFTING_SLICE.md 4, 5, 6; kenshi-k16.6.955): pure rules over BUILDING_FUNCTIONALITY `function` 10
// records. The state is state::CraftBench on a built PlayerBuilding; Simulation::stepCraftBenches runs it (Simulation::craft* are the API; no wire).

#include "ksim/combat/fighter_state.hpp"
#include "ksim/core/state.hpp"

#include "kdata/gamedata.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ksim::crafting {

inline constexpr std::size_t kMaxQueue = 100; // D2: untrusted input
inline constexpr double kDoneAt = 0.999; // the exe's completion threshold; the overshoot is lost

// CraftEntry::kind
inline constexpr std::uint8_t kItem = 0, kArmour = 1, kCrossbow = 2, kLimb = 3, kWeapon = 4, kBackpack = 5;

// prodState of a bench
inline constexpr std::uint8_t kOutOfResources = 0, kOutputFull = 1, kWorking = 2, kQueueEmpty = 3, kCannotCraft = 4;

// The bench functionality of a BUILDING (the first live `functionality` ref with `function` 10), null for any other record.
const kdata::Record* benchFunctionality(const kdata::GameData& data, const kdata::Record& building);

// One ingredient slot of the front entry: `units` of `item` per whole product, `cap` the slot's whole-unit limit (consumes v0).
struct Slot
{
	std::string item;
	double units = 0.0;
	std::uint32_t cap = 0;
};
// CRAFTING_SLICE 4.2: the item's `ingredients` (v0 / 100), else the functionality's `consumes` (v1 / 100, also when `overrides ingredients`);
// armour: consumes[0] x total coverage / 100, consumes[1] x that x `fabrics amount`.
std::vector<Slot> slotsOf(const kdata::GameData& data, const kdata::Record& bench, const state::CraftEntry& entry);

// CRAFTING_SLICE 4.6: what a hauler may still put in: the queue's ingredients, the front entry's first, each once, `upTo` the slot's `consumes` limit less
// what the input grid holds (craftAddInput's own rule). Empty when the queue is empty or every slot is full.
struct Want
{
	std::string item;
	std::uint32_t upTo = 0;
};
std::vector<Want> inputsWanted(const kdata::GameData& data, const kdata::Record& bench, const state::CraftBench& state);

// T of CRAFTING_SLICE 5.2, in game hours at rate 1. `k` = CONSTANTS `production speed`. 0 for a record with no time (CQ25: a zero-length job).
// ARMOUR is the instance default 3.0 (UNSURE, CQ28: the coverage lerp is lost).
double workHours(const kdata::GameData& data, const state::CraftEntry& entry, double k);

// The bench's rate: `production mult` x the BUILDING's `output rate`, / `max operators` when > 1 (the exe's +0x1a4, CRAFTING_SLICE 5.1).
struct Rate
{
	double rate14 = 1.0;
	int maxOperators = 1;
	std::int32_t statUsed = 0; // the functionality's `stat used`
	bool automatic = false; // maxOperators 0 or no stat: runs with no operator, skillMult 1
};
Rate rateOf(const kdata::Record& building, const kdata::Record& bench);

// CONSTANTS `production speed` (2.0 when absent).
double productionSpeedK(const kdata::GameData& data);

// The item level an armour / crossbow / limb gets from the operator's skill (5.3): tier 0..4 from the skill, +1 on a crit (max 5).
int tierOf(double skill, bool crit) noexcept;
inline constexpr int kTierLevel[6] = {5, 20, 40, 60, 80, 95};

// The crit chance (5.3): clamp01((skill - base) / 50), base = the queued grade's level (weapons) or the skill's floor tier in {5,20,40,60,80}
// (armour, crossbow); 0 for every other kind.
double critChance(std::uint8_t kind, double skill, int gradeLevel) noexcept;

// The stateless keyed roll in [0, 1): (building Id, entry uid, world seed). No stream, so reorder, save and load cannot shift it.
double critRoll(std::uint64_t seed, std::uint64_t building, std::uint32_t uid) noexcept;

// A skill field by the functionality's `stat used` id (3 Labouring, 4 Science, 5 Engineer, 6 Robotics, 7 Weapon smith, 8 Armour smith, 9 Medic,
// 13 Cooking, 38 Crossbow smith); null for an id the sim does not carry.
double* skillRef(state::FighterSkills& skills, std::int32_t statUsed) noexcept;

// A weapon grade's level: v0 of its entry in a WEAPON_MANUFACTURER's `weapon models` (PLAYER_WEAPONS first), 0 when none lists it.
int gradeLevel(const kdata::GameData& data, const std::string& grade);

// The grade a weapon comes out as (5.3): the queued one when its level <= skill and no crit; else the best grade the skill allows from `allowed`
// (the bench's unlocked `weapon crafts`; the lowest of them when none is low enough), or on a crit the next level above min(L, skill) of any
// PLAYER_WEAPONS grade.
std::string weaponGrade(const kdata::GameData& data, const std::string& queued, const std::vector<std::string>& allowed, double skill, bool crit);

// The WEAPON_MANUFACTURER record of the player's weapons (named PLAYER_WEAPONS); "" when the data has none.
std::string playerMaker(const kdata::GameData& data);

} // namespace ksim::crafting
