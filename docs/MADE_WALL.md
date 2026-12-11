# Made wall: a town wall is one generated wall, not N placed blocks

Beads kenshi-ffmi.83 (trial), kenshi-ffmi.88 (interior cull), kenshi-ffmi.89 (survey), kenshi-ffmi.90 (this doc and the port), written
by ksim-helper 2026-12-09 from the trials with the user and the kenshi-lab session. State: **built in `cpp/` on branch
`helper/made-wall`: generator, sites for every walled town, the bake. Looked at by the user at four towns only. Not built: the
drawn wall in the client, turret seats in the sim.** What is fact, what the user decided and what is open is marked per section.

User 2026-12-09: "I'll leave you to the work in getting this merged to master... including the writeup and dispatch for 'client' to
work on its end. - Using the new generated mesh - Fixing building interriors against intrusion. You'll have to tell ksim that it's
going to have to merge all this stuff asap for client to even be able to work on it."

## The short form

The game builds a town wall from rigid blocks (Wall, Short, Connector, Wedge) placed end to end. Each block has its own pitch and
its own collision, so the tops do not meet: the walkable top breaks at the joints, connectors leave slots, and most of a wall top
was never reachable in the original. We stop baking those blocks. From the placed blocks we derive **one line per wall** and
generate along it:

| output | what | who uses it |
|---|---|---|
| walkway | a strip of quads (inner edge, outer edge per station) plus balcony floor patches | the navmesh bake takes it **as it is** as the wall's only walkable top |
| collision | 8-corner boxes: the body from face to face down into the ground, a knee-high parapet on the outer edge; on a sculpted wall also bastions, pillars, balcony floors | the bake (solids that remove ground, no top of their own), the client (picking, camera), arrows and bodies |
| drawn wall | one mesh per wall, laid out from the parts of the game's own longest block | the client, in place of the placed blocks |
| mounts | turrets, turret nodes, light mounts at their place on the made wall | sim (where a turret stands, where one may be built), client |

The placed **wall, connector and wedge** blocks of a made wall leave the bake and the scene whole. **Ramps, gates, towers, turrets
and fences stay as the game placed them**; ramps join the strip by their own top.

The second rule, found on the way and independent of walls: **nothing from outside exists inside a building's interior space.**

## Decisions (the user's)

- 2026-12-08: a town wall is one wall along a line; drift from the original is fine, "the wall never matches the game and need
  not". No Kenshi connector or end piece is ever used: they are what broke the navmesh.
- 2026-12-08: the bake skips its normal rules for a generated wall: the strip is the walkable surface as it is.
- 2026-12-08: "skip the game's shipped collision": the made wall's collision is its own. "The collision is the same shape you've
  been working with: the outer and inner walls, flattened at floor level, extended down into the ground. The 'paraphet' is maybe a
  tiny little extra that covers 'knee height' along the outer wall... and I would make it even with the first mesh, so you don't
  create any weird overhangs that navgen needs to deal with."
- 2026-12-08: a turret never moves for the wall's sake (posts move); ramps and turrets keep their height; the number of light
  mounts stays the game's. **Turrets replaced 2026-12-11:** "We accepted that turrets will NOT match 1:1 with the original
  spots": the turret follows the wall, never the wall the turret (`WALL_GATE_ENDS.md` step 2). Makeshift Wall (level 1) and Swamp Fence are fences, not walkable: not rebuilt, left as placed.
- 2026-12-08: a wall end that stops at a house is run on into the house by the smallest turn that takes its whole end face in,
  never across a door.
- 2026-12-08, interiors: "Any outside building that tries to exist inside 'interrior space', should get chopped up and culled. No
  navmesh, no art."
- 2026-12-08, on the changed game rules: "We've altered the rules of the game. Because of their original design, a lot of those
  wall spots were unreachable. They were half decorative. Now, nearly our entire wall has a walkable lane". Accepted: "Should be
  fine."
- 2026-12-08, Heft: the gate tower top that became walkable (it links to the walkway) stays: "Leave it be. We don't need more
  bespoke rules layered on it." The level 3 rock breaks at Okran's Shield stay as they are: "The important thing is that the in-town
  and out-of-town meshes don't join there, and they don't".

## What exists (facts, 2026-12-09)

**The generator** is the library `kwall` (`cpp/src/kwall/`, header `cpp/include/kwall/madewall.hpp`): the kenshi-lab tool `walljoin`
(private repo `~/git/kenshi/kenshi-lab`, branch `stormview`, commit e262436; `walljoin/README.md` there is the full record: every
rule, every look by the user, the spec format) with its viewer removed, about 5.3 k lines, all inside `namespace kwall`. It runs
in two halves with a text between them: placed pieces (a **site**) -> **wall spec** (`style`, `run`, `point`, `attach` rows) ->
the wall. A wall built from its spec alone is byte-identical to the run from the site, so the spec is also what a player's wall
builder would write. `kwall_gen` is the file form (site or spec in; spec, walkway, collision, mounts, obj out), and its files are
byte-identical to the lab's on the four trial sites.

The line, in short (`make_stations`): pieces whose ends are closer than 45 u chain into runs; a joint turning more than 8 degrees
becomes an arc of straight pieces; a station at least every 40 u; heights fixed at run ends, ramps and turrets and smoothed between;
inner and outer edge = the centre line offset by half the walkway width, mitred. At a gate the run ends square in the gate's end
plane and the collision goes 8 u past it (a slot of open ground joined town and outside there otherwise).

