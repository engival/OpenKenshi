# Ground navmesh: slivers and straight vertices the shipped mesh lacks (kenshi-k16.7.334, for kenshi-k16.7.332)

Review of the ground navmesh pipeline (`cpp/src/knav/ground.cpp`, `surfgen.cpp`, `native_tiles.cpp`, `cpp/src/kworld/collision.cpp`) against the original's
shipped navtiles, asked by the user on 2026-11-29 at the stair foot in zone 18,35 (Border Zone, 0.8 k E of Squin, around -61640, 16350). Base: ksim f4a0eb19f
(recipe 106). The branch carries a proposal of four changes; none is merged, each needs a recipe bump, and two of them cost a join in one town (section 4,
"two regressions"): the proposal is evidence and a starting point, not a merge candidate as it stands.

## Verdict

Our mesh is not lean because of **what the simplifier is forbidden to touch and what the inputs hand it**, not because of the order of the steps. The
order is sound since kenshi-k16.7.297: everything is cut into the raw terrain, then one simplifier pass runs on the joined mesh. The user's guess
("terrain simplified first, then buildings cut out, which leaves the non-straight lines") describes the symptom correctly: the lines are the cut's, one
point where each terrain triangle's edge crosses a wall's line. They survive because four rules of ours, none of them the original's, keep them:

1. the ground beside a building's wall was a "building loop" that keeps every corner (`bld_`, 0.01 u, height included);
2. a concave or straight border corner had to lie within 1 u of its chord in height (the original: the same 15 u as a convex one);
3. a convex border corner more than 1.5 u from its chord stayed (ours; the shipped outline says no);
4. a tree's `navmesh cutter` was a 12-sided disc (the original carves an axis-aligned box; the shipped holes are those squares).

Beside those: every top face low over the terrain was sliced along every terrain grid line and diagonal under it, cut by the terrain or not, and the
vertex removal leaves fans of needles that no convex merge takes. All six are changed on the branch. With them the six zones measured lose 19 to 45 % of
their faces and 17 to 86 % of their ground slivers, the ground's wall corners are within 16 % of the shipped count (five zones), and the share of our wall outline within 1 u of the
shipped one rises in each of 8 current-hash zones (10,41: 68.7 -> 83.6 %).

Not done, and the larger part of what is left: **feature and foliage tops are never simplified** (the original simplifies a rock as terrain: zone 40,19
ships 650 faces, ours has 4488 after the proposal), the seam between ground and tops keeps every cut point, and the tile converter turns every straight
corner into a polygon. Section 5 lists them with figures.

## 1. Method

- Ours: `knav_bake --no-cache --zones X Z X Z --dump-faces <box>` (4 decimals now), the section "before the weld" = the generator's faces
  (`ground::generate`, ground and tops told apart), "given to nativeTiles" = after the lattice pass.
- Shipped: `knav_hkt_dump mesh X Z` (new): every face with its mesh, **face data** and a wall flag per edge. Face data -1 is terrain material (the terrain
  and, by kinspect `findings/rwh336_feature_foliage_nav_group_static.md`, every map feature and walkable foliage); 1 and 4 are a building's faces and doors.
  So "ground" below is ours: not a top; shipped: data -1 of the world mesh.
- `census.py` (beside this file) counts both by the whole-world check's own rules (`knav_navcheck`: a sliver is a face under 0.5 u2 or with a corner
  under 1 degree; a straight corner lies within 0.05 u of its neighbours' chord). A **wall corner** is a corner between two edges with no face across,
  the zone's own box left out (our rim is linked, not a wall).
- Outline: `knav_ground_vs_shipped` (kenshi-k16.7.231; `--concave=U2` added): the share of our wall length within 1 u (xz) of a shipped wall, and the
  reverse. It is the one grader here that says whether a rule moves the outline towards the original's or away.
