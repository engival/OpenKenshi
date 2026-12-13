# Object interaction nodes: ours vs the original (audit, kenshi-k16.6.910)

Read-only audit, no code changed. Base: `origin/ksim` d436881d4. Original side = the oracle rundown kenshi-rwh.312
(`object_node_rundown.md`, "RD" below, with `bed_seat_pose.md`, "BSP"); Steam addresses are the rundown's. Ours = file:line at the base.
**Node** (where the character goes: approach / stand point, facing) is kept apart from **animation** (clip / pose root offset).
H/M/U = the rundown's confidence (read in code / inferred / open). "OURS" = a choice the original does not show.

## 0. How ours reads nodes (the generic places)

- `routines::useNodePoses` (`cpp/src/ksim/ai/routines.cpp:765`): `is node` instances of node type 4 (`kNodeUse`), position x building `scale`, quaternion kept.
  `useNodes` (:781) drops the quaternion. Types 0 / 1 / 2 come through `classifyLayout` (:741) and the scorer's layout loop (`routine_scorer.cpp:~505-570`);
  3 and 5 are read nowhere in ksim (build mounts, `buildings.cpp:103` refuses "snaps to" / `is node` as `unsupported_site`).
- The node pick of the original (RD §3, vf `+0x470`): nearest node to the **character**, skipping the building's blocked map. Ours has this only for
  beds (`bedNodeNear`, `routines.cpp:916`); machines, cages and turrets take the node nearest the **piece origin** at build time
  (`routine_scorer.cpp:523-570`, `:238`, `:450`).
- Wire: bit 26 machine tail = (space, building, piece, slot) (`fighter_state.hpp:398`, `simlink.cpp:3660`). **`slot` is always 0xFF**: every
  `enterMachine` caller uses the default (`routine_scorer.cpp:2785,2821`, `carry.cpp:162`, `arrest.cpp:155`, `world_tasks.cpp:2489`, `combat.cpp:6543`).
  The client then picks "the node nearest the piece's origin, first of equals" (`client/src/world/worldbuildings.cpp:1650`, `machineSlot`); player-built
  machines (space 1) have no node source (`:1655`).

## 1. Table per object kind

Original: node used / character walks to / facing / occupancy / pose (RD §3, §4, §7; BSP). Ours: same columns with file:line.

### Bed (function 6, 25; Bed 2 nodes, Old Bed 0, Skeleton Repair Bed 2)

| | Original | Ours |
|---|---|---|
| node | nearest **unblocked** node to the character at task start (`Task_UseBed::vf1` 140357d00; vf+0x470 `14054b850`); 0 nodes -> `+0x26c` | carry put-in: `bedNodeNear(bed, carrier)` = nearest to carrier, no blocked map (`carry.cpp:139-152`, matches RD §5). Self-use: the site's one precomputed spot: nodes sorted by distance to the **piece origin**, one a neighbouring bed is nearer to, or one already `taken`, is skipped (`routines.cpp:839-905`, OURS); the pose tail re-reads `bedNodeNear` at the body (`routine_scorer.cpp:3099-3112`) |
| walks to | the building: arrival = use range (15) round the **origin**, not round the node; approach = the node itself | `inUseRange` (functionUseRange, `routines.cpp:820`, fallback 15) or within `kReach` 4 of the spot, else `kBedArrive` 12 / settle ticks (`routine_scorer.cpp:2735-2806`); then **snapped** to the node (:2775-2785) |
| facing | `node.q * RotY(-90)` (vf+0x480), re-applied each tick | `rotate(pieceQ, rotate(node.q, -X))` per node (`routines.cpp:880-884`), same rule; layout->world in `SiteIndex::add` |
| occupancy | operator set per **building**, `max operators` (functionality, 1); no node is reserved; blocked map is time-stamped path failures (RD §4 correction) | one holder per bed site in `routineBook_` (`routine_scorer.cpp:2827`, `carry.cpp:~175`); limit is the constant 1, not read from the record (producers do read it, `producers.cpp:85`) |
| blocked map | `addBlockedTarget` 140796ed0: nearest node within 20 u of the failed spot, 20 s; all blocked -> whole target 20 s | `addBlock(goal, target, kBlockTicks=400)` per (goal, **site**) (`routine_scorer.cpp:203,2745`): no per-node memory, so a bed with two nodes loses both |
| pose | clip from the functionality `animation` (`sleepinbed`); root offset in the clip: feet at the node, head ~19 u along node +X; Wwise only for get-in | `functionClip` (`routines.cpp:803`), default `kClipSleepInBed`; pose tail `Pose{node.x,node.y,node.z, atan2(face)}` (`routine_scorer.cpp:3112`); client clip + root from the machine tail slot |

