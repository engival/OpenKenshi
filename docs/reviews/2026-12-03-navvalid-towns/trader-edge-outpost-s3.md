# Trader's Edge, Outpost s-III: why the barracks is cut off (kenshi-k16.7.473)

Diagnosis only (no navgen or bake change). Recipe 137 tree, zone 42,22 (`zone_42_22_a277b8bb4e95d6c0.knav`), shipped tile via `knav_draw --native`.
Tools: `knav_draw --mesh --components / --native / --height`, `knav_doordiff --near`, `knav_navroutes` (`KNAV_ROUTE_POINTS=1`),
`knav_navvalid`, `knav_ground_vs_shipped`; a scratch dump of the shipped face list and a heightmap slope table (not committed).

## Place

`tools/name_site.py 48658 -43258`: Heng region, 0.9 k W of Trader's Edge (49563,-43045), zone 42,22. The point in unexplained.md B
(48658,-43258) is the building's **origin**, not the door. Building 42,22/3057-rebirth-INGAME = Outpost s-III, a round barracks about 110 u across.
Its door key `4276045153515105255` (8 polygons, box x 48724..48748, z -43216..-43191, y 1332) is on the south-east of the ring: the door point the
validator uses is (48735.7, 1332.4, -43203.8).

## What the 367-polygon set is

Not just the interior. In `--components` the set is the ground floor (y about 1330), the circular apron round the barracks (y 1320..1335)
and a lobe running south-east from it to z -43092 / -43056. The door is joined to the ring in ours (the door strip is intact, as in the
shipped tile). The whole set is cut off from the town ground, not only the door.

## The missing link

The shipped tile joins the apron to the terrain slope that climbs to the town, with ground faces (data -1) lying on the heightmap:

- f1512 (48744,1320.4,-43092) (48780,1351.5,-43056) (48815.9,1335.6,-43092): its edge at z -43092 is the apron's edge,
- f2327 (48780,1359.5,-43020) (48815.9,1388.9,-42876) (48887.9,1326.4,-43019.9) (48815.9,1335.6,-43092) (48780,1351.5,-43056),
- f1437 / f1436 / f1435 (x 48744..48780, z -43056..-42948, y 1342..1376), then on to the town.

Ours has the apron down to z -43092 (x 48762..48834; polygons p18/p19 of tile 766,407, border `|`) and the slope from z about -43015 on, and **nothing in
the band between** (about x 48744..48830, z -43092..-43020, roughly 80 x 70 u): `knav_draw --mesh ... --y 1290 1420 --height` against `--native`,
box 48600 -43200 49000 -42700. Ours has no ground route over it.

Regression case (ours today, body 4: no route either way, ends in the wrong place):

    zone 42,22, (48790, 1325, -43130) -> (48800, 1362.7, -43010), 120 u apart, expect route
    both directions: the apron -> slope plan goes 751 u round by the wall top at (48796,1439.5,-43087.6) and stops 23 u short;
    slope -> apron: "out of search nodes".
    The validator's own pair: town point (49563, 1378.6, -43045) -> door (48735.7, 1332.4, -43203.8): none (any radius).

## The generator step (partly pinned)