**The sites come from the world data** (`kworld::wallSites`, `cpp/src/kworld/made_wall.cpp`): every placed BUILDING part whose
name says wall, connector, wedge, tower, ramp or gate, and turret bases; pieces closer than 600 u in plan are one wall, **across
zone borders** (Heft is one wall in zones 46,16 and 47,16); one site per wall that has a walkable block, with the houses and doors
within 400 u (a wall end runs on into a house, never across a door) and the light mount / turret node places. **87 walls** in the
vanilla world; all 87 generate (24 s together on dev, Heft 2.1 s). A site is named `wall_<cellx>_<cellz>` after the zone cell of
its first walkable block. `kwall_sites OUT_DIR` writes them as files. Derived against the trial's hand-made sites: Okran's Shield
and Sho-Battai identical; Heft identical in plan, heights within 1.01 u (the hand site came from an old export); the level 2 wall
at 48,30 has 107 stations, not 97: it continues into zone 49,30, which the hand site left out.

**The bake takes it with no switch.** `kworld::AreaGatherer::gather` puts the walls with a piece in or beside the gathered cells in
`AreaGeometry::madeWalls` (`kworld::MadeWalls`, each wall generated the first time it is asked for, world coordinates; a wall whose
files cannot be read is reported once and its placed blocks stay). In `knav::ground::cuttersOfArea`: a placement the wall stands
in for is left out (`AreaGeometry::replacedByMadeWall`), the wall's boxes are solids with no top, and the strip (stations and
patches) is a prebuilt top, label `wallstrip`. `areaDigest` covers the wall, and the nav cache recipe is **165** on the branch (working number; 164 is the interior cull). Test
`kworld_made_wall`.

**Results** (branch `helper/made-wall`, sites from the world data; strip area kept / dropped by the bake):

| site | zone | strip kept / dropped u2 | notes |
|---|---|---|---|
| level 2 wall 1.7 k west of Farming Village | 48,30 | 93,295 / 0 | 4 of 4 ramps joined in the trial |
| Okran's Shield (level 3, balconies) | 30,21 | 469,004 / 3,105 | dropped part not located (kenshi-ffmi.97); 18 of 19 ramps in the trial (the 19th is missing with the placed blocks too) |
| Sho-Battai (level 4, houses in the wall line) | 43,11 | 344,567 / 34 | not located (kenshi-ffmi.97); no walkable ground under the wall in the trial |
| Heft (level 4 on a mountain, two zones) | 46,16 | 293,343 / 0 | 11 of 11 ramps in the trial |
| Heft | 47,16 | 214,172 / 0 | |
| the Hub (level 4) | 20,32 | 197,353 / 11 | never looked at; in the table because `knav_cutover` bakes it |

The Heft wall crosses the zone border; the two windows' meshes meet cleanly there (the 8 untwinned border edges exist without the
wall too).

**What the bake does to the strip** (`madeWallCutters`, `wallStripsGiveWay` in `cpp/src/knav/ground.cpp`). The strip is a prebuilt
top: nothing else in the bake cuts it against itself or merges it, so it has to arrive with no part lying over another. The
generator's output does not: three cases were found, each fixed where the strip is built and none in the generator
(kenshi-ffmi.96):

- **A tight corner.** The mitred line on the inside of the turn runs back (Heft's west corner: about 2 u at each of three
  stations). The quads there were folded (a triangle facing down that nothing joined: the strip was in two, in the trial as well,
  where the far part hung on the gate tower top) and the two legs lay over each other, 2.2 u apart (51 u2). Now every stretch of
  a side that runs against the wall's direction is one point, where the two legs' lines on that side cross: the corner is a fan.
  Since kenshi-ffmi.96 the generator does the same itself (`unfold_edges` in `cpp/src/kwall/wallpath.cpp`), from the true legs, so the
  solids and the drawn wall are unfolded too; the bake's pass stays for the four ends named under "Open".
- **A balcony at an inside corner** (level 3, Okran's Shield). The balcony floor of one leg runs on under the next leg's walkway or
  into the other leg's balcony, 0.6 to 1.5 u apart (88 u2 and 86 u2 at two corners). The patches now come after the whole strip and
  give way to it and to the patches before them.
- **Another walkable top just over the strip** (the Hub: the wall's end under the top of `20,32/4400-Newwworld-INGAME`, 2.5 u2,
  0.04 u apart). A walkable solid cuts a top only where it rises over 2 u, and the wall's own boxes remove the tops under the
  strip, so a top from 0.01 to 2 u over the strip lay double on it. There the other top is the walkway and the strip gives way.

At Heft the gate tower top (`46,16/433-Newwworld-INGAME`) the user saw walkable in the trial is not walkable now: with the true
heights the wall's box stands 0.12 u over it (in the trial 0.05 u under) and removes it beside the strip's end. No rule was added
either way. Not walkable, as in the original: the shipped navworld has no polygon at the tower top's height over its footprint; the user agrees
(2026-12-11, kenshi-ffmi.98).

**Tests** (dev, branch `helper/made-wall`): `kworld_made_wall` new. `knav_cutover` passes with one check re-keyed: at the three
Heft "stair" spots the one layer is now the strip (1413.85), where the stair's own top was over 1414.4; stair top and strip are
within 2 u, one walkway. `ksim_nav_cache_canary` pinned to recipe 165. `ksim_nav_islands` (the whole-world soak) was not run to
its end.

**Not checked:** the other 82 walls (no bake, no look: whether a strip lies double anywhere else is not known; ksim's whole-world
check kenshi-k16.7.588); any town's ramps, counted again with the derived sites.

## Interiors: nothing from outside exists inside a building

A building with an interior mask owns the space inside its mask hull (`kworld::interiorMaskHull`, the same hull that clips its own
floors and carves the terrain). The survey (kenshi-ffmi.89, `~/git/kenshi/kenshi-inspect/findings/wall_building_survey/`) found 93
wall-piece / building pairs in the placed world where a wall block's collision reaches into such a hull (median 13 u, deepest
68 u), all at houses standing in a wall line; a made wall that runs on into a house does the same on purpose.

