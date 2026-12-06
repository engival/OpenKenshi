# Fast bake: a confirmed ghost marks its ground "avoid" until the full bake lands

Bead kenshi-ffmi.59 (user 2026-12-06, written by ksim-helper), for build mode kenshi-5awtn. A design proposal, nothing built;
the open points at the end are the user's. Related: kenshi-k16.24.21, kenshi-m89bb, kenshi-vkbjl.

User 2026-12-06: "The server would need *just* the collision mesh cut of the ground, but instead of culling, the tiles are
split, and each 'soon to be removed' tile now gets an avoidance order attached to it. This is so 'ghost buildings' can land,
and the full navmesh can take over after its done baking properly."

## The short form

At the tick that applies `build_place`, the sim splits the resident navmesh polygons under the building's footprint and
retags the inside pieces with a new area, **Condemned**. Nothing is removed, so nobody loses the mesh under their feet.
Condemned ground is walkable at a high cost: routes go round it, anyone on it can still leave. The proper bake of the zone
runs on the bake pool. When it is ready and the condemned ground is clear, one tile swap replaces the marked tiles with the
real ones and the ghost turns into the construction site.

## What exists today (read 2026-12-06, ksim `08100af8e`)

- `build_place` (order 91) creates the building and calls `standBuilding` in the same tick
  (`cpp/src/ksim/world/buildings.cpp:878-892`). `MeshNavigator::standBuilding` gathers the zone, bakes the **whole zone**
  with the generator and replaces the tiles the building covers (`cpp/include/ksim/nav/navigator.hpp:630-636`). The bake
  runs on the sim thread (`docs/formats/NAVMESH_GENERATOR.md:201`, k16.7.175). How long that tick takes: not measured
  here, UNSURE; a zone of the world bake is seconds, not milliseconds.
- A deferred form exists for save import: `setStandFocus` / `pollStood` bake far zones on the pool and patch them in on
  a later tick (`navigator.hpp:638-645`). The full bake of this design is that path.
- A tile swap is one `NavMesh::replaceTiles` call at a tick boundary; tile versions go up, the client's tile stream sends
  the new tiles, and the tile epoch moves so every walker asks again for its same goal (`combat.cpp:3733-3741`).
- Polygons are already repainted at runtime without a rebake: `applyDoors` flips a door's polygons between DoorOpen and
  DoorClosed (`cpp/include/knav/travel.hpp:19-22`).
- Areas: Land, Shallow, Swim, DoorOpen, DoorClosed, Edge (`travel.hpp:14-29`, `kAreaCount = 6`). One flag bit per area;
  bits 8, 9, 10 are the locked door and the two provenance bits. Bits 6 and 7 are free.
- Placement validity 11, `characters_in_way`: a ghost with any living fighter in its footprint is refused
  (`buildings.cpp:718-730`, `docs/reference/BUILDINGS_SLICE.md` section 3). The footprint is an oriented box with a height
  range, from the record's collision.

## What the original does (kinspect `findings/navbuild/README.md`)

- At Confirm it queues one **Partial** job for the zone and one **Interior** job for the building: "1 building carvers",
  16 ms, zone 374 to 430 faces. The zone mesh gets a hole for the whole footprint; the floor inside belongs to the
  interior mesh. Construction progress changes nothing afterwards.
- So the original's own answer is already a fast carve at Confirm, with the full interior at once. Ours differs: the full
  result comes later and the site is avoided ground in between.
- Its Partial result is not the same as the Full bake after a reload (430 against 435 faces).

## The mark

Run at the tick that applies `build_place`, on the tick thread, for every ghost of that tick together.

1. **Shape.** The convex hull, in xz, of the placement's collision, grown by a margin (about a body width; value to
   pick), with the footprint's height range. Convex on purpose: a convex polygon cut by a convex shape leaves convex
   pieces, so no triangulation is needed. A bent building (the Longhouse of the user's shot) gets its inner corner covered
   too. That costs nothing: the ground is only avoided, never barred, and only until the swap.
2. **Tiles.** Every resident tile the hull's box touches, in whatever zone. A tile is 256 u (zone 4608 / 18).
3. **Split.** Read the tile's polygons back from its Detour data. A polygon that overlaps the hull and lies in the height
   range is cut along the hull's edges: the piece inside, the pieces outside. Polygons above or below the range (a bridge
   overhead) are left alone.
4. **Keep the tile whole.** A cut point on an edge shared with a neighbour polygon of the same tile goes into that
   neighbour too, as a vertex on its edge, so the two still share a full edge. Any polygon over 6 vertices is fan-split.
   Across a tile border nothing is needed: Detour links border edges by overlap.
5. **Tag.** Inside pieces get area Condemned; the provenance bits stay. Heights at new vertices come from the source
   polygon's detail mesh. An approximate y is enough (the client walks on the drawn mesh).
6. **Swap.** Rebuild those tiles' data and replace them in one `replaceTiles` call. Versions, the client stream and the
   replan on the tile epoch all work as they do for any swap.

The sim keeps the tiles as they were before the mark, per site, so a cancelled or dismantled ghost puts them back.

