# Navvalid: the unexplained cases of summary.md, diagnosed (kenshi-k16.7.466)

Diagnosis only (no navgen or bake change). Tree: recipe 137 (`w137_bfd16213c8f9e5f6`), `knav_navvalid` of this branch (base c70b8b998), routes from `KNAV_ROUTE_POINTS=1`; extra scratch probes (a gate scan with the gates Locked; a per-door route at body radius 4..0 with component ids) lived in the worker's untracked `.inputs/`, not committed; their method is in each section. Pictures: `knav_draw --native` (shipped tiles) next to `--mesh <zone file> --components` (our runtime zone).

Two sets of towns, two findings.

## A. Sealing fails with every gate door present: Defensive Gate II leaves its middle ~60 u open

Scan: with the town's gates Locked (as navvalid shuts them), plan a 4 u body route across the gate line, from 12 u on one side to 12 u on the other, at every 2 u along the slab axis; report where the crossing is open (route < 60 u). Results, `t` = offset along the axis from the door-polygon centre, footprint = the keyed polygons' vertex extent along the axis:

| town (name_site place) | gate (placement, record) | door polys | halfDeep | open crossing t | footprint |
|---|---|---|---|---|---|
| Flotsam Village | 23,13/26-rebirth, Gate II | 8 | 10.1 | -15..35 (also 87..89) | +-49 |
| Manhunter Base | 22,53/2-Newwworld, Gate II | 4 | 3.9 | -32..28 | +-38 |
| Manhunter Base | 23,53/2-Newwworld, Gate II | 4 | 5.1 | -30..30 | +-36 |
| Cult Village | 52,31/34-Dialogue, Gate II | 8 | 13.7 | -42..26 (also 68..86) | +-46 |
| Slave Farm South | 20,55/66-Newwworld, Gate II | 4 | 3.1 | -30..30 | +-36 |
| Slave Farm South | 20,55/68-Newwworld, Gate II | 4 | 3.1 | -30..30 | +-36 |
| South Stone Camp | 45,21/191-Newwworld, Gate II | 4 | 3.1 | -31..29 | +-35 |
| South Stone Camp | 46,21/46-Newwworld, Gate II | 5 | 4.2 | -41..21 | +-45 |
| South Stone Camp | 46,21/48-Newwworld, Gate II | 4 | 4.1 | -32..28 | +-38 |
| Fish Isle | 30,58/841-Dialogue, Gate II | 4 | 3.1 | -30..30 | +-36 |

Every Gate II slab, Locked, still has a 4 u body walking straight through its middle (the centred in-to-out route is 20.0 u long, the straight distance, on all ten). The Gate IV gates of the sealing towns are the contrast: Mongrel (2), Black Scratch, Admag, Squin (2) each have 1-2 door polygons with halfDeep 1.3, and the centred in-to-out route does not exist (sealed); Squin's two gates leak only 6-8 u wide at t = 83..97, 30-50 u beyond the slab end, which is the open ground past the gate, not the door.

Cause (mesh defect, not table): the door polygons of a Gate II cover only the two ends of the slab. The door's collision is one box over the whole slab (`tools/nav_towns.py` door parts: Flotsam 23,13/26 x -38150..-38083, z -84357..-84296, one 12-triangle box, about 90 u long; Manhunter 22,53/2 about 82 u), and the shipped tile has the opening as one 4 u x 70 u door face (`knav_draw --native --box -38260 -84440 -37980 -84220`: green strip between two post holes). In our zone the strip's middle polygons are plain Land (area 0, no door key; a polygon spanning the strip at Flotsam: tile 427,246, 6 corners from (-38137,-84297) to (-38081,-84340)); only the end pieces carry the key. Likely mechanism, read from `zone_gen.cpp` and not run: `cutDoorStrip` (line 261) "a face the cut would leave with a hole is left alone": the strip joins two post holes inside one big ground face, so cutting it leaves a face with holes and is skipped; `paintDoors` then keys only faces whose centre lies inside the 4 u ring. Verify by logging the faces `cutDoorStrip` skips for door `23,13/26-rebirth-INGAME#0` (zone 23,13).