- **Bake (built, always on):** in `cuttersOfArea`, the triangles of another building's solids (a
  made wall's boxes too) that lie inside a building's hull are cut away, so they remove no ground and leave no top inside. Only
  triangles facing up are cut (normal y over 0.3 of its length). Sides and undersides stay whole so the solid stays closed: cut
  open on one side it no longer counts as enclosing, and at the Sho-Battai Watchtower the ground under the made wall's outer part
  came back walkable. Foliage, map features and zone sides are not touched. With it the interiors of zone 43,11 are identical to
  the bake without a made wall (3,174 faces, 810,363 u2).
- **Art (not built, client):** the same rule for what is drawn: geometry of another building, a made wall included, is clipped at
  the hull's planes, so no wall block pokes through a room's wall. The hull is in `kworld`, which the client links.
- **Built (kenshi-k16.7.585, nav cache recipe 164 on the branch, the lead renumbers):** `cuttersOfArea` runs the cull always on, no switch; per
  window counts are in `CutterCounts` (`cullTris`, `cullSolids`, `culled`) and print under `KSIM_NAV_GEN_LOG`. Test: `knav_interior_cull`
  (zone 43,11: no upward triangle of another building lies inside a hull; the cull took triangles there).
- Not decided: whether the cull should also apply to placements that are not walls (a neighbour house's eave inside a hull). The
  bake applies it to every building solid, so it changes bakes world-wide: the whole-world check and the look at the 93 pairs'
  zones before and after are ksim's kenshi-k16.7.585.

## What changes in the game (for whoever owns AI, placement and balance)

- Wall tops are now a connected, reachable lane with ramps. In the original most of it was decoration. Anything that picks a
  random reachable point, a patrol, a flee target or a raid route may now end up on a wall.
- The wall top is a route. Whether it should cost more than ground (so townsfolk do not commute along it) is a design call; the
  strip has its own label in the bake and could carry its own area.
- Turret seats: a turret's saved height is not on its wall (off by 6.8 to 28.8 u at 48,30). The made wall gives each turret its
  place on the top (`mounts`: the Kenshi position, the made position, the move between them); sim and client must use the same.
- Closed by the made wall: gate-side slots and connector gaps. Opened: nothing between town and outside in the four sites (the
  user's look at the level 3 rock breaks; the Heft border check). A wall end run into a house can close a passage that exists
  today: the survey lists 127 buildings with a through passage under 20 u wide beside a wall piece (`report.md` there).

## For the client (kenshi-ffmi.92)

Sim and client link `kworld`, which links `kwall`: both make the identical wall from the same placed data, nothing goes on the
wire.

- The walls: `kworld::wallSites(gameData, placed, dataDir)` (or `kworld::MadeWalls::sites()`): name, world origin, plan box, zone
  cells, and the site text.
- The wall with its art: `kwall::generate(site.text, site.name, root, /*wantArt*/ true, wall, err)`, `root` = the install (the
  parent of `data/`). Everything in `kwall::Wall` is local to the site: add `site.origin`. One call at a time (others wait).
  - `Wall::art`: one mesh per texture file, 8 floats a vertex (position, normal, uv), triangle indices. Game-derived: keep it in
    the player's cache directory, never in the repo, never shipped.
  - `Wall::replaced`: the placed blocks not to draw, pick or collide with (building record id and the block's position;
    `AreaGeometry::replacedByMadeWall` is the same test on a `PlacedInstance`). Ramps, gates, towers, turrets, fences stay.
  - `Wall::mounts`: `turret`, `turretnode`, `lightmount` at their place on the made wall; `fromGame` and `was` give the game's
    own place (see "What changes in the game", turret seats).
  - `Wall::stations` / `patches` / `boxes`: the walkway the navmesh is baked from and the collision, for picking and the camera.
- A wall that fails to generate is left as the game's blocks by the bake; the client must do the same for that wall.

Costs known today: the drawn level 2 wall is about 300,000 triangles against the game's 51,000 for the same 24 blocks (everything
bent is subdivided uniformly; needed only at corners). The collision boxes are untested in any engine but the bake.

## Not built

- The drawn wall in the client, and the interior rule for art (kenshi-ffmi.92).
- (built, kenshi-k16.7.589: `World::placeBuildings` moves a turret MachineSite to its `Wall::mounts` seat; test `ksim_turret_wall_seat`.)
- A whole-world bake and navcheck with the made wall (ksim: kenshi-k16.7.588).

## Open

- Only four walls were ever looked at; 83 more are generated and unseen (the Hub's is baked by a test). Expect new piece combinations (Tower and Wedge pieces are
  shown as placed and not used by the line; a lone piece with both ends on another run is treated as a patch).
- Town variants (alt-town templates, a ruined town's missing blocks) and populate templates are not applied to a site: a ruined
  town gets its whole wall (kenshi-ffmi.93).
- A player-built wall needs the spec written by build mode, and light mounts / turret nodes at an interval; a wall block the player
  dismantles or a faction change replaces: the made wall is one object, and what a partly destroyed wall is has no answer
  (kenshi-ffmi.94). Level 0 (Swamp Fence) and level 5 (player-built only) were never run.
- A wall is generated in every process the first time a gather comes near it; nothing is cached (kenshi-ffmi.95).
- A run end at a gate snaps to the gate's attachment point (the whole gate's end, or the band's end where the gate is shorter at
  the wall's height: Gate4's inset top) and leaves square: one lead-out node on the gate's axis, 2 x halfWidth out (at most 0.8
  of the way to the next node), an ordinary corner after it; the plane cut stays for tower doorways only (kenshi-k16.7.607; user
  rule 2026-12-11). The band must be the same gate's (same plane direction, within 1.7 u of its axis: 5 u moved the wall_39_16
  ends, 1.0 u left wall_18_35's strip over a building). A ramp pinned within 2.5 half widths keeps the end where it was along
  the plane (square, with its lead, not centred). A placed turret is no path node and no stretch anchor (step 2, kenshi-k16.7.614:
  its seat is found on the built wall, then moved along it to the nearest turret node place; the slide of c2ea9d7cd and rule (b) for
  turrets are gone). The
  user's limit on how far that moves the line, and what to try instead: `WALL_GATE_ENDS.md` (kenshi-ffmi.120).
  A sculpted side is laid from its gate ends (step 1, kenshi-k16.7.612): the stretch next to a gate is at its own length, the
  slack goes to the far end, or to the middle between two gates (half the edge each); (a placed turret is no anchor any more, step 2). Run ends
  at a ramp, the wall_34_7 hairpin and a ramp ending on a deck still fold the strip (kenshi-ffmi.118); balcony floors
  still give way to the strip in the bake only; dropped strip pieces at two towns are not located
  (kenshi-ffmi.97).
