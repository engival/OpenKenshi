# Fenced mesh / walking reds on recipe 154 (kenshi-k16.15.117)

Base ds/k16.15.117 = origin/ksim f8a8c2a13. Build: second dir with `-DKSIM_NAV_TESTS=ON`, shared nav cache at recipe 154 (all zones hit).
All 29 tests of the item (kind a in kenshi-k16.15.108, `docs/reviews/2026-12-05-fenced-inventory/README.md`) ran through
`tools/wtest.sh`; **all 29 reproduced red on this base** (knav_bake_hub and knav_bake_world_sample were pulled in as fixtures and passed).

**Result of the item: 1 of 29 fixed, 28 diagnosed to a place and a failing check but not to a proven cause.** The depth of each diagnosis
is in the "state" column; "unproven" means the failing line and place are known, the cause is a first guess. Nothing was loosened, nothing
was added to `expected_failures.tsv`, no navgen change.

## Fixed here

| test | class | cause | fix |
|---|---|---|---|
| ksim_scenario_load | a2 (scenario loader) | The streaming mesh holds at most `kMaxZones` (25) zones and `applyCoverage` keeps the first 25 asked for. `scenario::apply` asked for `coveredZones()` first, then the file's character zones. The test opens 91 zones (sorted; the Hub's 25 first), so the Venge `animal_slopes` scene (zone 34,34, 31 characters) got none and `placeOnGround` found no ground. | The file's own zones go first, the held ones after (`cpp/src/ksim/save/scenario_file.cpp`). Test green (310 s, already `slow`); row out of `nav_fenced.tsv`. |

## Tests by place and class

Places from `tools/name_site.py`. Class: a1 mesh defect (to ksim-helper), a2 walker / route fault (a bigger cause for the lead), b stale
expectation, c fixture drift, `?` = not decided. Validity class (k16.15.19) in brackets: grounded / pin / unverified / infra.

### Hub, zone 20,32 (Border Zone, at The Hub; bar, tower, Storm-house-like block at -51125..-51341, 2538..2620)

| test | failing check | class | state |
|---|---|---|---|
| knav_tower_exit [grounded] | roof -> ground at radius 4: first route height 1609.2, start was 1619.2 (tolerance kStep). Our mesh has the roof at 1618.5 but as sliver polygons at (-51340.6, 2538.3); the shipped tile has one 9-corner roof polygon there. At radius 4 the start snap leaves the roof for the floor 10 u below. | a1 (roof fragmented; the start snap then picks a lower storey is the a2 half) | place and check proven; which half unproven. Image: `tower_ours.ppm` vs `tower_native.ppm` |
| ksim_fight_levels [infra] | fighter flip-flops 1627.2 <-> 1628.6 at (-51125.8, 2620.7), seed 5, 24 steps apart | a1? two surfaces 1.4 u apart there | unproven |
| ksim_bar_spread [grounded] | Bar Thug 4717 never seated after 31 min, at (-51209.6, 2581.6); the other 8 sit | ?  one patron's seat unreachable or taken | unproven |
| ksim_homebase [grounded] | "member arrives and the sit's hold starts" not reached | ? | unproven |
| ksim_interact [infra] | walker did not open the closed door 25 u ahead, goal x -51256 | ? walker stopped short of the door | unproven |
| ksim_interact_gate_lock [infra] | walker travelling away from its next point ended by the stall stop after 252 ticks | ? | unproven |
| ksim_item_nodes [grounded] | an item node's use point is off the node (95 nodes) | a1/a2? | unproven |
| ksim_building_membership [grounded] | "the walk never ended" (Storm House key 6489567328247663374, y 1570..1654) | ? | unproven |
| ksim_siv_residents [infra] | seated resident 1143 at y 1253.8, its chair at 1320.0 has a mesh surface | a1? two storeys 66 u apart | unproven |
| ksim_caravan_idle [grounded] | squad leaves the table before the departure | ? | unproven |
| ksim_arrest [grounded] | k16.6.15: the guard whose route was dropped 100 times never cages the target | ? | unproven |
| knav_furniture [grounded] | walkable at the centre of Interior Wall@-51312,3529 (0.7 k SW of The Hub); 23 of 24 pieces are cut out | a1 | place and check proven (test names the piece) |
| ksim_overlap_push [grounded] | "the walk push is not radial" (walk: 12 overlapped, cos 0.78) | a2? | unproven |

### Rebel Base, zone 21,31 (Storm House door, x -50650..-50610, z -1160..-1090)

| test | failing check | class | state |
|---|---|---|---|
| ksim_route_wall_start [grounded] | move (-50631.7,-1160.3) -> (-50621.7,-1161.6): route 15.9 u for a 10.1 u move, first point (-50631.7,-1162.7) | a2? The start is 2.6 u from the wall (-1157.7), inside the 4 u wall band; the route leaves the band (new Edge-area design, "no bake erosion") and detours 3 u. Whether the 1.2x bound or the band cost is wrong: lead's call | place and check proven; see images `rebel.ppm` / `rebel_native.ppm` |
| ksim_storm_door [grounded] | out (-50610,-1159) -> (-50642,-1095): walked 135 u on a 91 u route (backs off and retries) | a2? same band | unproven |
| ksim_stair_silent [grounded] | the body never climbed (y 1079.3 -> max 1081.1) | a1/a2 | unproven |
| ksim_stair_chase [grounded] | raider runs the stair at 37.9 u/s, run speed 70 (grounded bound: within 15%); player at (-50619, -1086) | a1/a2 | unproven; do not tune the bound |