- Zones: 18,35 (the user's spot; shipped hash STALE, so a reference for style only), and five whose shipped hash is CURRENT: 50,24 (Howler Maze, 1.8 k W of
  Lost Town; 20 interiors), 10,41 (Spider Plains, 1.8 k NW of Last Stand; 20 interiors), 25,32 (Border Zone, 6.7 k SE of Dust King Tower; trees, no building),
  37,30 (Grey Desert, 5.7 k SW of Waystation; rocks, the median zone of the world by slivers), 40,19 (The Great Desert, 14.4 k S of Stoat; rocks). The
  grader also ran on 24,9 / 18,9 / 37,10 / 34,13 (current, towns).

## 2. The stair foot (zone 18,35, box -61650..-61615 x 16330..16362)

Shipped, 13 faces: the stair ramp is 2 hexagons and 4 small triangles (data 1), the ground 6 faces (data -1). Ramp and ground **share four vertices** on
the line where the ramp's plane meets the terrain ((-61642.07, 327.57, 16337.82), (-61646.02, 324.96, 16336.56), (-61643.56, 324.99, 16332.44),
(-61642.05, 324.89, 16329.72)). The ground's wall along the building is two edges: 23.6 u from the stair foot to the wall's corner at (-61621.33, 328.21,
16349.13), across the terrain grid line x = -61632 with no vertex on it, then 31 u up the slope to (-61624.30, 338.30, 16379.94), rising 10 u, no vertex
between.

Ours (base), 17 faces, 11 of them ground. The same two walls carry 2 and 5 extra points: (-61634.67, 16341.33) and (-61632.00, 16342.48) on the first
(the second is on the grid line x = -61632), and (-61621.31, 16349.30), (-61621.30, 16349.41), (-61621.76, 16354.24), (-61621.91, 16355.74),
(-61621.99, 16356.68) on the second. Each is where one terrain triangle's edge, or the edge of a second cutter 0.1 u off the first, crosses the wall's
line; in xz they lie on that line within a few hundredths, in height they follow the terrain (0.9 u off the chord). Five ground faces fan from
(-61621.91, 330.87, 16355.74) onto the first chain: **the user's fan, and the fan's apex is the "floating mid-point" of the second shot**. The
coordinator's guess on kenshi-k16.7.332 (the vertex survives because the slivers use it) is the wrong way round: the slivers exist because the
vertices survive. `Gen::evaluate` refused every one of them by the building-loop rule (instrumented: all `bld_`, none fixed, none a seam).

Ours with the proposal, 12 faces, 6 of them ground (shipped 6): the wall up the slope is one edge (-61621.00, 16346.92) -> (-61624.25, 16380.00) as
shipped, the fan is gone. Left there: one point (-61628.40, 325.60, 16344.00) on the first wall, 0.18 u off its chord and concave (cap 2.2 u2, over the
1.5 u2 limit, which the shipped outline supports, section 4); a 0.2 u2 sliver at the stair's corner between a seam vertex and a second point 0.12 u from
it (the seam, section 5.2); and the stair is still cut along x = -61632 where the terrain does cut it.

## 3. Where the surplus is

Per zone, the generator's faces (before the weld). "1" = change 1 below, "1-2" = 1 and 2, "1-4" = all four. Detour polygons: the zone's tiles as baked.