- Whether the interior cull should also apply to placements that are not walls: see "Interiors".
- Doubled faces at stretch seams inside the drawn wall (lab: left in on purpose) could flicker where a seam shows.

## Interior cull in the bake: whole-world result (kenshi-k16.7.585)

The cull tests against each interior-mask part's own volume (`kworld::interiorMaskVolumes`, one convex hull per mask shape; the test is
`kworld::insideInteriorMask(volumes, point, margin)` and `kworld::cutTriangleOutsideInteriorMask(volumes, triangle, outside)`, the one function
the bake and the client's art clip share). The one hull of all points (`interiorMaskHull`, the ground carver's) reaches into open air beside
the parts (Holy Farm: a crossbow's leg beside a house) and is no longer used by the cull. Only upward faces are cut, as before.

Whole world at recipe 164 against the shared w163 tree. navcheck: FAIL (1 zone worse): 8,46 area ratio 0.8751, byte-identical to w163 (the same
row on both sides: not this change). The two zones the hull version failed (20,23 steps, 25,34 use_off) pass. 31 zones changed; the Hub zone
20,32 changed (canary digest 0xb82fcc87a9a9fd99). World deltas (w163 -> w164): int_cut, use_off, use_island and open edges unchanged; steps -3, island_area -1,983 u2, cut_area +3, links +118, slivers +6, comps -2, walkable area -13,567 u2, interior area -123 u2 (12,37 -149 u2, 14,56
+24, 43,11 +2). Holy Farm (zone 22,26, the crossbow at -43888, -23422): the zone is unchanged, nothing there was cut, its walkable top is kept.

**The interior volume is the mask's drawn mesh (kenshi-k16.7.596, recipe 170; user 2026-12-09, kenshi-ffmi.111).** `interiorMaskVolumes(mask, &maskMesh)`:
the mask part's `phs or mesh` (`CollisionLibrary::addInteriorMaskMesh`, `AreaBuilding::maskMesh`), the game's terrain clip (INTERIORS.md D2, C31), is the
volume, tested by the generalized winding number (the meshes are not closed solids: 3 to 186 open edges in 17 of the 33 records, and not convex);
the collision shapes are the volume only where a building has no mesh. The shell bound and the non-convex skip of the first rounds are gone from the
mesh path (the mesh leaves the collision shell by up to 164 u, so no shell fits it). A triangle straddling the mesh is cut by quarters (4 rounds,
classed by centroid), exact for the collision-shape fallback. The roof turrets (Mounted Crossbows 2881 / 2887) the collision hull held lie outside the
mesh: `kworld_interior_mask_mesh`. Whole world w169 -> w170: 19 zones changed (12,37, 14,56, 20,32, 20,33, 43,11, 50,32, 47,52, ... small); int_cut,
use_off, use_island, cut_area, open edges, steps unchanged; interior area -1,654 u2 net; navcheck FAIL is 8,46 area ratio 0.8752, identical in w169.

**The in / out split stays on the mask hull (kenshi-k16.7.597, not merged; branch archived).** Tried: surfgen's interior / exterior split taking the mask
mesh, a part of the hull's inside going to the zone side where the mesh holds nothing over it and the point just under it (a roof deck). Findings. (1) The mesh
is a terrain clip, not the room: "the mesh holds the point" as the interior test takes 30 to 45 % of the interior plan area (Heft camp 48,794 -> 26,555 u2,
Hub 23,878 -> 14,445, Armoury 91,641 -> 62,656); this bears on the cull of kenshi-k16.7.596 (checked on kenshi-k16.7.601). (2) Unbounded, the rule moved the
upper storeys of 3384 / 3809 / 4104 towers (about 9,000 u2 each) to the zone side, where the world cull drops them (only the interior's own stairs reach them):
int_cut +1 in six zones (47,16 22,20 24,22 12,35 18,35 25,50). (3) Bounded to decks the zone side reaches from the building's foot, nothing moves in the whole
world (w172 vs w170 identical). The roof decks (Storm House, Squin) are reached only through the interior, so interior is the right side for them; no change.

The survey tool (`knav_wall_building_survey`, 3,487 pairs) re-run on w164 against a w163 re-run: no pair changes class, route, passage width or
cover; the planner cross-check text changes on two (20,33 wall 12 / building 4645 "around 4879 -> 4848", 43,11 wall 218 / building 14 "around 7099 ->
7109", same route class). No passage opened or closed.

Per zone of the 93 pairs' 29 zones (pairs = intersecting pairs there; `ours` is all walkable area, so a change there with `ours_int` unchanged is
ground or tops outside interiors):

| zone | pairs | change |
|---|---|---|
| 10,41 | 2 | none |
| 11,41 | 1 | ours +2430 links +3 |
| 12,35 | 1 | none |
| 14,56 | 6 | ours -18 ours_int +24 slivers +3 links +9 |
| 18,20 | 1 | ours +810 links -1 island_area +1 |
| 18,25 | 7 | ours -9234 slivers +1 links +6 |
| 18,51 | 3 | ours +144 slivers -2 links +1 island_area +97 |
| 18,52 | 4 | ours -218 slivers -3 links +6 island_area +106 |
| 19,20 | 1 | none |
| 19,29 | 2 | none |
| 20,19 | 1 | none |
| 20,23 | 1 | none |
| 20,32 | 6 | ours +267 slivers +4 links +1 |
| 20,33 | 5 | ours +237 slivers -4 links -9 island_area -429 |
| 21,32 | 3 | ours +340 slivers -1 links +6 island_area -1447 |
| 23,22 | 1 | none |
| 23,33 | 2 | none |
| 24,22 | 2 | none |
| 24,27 | 12 | ours -6283 slivers +1 links -5 |
| 25,27 | 1 | links +11 |
| 25,50 | 1 | links +3 |
| 26,28 | 6 | ours -205 slivers +1 links -1 |
| 27,31 | 2 | ours +1 |
| 30,49 | 2 | ours -1 slivers +3 steps -2 links +25 |
| 34,46 | 2 | ours +163 cut_area +3 slivers +4 links +25 island_area -1 |
| 39,16 | 2 | ours -1 |
| 42,23 | 1 | ours -322 links -3 |
| 43,11 | 14 | ours -289 ours_int +2 slivers -2 steps -2 links -2 |
| 55,31 | 1 | links +1 |

Not measured again for the parts version: the split of cut triangles into wall pieces and other buildings' solids (hull version: 200 of 609
triangles were wall pieces), and the 16 pairs that reach a hull with sides or undersides only.

**Open: walkable area moves outside the interiors, far from every cut.** The rule only removes upward faces inside a mask part's volume, yet
18,25 changes by -9,234 u2, 24,27 -6,283, 26,9 -2,106, 11,41 +2,430, 22,45 +1,296 (26,9 and 22,45 are not among the 93 pairs' zones). What
was found in 18,25 (a `knav_bake --zones` bake of the zone, `--no-cache`, with the cull skipped by solid label via a throw-away env switch, not
committed): skipping every solid reproduces the w163 zone file byte for byte, so the cull is the cause. The cull cut 5 solid entries there
(solids 50, 754, 266 in the hulls of 25, 610, 23); skipping both 754 and 266 gives the w163 mesh again, skipping one of them leaves the change,
and solid 50 alone does nothing. The changed area is terrain: a patch of cliff-edge ground (-61400..-61200, -30500..-30300, about 9,900 u2) that
existed in w163 is gone, 1,000 to 1,500 u from the nearest cut triangle and inside no mask volume. So a cut changes ground far from it by a
route not found (not the carver, not a top over the hull). It is a defect to name per the rule "any change outside the mask volumes"; the
patch is not in an interior. Next step for whoever picks it up: dump the zone's ground faces (`--dump-faces`) and the pruned / flood-reached
sets with and without the 266 cut and see which stage drops the patch (the seed flood and the top prune are the candidates).

## Whole-world check at recipe 165 (kenshi-k16.7.587), after the seven generator fixes (kenshi-k16.7.592, .593)

Whole-world bake at 165 (parts cull + made wall + the helper/wall-fixes generator), navcheck against the w164 shared tree: FAIL, 50 zones worse (before the fixes:
51). World rows: fold_area 781.6 vs 33.8, use_island 3075 vs 2358, use_sealed 1.893e4 vs 1.921e4 (better). Named routes: 2 of 42 break (`metal_arch_54433_95121`,
`hub_6c0815`: 24.8 u off at the Hub's north wall, dy -6.1); `dust_king_wing_top` passes now (it ended 47 u off before). The reachability rows (island_area, use_off,
int_cut, int_sealed: 14,5 50,7 50,33 11,41 10,42 24,22 18,52 17,53 17,54 ...) come from wall tops now being walkable; fold_pairs in 20,23 17,53 20,55 27,31 47,32
50,39 are the generator's overlap; 8,46 (area ratio 0.8751) is the same row as at 164. The tool `knav_wall_report TREE [--wall NAME]` reads a baked tree and prints per wall
and zone the strip area, the baked area on it, what is missing, baked area over itself on the strip, ground 2..12 u under it, ramps whose foot is in the strip's component
(a bounded test) and the generator's own overlap. Of 86 walls in the tree, 19 have no strip at all in the baked mesh and no ramp (an unreachable top is cut whole: 10,41
10,42 10,45 11,38 12,35 14,5 14,41 18,7 30,58 32,10 33,10 33,50 37,10 42,22_2 48,45 49,49 51,37 52,31 52,41); 211 of 261 ramps joined by the tool's test. Total strip
11.58 M u2, kept 8.39 M (72 %); ground 2..12 u under a strip 355 u2, baked area over itself on a strip 2,590 u2.

Per wall (strip u2 from the generator; kept = baked walkable area on it within 1.5 u; ramps joined / ramps; double = baked area over itself on the strip; gen overlap = the generator's strip over itself; zones):

| wall | strip | kept | % | ramps | double | gen overlap | zones |
|---|---|---|---|---|---|---|---|
| wall_10_41 | 293135 | 0 | 0.0% | 0/0 | 0 | 10 | 10,41 |
| wall_10_42 | 248570 | 0 | 0.0% | 0/0 | 0 | 245 | 10,41 10,42 11,41 11,42 |
| wall_10_45 | 194966 | 0 | 0.0% | 0/0 | 0 | 95 | 9,45 10,45 |
| wall_11_38 | 33347 | 0 | 0.0% | 0/0 | 0 | 0 | 11,38 |
| wall_12_35 | 325213 | 0 | 0.0% | 0/0 | 0 | 6446 | 12,35 |
| wall_13_23 | 23364 | 6556 | 28.1% | 1/2 | 0 | 567 | 13,23 14,23 |
| wall_14_41 | 26414 | 0 | 0.0% | 0/0 | 0 | 0 | 14,41 |
| wall_14_5 | 49122 | 0 | 0.0% | 0/0 | 0 | 0 | 14,5 |
| wall_14_56 | 149627 | 145430 | 97.2% | 3/4 | 0 | 0 | 14,56 14,57 |
| wall_14_5_1 | 26091 | 11943 | 45.8% | 0/0 | 0 | 0 | 14,5 |
| wall_16_37 | 80210 | 71214 | 88.8% | 2/2 | 0 | 2593 | 16,37 |
| wall_17_53 | 78441 | 78120 | 99.6% | 1/2 | 265 | 500 | 17,53 17,54 |
| wall_18_25 | 107243 | 104543 | 97.5% | 4/4 | 0 | 0 | 18,25 |
| wall_18_35 | 37929 | 24148 | 63.7% | 1/1 | 0 | 0 | 18,35 |
| wall_18_35_1 | 46355 | 29913 | 64.5% | 1/1 | 0 | 0 | 18,35 |
| wall_18_51 | 148328 | 147641 | 99.5% | 2/3 | 0 | 762 | 18,51 18,52 |
| wall_18_7 | 20126 | 0 | 0.0% | 0/0 | 0 | 0 | 18,7 |
| wall_18_8 | 14461 | 13875 | 95.9% | 0/0 | 0 | 0 | 18,8 |
| wall_19_28 | 86298 | 64102 | 74.3% | 1/4 | 0 | 0 | 19,28 19,29 |
| wall_20_19 | 12288 | 9543 | 77.7% | 1/1 | 0 | 0 | 20,19 |
| wall_20_23 | 151042 | 126849 | 84.0% | 5/5 | 120 | 10618 | 20,23 |
| wall_20_28 | 63164 | 57052 | 90.3% | 2/4 | 0 | 0 | 20,28 20,29 |
| wall_20_32 | 276872 | 270987 | 97.9% | 8/13 | 0 | 2209 | 20,32 20,33 21,32 |
| wall_20_55 | 189488 | 189559 | 100.0% | 4/4 | 189 | 0 | 20,55 |
| wall_21_20 | 58703 | 40980 | 69.8% | 2/2 | 0 | 840 | 21,20 22,20 |
| wall_22_19 | 35146 | 17083 | 48.6% | 0/0 | 0 | 24 | 22,19 |
| wall_22_53 | 209613 | 208384 | 99.4% | 7/7 | 0 | 1674 | 22,53 23,53 |
| wall_23_13 | 165386 | 164161 | 99.3% | 2/2 | 0 | 0 | 23,13 |
| wall_23_22 | 398539 | 292037 | 73.3% | 6/13 | 0 | 11941 | 23,22 24,22 |
| wall_23_29 | 133758 | 131620 | 98.4% | 3/3 | 0 | 2 | 23,29 |
| wall_23_33 | 45099 | 44512 | 98.7% | 2/2 | 0 | 0 | 23,33 |
| wall_24_27 | 32204 | 27868 | 86.5% | 0/1 | 0 | 1174 | 24,27 |
| wall_24_27_1 | 67916 | 59183 | 87.1% | 2/4 | 0 | 0 | 24,27 25,27 |
| wall_24_31 | 38084 | 38076 | 100.0% | 2/2 | 0 | 13 | 24,31 |
| wall_25_34 | 13647 | 6566 | 48.1% | 0/0 | 0 | 3395 | 25,34 |
| wall_26_13 | 88834 | 37130 | 41.8% | 1/2 | 0 | 127 | 26,13 |
| wall_26_24 | 67600 | 67320 | 99.6% | 2/3 | 0 | 0 | 26,24 |
| wall_26_28 | 49204 | 48604 | 98.8% | 3/3 | 0 | 4 | 26,28 |
| wall_26_9 | 159348 | 130493 | 81.9% | 3/3 | 11 | 66 | 26,9 |
| wall_27_31 | 109177 | 106383 | 97.4% | 2/2 | 18 | 1603 | 27,31 |
| wall_28_25 | 117507 | 115981 | 98.7% | 3/3 | 0 | 2141 | 28,25 |
| wall_28_28 | 24789 | 24508 | 98.9% | 2/2 | 0 | 0 | 28,28 29,28 |
| wall_29_15 | 234186 | 210926 | 90.1% | 5/7 | 0 | 0 | 29,15 30,14 30,15 |
| wall_29_23 | 105535 | 105538 | 100.0% | 1/1 | 0 | 0 | 29,23 29,24 |
| wall_29_28 | 26555 | 19865 | 74.8% | 1/1 | 0 | 273 | 29,28 |
| wall_30_15 | 35019 | 29311 | 83.7% | 2/2 | 0 | 0 | 30,15 |
| wall_30_21 | 485064 | 468989 | 96.7% | 16/19 | 0 | 292 | 30,21 |
| wall_30_49 | 248539 | 233968 | 94.1% | 0/5 | 1 | 1008 | 30,49 |
| wall_30_58 | 125773 | 0 | 0.0% | 0/0 | 0 | 1 | 30,58 |
| wall_32_10 | 35239 | 0 | 0.0% | 0/0 | 0 | 0 | 32,10 33,10 |
| wall_33_10 | 62530 | 0 | 0.0% | 0/0 | 0 | 0 | 33,10 |
| wall_33_50 | 155058 | 0 | 0.0% | 0/0 | 0 | 0 | 33,50 34,50 |
| wall_34_13 | 113869 | 18711 | 16.4% | 0/0 | 0 | 672 | 34,13 |
| wall_34_45 | 177516 | 159214 | 89.7% | 6/6 | 0 | 1262 | 34,45 34,46 |
| wall_34_45_1 | 110886 | 108561 | 97.9% | 5/5 | 0 | 927 | 34,45 34,46 35,46 |
| wall_34_7 | 52678 | 10969 | 20.8% | 0/2 | 0 | 9452 | 34,7 35,7 |
| wall_35_42 | 31352 | 30404 | 97.0% | 1/2 | 0 | 18 | 35,42 36,42 |
| wall_37_10 | 205375 | 0 | 0.0% | 0/0 | 0 | 1655 | 37,10 |
| wall_37_34 | 22082 | 21944 | 99.4% | 0/0 | 0 | 0 | 37,34 |
| wall_38_29 | 68680 | 66612 | 97.0% | 2/2 | 0 | 0 | 38,29 |
| wall_39_16 | 344749 | 342135 | 99.2% | 9/9 | 0 | 200 | 39,16 |
| wall_42_13 | 181674 | 181433 | 99.9% | 8/8 | 0 | 0 | 42,13 |
| wall_42_22_1 | 53281 | 50253 | 94.3% | 0/3 | 0 | 1402 | 42,22 42,23 |
| wall_42_22_2 | 160552 | 0 | 0.0% | 0/0 | 0 | 7587 | 42,22 |
| wall_43_11 | 348045 | 344220 | 98.9% | 5/6 | 0 | 0 | 43,11 |
| wall_43_29 | 204102 | 202711 | 99.3% | 5/5 | 1678 | 2297 | 43,29 |
| wall_44_39 | 84132 | 83495 | 99.2% | 2/2 | 0 | 36 | 44,39 |
| wall_44_5 | 398285 | 384945 | 96.7% | 5/5 | 161 | 3395 | 44,5 44,6 |
| wall_45_21 | 257234 | 257215 | 100.0% | 12/12 | 0 | 0 | 45,21 46,21 |
| wall_45_24 | 365007 | 364264 | 99.8% | 5/5 | 0 | 0 | 45,25 |
| wall_45_33 | 23797 | 9461 | 39.8% | 0/0 | 0 | 0 | 45,33 |
| wall_45_33_1 | 11969 | 2524 | 21.1% | 0/0 | 0 | 118 | 45,33 |
| wall_46_16 | 508149 | 507531 | 99.9% | 11/11 | 0 | 895 | 46,16 47,16 |
| wall_47_32 | 78437 | 42186 | 53.8% | 0/0 | 125 | 0 | 47,32 48,32 |
| wall_48_30 | 111691 | 107543 | 96.3% | 4/4 | 0 | 0 | 48,30 49,30 |
| wall_48_45 | 92275 | 0 | 0.0% | 0/0 | 0 | 255 | 48,45 |
| wall_49_49 | 173262 | 0 | 0.0% | 0/0 | 0 | 0 | 49,49 50,49 |
| wall_50_12 | 272335 | 272239 | 100.0% | 9/9 | 0 | 38 | 50,12 51,12 |
| wall_50_32 | 229298 | 228360 | 99.6% | 5/11 | 0 | 268 | 50,32 50,33 |
| wall_50_39 | 186750 | 186758 | 100.0% | 2/2 | 18 | 0 | 50,39 |
| wall_50_7 | 264611 | 264214 | 99.8% | 6/7 | 0 | 750 | 50,7 50,8 51,7 51,8 |
| wall_51_37 | 22664 | 0 | 0.0% | 0/0 | 0 | 0 | 51,37 |
| wall_52_31 | 105193 | 0 | 0.0% | 0/0 | 0 | 0 | 52,31 |
| wall_52_41 | 93691 | 0 | 0.0% | 0/0 | 0 | 1 | 52,41 |
| wall_55_31 | 157454 | 136077 | 86.4% | 6/6 | 0 | 428 | 55,31 |
| wall_9_55 | 57916 | 22084 | 38.1% | 0/0 | 0 | 0 | 9,55 9,56 |

`ksim_nav_islands` in the test lane bakes cold (no shared tree of recipe 165): it timed out at 3600 s, as it did for the helper: the soak's cold bake, not the wall. Run on the whole-world bake above as the shared root (heavy lane) it takes 197 s and reports 1 region not in the baseline, the same as before the fixes: an island of 13,107 u2 at 85898, 1467, 5115 (zone 50,33, building 50,33/5-Newwworld-INGAME).

## Defects from the whole-world check (kenshi-k16.7.592)

Seven changes to the generator (`cpp/src/kwall`, branch `helper/wall-fixes`), each for a cause found in a zone of the check above. Measured on nine
zones re-baked on dev with and without them ("kept" = strip quads the live bake holds; "double" = quads held twice):

| zone | kept before | kept now | double before | double now |
|---|---|---|---|---|
| 24,31 | 56 % | 100 % | 0 | 0 |
| 20,23 | | 90 % | 13 | 0 |
| 45,24 | | 100 % | 20 | 0 |
| 29,15 | 65 % | 93 % | 0 | 0 |
| 23,22 | | 81 % | | 0 |
| 26,9 | | 83 % | | 0 |
| 34,13 | 19 % | 19 % | 0 | 0 |

- **The strip over itself (20,23, 23,22, 45,24).** Two causes. A control span that runs back on its line (two pins a few units apart, the second
  behind the first) folded the strip: `make_stations` takes such a span as one point (the crossing of the lines before and after it, or the fixed one
  of the two). Two end pieces of the game laid over each other from opposite sides gave two runs on one stretch: `build_wall_path` step 1b drops one
  and joins the other to its neighbour. The generator's own overlap over 87 walls went from 127,143 to 36,168 u2; what is left is a run's end over
  another run at a T or a corner, which the bake resolves (no quad held twice in the nine zones), and the places in kenshi-ffmi.100.
- **A ramp's landing lost (24,31; route `dust_king_wing_top`).** A ramp joins a Wall3 strip only through a balcony at its landing. The side layout
  gave the balcony up when a turret anchor or the block's head piece stood there, the run had no way up and was cut whole, and the route's start went
  with it. The gate is not the cause: a gate stays as placed (`kworld::wallSites` role `gate`). Now a ramp's anchor is laid first, the last stretches
  take one more or fewer for it, and the head or tail piece gives way to it. Anchors given up over the world: 66 -> 52 of 371.
- **The strip severed at a corner (29,15).** The strip is level across, so at a corner the inner edge is much shorter than the centre line and a rise
  that is walkable on the centre is over the baker's limit there; everything past it was unreachable and cut. `make_line` now moves such a span's
  excess rise to the spans beside it (free stations only, each kept within 15 u of its smoothed height).
- **34,13 Bast.** No ramp in the site, so the top is out of reach as in the game: kenshi-ffmi.101 (walls with no ramp: accepted for now, the user's call).
- **50,33, an island of 13,107 u2.** Not strip: the outer half of the terrace round a building, 43 u above the ground outside. Two wall ends stop at
  the terrace's rim in the game; the house run-on carries both across it to the building's wall, and the part between them is cut off. No door opens
  onto it. Left as it is: kenshi-ffmi.102 (the user's call).

- **A way round a locked gate (18,35 Squin, east gate; `ksim_doors`, kenshi-ffmi.103).** The game's wall block there stood 30 u past the gate's end
  plane, across the gate's own platform. The made wall's solid stopped 8 u past the plane: a 1.6 u slot of ground was left beside it, and the
  platform's floor joined outside and inside round the door. A run's end now records how far past the plane the game's wall went
  (`PathNode::buttPast`, the third number on the spec's end point) and the solid runs that far plus the overlap. Over the world: 116 of 159 gate
  ends, 15.6 u on average, 42.6 u at most. Walkways unchanged; recipe 167.
- **Test spots on raised parts of the old blocks (20,32 the Hub; `ksim_stair_walks`, `ksim_hunting_smell_floor`).** Four spots stood on parts of
  the game's wall blocks about 20 u over the walkway (a connector's top, a step beside the east gate). Those parts are not made: the spots were
  moved to the walkway and the gate's top.
- **Six walls' solids were garbage (kenshi-ffmi.104).** A run that goes into a house at both ends has a strip of one station; the line code read
  past it, so its collision pieces came out with coordinates near 1e13 and varied with what the process had done before (wall_18_25, 22_19, 42_22,
  45_33, 45_33_1, 9_55). Found when the generator's one-at-a-time lock was removed. A one-station line is now that station at every distance.
  Recipe 168. `kwall::generate` keeps its state per thread: walls can be generated in parallel, and `kworld_made_wall` checks all 87 come out the
  same on 8 threads as alone.
- **The inner line ran back at tight corners (kenshi-ffmi.96; 34,46 Mourn's west wall, Heft, Okran's Shield).** The bake's repair took the
  crossing of the two edges beside the folded stretch; where those were 0.15 u long (Mourn) their direction meant nothing and the corner became
  a stack of near-coincident faces, of which a different layer was kept from one bake to the next. The generator now unfolds its own line:
  a stretch of a side that runs back, with the edges under 1 u beside it, is one point where the two legs' lines cross; at a run's end the
  stations come to the end's point. Two pins at one place (a ramp's) no longer throw the edge three half widths out. Over the world: folded
  quads 129 -> 4, the strip over itself 36,168 -> 20,350 u2 (what is left is two runs crossing, and kenshi-ffmi.108). Mourn's zone: 10
  near-coincident face pairs (233 u2) -> 1 (0.1 u2), and 12,066 u2 of wall top that was cut as islands is kept. Recipe 169.
