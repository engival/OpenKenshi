#pragma once

// The live WORLD_EVENT_STATE set (WORLD_MODEL.md a; task AN). A state is the AND of its entries:
//   `NPC is` / `NPC is NOT`  a unique CHARACTER is alive (1), dead (0) or imprisoned (2): the entry's v0 compared equal (`NPC is`)
//                            or unequal (`NPC is NOT`) to the character's status now;
//   `player ally` / `player enemy`  the player faction's relation towards a FACTION at the sim's allied (>= 50) / hostile (<= -30)
//                            thresholds: the entry's v0 must match;
//   `player involvement`     tracked by the state::WorldEventState set but NOT used for truth: the literal reading (only a state the
//                            player took part in can be true) would start nine major towns destroyed or taken over
//                            (WORLD_MODEL.md "The player-involvement ambiguity", the chosen 69/152 evaluation).
// A unique character with no instance counts as alive (the initial snapshot: every unique NPC is alive). A record missing from the
// data makes its state false, so a requirement on it never holds.
//
// Consumed by the dialogue `world state` gate (DIALOGUE_DATA.md), by the spawn-time town variants / squads (SpawnBuilder) and, later,
// by the town swaps to ruins (FEATURES 410); Simulation::worldStateFacts() builds the live facts.

#include "kdata/gamedata.hpp"
#include "kworld/worldstate.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace flecs { struct world; }

namespace ksim::state { struct WorldEventState; }

namespace ksim::worldstate {

using kworld::worldstate::Facts;
using kworld::worldstate::involved;
using kworld::worldstate::kAlive;
using kworld::worldstate::kAllyRelation;
using kworld::worldstate::kDead;
using kworld::worldstate::kEnemyRelation;
using kworld::worldstate::kImprisoned;
using kworld::worldstate::listHolds;
using kworld::worldstate::stateHolds;

// Fills facts.npcStatus from the characters that exist now: a dead Fighter (or a record in the saved `events->dead` set; `events` null
// reads the world's own WorldEventState) is kDead, a caged body or a held slave is kImprisoned; a record with no instance is left out
// (not seen = alive).
void collectStatuses(const flecs::world& ecs, Facts& facts, const state::WorldEventState* events = nullptr);

// Every WORLD_EVENT_STATE record, and how many hold now (the model's fresh-world 69 / 152).
std::size_t countStates(const kdata::GameData& data);
std::size_t countTrue(const kdata::GameData& data, const Facts& facts);

} // namespace ksim::worldstate