### Bedroll / Camp Bed / Fish Bed (function 6 `sleeping on floor`, 0 nodes)

| | Original | Ours |
|---|---|---|
| node / walk | a different task (`Task_SleepOnFloor`): no node, **no snap**, random facing (BSP §4) | the same `SiteKind::Bed` path as a bed: spot = piece origin (`routine_scorer.cpp:~880-884`: no node -> own -X), snapped there, faces the piece's -X |
| pose | `sleeponfloor` | clip name from the record; quarter-turn fudge (`routine_scorer.cpp:3112`, UNSURE comment) |

### Machine / crafting bench / research / processor / training (functions 1, 3, 4, 7, 10; 2-8 nodes)

| | Original | Ours |
|---|---|---|
| node | **none snapped**; the walk ends anywhere inside use range of the origin; `computeApproachPoint` 14059bf30 = navmesh point 65 u from the origin toward the character (flag) or the nearest node (vf+0x470) | town resident (goal 43): the node **nearest the piece origin** is the approach point (`routine_scorer.cpp:553-570`, OURS). Player order: producer approach 65 u toward the actor (`interact.cpp:1196`, `kProducerApproach` `interact.hpp:116`, matches), arrival at the use range of the origin (`interact.cpp:105`); kind-12 machines the same, to the site origin (`interact.cpp:149`) |
| facing | nearest node's `q * forward` (vf+0x478), slerped 20 rad/s; no nodes: toward the origin | faces the piece origin (`hasIn` inX/inZ, `routine_scorer.cpp:3517`); the node quaternion is never read for a machine |
| occupancy | operator set, `max operators` per record (stone mine 6 on 8 nodes: two may share a node) | producers: `maxOperators` + `operators` (`producers.cpp:85`, `interact.cpp:377` `no_slot`); home machine: one holder per piece in the book |
| pose | `animation` ref, else `stonemine`; character stays a normal agent | `functionClip(..., kClipOperateMachine="stonemine")` (`routine_scorer.cpp:562`), same default |

### Storage (functions 2, 13; 0-8 nodes, 197 slot / stack nodes on Resource storage)

| | Original | Ours |
|---|---|---|
| node | what item handling does with type-4 storage nodes is **U** (RD §1 note) | not read. Use point = mesh point nearest the origin within footprint + `kInteractReach` (`interact.cpp:~726 placeUse`); reach `kReachStorage` 25, "the record is not read" (`interact.hpp:129`) |
| facing / pose | none seen | none |

### Turret (function 12; 1 node each)

| | Original | Ours |
|---|---|---|
| node | the one node; `Task_UseTurret` 1403474f0 for the AI | `turretInfoOf` (`routine_scorer.cpp:238-260`): **first** node rotated by the placement, else the origin; mounting sets `mount` + `enterMachine(building)` with piece 0xFFFF, slot 0xFF (`combat.cpp:6543`) |
| facing | node `q * forward` | **the placement's +Z**, not the node's quaternion (`routine_scorer.cpp:256`, `yaw = atan2(ahead)`) |
| occupancy | operator set, `max operators` 1 | `mount.mounted()` per fighter + `turretSites` claim (`routine_scorer.cpp:956,1302`) |
| pose | per record | gun / arc in `FighterMount`; no clip from the record |

### Seat (chair, stool, bench, throne, pillow, sitting spot; functions 17, 24; 0 nodes, Bench 3)

| | Original | Ours |
|---|---|---|
| node | none: pinned to the furniture origin each tick (`Task_OperateMachine::vf2`, function 0x11 / 0x18) | origin of the chair piece (`routine_scorer.cpp:~590-640`, Seat / BarSeat), no nodes read: matches |
| facing | toward origin + q*(+Z); flags 1 faces the nearest table-like building; flags 2 flipped (sign U); throne local +Z | chairs: `chair.face = q*(+Z)`, flags & 1 -> table (`routine_scorer.cpp:597,1827`); `chairFlags` (:443). Flags 2 not handled. **Throne**: piece pushed with no facing (`:515`, default (0,1)) and `SitOnThrone` sets no `e.face` (`:1667`), so the throne's +Z is not used |
| occupancy | operator set, `max operators` 1 | `routineBook_` per seat site |
| pose | `sitting chair` / `sitting idle` (pillow, spot) | `kClipSittingChair` / `kClipSittingIdle` via `functionClip` (`routine_scorer.cpp:3123-3130`) |
| arrival | use range 10 round the origin | `kSeatTolerance` 8 (`routines.hpp:84`, `routine_scorer.cpp:2896`) |