Cost: a handful of tiles and a few dozen polygons, no generator, no gather. It should be well under a millisecond per
ghost; not measured, nothing is built. No reader from a Detour tile back to polygons was found in ksim (the lab's
`navgen_export` has one for the viewer), so that part is new code.

## What Condemned means

- **Search.** Allowed, at a high cost per unit (20 is a starting guess). A route between two points outside goes round
  unless round is 20 times longer. A route that starts inside leaves by the shortest way. It is never a wall, so no
  character is ever sealed in and no route fails because of it.
- **Picking a place.** Anything that chooses where to stand (wander, idle spots, flee points, spawn, a dropped body)
  uses a filter without Condemned. A move order clicked inside snaps to the nearest ground outside.
- **Get out.** A character that can walk and stands on Condemned ground is told to step to the nearest ground outside,
  above its job, below combat. A route planned earlier replans on the tile epoch and goes round. The scatter of the
  user's note is this rule; who else is told to move is open.
- **Not solid.** The ghost has no collision and blocks no sight until the swap, as k16.24.21 says.

## Characters in the footprint: the original's rule does not carry over

The original never has this problem: it refuses the ghost while a character stands in it (validity 11,
`characters_in_way`) and the game is paused from the check to Confirm, so nobody can walk in. User 2026-12-06: "In a
multiplayer 'no pause' scenario, that simply won't work. So our method MUST be more complicated, unfortunately."

So the design may not lean on rule 11:

- **Paused single player (the 1:1 build mode now):** rule 11 stays, as the original's. The site is empty at Confirm and
  the mark only has to keep it empty until the swap.
- **No pause (kenshi-vkbjl):** rule 11 cannot refuse. A character can walk in between the check and Confirm, and a
  refusal would let anyone block a build by standing there. Confirm is accepted with characters inside; the mark lands
  under them, the get-out rule moves them, and the swap waits for the ground to clear. This is the case the mark is for:
  nobody is ever on missing mesh or inside a wall.
- That makes three things required parts, not edge cases: the get-out rule, what happens to someone who does not leave
  (open 4), and bodies at the swap (open 5). Fighting on the site is one more: characters in combat are not pulled
  out, so a fight holds the swap until it ends or moves (proposed; open).

## The swap to the full bake

- `build_place` also queues the zone's proper bake on the pool (the `pollStood` path). The building stays a ghost.
- On a tick boundary, when the bake is ready **and** no character that can walk stands on that site's Condemned ground:
  one `replaceTiles` with the real tiles, the building becomes the construction site, line of sight is rebuilt. The real
  tiles come from the zone's inputs, never from the marked tiles, so the mark leaves no trace.
- Bodies that cannot walk (unconscious, dead) and loose items do not hold the swap. At the swap each is put on the new
  mesh at its own x, z when there is floor there, else at the nearest point.
- The mark is runtime state only. It never reaches the nav cache or the sidecar, and the recipe number does not move. A
  save taken before the swap needs no field for it: loading stands every saved player building again
  (`restandBuildings`).
- Timing: the mark is on a fixed tick. The swap depends on wall time in Background mode, as zone loads do. In Blocking
  mode (tests) the bake is taken inline and the mark can be skipped.

## Why not something simpler

| option | why not |
|---|---|
| Tag whole polygons that touch the footprint, no split | Ground polygons on flat desert are hundreds of units across (the user's shot); far too much ground would be condemned |
| A cost volume at query time, tiles untouched | The search can price it, but the walker straightens its path inside a polygon, so it still walks through; the client cannot draw it either |
| Cut the hole at once | Whoever stands there loses the mesh; this is what the design avoids |
| The generator's own cut on the zone window | That is the full bake |

## What else changes

- `knav`: Area gains Condemned (7 areas, flag bit 6), its cost in `TravelFilter`, the split and tile rebuild.
- `ksim`: the mark at `build_place`, the saved pre-mark tiles, the deferred stand for build mode, the swap condition,
  the get-out rule, place pickers without Condemned.
- SIMLINK and the client: the tile stream carries area values already; the new value needs a line in SIMLINK. The client
  keeps the area as a plain u8 and its own queries (hover, move marker, snap) run through the shared `knav::NavQuery`, so
  Condemned applies there with no client code. Its navmesh overlay (`render/navoverlay.cpp`) draws an unknown area as
  plain cyan until it gets a colour (client lead, on kenshi-ffmi.59, 2026-12-06). The confirmed site is a targetable
  ghost for the BUILD order and materials until the swap and needs no floor of its own.

## Open, for the user

1. The shape: one convex hull of the whole building (proposed), the existing oriented footprint box, or a hull per part.
2. The margin round it, and the cost (20 proposed).
3. Scatter: only characters on the Condemned ground (proposed), or everyone working nearby too.
4. A character that will not leave (held position, stuck): wait for ever (proposed, with the get-out rule above a hold
   order) or swap after a time limit and move it.
5. Bodies and items at the swap: stay at their x, z on the new floor (proposed) or go outside.
6. A fight on the site: holds the swap until it ends (proposed), or the fighters are moved.
7. Whether the original refuses a ghost over an unconscious body is not known; an oracle question if it matters.
