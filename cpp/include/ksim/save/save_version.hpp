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

// 145: LockStates::cages (kenshi-k16.6.12.10): the cages a keeper's 77 Lock order locked (195 LOCK_ALL_THE_CAGES, one per cage site); SquadRoutine::cagesLocked is gone. An older save loads no marks.
inline constexpr std::uint32_t kCageLockVersion = 145;

// 146: the retired state::GateDuty component (unused since k16.6.12.3) is dropped from the component list (kenshi-k16.6.497): an older save's kind list has its name between GateCrew and CrimeRecord, later presence bits sit one higher, and its block (if any) is read and discarded.
inline constexpr std::uint32_t kGateDutyGoneVersion = 146;

// 147: RunStates::arriveUntil (kenshi-k16.6.870; coded as 147, the lead renumbers at the merge): a newGame world's walk-in window end (Simulation::arriveUntil_, absolute clock tick), so a load inside it bursts the resident pass as the straight run does. An older save loads 0 (no window).
inline constexpr std::uint32_t kArriveWindowVersion = 147;

// 148: RunStates::gateClosed (kenshi-k16.6.709; coded as 148, the lead renumbers at the merge): DoorSystem::closedSince_, the tick a crewed gate was found shut by the player, so a save during the crew's reopen wait reopens on the straight run's tick. An older save restarts the count.
inline constexpr std::uint32_t kGateClosedVersion = 148;

// 149: Fighter::walkWindowX / walkWindowZ / walkWindowAsked / walkWindowTime (kenshi-iwuf6, the net-displacement stuck window of k16.15.139): a save taken mid-window keeps its origin, distance asked and time, so the stuck repath fires on the straight run's tick. An older save restarts the window (0).
inline constexpr std::uint32_t kWalkWindowVersion = 149;

// 150: RunStates::buildOrders (kenshi-00zbd.8; coded as 150, the lead renumbers at the merge): Simulation::buildOrders_, the running construction order of a player's 97 BUILD (task, building, start tick, warm-up progress), so a load mid-build continues. An older file loads none (the builder stands idle).
inline constexpr std::uint32_t kBuildOrdersVersion = 150;

// 151: Fighter::look.sliders of every human (kenshi-k16.6.885; coded as 151, the lead renumbers at the merge): a non-custom character holds the editor sliders rolled once at creation (as the original's Randomise). No layout change: an older file has none held and reads the race mids.
inline constexpr std::uint32_t kLookSlidersVersion = 151;

// 152: Fighter::levelHold (kenshi-16bm5; coded as 152, the lead renumbers at the merge): the seconds the portal level gate has held a walker at its next portal, so a load mid-hold lets it through on the straight run's tick. An older save loads 0.
inline constexpr std::uint32_t kLevelHoldVersion = 152;

// 153: RunStates::useNodeBlocks and RunStates::faced (kenshi-k16.6.943; coded as 153, the lead renumbers at the merge): Simulation::useNodeBlocks_ (the building's per-node blocked map, 20 s) and facedSince_ (the node arrival facing done per member and goal). An older save loads none.
inline constexpr std::uint32_t kUseNodeBlocksVersion = 153;

// 154: state::CraftBench (a crafting bench's queue, stock and partial draws) and FighterSkills robotics / weaponSmith / armourSmith / cooking / crossbowSmith (kenshi-k16.6.955; coded as 154, the lead renumbers at the merge). An older save has no bench and loads the new skills at 1.
inline constexpr std::uint32_t kCraftBenchVersion = 154;

// 155: MemberDelta::age (kenshi-k16.7.697; coded as 155, the lead renumbers at the merge): the body block also holds an animal's age, so growth in detail survives demote / promote. An older record holds none (the build age stays).
inline constexpr std::uint32_t kAnimalAgeVersion = 155;

} // namespace ksim
