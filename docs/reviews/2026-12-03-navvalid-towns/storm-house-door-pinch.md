# Storm House door pinch: the exe's per-portal clearance rule on the shipped tile and on ours (kenshi-k16.7.470)

Diagnosis only (no navgen, planner or bake change). Rule: kinspect `findings/rwh400_narrow_passage_clearance_static.md` (clearance once per crossed
portal edge, at the edge's best point, against boundary segments only). Tool: `knav_pinch` (new, `cpp/tools/knav_pinch.cpp`): per portal edge the best
point (3-D, sampled every 0.05 u) and its distance to the nearest obstacle segment (edge with no neighbour and no streaming link, flag 0x20, closed-door
neighbour), then the widest chain of portals from the door face outward. Ours = `w137_bfd16213c8f9e5f6` zone files, read only.

## The door is not at the building's position
The failing rows aim at the **centre of the mesh door polygons**, not at the quoted building position: Holy 20,23/8 door = (-52835.9, 1048.0, -39120.3)
(the building is at -52912,-39131, 76 u west); Slave Farm 45,25/6 door = (61261.5, 1137.3, -30060.3) (building 61208,-30005). The probes use those.

## Holy Military Base#2, Storm House (zone 20,23, y 1030-1070)
| | shipped (interior mesh 15805d5 + world tile) | ours |
|---|---|---|
| door faces | data 4: 12615 / 12653 / 10020 / 12344, long strips (portals 8.5-15 u) | data 3: 4141 + 7 small faces (portals 2.1-9 u) |
| widest chain to the open | **8.01** (one portal 12615.1 -> 12660, 15 u long, best point 8.0 from the nearest wall) | **3.03** (4141.1 -> 4152) ... 3.24 (best of the chains); fails r=4 |
| with the hop into the goal exempt | 8.01 (the exemption plays no part) | 3.24, still fails |
| route from door 20,23/4 at r = 4 / 3.5 / 3 / 2 / 0 | - | partial / partial / partial / complete / complete (knav_draw --path) |
The wall segments near the door are the same on both sides (the strip's two ends at z -39113 and -39129, 8 u either side of the door point). What ours has
extra is **one 0.2 u boundary stub at (-52836, 1047.62, -39123.0)**: the strip is cut into a flat top (y 1048.12, faces 4141/4142) and sloped faces
(4143/4153, y 1047.4-1047.8) that meet along an edge with a 0.5 u height step, and 0.2 u of that edge has no neighbour. Every portal across the strip has its best
point 3.0-3.2 u from that stub. `knav_pinch --minseg 0.5` (drop obstacle segments under 0.5 u) gives bottleneck **5.92: passes r = 4**. Verdict: **mesh defect,
shipped passes, ours not.**

## Slave Farm, Old Storm House (zone 45,25, y 1120-1160)
| | shipped (world tile, door faces data 4: 5957/5958/5952) | ours (data 3: 3178, 3176, 3198) |
|---|---|---|
| widest chain | **7.05** (5957.0 -> 5958, then 5952, 4760) | **3.946** (3178.0 -> 3176, 14 u portal), 3.94 (-> 3177), 4.04 (3198 -> 3176), 4.30 |
| route from door 45,25/4 at r = 4 / 3.5 / 3 / 2 / 0 | - | partial / complete / complete / complete / complete |
Ours fails by 0.05 u: the best point of the strip's long portals sits **3.9 u from a 6 u internal wall** (face 3178 edges 1-2: (61268.8,-30058.3)-(61263.2,-30060.2)-
(61262.6,-30060.4), and its mirror on the ground sheet below, y 1136.1-1136.8 vs the door sheet 1137.25: the door polygons and the ground under them meet
with a 0.5-0.75 u step and no link). The shipped strip has no such wall inside; its only obstacles are the two ends of the slab, 7 u from the centre.
Verdict: **mesh defect, shipped passes, ours not.** The cache is within one exe byte step (0.39 u) of passing: r = 3.5 passes.

## The two questions
- **Our rule vs the exe's:** form the same (per portal, best point, boundary only). The exe's cache is a byte in 0.39 u steps, ours samples the portal;
  neither explains these doors, the shipped chains clear 4 by 3-4 u.
- **Last hop into the goal exempt vs the exe's goal snap (r + 0.05 off boundary edges):** no effect at the shipped doors (one portal, 8.0 / 7.05, the goal
  is 7-8 u from every wall, so no push). On ours the exemption saves nothing at Holy (the next hop 3.24 fails) and about nothing at Slave (the goal is
  in 3176; the hop into it, 3198 -> 3176, is 4.04). Not a difference at these doors.
- Straight walk (item 5 of rwh.400) and `140d065c0` are **not needed**: the shipped tile passes by the A* rule alone. No oracle request.

## Regression cases for the helper (expect a complete route at radius 4)
- zone 20,23: (-52587, 1050, -39052) -> (-52835.9, 1048.0, -39120.3), the Holy 20,23/4 door to the 20,23/8 door.
- zone 45,25: (62155, 1140, -30196) -> (61261.5, 1137.3, -30060.3), the 45,25/4 door to the 45,25/6 door.
Both are the 1073-gamedata.base door_to_door and 18923-Newwworld.mod#2 rows named in `nav_known_failures.tsv`; they stay until the door polygons are fixed.

## Where the fix is (not done here)
The door polygons the generator paints: the door sheet and the ground around it must share edges (no 0.5 u step, no stub). Holy: the flat / sloped split of
the strip leaves a 0.2 u unlinked edge; Slave Farm: the door slab edge is a boundary 6 u long. Then both pass r = 4 with the planner as is.
Repro: `knav_pinch --mesh ZONE.knav X Z Y0 Y1` and `--native --zone I J ...` at the door points above; `--minseg 0.5` shows Holy flips on the stub.

## Rerun on the current tree w150 (recipes 142/144 hair faces and holes, 147-150; ksim rework 2026-12-04)
The sections above are the w137 diagnosis. On `w150_bfd16213c8f9e5f6`:
- **Slave Farm: gone.** The door strip (faces 3182/3200/3206) has widest chain **7.17** (7.26 next hop), the shipped 7.05; the 6 u unlinked slab edge no longer exists.
  Route from door 4 at r = 4 / 3.5 / 3 / 2: complete at all. `knav_navvalid` lists the 1073-gamedata.base door_to_door and gate_out_reaches_door cases as
  "listed case now passes"; their known rows are removed in this commit (`gate_wall_walk` rows stay: another bead).
- **Holy: still fails.** The 0.2 u stub at (-52836, 1047.62, -39123.0) is unchanged and still decides: widest chain **3.03** (4190.1 -> 4203; shipped 8.01), 3.70 with
  the hop out of the door face exempt; a new 1.9 u boundary (-52836.5,-39124.8)-(-52835.6,-39126.5) sits in the strip too (flat face 4190/4191 vs the sloped
  faces 4078 ..., 0.5 u height step). Route from door 4: partial at r = 4, 3.5, 3; complete at 2. `knav_navvalid` still fails the 9 listed
  18923-Newwworld.mod#2 cases (0 not in the known list). Those three known rows stay on kenshi-k16.7.470; the fix is the flat/sloped door-face seam at Holy.
