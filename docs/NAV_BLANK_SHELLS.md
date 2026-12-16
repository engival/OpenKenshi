# Blank-shell world navmesh, made building nav, runtime furniture cut

Design (kenshi-ffmi.145, 2026-12-14). Not built. Where the bake is today: `formats/NAVMESH_CACHE.md`; generator:
`NAVMESH_GENERATOR.md`; ground: kenshi-ffmi.144 (helper/nav-v2).

## Contents

1. Decision
2. Why
3. The parts
4. The runtime furniture cut
5. Measured cost
6. Open points the decision leaves
7. Order of work

## 1. Decision

User 2026-12-14, verbatim:

- "world navmesh is blank buildings only"
- "We no longer rely on "simplification". That started because ground mesh was lumpy. You solved that with the new
  ground mesh."
- "Simplify also worked on the messy interriors of buildings. You solved that with stormhouse generator. We need to do the
  same with ALL BUILDINGS, so no simplification is required anywhere."
- "On game load, the runtime cuts out furniture. It's just poking holes, and doesn't need to simplify."
- On the cutter: "I don't think you need to re-tile, do you? Just make a tile-aware cutter. The input mesh is already tiled."

## 2. Why

- **Wrong furniture in the bake.** The Storm House at -25280, -86163 (756-rebirth-INGAME) is baked with the zone file's
  'Hydroponic' layout. The user's game shows a bar there (kenshi-k16.7.660). Town population rewrites layouts from the
  assigned template's `layout interior` (kinspect rwh316, rwh327). Our `applyTownTemplates` (kworld/townpopulate.cpp)
  applies only the ruin state. Furniture comes from the game state, not the world files. A bake made before the save is
  read cannot know it.
- **The original works this way.** kinspect `findings/navbuild/README.md`, summed up in NAVMESH_CACHE.md "Runtime mesh":
  - furniture (path mode 1) is an Interior job only, and the zone's hash ignores furniture;
  - saves hold no navmesh: on load, a hash mismatch rebakes the zone and its interiors;
  - the Interior job reads furniture with a PhysX overlap when it runs, and often bakes unfurnished (rwh380).
- **Simplification goes.**
  - The ground: the contour ground (kenshi-ffmi.144) is the heightmap's walkable part as convex polygons on the nav tile
    squares, with no ground simplifier.
  - The buildings: surfgen still simplifies each region's outline (`c2::SimplifyPaths(r, 1.5)`, surfgen.cpp) and runs its
    narrow stage. A made navmesh per building (the Storm House, kenshi-ffmi.140) has no inferred geometry to clean up.
  - With both in place nothing needs simplifying. The furniture cut only removes area.

## 3. The parts

1. **World bake: shells only.**
   - A placement enters as its building's parts and its made nav, with no layout children. The bake stops reading
     interiors.level and town layouts.
   - Shell key = building type + destroyed. layout_census.py over the world, 2026-12-14:
     - 1422 interior placements, 42 types;
     - **62 shell keys**, against 178 layout keys.
   - The cache key (NAVHASH) drops the furniture part.
2. **Ground: the contour ground**, kenshi-ffmi.144, as is.
3. **Buildings: a made nav per shell.**
   - The Storm House is the model: made polygons, an interior volume and base solids as code clips (kenshi-ffmi.140, .141).
   - kenshi-k16.7.662 proposes one per type from the data, by the user's block rules; the user reviews and redraws misfits.
   - kenshi-k16.7.657 wires a MadeNav into the bake. MadeNav polygons replace surfgen's pieces. Base solids cut the ground.
   - When every shell has one, surfgen's building path and its simplify and narrow stages go. Until then, a shell without
     one falls back to surfgen.
4. **Runtime: furniture cut** (section 4), at load and on every furniture change.

## 4. The runtime furniture cut

It works on the loaded Detour tiles. Nothing is re-tiled.

- **Input.** The baked tile is the converter's finished output (`knav/native_tiles.cpp`): convex polygons of up to 6
  corners on the 1/1024 lattice, with neighbour links, detail triangles and a BV tree.
- **Per furniture piece:**
  1. Find the polygons under its footprint through the tile's BV tree (as `dtNavMeshQuery::queryPolygons`), within the
     piece's height band.
  2. Subtract the footprint from each touched polygon (Clipper2). Split what remains into convex pieces of at most 6
     corners, reusing the converter's `earClip` / `mergePieces`. New corners go on the lattice.
  3. Each piece copies its source polygon's flags, area, door key and floor label. Detail triangles for a new piece take
     their heights from the source polygon's detail mesh.
- **Per tile:**
  - Rewire the internal neighbours and rebuild the BV tree.
  - Then `removeTile` / `addTile`. Detour reconnects the border links on add, matching segments, so a piece across a tile
    line is cut in both tiles.
