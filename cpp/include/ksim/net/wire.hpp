#pragma once

// SIMLINK's wire facts, owned by the sim (docs/formats/SIMLINK.md; kenshi-k16.15.2): protocol version, frame type ids, the
// CHAR_DYNAMIC flag bits, enum values sent on the wire and the fixed field widths. <cstdint> only, so the client can include it
// without linking the sim. Changing a value here is a wire change: bump kProtocol in the same commit (SIMLINK.md "Protocol version").

#include <cstdint>

namespace ksim::simlink {

// Framing (SIMLINK.md section 2): u32 length (bytes after this field), u16 frame type, payload; little-endian.
inline constexpr std::uint32_t kFrameLengthBytes = 4;
inline constexpr std::uint32_t kFrameTypeBytes = 2;
inline constexpr std::uint32_t kFrameHeaderBytes = kFrameLengthBytes + kFrameTypeBytes;
// HELLO (SIMLINK.md section 3): u32 magic, u16 protocol, u8 role.
inline constexpr std::uint32_t kHelloFixedBytes = 4 + 2 + 1;

inline constexpr std::uint32_t kMagic = 0x4D49534B; // 'KSIM'
inline constexpr std::uint16_t kProtocol = 9; // bump in the same commit as any incompatible wire / snapshot / server-args change (SIMLINK.md "Protocol version"); the client has its own copy
// INTERACTABLE `kind` (SIMLINK.md section 13).
inline constexpr std::uint8_t kInteractableDoor = 1;
inline constexpr std::uint8_t kInteractableItem = 2;
inline constexpr std::uint8_t kInteractableContainer = 3;
inline constexpr std::uint8_t kInteractableProducer = 4; // a deposit, mine or drill (state::Producer); carries the kind-4 tail
inline constexpr std::uint8_t kInteractableBed = 5; // a real layout bed (Simulation::bedViews); carries the kind-5 tail (client-approved 2026-11-06)
inline constexpr std::uint8_t kInteractableMachine = 12; // a placed machine with no producer entity of its own (converter, power, turret, furnace; kenshi-k16.5.26)
// move_to `flags` (SIMLINK.md section 7): bit 0 queue, bit 1 the y field is the clicked surface height.
inline constexpr std::uint8_t kMoveQueue = 1;
inline constexpr std::uint8_t kMoveYValid = 2;
// A valid click height must be within this of 0 (the world is 0..~3000 high; wide on purpose).
inline constexpr double kMaxMoveY = 100000.0;

enum FrameType : std::uint16_t
{
	kHello = 1,
	kStrtab = 2,
	kError = 3,
	kPing = 4, // client keepalive, empty payload (SIMLINK.md section 11)
	kSnapBegin = 10,
	kSnapEnd = 11,
	kAppearance = 20,
	kDynamic = 21,
	kMedical = 22,
	kRoute = 23, // CHAR_ROUTE (SIMLINK.md section 6)
	kInteractable = 24, // INTERACTABLE (SIMLINK.md section 13)
	kInventory = 25, // INVENTORY (SIMLINK.md section 6)
	kDetect = 26, // CHAR_DETECT: a player character's detection meter (SIMLINK.md section 6)
	kItemQuality = 27, // ITEM_QUALITY: the generated quality of an INVENTORY's weapon / armour entries (SIMLINK.md section 6)
	kItemGrid = 28, // ITEM_GRID: the grids and each INVENTORY entry's cell, material and colour (SIMLINK.md section 6)
	kItemLock = 57, // ITEM_LOCK: the lock state of the worn shackles, after ITEM_GRID (SIMLINK.md section 6)
	kItemStats = 29, // ITEM_STATS: one entry's weapon / armour numbers, the answer to order 69 (SIMLINK.md ITEM_STATS); asker only
	kMenuEntries = 61, // MENU_ENTRIES: which right-click entries apply to a target, the answer to order 99 (SIMLINK.md MENU_ENTRIES); asker only
	kCrafting = 71, // CRAFTING: the owner faction's crafting benches, a full set that replaces the last frame (SIMLINK.md CRAFTING; kenshi-k16.6.961, approved on kenshi-82iy4)
	kProfile = 70, // PROFILE: the per-system tick timings, the answer to order 120 (SIMLINK.md PROFILE); asker only, KSIM_PROFILE builds
	kCharStats = 49, // CHAR_STATS: the character panels of the session's player characters and its focus (SIMLINK.md CHAR_STATS)
	kSquads = 30,
	kPlayerSquads = 31, // PLAYER_SQUADS: the player faction's squads, to the owning session (SIMLINK.md section 6)
	kSaves = 32, // SAVES: the save directory's listing, to admin sessions (SIMLINK.md section 6)
	kStarts = 33, // STARTS: every NEW_GAME_STARTOFF and whether it is ready (SIMLINK.md section 6)
	kJobs = 34, // JOBS: the player characters' jobs lists (SIMLINK.md section 6)
	kProspect = 35, // PROSPECT: a finished prospecting, to every session (SIMLINK.md section 6)
	kUnlocks = 36,
	kDiscovered = 37, // DISCOVERED: the places the player faction has discovered and visited (SIMLINK.md section 6) // UNLOCKS: the player faction's completed research and the buildings it enables (SIMLINK.md section 6)
	kTaskProgress = 39, // TASK_PROGRESS: the player characters' timed tasks with a bar (SIMLINK.md section 6)
	kFactionRelations = 38, // FACTION_RELATIONS: the player faction's relation to the other factions (SIMLINK.md section 6)
	kGameOptions = 67, // GAME_OPTIONS: the global option switches and the new-game floats, to every session (SIMLINK.md GAME_OPTIONS; kenshi-k16.6.797)
	kTownState = 66, // TOWN_STATE: the visited towns' owner, flags and population for the map tooltip (SIMLINK.md TOWN_STATE)
	kClock = 40,
	kWeather = 41,
	kTrade = 53, // TRADE: an open trade's prices and the trader's wallet, to the trading session (SIMLINK.md section 6; 43 is NAV_PARAMS)
	kBuilding = 47, // BUILDING: the player faction's buildings, first sight and on change (SIMLINK.md section 6)
	kBuildingGrid = 48, // BUILDING_GRID: the player-town list (Phase 6, not sent yet)
	kBounds = 42,
	kNavParams = 43, // navmesh tile stream (SIMLINK.md section 12)
	kNavTile = 44,
	kNavPolyFlags = 45,
	kEvent = 50,
	kScenarioList = 54, // SCENARIO_LIST: the playtest scenarios the server carries (SIMLINK.md SCENARIO; task CE)
	kScenarioStarted = 55, // SCENARIO_STARTED: the answer to SCENARIO_LOAD 103
	kSeenBy = 59, // SEEN_BY: the non-allied observers that know (seen now, not merely heard) a sneaking player character, the stealth KO's abort test (SIMLINK.md section 6)
	kDetectedBy = 60, // DETECTED_BY: a sneaking player character's detection records (observer, red/yellow, friendly) for the stealth arrows (SIMLINK.md)
	kBeams = 58, // BEAMS: Venge's sky beams, planned ahead, to the sessions in range (SIMLINK.md section 6; 57 is ITEM_LOCK)
	kScenarioMetrics = 56, // SCENARIO_METRICS: the answer to SCENARIO_END 104
	kServerStatus = 68, // SERVER_STATUS: the server's start status (state, stage, n / m, cache path, estimate, ETA, elapsed, failure reason, dataHash); simlink_status.hpp (SIMLINK.md SERVER_STATUS; kenshi-k16.7.599.10)
	kCameraStart = 65, // CAMERA_START: the imported save's camera (pos, rot, zoom) and floor, once per session before the first SNAPSHOT_BEGIN (SIMLINK.md CAMERA_START; kenshi-cym.39)
	kCages = 64, // CAGES: the caged characters in the session's view: cage key, record, lock state, level, hardness (SIMLINK.md CAGES; kenshi-k16.5.7)
	kResearchState = 63, // RESEARCH_STATE: the player faction's tech level, every RESEARCH record's state and the unlocked refs per kind (SIMLINK.md RESEARCH_STATE)
	kNewGameResult = 62, // NEW_GAME's answer: result, then the faction and its members, or the reason (SIMLINK.md NEW_GAME, MULTIPLAYER.md 4a)
	kScenarioListReq = 102, // SCENARIO_LIST_REQ (client -> server): u32 clientSeq (SIMLINK.md SCENARIO; task CE)
	kScenarioLoad = 103, // SCENARIO_LOAD: u32 clientSeq, str name, u32 seed (0 = the server picks); any session
	kStartAbort = 105, // START_ABORT (client -> server): u32 clientSeq; stops a cold bake while SERVER_STATUS says abort allowed (SIMLINK.md START_ABORT)
	kScenarioEnd = 104, // SCENARIO_END: u32 clientSeq; answered with SCENARIO_METRICS; any session
	kOrder = 100,
	kNewGame = 111, // NEW_GAME (client -> server): start a player faction at a start-off (MULTIPLAYER.md 4a). 110 AUTH, 112 JOIN, 113 LEAVE: not built
};

enum Flag : std::uint32_t
{
	kFlagCombat = 1u << 0,
	kFlagStealth = 1u << 1,
	kFlagDrawn = 1u << 2,
	kFlagKO = 1u << 3,
	kFlagDead = 1u << 4,
	kFlagProne = 1u << 5,
	kFlagPlayer = 1u << 6,
	kFlagCarryL = 1u << 7,
	kFlagCarryR = 1u << 8,
	kFlagYValid = 1u << 9,
	kFlagLowDetail = 1u << 10,
	kFlagBlockMode = 1u << 11,
	kFlagRun = 1u << 12, // the run gait is on (toggle 2); with speed modes: set when the mode is not Walk
	kFlagHold = 1u << 13, // standing in hold (order 4 hold = 1, or the AI-off hold); cleared by any replacing order
	kFlagHostile = 1u << 14, // would fight this session's player characters (the sim's enemy() test); never on the player's own
	kFlagSeated = 1u << 15, // a resident on RELAX standing within 1 u of a layout seat of its squad's bar table (TOWN_LIFE_SLICE 5.17); never for the ring fallback
	kFlagAsleep = 1u << 16, // a sleeper lying in its bed (Fighter::asleep: the routine set it on arrival at a bed)
	kFlagSpeedModeShift = 17, // bits 17-18: the speed mode (order 10 `which` 5), (flags >> 17) & 3
	// Under a ceiling (Fighter::indoors, the exe's char+0xd5): in a building's interior and with a surface above this floor, so a
	// roof / top deck is clear. Approved by the client 2026-11-07 (additive, no protocol bump); its roof cut-away may use it.
	kFlagIndoors = 1u << 19,
	// The aim tail is present: a trailing f32 aimYaw after every other conditional tail. Set while a technique with a clip plays
	// (Fighter::aimYaw, the look hand the clip's root motion is turned by). Approved by the client 2026-11-07 (additive).
	kFlagAimTail = 1u << 20,
	// The mounted tail is present: a trailing u64 turret (the kworld::doorKey of the turret placement) after the aim tail. Set while
	// the fighter mans a turret (FighterMount). Approved by the client 2026-11-10 (additive).
	kFlagMounted = 1u << 21,
	// The applied strafe of a direct drive (Fighter::driveStrafe, order 20's trailing i8): 22 left (towards heading - 90 degrees), 23 right.
	// Approved by the client 2026-11-14 (kenshi-k16.8.15; additive, no protocol bump).
	kFlagStrafeLeft = 1u << 22,
	kFlagStrafeRight = 1u << 23,
	// The per-character PASSIVE (24) and HOLD POSITION (25) toggles (Fighter::passive / holdPosition), set by order 10 which 6 / 7.
	// Not bit 13 (kFlagHold, the order-4 stand-and-stay state). Approved by the client 2026-11-16 (k16.6.312; additive, no protocol bump).
	kFlagPassive = 1u << 24,
	kFlagHoldPosition = 1u << 25,
	// In a machine (26, k16.6.730, approved by the client 2026-11-23 with amendments C1-C5): the machine tail follows the mounted tail.
	kFlagInMachine = 1u << 26,
};

enum RouteFlag : std::uint8_t
{
	kRouteTruncated = 1u << 0,
	kRouteApproach = 1u << 1, // the destination is an approach point, not the clicked spot
	kRouteDiag = 1u << 2, // the diag tail follows the waypoints (30 bytes, SIMLINK.md section 6); written on every CHAR_ROUTE
};

static_assert(kMagic == ('K' | ('S' << 8) | ('I' << 16) | ('M' << 24)), "magic is 'KSIM' little-endian");
static_assert(kFrameHeaderBytes == 6, "length u32 + type u16");
static_assert(kHello == 1 && kStrtab == 2 && kError == 3 && kPing == 4, "session frame ids");
static_assert(kSnapBegin == 10 && kSnapEnd == 11, "snapshot bracket ids");
static_assert(kAppearance == 20 && kDynamic == 21, "character record ids");
static_assert(kClock == 40 && kEvent == 50 && kOrder == 100 && kNewGame == 111, "anchor frame ids");
static_assert(kFlagSpeedModeShift == 17 && kFlagInMachine == (1u << 26), "CHAR_DYNAMIC flag layout");
static_assert(sizeof(FrameType) == 2 && sizeof(Flag) == 4 && sizeof(RouteFlag) == 1, "wire widths");

} // namespace ksim::simlink