### Elsewhere

| test | place | failing check | class | state |
|---|---|---|---|---|
| ksim_move [grounded] | (-47296, 3904), zone 21,32 (3.8 k E of The Hub) | `nearestWalkable` (XZ, any height) finds nothing at reach 40 where the 3D snap at the ground height finds a polygon (1 of 10301). The point is beside a 6-corner polygon whose heights run 1359 .. 1544 over 130 u (a cliff face). | a1/a2: cliff-face polygon, or `NavQuery::nearestPointXZ` | unproven. Image `move_miss_ours.ppm` |
| ksim_mine_node_cut [unverified] | copper node (-52764, 1882), 2.1 k NW of The Hub | 524 u2 of walkable ground inside the node's 3208 u2 collision cover (test expects none) | a1? the rock's top is collision and now walkable | oracle question: does the original keep the top of a mining rock walkable? Images `mine_node_ours.ppm`, `mine_node_native.ppm` |
| ksim_stand_building [pin] | zone 38,13 (Desert Paradise Longhouse pose) | after standing the Storm House the footprint grid has 1088 walkable spots, before 961; the test expects a drop | b? the building's floors count as walkable after (collision-only mesh) | unproven |
| ksim_route_walk [pin] | soak routes around (-59400, 8300), (-58000, 6900), (-51451, 1821) | 8 stalled legs ("height", walkLeg refuses 6), pin is 1 | a1/a2: height steps the walker refuses | unproven |
| ksim_height_sweep [pin] | Heft 1534 / 6496, Rebel Base 83 / 217, The Hub 2351 / 2878 faces | 3009 failing cells, 2738 not in `height_sweep_known_gaps.tsv` (1413 rows; many rows now pass). most failing cells (the "no hit" column: deck 1135, flat 1056, slope 476, stair 545) have **0 ray hits** from face + 20 down: no collision and no terrain hit under a deck/flat/slope/stair face | ? gaps file stale (b) plus a new family "0 hits" that is either the sweep's ray (a2/c) or faces with no collision under them (a1) | unproven; not re-pinned: regenerating the file would hide the 0-hit family |
| ksim_nav_islands [pin] | 105 islands, 24 not in `nav_islands_baseline`: e.g. 8.26 M u2 at (99894, 129449), 5.1 M u2 at (-97869, 82173), 10204 u2 at (-16191, -29130) (Skinner's Roam, at Holy Mine Ruin) | pin, baseline is recipe-old | c, but the 24 rows are individual cases and the baseline "may only shrink without a bead"; the multi-million ones are probably sea islands | not edited; each new row needs a note |
| knav_coarse [pin] | Hub -> nearest town (Rebel Base) | coarse route 4345.7 vs plain Detour 4401.0 (one search, complete): ratio 0.9874, lower bound 0.99 | b: the refined route is shorter than Detour's path by 1.3 %, the bound assumes it cannot be | not loosened (no source for a number); proposal: the bound is a sanity check, 0.97 |
| ksim_far_move [grounded] | Heft gate -> (67406, -54491) | 21 ticks under quarter speed, 87 reroutes (leg handover) | a2? | unproven |
| ksim_road_exe_rule [grounded] | Heft walk, markers around (67100..70000, -72200..-71100) | 62 markers, 0 missed, but ended 1236 u from the goal | a2? | unproven |
| ksim_slaver_route_0 / _5 [grounded] | route to the depot | captive > 250 u behind the boss for 1443 ticks (worst 978 u) | a2? the captive's route / follow | unproven |

## Regression cases for ksim-helper (k16.15.76), a1 only

Images are PPMs from `knav_draw` (zone files of the w154 shared tree), kept in the dev worker's `.inputs/draw/` for this bead (not committed).

1. **Hub tower roof**, (-51341.5, 1618.5, 2538.6): roof is a thin polygon in our mesh (5 corners, flat at 1618.5) where the shipped tile has one 9-corner polygon. Check: `knav_tower_exit` (radius 4 legs). Image `tower_ours.ppm`, `tower_native.ppm`.
2. **Interior Wall@-51312,3529** (0.7 k SW of The Hub): walkable polygon at the centre of the furniture piece. Check: `knav_furniture`.
3. **Copper node (-52764, 1882)**: walkable top on the node's collision cover (524 of 3208 u2). Check: `ksim_mine_node_cut` (unverified class: needs the oracle answer first). Images `mine_node_ours.ppm`, `mine_node_native.ppm`.
4. **Cliff polygon at (-47296, 3904)**: one 6-corner polygon spanning 185 u of height over 130 u. Check: `ksim_move` height-free snap. Image `move_miss_ours.ppm`. (Could instead be `nearestPointXZ`; unproven.)
5. **Storm House door, Rebel Base** (-50631.7, -1160.3): the wall band leaves a 2.6 u start inside the Edge polygons; the route detours 58 %. Check: `ksim_route_wall_start`, `ksim_storm_door`. Images `rebel.ppm`, `rebel_native.ppm`.

## Asks for the lead

- The wall-band detour (case 5) is a design question: grounded tests expect a route at most ~1.2 x the move for a start inside the band.
- ksim_height_sweep and ksim_nav_islands need their gap / baseline files regenerated only after the "0 hits" family and the large islands are classified.
- No row was removed from `nav_fenced.tsv` except ksim_scenario_load.
