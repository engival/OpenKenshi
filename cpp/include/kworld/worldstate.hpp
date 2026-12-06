#pragma once

// The WORLD_EVENT_STATE evaluator (docs/reference/WORLD_MODEL.md a), free of the sim: it reads a record's own entries and a Facts snapshot.
// It lives in kworld so the static gather (townpopulate.hpp: the town variant a fresh world has) and the sim (ksim/world/world_state.hpp,
// which adds the live-world parts) share one evaluator.

#include "kdata/gamedata.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace kworld::worldstate {

// `NPC is` v0 (a character with no instance, and none in the dead set, is kAlive).
inline constexpr std::int32_t kAlive = 1;
inline constexpr std::int32_t kDead = 0;
inline constexpr std::int32_t kImprisoned = 2;

// The relation thresholds (the sim's: door_plan.hpp kAlliedRelation / kHostileRelation).
inline constexpr double kAllyRelation = 50.0;
inline constexpr double kEnemyRelation = -30.0;

// What the evaluator reads of the world. A default-constructed Facts is the fresh world: every unique NPC alive, no player relations.
struct Facts
{
	// A unique character's status by CHARACTER record sid; a sid absent from the map is kNotSeen (alive).
	std::unordered_map<std::string, std::int32_t> npcStatus;
	// The player faction's relation towards a FACTION record sid (-100..100); 0 when there is no player or no known faction.
	std::function<double(std::string_view)> playerRelation;
	// The unique characters the player has killed or imprisoned (record sids): the involvement set (UNSURE).
	std::unordered_set<std::string> playerTouched;
};

// The truth of one WORLD_EVENT_STATE record; false when the record is not a state.
bool stateHolds(const kdata::GameData& data, const Facts& facts, const kdata::Record& state);
bool stateHolds(const kdata::GameData& data, const Facts& facts, std::string_view sid);

// A record's own `world state` list (a town variant, a squad template, a faction campaign): every entry's state must equal the
// entry's required v0 (1 true / 0 false). An empty list holds; a missing state fails.
bool listHolds(const kdata::GameData& data, const Facts& facts, const kdata::Record& record,
	std::string_view category = "world state");

// Whether the player was involved in the state: it killed or imprisoned one of the state's NPC entries (the literal
// `player involvement` reading; kept for the town swaps, not used for truth).
bool involved(const kdata::GameData& data, const Facts& facts, const kdata::Record& state);

} // namespace kworld::worldstate