Table verdicts: Fish Isle "seals" only because it has no building doors (0 buildings, so no sealing case exists); its gate has the same open middle. So the six fail-with-gates towns are all this one defect, and the 4 "pass" towns are the Gate IV ones. `enclosed` is not shown wrong anywhere in A. Rows covered: all `door_to_gate_out` / `gate_out_to_door` rows of Manhunter Base (48), Flotsam Village (18), Cult Village (11), Slave Farm South (24), South Stone Camp (42), and the Fishing Village#2 rows of its Gate II gate (1072) with its Gate III (33, cause 1) mixed in.

Regression case for the contour rewrite: zone files of the 3x3 around the gate; gates of the town Locked; plan with body radius 4 between the two points below (centre -/+ 10 u along the slab normal): expect NO route (or one over 500 u). Fails today (route 20 u).

| zone | gate | point A | point B |
|---|---|---|---|
| 23,13 | 23,13/26-rebirth | -38119,-84313 | -38133,-84328 |
| 22,53 | 22,53/2-Newwworld | -41929,99720 | -41946,99710 |
| 23,53 | 23,53/2-Newwworld | -40495,100661 | -40513,100652 |
| 52,31 | 52,31/34-Dialogue | 92957,-4255 | 92947,-4273 |
| 20,55 | 20,55/66-Newwworld | -52693,109573 | -52674,109568 |
| 20,55 | 20,55/68-Newwworld | -53544,109913 | -53530,109899 |
| 45,21 | 45,21/191-Newwworld | 64181,-50502 | 64171,-50519 |
| 46,21 | 46,21/46-Newwworld | 64664,-48647 | 64677,-48662 |
| 46,21 | 46,21/48-Newwworld | 65449,-49507 | 65460,-49524 |
| 30,58 | 30,58/841-Dialogue | -8759,121234 | -8748,121217 |

Each gate's other doors of the town stay Open; heights are the mesh's (snap within 12 u).

### Blister Hill (3 Gate IV): a leak elsewhere, or an inner gate

Not the Gate II defect: all three Gate IV slabs are one or two polygons and seal at their centre (in-to-out: none for 211441 and 242). The 22 failing `gate_out_to_door` rows, and the matching `door_to_gate_out`, all start at gate `23,22/854809-rebirth` (the other two seal): its centred in-to-out route exists with the gates Locked, 3217 u long, round the plateau at y 930 (via -36224,-44441 and -36495,-44789) and back to the gate, so the inside is joined to the outside by a path that crosses none of the three slabs. The gate is 166 u from the wall centroid (the other two 1056 and 1581 u): an inner gate (the keep, near the Stationhouse), so its "out" point may sit inside the outer ring. Either an `enclosed=yes` value that does not hold for the whole town (Blister's walls cover 15 of 16 sectors; ksim sets the value) or a ring gap on that plateau side; I did not pin the place. Verify: `knav_draw --mesh <zone 23,22 file> --components --box -37400 -44900 -36100 -43500` with the three gates Locked, and look for where the 3217 u route (KNAV_ROUTE_POINTS=1 prints its corners) leaves the town. Rows: 44 (22 + 22) of Blister Hill.

## B. Reach failures: five single doors, three islands and two narrow doorways

In every one of the five towns the failing rows have ONE common target (or source): a single building door (every other pair passes), so it is the door point, not the town. Body radius sweep (gates open, route from a gate point, 4/3/2/1/0 u) and the point's connected set (the sim's RouteSets, doors count as ground):

