#pragma once

// The original's shipped navmesh (knav/native.hpp) as Detour tiles: the runtime base mesh, which our recipe bake patches
// only where the world changes (docs/formats/NAVMESH_CACHE.md "Runtime mesh"). Each face is ear-clipped in xz, the
// triangles are clipped to the 256 u tile square, and the pieces of one face are merged back into convex polygons of at
// most six corners; the triangles become the detail mesh, so a non-planar face keeps its heights at the corners.

#include "knav/native.hpp"
#include "knav/navmesh.hpp"
#include "kworld/collision_area.hpp"

#include <array>
#include <cstddef>
#include <functional>
#include <map>
#include <utility>
#include <vector>

namespace knav {

// The door a door face (faceData 4 / 5) belongs to, from the mean of its polygon's corners (world); 0 = none, the polygon
// stays DoorOpen with no door to repaint it.
using NativeDoorKeys = std::function<DoorKey(const std::array<double, 3>& centre)>;

// The doors of `buildings` as NativeDoorKeys. The shipped faces carry no door id, so a door face belongs to the door whose
// footprint, grown by `reach` (the bake's door margin), holds its centre in xz, at most `below` under the door's bottom and
// not above its top; the nearest footprint wins.
NativeDoorKeys nativeDoorKeys(const std::vector<kworld::AreaBuilding>& buildings, double reach = 8.0, double below = 10.0);

struct NativeTileStats
{
	std::size_t faces = 0; // faces placed, once per tile they reach
	std::size_t polys = 0;
	std::size_t slivers = 0; // polygons with no area on the 1/8 u vertices, kept as bridges
	std::size_t fanned = 0; // faces whose outline is not simple (after the spike and pinch repair): left out of the tile, once per tile they reach
	std::size_t ownCorners = 0; // faces placed on their own corners: the vertex joins made their outline cross itself (once per tile they reach)
	double areaIn = 0.0; // xz area (u2) of the faces given, inside the tiles asked for, on the corners they came with (kenshi-k16.7.306)
	double areaOut = 0.0, areaDuplicate = 0.0; // xz area (u2) of the polygons made / of the coincident copies left out (kenshi-k16.7.300: in = out)
	// polygon edges by the rule that found their partner: [1] the reversed edge, [2] the piece of the native opposite edge, [3] through a face that
	// left no polygon, [4] the same edge the same way round, [5] the last resort (any edge running back along it). A generated mesh: [3] to [5] are 0.
	std::array<std::size_t, 6> partnerRule{};
	std::size_t linkSnapped = 0; // doorway corners moved in xz onto the other mesh's (snapLinks), and the furthest of them (u)
	double linkSnapReach = 0.0;
	std::size_t linkSplits = 0; // points a streaming-link edge is split at (the other mesh's edge ends inside it)
	std::size_t offGrid = 0; // edge ends whose xz was off the cell grid coming in (a generated mesh: 0, kenshi-k16.7.300)
	std::size_t repaired = 0; // faces repaired by union (once per tile they reach)
	double repairStep = 0.0; // worst height of a repaired corner minus that of its nearest original corner (u)
	std::size_t overfull = 0; // tiles past kMaxPolysPerTile, left out
	std::size_t duplicates = 0; // coincident polygons merged into one
	std::size_t joined = 0; // polygons of different faces joined into one inside the tile (generated meshes; kenshi-ffmi.31)
	std::size_t unsplit = 0; // corners dropped that split one edge two polygons share into two links (generated meshes; kenshi-ffmi.144)
	std::size_t openLinks = 0; // streaming-link edges with no partner in their tile and not on its border
	std::size_t stepsAcrossLine = 0; // shared edges of a generated mesh whose opposite lies in another tile: borders in their tile, not open shared (kenshi-k16.7.313)
	std::size_t oneWayLinked = 0, oneWayDropped = 0; // one-way neighbours made two-way / dropped (kenshi-k16.7.393)
	std::size_t openShared = 0; // edges with an opposite face that found no partner (welding or clipping lost it)
	// every open shared edge (kenshi-k16.7.307): its ends (world), source mesh / face / the face its opposite names, and why no partner was found:
	// 0 the mesh edge names no opposite, 1 its opposite left no polygon edge in this tile, 2 it did, but none runs along this edge
	struct OpenEdge
	{
		int tx, tz;
		std::array<double, 3> a, b;
		std::uint32_t mesh, face;
		std::int32_t oppositeFace;
		int cause;
	};
	std::vector<OpenEdge> openSharedEdges;
	std::size_t partnered = 0; // polygon edges joined to a neighbour polygon in their tile
	std::size_t doorPolys = 0; // polygons of door faces (faceData 4 / 5)
	std::size_t unkeyedDoors = 0; // ... that no door claimed
	int maxPolys = 0; // most polygons in one tile
	std::vector<std::array<int, 3>> tilePolys; // {x, z, polygons} of every tile built or left out over the cap
	std::vector<std::uint32_t> fannedFaces; // world-mesh faces that would not ear-clip (may repeat per tile)
	std::map<std::pair<int, int>, std::vector<std::uint32_t>> polyFace; // per tile, per polygon: its source face in the world mesh (0xffffffff: an interior), the fold census
	std::map<std::pair<int, int>, std::vector<std::array<std::uint32_t, 2>>> polySource; // per tile, per polygon: its source mesh (index into `meshes`) and face there
	std::map<std::pair<int, int>, std::vector<std::uint8_t>> topPolys; // per tile, per polygon in Detour order: 1 = from an object top (the fold census)
};

// The xz grid of the tile vertices (`cell`; heights are kept to 1/8 u). A shipped mesh takes 1/8 u; a generated one (knav::bakeZone) 1/64 u, the
// finest a float holds over the whole world, so the rounding folds no thin face (kenshi-k16.7.291).
inline constexpr double kShippedTileCell = 0.125;
inline constexpr double kGeneratedTileCell = 1.0 / 64.0;

// Converts the faces of `meshes` (any mix of zone world meshes and interiors) into the tiles `coords` of `config`'s grid,
// in `coords` order; tiles no face reaches are absent. Vertices are kept to `cell` in xz, 1/8 u in height.
// A generated mesh (`cell` under kShippedTileCell; kenshi-k16.7.306) is converted as it is: its corners are on the grid and so is every
// point where an edge crosses a tile line (ground::latticeMesh), so a face is cut to the tile at its own corners and triangulated there on
// exact arithmetic. No corner is joined to another, nothing is rounded, no triangle has no area, the area out is the area in, and an edge
// finds its partner by its reversed edge or by its opposite's name (a streaming link by its run); the repair rules are a shipped mesh's.
//
// `floorAt` (kenshi-k16.7.313): the terrain height under a point. A face lying on the sea plane (y = config.waterLevel) is the original's one flat water
// surface (shipped faceData 3, no depth in it), so its Shallow / Swim tag takes its depth from the ground under the polygon's centre, not from the
// polygon's own height (always 0 on the plane). Without it a plane polygon is Land.
using WaterFloor = std::function<double(double x, double z)>;
std::vector<BakedTile> nativeTiles(const NavConfig& config, const std::vector<native::Mesh>& meshes,
	const std::vector<TileCoord>& coords, const NativeDoorKeys& doorKeys = {}, NativeTileStats* stats = nullptr, double cell = kShippedTileCell,
	const WaterFloor& floorAt = {});

} // namespace knav