### Cage / prisoner pole / peeler (function 8; Cage 6 nodes, Spiked 0, Pole 0, Peeler 1)

| | Original | Ours |
|---|---|---|
| node | `UseCage::vf1` calls `UseBed::vf1` first; the body goes to the cage's **own position getter** (`140330600`, vf+0x40), no node lookup on put-in (RD §5, last line) | layout cage: `Piece{x,z}` = the node nearest the piece origin, `hasIn` = piece origin (`routine_scorer.cpp:523-545`); furniture cage: node nearest the placement, `hasIn` = centre (:450-468). `imprison` / put-in / goal 172 place the body at `cage.x/z` = **that node**, not at the cage position (`arrest.cpp:134-155`, `world_tasks.cpp:2479`); client draws via the slot 0xFF = nearest-origin node |
| walks to | use range 25 round the origin | `cagePutSpot` (`routine_scorer.cpp:3299`): origin, `functionalityReach` / `use range`, x2 once stopped: matches |
| facing | cage orientation getter | node facing via client (`machineSlot`) |
| occupancy | operator set, 1; `char+0x2f8 = 2`, repertoire 4 or **0x10 (restrained) when `restrains movement`** (Pole, Peeler) | `cageTaken` per (building, slot) (`routine_scorer.cpp:3320`); `cageBuilding` + `machineUse`; `restrains movement` and `occupant selection` are read nowhere in ksim |
| pose | `animation KO/dazed` clips of the occupant; pole / peeler data | cage clip from the functionality via the tail; KO / dazed not seen |

### Shop counter / shopkeeper stand (function 9; Shop Counter 6 nodes; node type 0)

| | Original | Ours |
|---|---|---|
| node | type 0 `LocationNode`, stand point behind the counter, reservation `node+0xf8` (rwh55) | `ShopkeeperNode` piece (type 0): position only (`classifyLayout`, `routines.cpp:741`; scorer :515); `Counter` falls back when no shopkeeper node (`routine_scorer.cpp:3988`). The counter's 6 type-4 nodes are not read |
| facing | `q * -X` (`+0xc0`); sensor-face branch (rwh55 §5) | **none**: only type 1 gets `faceX/faceZ` (`routines.cpp:750`, `routine_scorer.cpp:521`); type 0 stands at the node with the member's own yaw |
| occupancy | one reservation per node (free-or-mine) | `routineBook_` per site |

### Guard post / general node (types 2 and 1)

| | Original | Ours |
|---|---|---|
| node | `LocationNode` (0x148) from factory 14057c860; guard post marker is the same record for every wall segment | `GuardNode` (type 2) pieces and synthetic ones (`kBuildingGuardNodes` 8, `routine_scorer.cpp:69`); `GeneralNode` (type 1) real pieces only |
| facing | `q * -X` for all types | type 1 only (`routine_scorer.cpp:1686`); type 2 none: the guard keeps its yaw (U whether the original turns it) |
| occupancy | reservation `node+0xf8` | `routineBook_` |

### Build mounts (types 3 turret / defensive, 5 light) and marker figures

Original: types 3 and 5 are mount points for placing turrets / lights (ghost snaps to the nearest node of that type); `UsageNode` draws a
green / red `nodemarker` figure per node in the preview (RD §2, §6). Ours: not read (`buildings.cpp:103` `unsupported_site` "needs_node"). Client has no
marker draw (grep: none).

## 2. Gaps, each as a proposed child