- **Footprint.** It has to be the current rule's (NAVMESH_CACHE.md "Interior furniture"), so a cut tile equals what a full
  furnished bake would make:
  - OBSTACLE within the piece's own height band;
  - seats, `is node` markers and lamps not cut.
- **Cache key.** It is the tile, not the building: a 256 u tile can hold ground and parts of several interiors. A furnished
  tile = the blank tile minus every piece on it. Subtraction does not depend on order, so the key is the blank tile's hash
  plus the sorted furniture hashes on it. At the cost below a cache may not be needed at all.
- **On a change** (furniture placed or removed, a building built, destroyed or removed): reload that tile from the blank
  cache and cut again.

## 5. Measured cost

Timers on dev around the two cuts that run on the finished mesh today, at knav_cutover's zones (2026-12-14):

| zone | mesh faces | door cut | floor-label cut |
|---|---|---|---|
| Heft 46,16 | 7.5k | 19 doors, 350 ms | 289 parts, 25 ms |
| Hub 20,32 | 21.6k | 3 doors, 673 ms | 162 parts, 70 ms |
| Hub east 20,33 | 21.7k | 2 doors, 179 ms | 158 parts, 65 ms |
| Hub bar 21,31 | 12.0k | 1 door, 46 ms | 143 parts, 27 ms |
| 18,35 | 25.1k | 12 doors, 877 ms | 89 parts, 14 ms |

- **Floor-label cut:** 0.1 to 0.4 ms per part, mostly the scan of the whole zone mesh. It is the closest analog: box
  parts, links carried by mesh_edit.
- **Door cut:** 18 to 225 ms per door. It copies the whole zone mesh for each of up to 8 trial rounds, so it grows with the
  zone, not the cut. A furniture cut must not be built that way.
- **The tile cutter**, estimated: a piece touches a handful of polygons of at most 6 corners, so microseconds per piece and
  about 1 ms per building. 600 furnished buildings come to well under a second at load.
- **UNSURE:** the estimate is from analogs. The furniture count per building is not counted world-wide (the Hub: 465
  pieces, 114 with collision, 23 buildings). The first build of the cutter must time it at the Hub.

## 6. Open points the decision leaves