| zone | mesh | faces (ground + top) | ground faces | ground slivers | ground wall corners | of them straight | top faces | top corners | Detour polygons |
|---|---|---|---|---|---|---|---|---|---|
| 18,35 | base | 6637 | 4864 | 668 | 1349 | 562 | 1773 | 10526 | 13197 |
| 18,35 | 1 | 5679 | 3906 | 497 | 752 | 274 | 1773 | 10509 | 12074 |
| 18,35 | 1-2 | 5276 | 3860 | 458 | 744 | 256 | 1416 | 7336 | 11268 |
| 18,35 | 1-4 | 4640 | 3219 | 291 | 746 | 251 | 1421 | 7348 | 10331 |
| 18,35 | shipped | 3234 | 2608 | 92 | 641 | 47 | 626 | 2511 | - |
| 50,24 | base | 7339 | 6755 | 686 | 1608 | 523 | 584 | 2798 | 12857 |
| 50,24 | 1 | 5882 | 5298 | 438 | 577 | 80 | 584 | 2789 | 11040 |
| 50,24 | 1-2 | 5867 | 5303 | 442 | 574 | 80 | 564 | 2619 | 10995 |
| 50,24 | 1-4 | 4648 | 4106 | 121 | 599 | 91 | 542 | 2509 | 9027 |
| 50,24 | shipped | 3875 | 3272 | 71 | 673 | 86 | 603 | 2727 | - |
| 10,41 | base | 6059 | 5740 | 856 | 1729 | 662 | 319 | 1719 | 13255 |
| 10,41 | 1 | 4345 | 4026 | 539 | 308 | 45 | 319 | 1705 | 11098 |
| 10,41 | 1-2 | 4331 | 4024 | 544 | 309 | 45 | 307 | 1596 | 11079 |
| 10,41 | 1-4 | 3354 | 3047 | 170 | 320 | 48 | 307 | 1596 | 9452 |
| 10,41 | shipped | 2920 | 2529 | 102 | 353 | 64 | 391 | 1469 | - |
| 25,32 | base | 6020 | 5922 | 270 | 1130 | 156 | 98 | 771 | 9072 |
| 25,32 | 1 | 5340 | 5244 | 281 | 753 | 34 | 96 | 767 | 8283 |
| 25,32 | 1-2 | 5320 | 5240 | 281 | 754 | 35 | 80 | 612 | 8234 |
| 25,32 | 1-4 | 4048 | 3967 | 39 | 767 | 38 | 81 | 614 | 6464 |
| 25,32 | shipped | 3076 | 3076 | 23 | 838 | 27 | 0 | 0 | - |
| 37,30 | base | 2928 | 2004 | 149 | 429 | 82 | 924 | 6513 | 5854 |
| 37,30 | 1 | 2714 | 1793 | 148 | 283 | 39 | 921 | 6506 | 5571 |
| 37,30 | 1-2 | 2414 | 1802 | 154 | 284 | 41 | 612 | 3454 | 4684 |
| 37,30 | 1-4 | 2368 | 1754 | 124 | 287 | 40 | 614 | 3458 | 4584 |
| 37,30 | shipped | 1406 | 1406 | 18 | 334 | 39 | 0 | 0 | - |
| 40,19 | base | 5665 | 1957 | 682 | 156 | 137 | 3708 | 26423 | 12617 |
| 40,19 | 1 | 5651 | 1946 | 681 | 144 | 136 | 3705 | 26413 | 12599 |
| 40,19 | 1-2 | 4742 | 1953 | 688 | 140 | 133 | 2789 | 18187 | 10179 |
| 40,19 | 1-4 | 4488 | 1700 | 471 | 139 | 132 | 2788 | 18185 | 9897 |
| 40,19 | shipped | 650 | 650 | 44 | 46 | 20 | 0 | 0 | - |

(In a zone without buildings the shipped mesh has no data-1 face: its rock tops are in its "ground" column, ours in "top". Compare the first column.)

What the base rows say, before any change:
- **The shipped ground has almost no straight wall corner**: 47 of 641 (7 %) at 18,35, 86 of 673 at 50,24, 27 of 838 at 25,32. Ours: 562 of 1349
  (42 %), 523 of 1608, 156 of 1130. Without the straight ones the two sides nearly agree (18,35: 787 against 594). The original does keep straight
  corners, on its **building** faces: 183 of 446 on the tops and 1190 of 2291 in the interiors of 18,35.
