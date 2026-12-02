// The save version and the gates that must move with it (state.hpp cannot include save.hpp: command.hpp needs state.hpp).
#pragma once

#include <cstdint>

namespace ksim {

// 136: CrimeRecord::announced (task ds/k16.6.457): the act's EVENT 51 went out, so a seen-but-uncommitted act is not sent twice across a load; an older save derives it from `committed`.
// The lead assigns the final number at the merge: change it here and kSaveVersion follows.
inline constexpr std::uint32_t kCrimeAnnouncedVersion = 136;
// 137: ArrestStates removed (task ds/k16.6.842): an arrest is the guard's saved Routine (goal 112); no converter, a v109-v136 save holding an arrest order does not load.
inline constexpr std::uint32_t kArrestRaisedVersion = 137;

// 138: Fighter::scaleMin / scaleMax / lifespan (task ds/k16.17.13.18, rwh.248; coded as 137, renumbered at the ksim merge): an animal's size-by-age range and growth period.
inline constexpr std::uint32_t kAnimalScaleVersion = 138;

// 139: Routine::arrest and Routine::lift (task ds/k16.6.844): an arrest raise is marked on the Routine, and the plan's lift run (snatched / started / gaveUp) is saved with it. An older save loads both clear.
inline constexpr std::uint32_t kRoutineLiftVersion = 139;

// 140: RunStates::runAways (task ds/k16.6.12.15, first coded as v127 then v133, assigned 140 at the ksim merge): the 280 RUN_AWAY_FORCED runs (point, cap tick); an older save loads none (the run ends).
inline constexpr std::uint32_t kRunAwayVersion = 140;

// 141: GroundItem / Container / ItemNode::hasUse (task ds/k16.7.399): the thing has a use point within the interact reach of its footprint; false = it exists and nobody can use it. An older save loads true.
inline constexpr std::uint32_t kUseFlagVersion = 141;

// 142: Fighter::chaseY / followSeenY, FighterMount::y, GateCrew::postY (task ds/k16.7.410, positions 6; coded as 142, the lead renumbers at the merge): the chase / follow last-seen point and the gate post and turret post keep their mesh / data height. An older file loads the heights from the character's own y (chase, follow) or the gate site (post, refreshed at the next crew step), and the mount's y from its holder.
inline constexpr std::uint32_t kPositionsYVersion = 142;

// 143: BoardStates::Entry::smellY (task ds/k16.7.413, positions 8; coded as 143, the lead renumbers at the merge): the platoon smell keeps its source's height. An older file loads NaN: the walk takes the outdoor rule.
inline constexpr std::uint32_t kSmellYVersion = 143;

// 144: Fighter::fistsDrawn (task ds/k16.6.654, rwh.242; coded as 144, the lead renumbers at the merge): the fists 6 EQUIP_WEAPON put in hand, read as hasWeaponEquipped = 1 until 7. An older file loads them sheathed.
inline constexpr std::uint32_t kFistsVersion = 144;

} // namespace ksim