1. **Ruined shells.** The 62 shell keys are types × intact / destroyed. kenshi-k16.7.662 lists types. A destroyed shell has
   its own geometry and needs its own made nav (or the proposer run on the ruin's parts).
2. **Walkable buildings without an interior.** Walls, gates, bridges and walkways (path mode 3, no interior mask) go through
   surfgen today and are outside the census and kenshi-k16.7.662. "No simplification anywhere" needs made nav for them too
   (the made-wall work, helper/made-wall). UNSURE: how many types.
3. **Buildings that change at runtime are not hole-poking.** A player building placed, a building destroyed into a ruin, a
   removal: the shell itself is inserted or swapped. That needs a runtime shell insert:
   - cut the ground with the base solids;
   - add the made polygons;
   - link them at the doorway.

   The original does this as a Partial job at Confirm, 16 ms (findings/navbuild/README.md). NavWorld's rebuild covers it
   today with the generator.
4. **The game-start layout.** A loaded save names its furniture, so the cut takes the layout from the save. A new game takes
   it from town population. `applyTownTemplates` must apply the template's `layout interior`, and at World's End it has to
   match the game (bar, not hydroponics, kenshi-k16.7.660). A separate fix in kworld.
5. **Connectivity after a cut.** A piece can close a passage. Island ids, the coarse cluster graph (knav_coarse) and the
   town gate flood fill must refresh for the cut tiles (the original reruns the flood fill).
6. **Walkable furniture.** A layout child with path mode 3 (WALKABLE) would add surface, which a hole cut cannot. UNSURE
   whether any exist; layout_census.py can count them. If some do, they belong in the shell's made nav, or the runtime
   needs an add as well as a cut.
7. **Furniture at a doorway.** A piece over a door polygon or a doorway link edge would cut a face the door code made whole
   on purpose. Rule to decide: skip the piece there, or cut the door polygon.
8. **Player-placed furniture.** Not supported yet (buildings.cpp refuses furniture sites). When it is, it goes through the
   same cutter.
9. **Tests.** The world bake's validation (navcheck, the CHECK validation) then checks blank shells. knav_furniture and
   knav_storm_house's furniture samples move to the runtime path (load, cut, check).

## 6a. The tile cutter as built (kenshi-k16.7.664, 2026-12-14)

`knav/furniture_cut.{hpp,cpp}`; test `knav_furniture_cut` (five zones: a blank bake, `AreaGatherer::omitLayoutChildren(true)`, cut with the
`layoutChildShapes` of the furnished bake's buildings, against the furnished bake). Not wired into server load; no recipe change.

- **How.** Decode the tile blob (integer lattice), BV query per piece, `surfgen::Obstruction` footprints per touched polygon (surfgen's own cut
  rule), convex half-plane subtraction on the lattice, T-junction repair, merge, split of anything over 6 corners, relink by reversed edge then by
  overlap, `dtCreateNavMeshData`, `NavMesh::replaceTiles`. A tile with an off-mesh link, extra detail vertices or a non-lattice vertex is refused
  (left as it was); none was in the five zones.
- **Deviations from section 4.** D1 and D3 are gone (round 3, kenshi-k16.7.675 part 1): per touched polygon one Clipper64 union of the footprints and one
  difference against the polygon, `clipper2::Triangulate` of the result (holes included), the triangles merged back into convex pieces of at most six corners
  (`mergeAll`). D2: corners go on the tile's own lattice, 1/64 u in x/z and 1/8 u in y (Detour's u16 vertices), not 1/1024. A triangle edge on an edge of the
  source polygon (within 1.5 cells) keeps that edge's neighbour or portal. D4: the 2 u walkway rule of k16.7.657 round 4 has not landed; not applied.
- **6.5 (connectivity).** `PolyComponents` is rebuilt from the cut mesh; `CoarseGraph::update` over `cutFurnitureMesh`'s tiles equals a rebuild in all
  five zones (asserted). No "town gate flood fill" exists in the tree (`bindGates` only binds gates to towns), so there is nothing to refresh.
- **6.6 (walkable furniture).** `tools/layout_census.py --walkable`: **770** layout children with path mode 3 in 192 placements, 7 types (Interior
  Wall: Metal 400, Support Beam 1 184, Beam 2 111, Beam 3 50, Hydroponic Vegetables 15, Throne Platform 5, Hydroponic Hemp 5). An add path is not built.
- **6.7 (doors).** A footprint over a door polygon, or touching an edge to the other mesh or a door polygon, is skipped. Pieces skipped: Heft 1 of 981,
  Hub 0 of 95, Hub east 0 of 68, Hub bar 0 of 59, 18,35 5 of 410. Not counted world-wide (that needs every zone's layouts gathered).
- **Cost** (dev VM, one thread, test log): Hub 20,32 0.9 ms per building (0.04 ms per piece, 0.9 ms per tile); Hub east 2.4 ms per building (0.1 per
  piece, 1.8 per tile); Heft 5.1 ms per building (0.14 per piece, 3.6 per tile; 26 buildings, 981 pieces); 18,35 18 ms per building. The estimate of
  1 ms per building holds at the Hub; it is 5 to 18 x off in the furniture-heavy Heft and 18,35. Without D3 it was 25 to 2800 ms per building.
- **Result against the furnished bake.** Walkable area +0.17% (Heft), +0.006% (Hub), +0.017%, +0.006%, +0.149%. No polygon over 6 corners. The cut makes
  more polygons (Hub 7943 furnished, 8496 cut; Hub bar 4948, 5385; zone 18,35 8149, 18322 before the footprint consolidation; Heft not re-read after it) because it does not merge across footprints. The islands are **not** the same (below).
- **Criterion (round 2, helper's call on kenshi-k16.7.674).** Island counts are printed, not asserted (the furnished bake's narrow / minimum-island / prune
  stages are not ported; `PolyComponents` of the cut mesh keeps closed-off pockets out of routes, and body-width gaps are the navigator's
  `clearanceCorridor`). Asserted instead: per building, the area reachable from its doors (polygons in the zone's main component, clipped to the hull of
  the building's furniture) within 1 % of the furnished bake; per zone, the main component's area within 1 %. The test also names the islands the blank
  bake already has before any cut (place; inside a building box or not): the shell's job (kenshi-k16.7.669 / 657), no fix here.
- **Relink bug found (round 3).** The fallback edge match joined edges only within 1.5 u of height; the mesh's climb is 5 u (the converter's own match).
  Stair steps next to a cut polygon lost their link and whole upper floors dropped out of the main component (Heft 9, 18,35 21 and 25). Fixed (5 u).
- **Measure (round 3).** Per building: interior-flag polygons in the building's collision bounds, clipped to them, in the zone's main component. Result:
  main component Heft +0.11 %, Hub +0.007 %, Hub east 0, Hub bar +0.007 %, 18,35 +0.11 % (all within 1 %). Per building the cut is +1.4..+15.6 % over the
  furnished bake (uncut blank +11..+62 %); Heft 5412 lost reach in round 3 (-39 %) and is fixed in round 4 (see below). The 1 % per-building assert fails in nearly every building; not loosened. The extra area is floor: furnished bake removes it by
  the narrow / prune stages and clearance the runtime cut does not do.
- **Heft 5412 (round 4).** Cause: the same relink fallback measured its side tolerance (1.5) in lattice cells (1/64 u = 0.023 u) where the converter's reach is
  2 u. A shared edge whose two sides are 0.05..0.13 u apart (blank poly 44 / 41 at x 68379.5 z -72225: ends 68379.5 vs .45, 68394.86 vs .83) was
  retriangulated on one side, no longer matched by key and dropped by the fallback: a landing link, not a floor change. Now 2 u / cs. 5412: -39 % -> +4.6 %.
  After the fix every building is +1.4..+15.6 % over the furnished bake (none loses reach); per building the cut figures: Heft 286 +11.7, 2905 +2.0, 2907 +15.6,
  3 +5.6, 357 +3.3, 7 +2.9, 9 +5.5, 16928 +5.7, 5400 +6.0, 5402 +5.6, 5404 +12.8, 5412 +4.6, 5414 +5.3, 5416 +3.0, 5418 +3.2; Hub 24 +1.6, 4933 +4.5; Hub bar 402 +3.8;
  18,35 11 +3.5, 13 +2.1, 15 +1.7, 17 +1.4, 21 +1.4, 210 +3.1, 25 +1.4, 27 +5.2, 29 +1.9. Main components: Heft +0.155 %, Hub +0.007, Hub bar +0.007, 18,35 +0.113.
- **Bound (round 5, helper call kenshi-k16.7.678).** Lost reach is the defect, extra floor is by design. Asserted per building: cut reach >= furnished - 1 %
  (what Heft 5412 was: a lost link). The extra over the furnished bake (+1.4..+15.6 %) is floor the furnished bake drops by its narrow / prune / clearance
  stages, which the runtime cut does not port (the runtime has PolyComponents for pockets and clearanceCorridor for body-width gaps); printed, with a +25 % guard
  against a whole piece left uncut. Also asserted: a point inside each footprint the cutter took has no cut-mesh polygon over it, for every shape
  (round 6: the point is the pole of the shape's xz silhouette, and "over" means surfgen's cut rule, asked at that polygon's height, takes a footprint
  around the point; a shape too tall or low for that height is no obstruction there). Zone main component within 1 % as before.
- **Footprint-point check, the 4 tall shapes (kenshi-k16.7.675).** The vertex mean of a hollow or non-convex shape lay in a gap, and a polygon at another
  floor under a tall shape is no cut target; with the pole and surfgen's rule 1 of ~1500 points was still over a polygon (Heft, tile 838,300, shape y
  1578.5..1593.4, 8 corners). Cause: `Clipper2Lib::Triangulate` of the difference bridged a hole that touched the outline (triangle areas over the region's
  area). `cutRing` now compares the triangle area with the region's and, on a mismatch, grows the footprints by one lattice cell (1/64 u) so the hole becomes
  a notch, then (last resort) splits the region in two along its longer box side. The seam of that split loses links (18,35 building 11 -5.5 %), so it is
  not the normal path. All five zones pass, every shape asserted.
- **World cut (kenshi-k16.7.675, `knav_world_cut`, dev tool).** Blank-bakes every zone with a layout building (191 zones, 703 placements with
  furniture, 23404 obstacle pieces; the other placements have none), then times `cutFurnitureMesh` over every zone on a thread pool (blank bakes untimed).
  Numbers in the report of kenshi-k16.7.675; run it through the heavy lane (`tools/wheavy.sh cpp/build/knav_world_cut 4`; phase 1 takes ~10 min).
- **Cost (round 3, test log, one thread).** Heft 2.2 ms per building (0.058 ms per piece, 1.5 ms per tile); Hub 1.4 ms per building; Hub east 2.0; Hub bar
  0.6; 18,35 5.1 ms per building (0.11 per piece). The Hub estimate of 1 ms per building holds within 1.4 x. World timing is kenshi-k16.7.675 part 2.
- **D4 (2 u walkway rule).** kenshi-k16.7.657 is not on dev/ksim yet (only its prerequisites); not applied.

## 7. Order of work

1. The contour ground merged (kenshi-ffmi.144).
2. Made nav per shell: kenshi-k16.7.662 proposer, user review, kenshi-k16.7.657 wiring. Covers ruins (6.1) and
   walkable non-interior buildings (6.2).
3. The tile cutter, timed at the Hub; its footprint rule (6.7) and connectivity refresh (6.5).
4. The world bake without layout children; NAVHASH without furniture; the furniture tests moved (6.9).
5. Town population applies the layout (6.4).
6. Runtime shell insert for changes (6.3).
7. surfgen's building path removed once no shell falls back to it.