- The whole-world check hides this. Its `straight` column sums ground, tops and interiors and compares our tiles with the shipped faces: zone 18,35
  reads ours 717, shipped 1421, "better than shipped", while the ground alone is 12 times worse. Its `slivers` column counts our Detour polygons
  (after the tile cut and the six-corner split) against Havok faces that were never cut: of the 1447 it reports for 18,35, at most 842 are the generator's
  (668 ground, 174 top), the rest the converter's and the interiors'. Over the 1142 current zones with no interior and no sea the check has ours 542,109, shipped 37,761.
- Which rule kept a border vertex (`Gen::evaluate` instrumented, the five windows of a zone bake summed; zone 50,24): concave and over 1.5 u2 26,884
  (the original's rule as we read it); the depth bound 5,858; the building loop 3,005 (1,442 of them straight); the rim, fixed whole, 2,719; the loop
  guards 1,840; concave, under 1.5 u2 but more than 1 u off the chord in height 1,591, **all but 29 of them straight**: a straight corner has a turn of
  zero and went down the concave branch with its 1 u height limit.

## 4. The proposal on the branch

Each is a rule, applied everywhere; none looks at a place. Commits in this order (hashes in the close report).

**1. The simplifier's border rules** (`Gen::evaluate`, `ground.hpp` Params).
- *The ground beside a building's wall is a terrain loop.* `classifyBorder` marked a ground loop "building-owned" when a building cutter took the ground
  out beside it, and such a loop kept every corner not within 0.01 u of its chord, in xz and in height. A cut point on a wall's line follows the terrain
  in height, so none went. In the original the block is chosen by the material of the **faces** on the loop (kinspect
  `findings/rwh291_navmesh_terrain_simplification_static.md` "Which block applies to a loop", `rwh335_zone_volume_override_is_inverted.md`): a wall is
  no face, so the ground's border along it has terrain on one side and nothing on the other: the terrain block. The building block (areas 0) is for a loop
  with a building face on it: a top's outline, an interior. We have that already, by other means: a seam vertex is fixed, a top's outline drops only
  collinear corners. Evidence beyond the reading: the 7 % above, and the grader (below). The flags stay as counters (`Stats::buildingLoops`).
- *The concave pass takes the block's height error.* `concaveHeight = 1` had no source. `FUN_140de5740` (the concave pass, decompile lines 317-327) reads
  the area limit from block + 4 and the height error from block + 0x1c, the field the convex pass reads (`FUN_140de3df0` line 475: `local_228[7]`): 15 u,
  1 u in the rim block. The parameter is gone; `borderHeight` / `rimBorderHeight` serve both. No effect on the outline (grader equal to 0.2 points),
  2 to 6 % fewer faces.
- *The depth bound is off* (`borderDepth` 1.5 -> 0 = none). It was ours, added for one stoop at the Hub bar, a zone whose shipped bake is stale. On the 8
  current zones the outline is nearer the shipped one without it, every zone, both directions (table below). The original's own guards (loop shrink
  0.75, corridor 4 / 6 u) are in `loopGuard` and take over: refused by the loop guard 68 -> 633 at 50,24.

**2. A top face the terrain cuts nowhere is one piece** (`Gen::topPieces`). A face not "above every terrain sample under its box" was clipped to each
terrain triangle under it and then to that triangle's line; where no line took anything off, the slices were still slices. Their corners on the grid lines
became corners of the top, fixed seam vertices of the ground, and fans after the tiles' six-corner split: 48 % of the top corners of 18,35 lay on a terrain
line, 69 % at 40,19. Now such a face stays whole. The kept area is the same (18,35: 307,963 -> 307,938 u2; 40,19: 1,607,634 -> 1,607,631).

