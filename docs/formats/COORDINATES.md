# Coordinate systems

The one home for which frames and heights exist, which code reads which, and how a point moves between them.
User 2026-12-14: "keep a master md file of the different coordinate systems, and how they're used, converted
between, and interacted with. So we stop re-deriving all this every time." Per-format detail stays in the format
docs linked below; this file says how they fit together.

Marks: (V) verified against data or code, (D) decided by us, (P) proposed, not built.

## 1. The world frame

| Item | Value |
|---|---|
| Units | Kenshi world units (FCS `KenshiZoneSize = 4608`) (V) |
| Axes | x, z = ground plane; **y = up** (V) |
| Extent | x, z in [-147456, +147456) = 294,912 per side (`kworld::kWorldMin`, `kWorldExtent`, `cpp/include/kworld/coords.hpp`); heightmap y 0..9,800 (V) |
| Zones | 64 x 64 cells of 4,608. `zone.X.Y.zone`: `X = floor((x + 147456) / 4608)`, `Y = floor((z + 147456) / 4608)`; index `X + 64 Y` (`features.dat`); `kworld::zoneCellOf` (V) |
| Heightmap | 16385^2 samples, 18 apart; col = x, row = z, row 0 = z min; `y = raw * 9800 / 65535` (`TERRAIN_FORMAT.md`) (V) |
| Coarser grids | blend / biome cells 32 x 32 (2 x 2 zones); `globalPathing` blocks 16 x 16 (4 x 4 zones, 18,432) (V) |
| Nav tiles | origin `kWorldMin`, 256 x 256 (`navmesh.hpp`); a zone is 18 tiles; the zone bake frame is centred on the zone and 2304 = 9 x 256, so bake-frame multiples of 256 are tile lines (V) |
| Nav lattice | a generated tile's corners sit on 1/64 in x z and 1/8 in y (`ground::latticeMesh`, `kGeneratedTileCell`) (V) |

Every other frame below is this one with a different source for y, or a local frame placed into it.

## 2. The heights of one (x, z)

The same ground point has several y values. They differ, and each has its own consumers.

| y | what it is | source | read by |
|---|---|---|---|
| terrain (drawn) | the original's `Terrain::getHeight`: 18 u lattice, two triangles per cell split on (i+1, j)-(i, j+1) | `Heightmap::terrainHeight` over `newland/land/fullmap.tif` (`TERRAIN_FORMAT.md`, `reference/TERRAIN_HEIGHT.md`) | client body ground-snap, line of sight's terrain test, zone placement y, prospecting altitude (V) |
| terrain (bilinear) | bilinear between samples; off the drawn one by up to ~0.5 on rough ground, metres on a slope per the client (k16.2.382.1) | `Heightmap::height` | coarse uses only; anything that must match the drawn ground uses `terrainHeight` (V) |
| nav (sim) | the navmesh surface: **the master position of a walking character** (user 2026-12-14) | the baked mesh; Detour interpolates inside a polygon from its detail triangles, or the polygon fan when it has none | every sim position, route, snap, reach test, SIMLINK `x, y, z` (V) |
| shipped nav | the original's Havok navtiles | `data/newland/land/navtiles/*.hkt` (`NAVMESH_CACHE.md` "Runtime mesh") | reference and comparison only; never a target (V) |
| drawn surface | the art mesh or collision the client stands a body on | client ray from the sim point onto its own collision | display only (V) |

How far nav sits from the drawn terrain on open ground:

- Shipped Havok: chords up to ~30 u off on a slope (combat.cpp `kFloorSlope` note, k16.6.271); a 120 u chord 12 u under a hump (k16.7.679) (V).
- ksim's grid mesh (recipe <= 184): within ~10 u (measured on zone 21,32, kenshi-ffmi.144) (V).
- v2 ground (helper/nav-v2): 256 u tile quads of any height, filled from their four corners. 20-52 u above and 4-13 u under the
  terrain on one zone 21,32 tile (V). The mesh need not follow the terrain (user 2026-12-14: "Navmesh never followed terrain") (D).

## 3. Local frames placed into the world