| town (place) | door | building | result | set of the door |
|---|---|---|---|---|
| Fishing Village#2 (Stormgap Coast, at the village) | 55,31/9-Newwworld (109398,-2426) | Small Shack | no route at any radius | island of 8 polygons (town set 43860) |
| Cult Village (Stormgap Coast, 0.5 k SE) | 52,31/231-Dialogue (93372,-3662) | Small Shack | no route at any radius | island of 22 polygons (set 41929) |
| Trader's Edge (Heng, 0.8 k W) | 42,22/3057-rebirth (48658,-43258, y 1332) | Outpost s-III (Barracks) | no route at any radius | set of 367 polygons (main 49973) |
| Holy Military Base#2 (Okran's Gulf, 0.5 k W) | 20,23/8-Newwworld (-52912,-39131) | Storm House | none at 4 and 3 u, found at 2, 1, 0 | same set as the town |
| Slave Farm (Heng, 1.0 k S) | 45,25/6-Newwworld (61208,-30005) | Old Storm House | 4 u none; 3 u stops 2.8 u short, 0 u reaches | same set as the town |

- **Islands (Fishing Village#2, Cult Village: both Small Shack).** Native vs ours: the shipped tile has the door as a 4 u wide face joining the outside ground to the shack floor (`knav_draw --native --box 109278 -2546 109518 -2306`, `--box 93252 -3782 93492 -3542`); in our zone the strip is a few sliver polygons (under 1 u wide) along the wall and the shack floor is its own set with no link to the ground outside (`--mesh ... --components`: 2 and 5 sets in the box). A mesh defect of the same family as A (door ring cut into slivers). The shack door is the case for the contour rewrite: zone 55,31: expect a route from the outside point (109361,-2421) to the door point (109398,-2426); zone 52,31: from (93379,-3697) to (93372,-3662); both with body radius 4 and no route today.
- **Trader's Edge, Outpost s-III.** The door point is on an upper floor (y 1332) whose 367 polygons are cut off from the town; the shipped interior is one connected floor in the native picture (`--native --box 48598 -43318 48718 -43198 --y 1310 1350`), so the link to the ground (stair or doorway) is missing in ours. The entrance was not found: unpinned, needs a look at the building's door and stair against the 367 set. (`gate_out_reaches_door` here says "out of search nodes" because that search starts in the 49973-polygon main set and exhausts the 32768 node cap before the set is closed; the other rows say "closed short": same cause, both mean no route. The cap itself is not the defect.)
- **Narrow doorways (Holy Military Base#2 Storm House, Slave Farm Old Storm House).** Reachable for a body of 2 u (Holy) or 0 u (Slave Farm), not 4 u: the approach to the door has a pinch under 8 u (Holy: between a wall block and the door strip, about 6 u; the door strip itself is 2-3 u wide). The shipped tile has the same pinch (`knav_draw --native --box -52900 -39180 -52770 -39060 --y 1030 1070`, same picture as ours), so this is the 4 u body of the tool, not the mesh: the original's people use the door. Question for ksim (not a bug in the mesh): does the 4 u body hold through a door, or is there a door exemption (door middle / `throughDoorMiddle`)? Until answered the two Storm House doors stay in the known list. No mesh regression case; an expected-reach row at body radius 2 would pin them.

Rows covered: Fishing Village#2 door_to_door 9 + gate_out_reaches_door 1; Cult Village door_to_door 5 + 1; Trader's Edge door_to_door 4 + 1; Holy Military Base#2 door_to_door 8 + 1; Slave Farm door_to_door 7 (+ its 2 gate_out_reaches_door rows, and 2 `door_on_mesh` rows of the Gate III gates, cause 1).

## C. What this changes in summary.md

- "Sealing with every gate door present (unexplained)": Manhunter, Flotsam, Cult, Slave Farm South, South Stone Camp = the Gate II slab covered only at its ends (A). Blister = a path round the three gates (A, last part). Fish Isle's pass was vacuous (no buildings).
- "Reach failures": three isolated door sets (two Small Shacks, the Barracks floor) and two doors only a body under 4 u gets through.
- No `enclosed` value is shown wrong, except that Blister's gate 854809 (inner gate) needs ksim's call.
