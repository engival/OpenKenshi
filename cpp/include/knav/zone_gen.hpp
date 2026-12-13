#pragma once

// A zone's tiles from our own generators (kenshi-k16.7.189): knav::ground for the terrain and every building's shapes, knav::surfgen for
// the walkable buildings with an interior mask, one nativeTiles call. No Recast and no shipped tile; a building the generator throws on is
// reported (ZoneGenReport::failedIds), never baked another way.

#include "knav/ground.hpp"
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "knav/seeds.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/heightmap.hpp"

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace knav
{

struct GeneratedBuilding
{
	const kworld::AreaBuilding* building = nullptr;
	std::string id; // the building's id (the pointer can dangle in a cached copy)
	native::Mesh interior; // info set: a generated interior
	native::Mesh zoneSide;
	// debug (ZoneGenReport::surfStages): what each surfgen stage left, in the order they ran: (stage, rings of the interior call, of the zone side call)
	struct Stage
	{
		std::string name;
		std::array<std::vector<std::vector<std::array<double, 3>>>, 2> rings;
	};
	std::vector<Stage> stages;
	double min[2]{}, max[2]{}; // xz box of the building's shapes
	bool rayLanded = false; // the origin ray landed on a floor and seeded the prune (a ruin's, or any building with no node)
	int doorSeedKind = 0; // with doorSeeded: 0 the door shape's inside point with a ray hit, 1 the same with no hit (pivot height), 2 the door has no shape: its construction position
	bool gatewaySkipped = false; // a GatewayBuilding-class building: no Interior job, no interior side, nothing pruned (rwh.404 Q3)
	bool doorSeeded = false; // its prune seed is its door's inside stand point (a building with a door object; checked before the origin ray)
	bool nodeSeeded = false; // its prune seed is its first location node (else the lowest walkable piece, or a ruin's ray)
};

struct ZoneGenReport
{
	// debug input (the helper's viewer, kenshi-ffmi.57): called in the bake's own order, once per step, with the step's name and its polygons in world
	// coordinates. Only the zone's own bake calls it (a window built earlier for another zone's rim has no ground steps). Empty: nothing is copied.
	struct StepPoly
	{
		std::vector<std::array<double, 3>> ring;
		int cls = 0;	// 0 ground, 1 top, 2 door, 3 interior, 4 zone side, 5 dropped by this step
	};
	std::function<void(const char* step, const std::vector<StepPoly>& polys)> onStep;
	bool surfStages = false; // in: generateBuildings keeps each building's surfgen stages (GeneratedBuilding::stages); bakeZone sets it with onStep
	std::size_t buildings = 0; // generated
	std::size_t doorSeeded = 0, gatewaySkipped = 0; // seeded from the door's inside point / GatewayBuilding class, no interior job
	std::size_t nodeSeeded = 0, raySeeded = 0, fallbackSeeded = 0; // generated buildings seeded from a location node / the origin ray / the lowest piece (no node, no landing) (ruins, seeded by their ray, are in neither)
	std::size_t buildingsFailed = 0; // the generator threw: no interior, no tops; the building still cuts the ground
	std::vector<std::string> failedIds;
	std::vector<std::string> failedWhy; // the exception text of each failedIds entry (same index)
	// bakeZone (the cutover: ground + surfgen, no Recast)
	std::size_t groundFaces = 0, topFaces = 0; // the zone window's faces, and the walkable tops among them
	std::size_t reflexFaces = 0, selfOverlapFaces = 0; // the welded mesh's faces with a reflex corner (turn against the face's winding over 0.01 u^2), and those whose vertex-0 fan overlaps itself (concave faces: a count of non-convex faces, not of folds)
	std::size_t weldMoved = 0; // vertices ground::weldMesh moved to another position (0: the seams are made on shared vertices)
	ground::LatticeStats lattice, interiorLattice; // ground::latticeMesh over the window's mesh / summed over the interiors (kenshi-k16.7.300)
	std::size_t welded = 0, weldSplit = 0, weldPaired = 0, seamPruned = 0; // ground::weldMesh: copies of one position made one / vertices put into a boundary edge / edge pairs made opposites; tops the seam prune dropped
	std::size_t collinearDropped = 0; // ground::dropCollinearWallVertices after the weld
	ground::SurroundedStats surrounded; // ground::removeSurroundedVertices after the doors are painted (kenshi-ffmi.31)
	ground::LatticeStats surroundedLattice; // the lattice pass after it (the new edges' tile-line corners)
	std::size_t stitched = 0; // rim vertices inserted by stitchRims over the four neighbour windows
	std::size_t doorFaces = 0; // door keys that got their face (cutSlabDoors; the doorways with no door, key 0, count as one)
	std::size_t doorFacesPainted = 0, doorsFromShapes = 0; // always 0: the painted doors and the strips are gone (cpp/deprecated/knav/door_strips.cpp)
	std::size_t doorsUnkeyed = 0; // doors that got no face: the slab found no four points on the mesh
	// the floor label (labelFloors, NAVMESH_CACHE.md "Floor label"): building parts with a floor and of them stairs, faces cut at a 70 % line / left whole
	// across one (concave), faces tagged stair top, faces over a part but outside its interior-mask volume
	std::size_t floorParts = 0, floorStairs = 0, floorCut = 0, floorUncut = 0, stairTopFaces = 0, floorOutdoorsOnPart = 0;
	// the cut's link carry (FloorLabelStats): faces that took a corner from a split partner, pairs lost (0), stretches unpaired, doorway edges split,
	// opposite asymmetry (0), face components added (0)
	std::size_t floorTouched = 0, floorPairsLost = 0, floorPartsUnpaired = 0, floorLinkedSplit = 0, floorAsymmetry = 0, floorComponentsLost = 0;
	std::size_t tiles = 0, overfullTiles = 0; // tiles built / left out over the polygon cap
	int maxPolys = 0; // most polygons in one tile
	std::size_t openLinks = 0, openShared = 0, stepsAcrossLine = 0; // NativeTileStats: streaming-link / shared edges that found no partner polygon
	std::map<std::pair<int, int>, std::vector<std::uint32_t>> polyFace; // see NativeTileStats::polyFace
	std::vector<NativeTileStats::OpenEdge> openSharedEdges; // see NativeTileStats::openSharedEdges
	std::map<std::pair<int, int>, std::vector<std::array<std::uint32_t, 2>>> polySource; // see NativeTileStats::polySource
	// with wantWelded: every mesh nativeTiles was given (0 the zone's, then the interiors), and the same before the lattice pass (0: preWeldWorld's copy is not repeated, left empty)
	std::vector<native::Mesh> finalMeshes, preLatticeMeshes;
	std::vector<std::uint32_t> fannedFaces;
	std::size_t weldCutRefused = 0;
	std::size_t nativeRepaired = 0;
	std::size_t nativeOffGrid = 0; // edge ends the tile converter had to round in xz (the invariant: 0, the meshes are made on its grid)
	double tileAreaIn = 0, tileAreaOut = 0, tileAreaDuplicate = 0; // xz area of the faces nativeTiles was given, inside the zone's tiles / of its polygons / of the coincident copies it left out
	std::array<std::size_t, 6> partnerRule{}; // NativeTileStats::partnerRule
	std::size_t linkSnapped = 0, linkSplits = 0; // NativeTileStats: doorway corners the link snap moved, points link edges are split at
	double linkSnapReach = 0;
	std::size_t nativeOwnCorners = 0; // faces nativeTiles placed on their own corners (the vertex joins made their outline cross itself)
	double nativeRepairStep = 0.0; // see NativeTileStats::repairStep
	std::size_t nativeFanned = 0; // faces nativeTiles could not ear-clip
	std::map<std::pair<int, int>, std::vector<std::uint8_t>> topPolys; // see NativeTileStats::topPolys
	ground::Stats groundStats; // the zone window's ground::Stats (with wantWelded: the tops' overlap census too)
	bool wantWelded = false; // input: keep weldedWorld (a copy of the whole zone mesh; the fold census asks for it)
	native::Mesh preWeldWorld; // the same before weldMesh (after stitchRims and pruneJoined)
	native::Mesh weldedWorld; // the world mesh after weldMesh, before nativeTiles (the fold census)
	native::Mesh finalWorld; // the world mesh nativeTiles was given (weldedWorld after the collapsed faces were dropped): polyFace indexes this one (kenshi-k16.7.229)
	std::vector<std::array<int, 3>> tilePolys; // {x, z, polygons} per tile reached, over the cap or not
	std::map<std::string, double> topKept; // kept top area (xz u2) per source label (a building id, "foliage", "feature @ x, z")
	double msGround = 0, msSurf = 0, msTiles = 0;
	// the generated interiors as nativeTiles got them: building id, the xz centre of the building's box, walkable area (xz u2); the area table (kenshi-k16.7.293)
	struct InteriorArea
	{
		std::string id;
		double x = 0, z = 0, area = 0;
	};
	std::vector<InteriorArea> interiors;
	// the world cull (ground::cullUnseeded): faces dropped from the zone's mesh, their xz area by kind, the windows it read, components kept undecided at the window cap
	std::size_t cullFaces = 0, cullWindows = 0, cullCapped = 0;
	double cullTopArea = 0, cullGroundArea = 0;
	double cullKeptArea = 0; // faces with no seed in the zone's own window that a neighbour's seed reaches (the original, pruning per zone, has none of these)
	std::size_t cutPolys = 0; // top polygons of the finished tiles that no link joins to a ground or interior polygon or to the zone's rim: flags 0 (NavMesh::pruneFrom)
	double cutArea = 0; // their xz area
	// trace (kenshi-k16.7.293): xz area of the top faces in a component (opposite edges only) with no ground face and no seam or rim edge, on the mesh
	// right after the cull and on the mesh nativeTiles is given; cutArea beyond the latter was lost in the tile build
	double topsUnlinkedAfterCull = 0, topsUnlinkedFinal = 0;
};

// The buildings of `area` the generator takes, generated (a throwing building is counted in `report` and left out). With `config`, only
// the buildings whose box (plus 16 u) meets its tile window: a neighbour zone's building touches none of its tiles.
std::vector<GeneratedBuilding> generateBuildings(const kworld::AreaGeometry& area, ZoneGenReport* report = nullptr, int threads = 1, const NavConfig* config = nullptr);

// A zone's prune seeds as xz points: its probes (seeds.def, else the 3 x 3 grid) and the building origins.
std::vector<std::array<double, 2>> zoneBakeSeeds(const kworld::Heightmap& terrain, const kworld::AreaGeometry& area,
	const std::vector<Point>& seedsDef, kworld::ZoneCell zone, float waterLevel);

// The ground windows of a bake run, each built once from its own zone's gathered area and seeds (kenshi-k16.7.215). bakeZone takes its own
// window and its four neighbours' rims from here, so a zone's mesh and its neighbours' agree by construction; a window is built by the first
// zone that needs it (as a neighbour or as itself). A scan in row order lets bakeZone drop the entry two rows back. `gather` gathers a zone's area.
struct GroundWindows
{
	struct Entry;
	std::function<kworld::AreaGeometry(kworld::ZoneCell)> gather;
	std::vector<Point> seedsDef;
	std::map<std::pair<int, int>, std::shared_ptr<Entry>> entries;
	// A building was placed, removed or changed in `zone`: the windows that can hold any of it (the zone's and the eight around it, as far as a
	// gather sees a building) are dropped, so the next bake of the zone builds them again from the data as it is now (kenshi-k16.7.293).
	void invalidate(kworld::ZoneCell zone);
};

// The cutover bake of a zone (config = configForWorldZones(zone, zone)): every tile of its window from knav::ground (terrain, every
// building's shapes as cutters, walkable tops of no-mask buildings, foliage and features) and knav::surfgen (masked buildings: interior
// meshes, zone sides joined as tops, door faces painted), the window stitched to its four neighbours' rims, and one nativeTiles call.
// `seeds`: the prune's xz points (zoneSeeds + buildingSeeds). No Recast, no shipped tile, no fallback: what could not be built is in `report`.
// The world cull (ground::cullUnseeded) runs per zone: a component with no seed in the zone stays only if it reaches seeded ground over the
// seams; with `windows` it reads whatever zone windows the component leads through, without only the four neighbours (built from this zone's data).
std::vector<BakedTile> bakeZone(const NavConfig& config, const kworld::Heightmap& terrain, const kworld::AreaGeometry& area,
	const std::vector<std::array<double, 2>>& seeds, int threads, ZoneGenReport* report = nullptr,
	GroundWindows* windows = nullptr, kworld::ZoneCell zone = {});

// Run first on every thread bakeZone starts itself (a Windows thread does not inherit its creator's priority; the host passes the bake
// priority here, knav calls no OS API). nullptr = none. Set before baking starts.
void setWorkerThreadInit(void (*init)());

} // namespace knav