All fixes go through the shared node resolver (one function that takes the building's nodes, a position and a blocked set), never per object kind.

1. **Wire the chosen node: send `slot`.** The sim picks a node (`bedNodeNear`, the site spot) but the tail says 0xFF, so the client re-picks by distance to the piece
   origin: a two-node bed put in from the far side draws on the other node. Fix: `enterMachine(..., slot = node index)` from a shared `pickUseNode()` in
   `routines`; `machineSlot` already honours a numbered slot. Tests: `ksim_bed_pose` + `ksim_machine_wire` (a put-in from each side: slot 0 / 1, pose matches), a
   client `machine-check` on a two-node bed from both sides.
2. **One node pick (nearest the character, skipping blocked nodes) for every kind.** Today beds only; machines / cages / turrets use nearest-the-origin at build time.
   Fix: `pickUseNode(nodes, from, blocked)` next to `useNodePoses`, called from the machine / cage / turret site builders (`routine_scorer.cpp:523-570,238`,
   `interact.cpp:149`). Tests: `ksim_machines`, `ksim_cage_inside`, `ksim_turret` with two nodes and a body on each side.
3. **Per-node blocked map.** Replace the per-(goal, site) `addBlock` fallout for object use with a per-building node map (node index -> expiry; 20 u match, 20 s; all blocked ->
   whole target 20 s; node 0 as the all-blocked fallback), fed by the failed-move path next to `routine_scorer.cpp:2745`. Tests: `ksim_town_beds`, `ksim_bed_choice`
   (second node used after the first fails; both failed: 20 s skip).
4. **Cage put-in position.** The original places the body at the cage's own position getter, ours at a use node. Needs the oracle question first
   ("what does `140330600`'s position (vf+0x40) return per cage record, and does Spiked Cage / Pole differ?"); then `imprison` / `world_tasks.cpp:2479` / the
   client slot use that. Tests: `ksim_cage_inside`, `ksim_cage_wire`, `ksim_carry_cage`. (unsure: BSP and RD disagree with the current client draw; verify live.)
5. **Operator facing from the node (machines, turrets).** Original: nearest node `q * forward` (vf+0x478), toward the origin only with 0 nodes. Ours: machines face the
   piece origin (`routine_scorer.cpp:3517`), turrets the placement's +Z (:256). Fix in the shared resolver (gap 2 returns pos + facing). Tests: `ksim_machines`,
   `ksim_turret`, `ksim_turret_wall_seat` (yaw from node q on a rotated placement).
6. **Facing for node types 0 and 2 (shopkeeper, guard) and the throne.** Generalise the type-1 `q * -X` facing (`routines.cpp:750`, scorer :521) to every `LocationNode`;
   set `e.face` for `Shopkeeper` / `SitOnThrone`; throne +Z from the piece quaternion (:515). Guard-node facing is U: confirm with oracle before turning guards.
   Tests: `ksim_barman_node`, `ksim_stand_at_node`, a throne / shopkeeper facing test.
7. **Floor beds (bedroll, Camp Bed, Fish Bed) are a different task.** Original `Task_SleepOnFloor`: no snap, no node, random facing; ours routes them through the Bed
   node path. Fix: in the resolver, classify by functionality `sleeping on floor` (data, not name) -> sleep where standing, seeded random yaw. Tests: `ksim_town_beds`,
   `ksim_get_out_of_bed`.
8. **`max operators` for site holders.** Beds / cages / seats / machine pieces hold one by constant; read the functionality's `max operators` in the book's `take`
   (producers already do). No vanilla difference known (all 1); do it for mods and for the stone-mine style 6 on 8 nodes. Tests: `ksim_machine_records`, `ksim_machines2`.
9. **`restrains movement` and `occupant selection`.** Data bools, unread in ksim: pole / peeler select the restrained repertoire (0x10), `occupant selection` redirects a
   hover / order on the building to its occupant (`1407a6bc0`). Fix: read both in the cage-entry path and the order-target resolver (and a client pick). Tests:
   `ksim_cage_scenario`, `ksim_machine_order`.
10. **Player-built machines (space 1): node source.** `machineSlot` returns false for space 1 (`worldbuildings.cpp:1655`), so a built bed or bench has no slot point.
    Fix: the same node table keyed by BUILDING id. Tests: `ksim_machine_wire`, client `machine-check`.
11. **Build mounts and node markers (types 3 / 5, figures).** The preview's node figures and turret / light snapping are not built (`buildings.cpp:103`). Feature,
    not a fix: depends on the build-mode slice. Tests: a placement test per snap type.
12. **Arrival radius.** Seats arrive at `kSeatTolerance` 8 (original: use range 10); beds mix `kReach` 4 / `kBedArrive` 12 with use range. Fix: one arrival test from the
    functionality `use range` x2 for non-player callers (RD §3). Tests: `ksim_town_beds`, `ksim_stand_at_node`.

Oracle questions (no child until answered): what item handling does with type-4 **storage** and **shop counter** nodes (RD §1 note, U); bench flags 2 sign
(BSP §3); guard-node facing; whether 3 / 5 markers are drawn by the ghost.

## 3. Unsure

- The client's `machineSlot` "nearest the piece origin" rule is described as the sim's own choice for a lone body; with the sim's spot logic (:839-905,
  neighbour test) the two can still differ on two-node beds (gap 1 covers it).
- Throne facing: read from the code only (no live run).