The ground step, not the door or the building: the band is terrain ground in the shipped tile on every vertex (all native vertices
lie on the 36 u heightmap lattice and match `terrainHeight`). Two facts from the heightmap (36 u cells, max slope of the cell's two triangles):

- the cell x 48744..48780, z -43092..-43056 (the cell under f1512) holds a triangle of **42 deg**; its neighbours x 48708 are 46 and 56 deg. Our ground
  step keeps triangles up to 40 deg (`slopeDeg`, `slopeRefine` keeps the parts under the limit). The shipped faces keep these cells whole, so the original's
  test is not "every grid triangle at most 40" (UNSURE what it measures: the face, a mean normal, or a looser limit).
- but the cell next to it (x 48780..48816, z -43092..-43056: 37 deg, and the cells above it 21, 21, 16 deg) is under 40 deg on both
  triangles and is **still missing in ours**. So the slope test alone does not explain the gap; something else removes walkable ground
  there: the only cutter within 40 u is the building 42,22/2891-rebirth-INGAME (a wall piece with a walkable top; its top fan holds the vertex
  (48780.8, 1438.9, -43091.2) over the gap; `KNAV_CUTTERS="48800 -43055 40"`), and dropping it (`KNAV_SKIP="48800 -43055 40 -1"`) changes the zone from 4537 to 4067 faces.
  Not yet shown: which of cut / trim / simplify / prune removes the cells (the viewer's `onStage` snapshots would show it; `KNAV_FACES` of the tool printed nothing here).

A side effect worth knowing: with the band gone the planner's way from the apron to the town is a link from the apron's edge up to the wall top (y 1439, 119 u
higher, at the lid vertex above), then along the wall tops: the path corners of `KNAV_ROUTE_POINTS` start at (48780.8,1439.0,-43091.2). A real
stair would never be that. This one-vertex contact is also why the reverse search (the town, 49973 polygons, to the door) exhausts the node cap at
radius 0 and says "closed short" at radius 4 (a point contact has no clearance): the planner's "out of search nodes" is the cap, as unexplained.md B said.

## Outpost s-IV at Heft: not the same defect

`outpost_s4_f0_to_f2` / `f2_to_f0` (zone 46,16, floor 0 y 1203.5 to floor 2 y 1246.4) pass in both directions on this tree: a spiral stair of 16 corners
(1203.5 -> 1205.4 -> 1216.9 -> 1240.5 -> 1246). s-IV is a tower whose floors join by a stair inside the building; s-III's trouble is the ground
outside: the building and its apron are an island from the town (its interior is fine). So the s-IV stair is no model for the missing link here.

## Other Outpost s-III placements

44 placements in 33 towns of the generated town table (`tools/nav_towns.py`; not-in-town placements are not in it). `knav_navvalid` on those towns: a "no route"
failure that involves an Outpost s-III door occurs only at **Trader's Edge 42,22/3057** (4 door_to_door + 1 gate_out_reaches_door). Slave Farm 45,25/10 (an
Outpost s-III) appears only as the source of the Old Storm House door pair (45,25/6, the narrow door of unexplained.md B), not as an island. The rest are sealing rows
("reaches", enclosed towns), a different cause. So the island is a one-off of this site's terrain (a 36 u slope band under a wall lid), not of the building type.

## Unsure

- Which ground stage drops the cells x 48780..48816, z -43092..-43020 (below the 40 deg limit): check with the viewer's stage snapshots (`onStage`) on zone 42,22.
- What the original's slope test measures (a 42 deg triangle kept whole): ask the oracle (a decompile question on the navbake slope test, C42).
- Whether the wall-lid cutter 2891 (huge box, y 1202..1485) takes part: it is the only cutter in range; drop-test shows it matters to the zone but not the band alone.

## Stage finding (kenshi-k16.7.495, diagnose only, recipe 148 code)

Probe: `KNAV_STAGE_BOX="48744 -43092 48830 -43020"` (new, `knav_ground_vs_shipped`; `KNAV_STAGE_LIST=1` lists the polygons) prints per `onStage` snapshot the
area of the live polygons whose centroid is in the box. Zone 42,22 baked fresh from the branch (not the shared tree), with and without the lid.

| stage | with lid 2891 | lid dropped (`KNAV_SKIP="48800 -43055 40 0"`) |
|---|---|---|
| grid | 6480 | 6480 |
| slope | 1458 dropped | 1458 dropped |
| cut | **430** | 4860 |
| trim / simplify / retrim | 430 -> 162 | 4860 -> 7128 (box merges) |

- The band is still missing at the current code (final 2 polygons, 172 u2 of 6192). **The cut stage removes it.** The slope test takes only 1458 u2 (the 42 deg
  cells, 2.25 cell triangles); trim, simplify and prune take nothing of note. With the lid dropped the cut keeps 4860 and the zone has 4067 faces (4537 with it).
- **Wall lid 42,22/2891 takes part, and it is the whole cause**: dropping only its first cutter (the 16 triangle one, `top 1`, y 1202..1485, x 48270..49520: a
  sheet at y 1439..1446 over the band, no body under it; ground there is y 1320..1390) restores the band.
- **Mechanism: the odd-hit closure in `cutterDrops` (the non-top, non-projected branch, "a shell open at the bottom", k16.7.358).** One lone sheet over the ground
  is one hit (odd), the closure adds -1e300 as the first hit, so the span (-inf, lid] counts as solid and the ground under it goes at any height (here 90..120 u,
  characterHeight is 18). Check: a local build with the closure off for the zone (`KNAV_NOODD`, patch reverted, not committed) leaves cut at 4860 and
  pruned at 10 u2; zone 4887 faces. The tops stage is not the cutter (its pieces at y 1440 are more than 18 u over the ground).
- Not the generator fix (none made). Candidate for ksim / the helper: the closure should need the sheet to belong to a closed or solid shape (`s.solid || s.closed`),
  or cap the span at the ground + some reach; the k16.7.358 comment names the case it was added for (rebirth compound bodies, boxes -50..+130 u around the ground,
  426k u2 of 10,41). Check any change against 10,41 and the 4537 -> 4887 face change of 42,22 (the lid is not the only open sheet in the zone).
- Regression pair (48790,1325,-43130) -> (48800,1362.7,-43010) kept as in the report above; not re-run (needs the changed generator).