**3. Needles turned** (`Gen::flipNeedles`, `Params::needleShape` 0.1). The vertex removal closes each hole by ear clipping, one hole at a time, so a
border with short edges ends as a fan of needles from one far corner, and a needle merges into no convex polygon: 422 of the 442 ground slivers of
50,24 (after 1-2) were triangles with exactly one wall edge. After the simplifier the diagonal of two ground triangles is turned where one is narrower
than sin = 0.1 and the other diagonal leaves both at least twice as wide, the quad is convex, both new triangles walkable and every sample under the two
within `heightError` of the new pair. No vertex moves, no border changes. Ground slivers 50,24 442 -> 297, 18,35 458 -> 359, 25,32 281 -> 195. It
cannot take a fan onto a concave chain (the quad is not convex there); that is the border's own detail, see change 4 and section 5.

**4. A tree's `navmesh cutter` is a box** (`kworld::CollisionLibrary::addFoliage`). Ours: a 12-sided disc of the cutter radius. The original: a carver box
of +-(radius x scale) on the world's x and z (kinspect `findings/navbake_static.md` C29 / C30, medium there). The shipped tiles settle it: of the 214
obstacle holes of 10 to 1000 u2 in the ground of 25,32, 137 are axis-aligned squares (13.16 x 13.17, 27.50 x 27.50, 22.68 x 22.68, 11.18 x 11.18 u ...),
162 of 332 at 50,24; ours had 1 and 8 four-cornered holes there, 212 and 249 with seven corners or more. Twelve corners per tree, each concave for the
ground and over nobody's limit, were the bulk of the short wall edges (50,24: wall edges of 1 to 3 u ours 965, shipped 129) and of the needles onto them.
The shapes are Projected (the bake's only; line of sight never sees them).

Outline against the shipped tiles (`knav_ground_vs_shipped`: our wall within 1 u of a shipped wall / the reverse, %):

| zone | base | 1 | 1-4 | faces base -> 1-4 (shipped) |
|---|---|---|---|---|
| 50,24 | 73.5 / 69.3 | 78.8 / 72.3 | 84.2 / 79.1 | 6625 -> 4025 (3875) |
| 10,41 | 68.7 / 72.4 | 75.6 / 77.4 | 83.6 / 89.0 | 5842 -> 3162 (2920) |
| 24,9 | 85.7 / 86.1 | 86.5 / 86.2 | 92.7 / 95.2 | 4169 -> 2460 (2241) |
| 18,9 | 87.0 / 85.3 | 89.0 / 86.3 | 93.1 / 93.2 | 3114 -> 1693 (1379) |
| 37,10 | 82.1 / 81.7 | 85.2 / 83.5 | 90.0 / 91.2 | 3212 -> 1791 (1860) |
| 34,13 | 80.1 / 81.6 | 82.5 / 82.8 | 87.2 / 89.9 | 6967 -> 4354 (3775) |
| 25,32 | 83.3 / 88.7 | 85.3 / 89.9 | 89.0 / 95.3 | 6060 -> 4080 (3076) |
| 37,30 | 84.2 / 91.1 | 86.2 / 92.4 | 86.3 / 92.4 | 2933 -> 2373 (1406) |

(The tool's window is the ground pass alone, so its face counts differ a little from the bake's.) Parts of change 1 on their own, 50,24 and 10,41:
building loop alone 74.0 / 69.8 and 69.3 / 73.0; depth bound alone 77.5 / 71.6 and 70.2 / 73.4; both 78.8 / 72.3 and 75.6 / 77.4.

**Tried and refused: a concave limit of 15 u2.** The settings constructor (`FUN_140de2fa0`) sets `maxConcaveBorderSimplifyArea` to 0.15 Havok, and
Havok areas are x 100 (the convex 1.0 = 100 u2 is measured, kenshi-ffmi.23), so 15 u2, not the 1.5 u2 that `rwh291` writes and we use. With 15 the
faces fall most (50,24 ground 6755 -> 4920 on its own), but the outline leaves the shipped one: with the four changes in, 50,24 reads 84.7 / 79.6 at
0.15 u2, 84.4 / 79.4 at 0.5, 84.2 / 79.1 at 1.5, 83.9 / 78.8 at 3, 83.6 / 78.5 at 5, 81.1 / 75.4 at 15, and the other seven zones the same way. The
shipped tiles fit 1.5 u2 or less. It stays 1.5; the unit is an oracle question (section 7).

Tests (worker lane, `tools/wtest.sh`, on the four changes): `knav_ground`, `knav_ground_features`, `knav_ground_objects`, `knav_ground_buildings`,
`knav_ground_tops`, `knav_dropin`, `knav_cutover`, `knav_native_tiles`. One fixture changed: the ore node's sample window in `knav_ground_objects` is 12 u,
not 15: at 15 it reached the corner of the carve box of a tree beside it (24.6 u square), 5 of 256 points; its validity row says so.

### The whole-world check on six regions, and two regressions it found

A private bake of the six regions (96 zones, 59 of them with a current shipped hash) holding the six zones above, with the four changes, read by
`knav_navcheck` beside the shared recipe-106 tree for the same zones (sums over the 96):

| | base | proposal | shipped |
|---|---|---|---|
| slivers (Detour polygons) | 67,272 | 42,157 | 6,615 |
| straight wall corners (ground, tops and interiors together) | 12,691 | 5,628 | 10,505 |
| Detour links (two per shared polygon edge: the polygon count's measure) | 1,147,261 | 850,904 | |
| fold pairs / fold area u2 | 21 / 9 | 12 / 6 | |
| open shared edges | 907 | 853 | |
| riser steps | 5,180 | 4,293 | |
| tile-line edges unlinked | 0 | 0 | |
| walkable area over shipped, current zones (all 59 within 10 % on both sides) | 1.0048 | 1.0035 | |
| interiors under 90 % covered (`int_off`) | 22 | 22 | |
| interiors not wholly joined to the ground (`int_cut`) | 24 | 26 | |
| interactables on an island (`use_island`) | 31 | 81 | |
| interactables out of reach where shipped reaches them (`use_off`) | 137 | 158 | |

Better in every mesh figure; worse in the routes section, and all of it in one town (zones 10,41 and 10,42, Spider Plains, by Last Stand): three
interiors lose their join to the zone's ground (reach 1.0 -> 0.0: 10,41 `580a4b` and `520a4b`, 10,42 `812e0a8b`) and 20 interactables of 10,41 go
with them; one more interactable at 25,34. Open shared edges rise by 1 or 2 in four zones (18,33 / 19,33 / 36,31 / 42,17) and fall in twenty. Traced:

- **`580a4b` (10,41, the yard at -97290, 45780): change 1.** In the base three strips of wall stand round the foot of this building's stair, and the
  yard between them joined the outer ground only through slits 1 to 2.4 u wide at the strips' ends. With the ground beside a wall on the terrain rule the
  convex pass takes the slits' corners (one cap of 92 u2, 5.9 u deep, at the stair's corner) and the yard, two ground faces and the stair, is an island.
  The corridor guard does not see it: it looks at a loop's own stretches only (`loopGuard`, marked UNSURE there), and a slit between two walls is
  between two loops. **In the shipped mesh there is no wall there at all**: the stair stands on open ground, one component (zone hash CURRENT; this
  interior's own hash is STALE). So the base was joined by an accident of 1 u slits through walls the original does not cut, and the first question is
  why those three strips cut our ground (a collision-shape or path-mode matter, not the simplifier's). Not fixed here. Until it is, change 1 can cut a
  yard off that hangs on a slit under the 4 u corridor minimum; a corridor guard across loops (the nearest border edge of any loop within
  `corridorMax`, never closing what is open) is the rule that would hold it, and is not written.
- **`520a4b` (10,41, the stair at -99805, 43127): change 2.** A step strip 26 u long and 0.3 u wide (top y 862.9 to 863.2) and the landing 0.87 u over
  it met along one line. In the base both were sliced at the terrain line z = 43128; the half from there to 43137 linked, the other half did not. Whole,
  the pair does not link at all, and four top faces (94 u2) with the doorway hang free. The matcher makes the candidate; I read `linkTops`' claim loop
  as the place it is lost (a stretch another candidate already claimed inside the piece drops the whole piece: `inside` -> `continue`), not verified.
  So the join hung on where a terrain line happened to cut the edge (the same finding as kenshi-k16.7.212's comment in that function). To verify:
  `knav_cutover 10,41` with `KNAV_SEAM_SPOT` at -99805,43127. The fix belongs in `linkTops` (split the piece round the claimed stretch), not in
  slicing tops again.
- `812e0a8b` (10,42) and the interactable at 25,34: not traced.

**So the proposal is not ready to merge as it stands.** Changes 3 and 4 showed no regression of their own (the three interiors are lost at changes 1
and 2; `812e0a8b` not attributed). The order I would take: change 4 (the tree box) first, alone: it has the largest effect on the outline, touches no
rule of the simplifier, and its evidence is the shipped tiles themselves; then change 1 with the cross-loop corridor guard and the yard's walls
explained; change 2 with the `linkTops` fix; change 3 last or not at all.

## 5. Not done: what still separates us from the shipped mesh

In the order of what they cost.

**5.1 Feature and foliage tops are never simplified.** The simplifier works on the ground's triangles only; a top is surfgen's faces, merged where
convex and planar, nothing more. In the original a rock is terrain material (-1), in the same mesh, and the one simplifier takes its loops by the terrain
block and re-triangulates its regions (`rwh291` stages 0xe-0x14). Zone 40,19: shipped 650 faces for the zone, ours 1700 ground + 2788 top after the
proposal, and of its 688 ground slivers after changes 1-2, 578 sat on a seam with a top. Zone 48,48, the world's worst by slivers: 9165 ground + 22,436
top faces against shipped 5043. This is the first thing to file. By rule it means the tops of features and foliage go through the same vertex removal as
the ground (inner vertices by the 15 u sample rule, their outline by the border rule), which needs `Gen::evaluate` to work on a surface that is not one
height per xz; building tops stay as they are.

**5.2 The seam keeps every cut point.** A ground vertex that a top piece uses is fixed (`fixSeams`); one on a top's edge under no top corner goes only
when it is within 1e-3 u of its chord in xz **and 0.01 u in height** (`buildingTol`). At 18,35, summed over the five windows: 7,659 fixed seam vertices,
5,251 of them straight and 5,254 with an edge under 3 u; 3,995 held to the line, 2,938 straight. Change 2 removes the ones the slicing made; what is left is the
cut's chain where pieces a few hundredths apart cross a top's edge (kenshi-k16.7.310's "five within 0.13 u"). Two rules would take most: the height
limit of a held seam vertex as wide as the join allows (the links' own step, not 0.01 u), and fixing only the vertices where the merged top's outline
turns, which needs the tops merged before `fixSeams` rather than in `finish`. Not tried: `knav_cutover` asserts the share of joins on shared vertices and
I did not want to move it in a review.

**5.3 The tile converter turns straight corners into polygons.** A Detour polygon has six corners, and a corner on a straight edge takes one; the
lattice pass adds a corner wherever an edge crosses a tile line (25,32: 671 straight corners before it, 5,720 after, on 25,938). That is needed (the
neighbour across a T-junction must find a vertex), but it makes the count of straight corners in the generator's output the lever: 18,35 ground 2,366
before the proposal, 1,707 after, shipped 175. Most of the 1,700 are seam points (5.2) and interior T-junctions of the convex merge.

**5.4 The rim keeps every sample** (`fixWholeRim`): 129 per side, about 500 straight corners a zone. The original takes the rim by its finer block (10 u2
/ 1 u, `rwh335`); the shipped ground of 18,35 has 403 corners on the zone box, 31 of them straight, ours 768 and 342. Ours is by design (two windows must
agree on the rim, kenshi-k16.7.188); a rule that both windows can compute from the shared samples alone (the rim's own Douglas-Peucker is one) would
take them. Low gain per zone, every zone.

**5.5 The merge is strictly convex.** `Gen::finish` refuses a union that is concave by 1e-9; the original's merge has a `nonconvexityThreshold` (0.1,
`rwh337`, "not fully read"). A fan onto a chain that bends by a hundredth cannot merge. Detour needs convex polygons, so this is not free to loosen; it
is listed because it is one of the two places (with 5.2) where a 1e-3 or tighter tolerance decides the face count.

**5.6 The inner terrain.** With the border equal, 25,32 still has 3967 ground faces against 3076: ours is a vertex decimation under a 15 u sample bound
and a greedy longest-edge-first convex merge; the original fits planar regions and re-triangulates them. Not looked at further; the earlier reviews
(2026-11-26 terrain-first, straighten part 2) cover it.

## 6. Other things seen

- `rwh337` Q1 ("the cut is whole-triangle, a port must cut per triangle") is superseded by `rwh343` (each triangle is cut along its intersections first)
  but still reads as current; anyone starting from it will draw the wrong conclusion about slivers.
- `Gen::classifyBorder` now only counts. If change 1 is taken, `bld_`, `buildingAt` and the two `Stats` fields can go in the same item.
- `knav_navcheck`: a ground / top / interior split of `slivers` and `straight` on the shipped side needs only the face data it already loads; on our
  side the cache does not store which polygons are tops (the doc says so). Until it does, the generator-side census here is the measure for this bug.
- The shipped holes that are not squares at 37,30 and 40,19 are rocks; their outlines there are as rough as ours. The squares are trees only.

## 7. Unsure, each with how to settle it

- **`maxConcaveBorderSimplifyArea` 0.15 Havok: 1.5 or 15 u2?** The decompile says 0.15 and the area list is the one the convex pass uses; the tiles fit
  1.5 or less. Oracle: break in `FUN_140de5740` at the compare (decompile line 317, `fVar31 < *(float *)(local_2c8 + 4)`) during a zone regenerate and
  read both operands for a few loops.
- **Is the ground beside a wall a terrain loop in the exe?** Read, not watched: the loop's two materials (`FUN_140de1680`, not read line by line) and
  the override index `FUN_140dda540` returns for such a loop. The tiles agree with the reading.
- **The tree box's size.** C29 / C30 give radius x scale as the half side; I did not match one shipped square to its instance. Check: one tree of 25,32
  (a 13.16 u square at -28257.6, 2242.4) against its FOLIAGE_MESH `navmesh cutter` and scale.
- **The depth bound and the Hub bar's stoop.** The bound was added for a passage that two 3 u cuts narrowed from 14 u to 8. Off, the original's
  corridor guard (4 / 6 u) is what protects a passage. `knav_ground_buildings` (Hub bar 4933: the entrance reaches the ground) passes; the user's basic
  look should pass that door again.
- **Change 3 is ours.** The original has no such pass (it re-triangulates regions instead). It moves no outline and no vertex; if the lead wants the
  proposal minimal it is the one to leave out (cost: the slivers quoted there).
- The whole-world figures were measured on six regions only (section 4's table); the world run is the lead's, and the routes section of the check is
  where to look first (the two regressions above were both found there, neither by a named test).
- **Why do three wall strips cut our ground at -97300..-97250, 45740..45800 (zone 10,41) where the shipped ground is open?** Place: the foot of the
  stair of interior `580a4b`. Look: a strip 6 u wide and two 2 u wide, round a yard. Evidence: `knav_bake --dump-faces` there against
  `knav_hkt_dump mesh 10 41` (one component, no hole). Not looked into: which building's parts they are and their path mode.