| frame | convention | into world | where |
|---|---|---|---|
| zone instance (building, node, feature) | `x, y, z` + quaternion; **y relative to the terrain** | absolute y = `kworld::zoneBuildingY`: nodeY + max(sea plane, terrain(x, z)); a door building keeps the terrain height | `kworld::PlacedInstance` (`zones.hpp`), `WORLD_LAYOUT.md`, `COLLISION_FORMAT.md` sect. 4 (V) |
| collision file | **z-up**; the game folds (x, y, z) -> (x, z, -y) | world vertex = (x, terrain(x,z) + y, z) + R(q) (scale * physx_to_ogre(Actor * Shape * v)) | `COLLISION_FORMAT.md` (V) |
| render mesh | Ogre, y-up, same instance matrix as collision | client only | client (V) |
| zone bake frame | world shifted to the zone centre | + zone centre; tile lines kept (sect. 1) | `knav` zone generation (V) |
| building floors | storeys from the interior-mask-clipped walkable tops, 30 u clusters | `BuildingSite::floors`, SIMLINK `floor` | `SIMLINK.md` CHAR_DYNAMIC (V) |

## 4. Conversions and who does them

### Sim to client

- SIMLINK CHAR_DYNAMIC `x, y, z` is the sim's stored nav point, exactly (no terrain snap; k16.8.31). The client places the
  body with a ray from it onto its own collision; it snaps to `terrainHeight` only when flag `yValid` is clear (V).
- CHAR_ROUTE waypoints: y = the nav surface height (V).
- Ground-only things the sim sends without a real y (beams, prospect points) carry x z; the client takes the terrain (V).

### Client to sim

- `move_to` carries the click height `y` (protocol 3+): a point on the drawn surface, not on the nav (V). The sim turns it
  into a nav point with the ground lookup below.

### World data to nav (the ground lookup)

World points come with real heights: placements, doors, beds, stand and use points, spawn points (`terrainHeight` in new game
and scenarios), AI goal and patrol points, imported save positions. The sim matches each to the mesh with `Walker::snap(p, reach,
.., reachY)`, a Detour `nearestPoint` in a box `reach x reachY x reach` (`walk.cpp`). Reaches in use are 1.5 to 100 (doors and
gates 40, many 60 or 100).

- A box that tall only finds the mesh while nav is within reachY of the world point's y. On the grid mesh it was (~10 u);
  on v2 ground it is not (52 u), and the lookup returns nothing (road_route, kenshi-ffmi.144) (V).
- Rule (D, user 2026-12-14; being built on helper/nav-v2, kenshi-ffmi.144, not on ksim yet): **outdoors, a world point finds the ground by x and z; y only picks
  between stacked surfaces.** A snap that finds nothing in its box retries on ground polygons only, the box tall enough to
  hold any ground under that x z; the xz reach is unchanged.

### Reach tests between a body and an object

- Interaction uses a vertical reach (`kInteractReachY`, `interact.cpp`); combat's leg test 4 u (V).
- Rule (D, user 2026-12-14): interaction should not care whether a bedroll is at chest height or at the feet. What replaces
  height is "the same surface or one step from it" (the polygon the body stands on and the one the object snaps to), so a bed
  upstairs is not in reach from the room under it (P).

### Line of sight and shots

- `ksim::LineOfSight` (`los.cpp`): ray ends at the character's nav y + 18 (`kEyeHeight`), tested against collision hulls and
  the drawn terrain (sampled every 8, bisected). An end more than 10 under the terrain (`kSunkMargin`) counts as inside a sunk
  building and skips the terrain test (V).
- Rule (P, user 2026-12-14): the terrain half needs no nav at all; outdoors the ray ends should start at `terrainHeight + 18`,
  on a building surface at that surface's real height. Not built: v2's 4-13 u under-terrain spots can only make grazing rays
  on bulging slopes fail.

### Buildings against the ground

- A building's own nav is baked against its collision, so it is true to the drawn building (V).
- The ground cut (`ground::cut`) puts its new corners on the drawn terrain (`terrainAt`), so the ground's edge around a
  footprint, and the join to a ramp or door mat, is at the real terrain height even on v2 (V, helper/nav-v2).
- User 2026-12-14: buildings and nodes "should be lowered to roughly match the ground plane, and cut it as best as it can";
  only the building nav and collision move, art and display stay. On a slope one rigid shift cannot meet every entry; the
  cheaper form is the one above: the ground edge takes the building's height at each entry (P).

## 5. Where y still matters

- Choosing between stacked surfaces: storeys, roofs, interiors over ground.
- Joins: ground to ramp, door mat, stair (Detour links by the step between edges).
- Not water: wade and swim depth are applied at bake time only (`zone_gen.cpp` seeds, `navigator.cpp`); the sim never compares a
  body's y with the water level (V).
