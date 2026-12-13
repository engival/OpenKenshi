#pragma once

// PhysX collision files and placed collision geometry
// (docs/formats/COLLISION_FORMAT.md). Port of tools/collision.py and
// tools/building_geometry.py. Standard library only.

#include "kworld/foliage.hpp"
#include "kworld/layouts.hpp"
#include "kworld/zones.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kdata {
class GameData;
struct Record;
} // namespace kdata

namespace kworld {

// One shape of a collision file, actor and shape poses applied, in Ogre y-up
// axes (the z-up fold (x, y, z) -> (x, z, -y) is done), before placement.
struct CollisionShape
{
	// Boxes, capsules, spheres and convex hulls: a closed solid. Triangle
	// meshes are surfaces (their winding is whatever the cooker wrote).
	bool closed = false;
	std::vector<float> vertices; // xyz triples
	std::vector<std::uint32_t> indices; // triangle triples, outward = CCW
	// The shape's frame, folded: R = actor globalPose * shape localPose; axes holds R's columns
	// (the shape's local x, y, z) at unit length. actor is the actor's origin. half: a box's half
	// extents along those axes (0 for other kinds).
	std::array<float, 9> axes{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	std::array<float, 3> actor{};
	std::array<float, 3> half{};
};

struct CollisionModel
{
	std::vector<CollisionShape> shapes;
	std::size_t planes = 0; // infinite ground planes: skipped
};

// Parses an NXUSTREAM2 XML collision file. Throws Error when the text is
// not a collision collection or a cooked blob does not decode.
CollisionModel parseCollisionXml(std::string_view text);

// The triangles of an Ogre binary .mesh (a drawn mesh) as one open shape, every triangle-list submesh together. Throws Error when the
// bytes are not a mesh or hold no triangles. For a map feature with no collision file (the solid features list).
CollisionModel parseOgreMeshShell(std::string_view bytes);

// The solid features list (data/fixups/solid_features.tsv; kenshi-ffmi.38, user 2026-12-03: "by whitelist"): the MAP_FEATURES records
// with a drawn mesh and no collision file that are solid for us. First line "# kenshi-solid-features 1", then one record per line:
// stringID, a tab, a note (lines starting with # and blank lines skipped). Returns the stringIDs; "" or a missing file gives none.
// Throws Error on a file without the first line.
std::vector<std::string> readSolidFeatures(std::string_view path);
// $KSIM_SOLID_FEATURES (an empty value = no list), else simdata/fixups/solid_features.tsv beside the executable, else the source tree's data/fixups/solid_features.tsv when it exists, else empty.
std::string defaultSolidFeaturesPath();

// BUILDING `path mode` (fcs.def: IGNORE, PROJECTED, OBSTACLE, WALKABLE; the
// integer order is that of the description, confirmed by the data: 0 holds
// signs and tents, 1 small tables and barrels, 2 doors and ovens, 3 houses,
// walls, ramps).
enum class PathMode
{
	Ignore = 0,
	Projected = 1,
	Obstacle = 2,
	Walkable = 3,
};

// How a placed shape enters the navmesh.
enum class NavUse
{
	Walkable, // rasterised walkable; closed shapes also fill their interior
	Obstacle, // solid, not standable on top
	Projected, // 2D footprint cut through all heights, not rasterised
	Door, // a doorway: never geometry, its footprint marks the passage (knav/door.hpp)
};

// A door's identity across the bake, the cache and the runtime: FNV-1a 64 of its id string.
using DoorKey = std::uint64_t;
DoorKey doorKey(std::string_view id) noexcept;
// "cellX,cellZ/instanceID" of a placement; a door is that plus "#n", n the index in the
// building's `doors` reference list.
std::string placementId(const PlacedInstance& placed);
std::string doorId(const PlacedInstance& placed, std::size_t index);
// A placement spawned as a ruin: its squad template's SQUAD `building ruined` (the Hub's 21). A ruin has no doors; its doorways
// stay (kinspect: building setup spawns the `doors` refs only while not destroyed). UNSURE: the exe's extra vf 0x348 gate.
bool placementRuined(const kdata::GameData& gameData, const PlacedInstance& placed);

// One shape placed in the world.
struct WorldShape
{
	NavUse use = NavUse::Walkable;
	DoorKey door = 0; // NavUse::Door only; 0 = a doorway with no door (a ruin's)
	bool closed = false;
	// A convex solid whose interior the bake fills by column (bake.cpp "volume fill") instead of
	// by footprint: the shapes `closed` leaves open because they must keep a sloped top (stairs,
	// gateway bodies). The ground inside them is not walkable; their top surface is. On an open
	// foliage obstacle shell (a rock) it means: cut the xz cover of its triangles (knav bake.cpp rockShell).
	bool solid = false;
	bool foliage = false; // a generated foliage instance (a rock, a tree), not a placed building
	std::vector<float> vertices;
	std::vector<std::uint32_t> indices;
	std::array<float, 3> min{};
	std::array<float, 3> max{};
	// CollisionShape's frame after placement (axes rotated, actor placed, half scaled); the door
	// pick moves a leaf by it (kinspect door_pick.md).
	std::array<float, 9> axes{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	std::array<float, 3> actor{};
	std::array<float, 3> half{};
	// Walkable only inside this convex region (planes nx, ny, nz, d; inside: n . p <= d), cut outside: the upper floors and
	// stairs of a building with an interior mask (the original bakes them only in the building's interior mesh, carved to
	// its mask hull; kinspect findings/navgroups_static.md, navinterior_cut.md). Null: no clip.
	std::shared_ptr<const std::vector<std::array<float, 4>>> keepInside;
	// A shape of an upper-floor (`building floor` >= 1) or stairs part, whether or not the mask clip (keepInside) could be built: a
	// mask with no box (Outpost s-IV's) has no planes, so keepInside stays null there. ksim's BuildingSite floors read it (kenshi-k16.6.277).
	bool upperPart = false;
	bool stairPart = false; // a stairs part: its treads are left out when measuring floor slabs
	// The exe's collision group 9 (floor-0 default part: `building floor` 0, not stairs, not `is unwalkable roof`, the building not furniture; kinspect navgroups_static.md): the one group the
	// interior seed's ray hits (rwh.370). Walls of such a part are in it.
	bool group9 = false;
	// The original's floor of a walkable building part (`building floor`, clamped 0..3 as the exe's part loader 14055f6e0 stores it; with stairPart:
	// PhysX group 15+N, else 9+N; kinspect camera_rts.md section 6). -1: not a floor (furniture, an unwalkable roof, a door, foliage, a feature).
	// The navmesh floor label reads it (kenshi-ffmi.126).
	std::int8_t floor = -1;
	// The part this shape came from: its index among the building's chosen parts (one PhysX actor in the exe; the auto floor's 70 % stairs line is
	// measured on the actor's box, so the shapes of one part go together). -1: not from a part (a mask, a boundary, foliage, a feature).
	std::int16_t partIndex = -1;
	// The building's interior volume, on every shape of a walkable building with an interior mask whose BUILDING `interior terrain` is 0: one convex
	// plane set per mask box, the volume being their union (a Longhouse's mask is three boxes of different yaw and height). The bake does not rasterise
	// the terrain inside it, so the interior floor stands alone (kenshi-rwh.90: "building interior includes terrain for generating navmesh", default
	// off; a sunk house is walkable under the dune). Null: the terrain stays.
	std::shared_ptr<const std::vector<std::vector<std::array<float, 4>>>> carveTerrain;
	// The world positions of this shape's building's use nodes (`is node`, `node type` 4: where a user stands at a bed, a counter, a seat). The
	// bake spares the spans within reach of them from a prop's body clearance (knav bake.cpp), so a furniture piece stays usable. Null: none.
	std::shared_ptr<const std::vector<std::array<float, 3>>> useNodes;
	// The world position of the building's first LocationNode of `node type` 0 or 1 (shopkeeper / general), in `inst` order: where the exe seeds
	// the interior prune (rwh.290, rwh.370). On every shape of the building; empty: the building has none.
	std::optional<std::array<float, 3>> seedNode;
	// A separately placed furnishing (barrel, counter, bed, crate, table, rack: a layout item, or a building record with `is interior furniture`), never a building's shell (walls, floors, stairs). Only these get the bake's hard
	// body clearance (kenshi-k16.7.89).
	bool furniture = false;
	// A ruin's `destroyed boundary` mesh (kenshi-k16.7.294): an outline of walls through the floor. A cutter of the interior job only (surfgen; the ground skips it, kenshi-k16.7.373), and the surface
	// generator keeps a ruin's interior floor inside the outline it closes.
	bool boundary = false;
	// The BUILDING_PART record this shape came from (addBuilding's exterior and interior parts; null for doors, masks, foliage, features): the build
	// placement tests box each `affects footprint` part on its own (kenshi-00zbd.36).
	const kdata::Record* part = nullptr;
};

// The BUILDING fields that decide how a placement affects the navmesh.
struct BuildingNav
{
	PathMode pathMode = PathMode::Obstacle;
	float buildThreshold = 0.0f; // percent built before walls enter the navmesh
	bool destroyedNavmesh = false; // a destroyed building leaves the navmesh
	// Spawned as a ruin (placementRuined): no doors, but the doorways stay open: their shapes are still NavUse::Door,
	// with door key 0 and not in `doors`.
	bool ruined = false;
	bool gateway = false; // walk under it on the terrain: its solids do not fill
	// The exe's GatewayBuilding class (vf+0x3d8 != 0): the factory builds it for a BUILDING with `is wall gate` (rwh.209, rwh.404; this includes the one
	// ramp record with no `doors` ref). Such a building gets no Interior job (rwh.402, rwh.404 Q3).
	bool wallGate = false;
	// The first non-removed entry of the `doors` list (the exe's vf+0x3e0 door, rwh.404 Q1) of an intact building: its key (as in `doors`, though the door may have
	// no collision and so no entry there) and its record's `door navmesh axis`. A ruin has none.
	bool hasDoor = false;
	DoorKey firstDoor = 0;
	int doorNavAxis = 0;
	bool enforceCeiling = false; // the exe's building+0xc3: indoors on every floor but the ground, ray or no ray (indoors_state.md section 1)
	// The exe's building+0xc2: a cave, a lab (Ancient Lab, Metal Warehouse, Ash Dome). The weapon `indoors mod` is skipped inside one
	// (indoors_state.md section 2); it does not change the indoors state itself.
	bool cavernous = false;
	// The BUILDING record's `is shelter`: its roof stops acid rain for someone under it (weather_acid_rain.md section 5).
	bool shelter = false;
	bool interiorTerrain = false; // BUILDING `interior terrain`: the terrain stays inside the interior volume (WorldShape::carveTerrain)
	std::vector<DoorKey> doors; // the doors of this placement; their shapes are NavUse::Door
};

// What building and foliage lookup found, for the coverage report.
struct CollisionCoverage
{
	std::size_t placements = 0;
	std::size_t placementsWithCollision = 0; // at least one collision part
	std::size_t placementsRenderOnly = 0; // parts, none with collision, some render mesh
	std::size_t placementsNoGeometry = 0; // no parts, or nothing but empty parts
	std::size_t placementsMissingTarget = 0;
	std::size_t parts = 0; // parts the placements selected
	std::size_t partsWithCollision = 0;
	std::size_t partsRenderOnly = 0; // skipped: render-mesh fallback not done
	std::size_t partsNoGeometry = 0;
	std::size_t partsFlagged = 0; // `passable` or `no collision`
	std::size_t partsRuinRemoved = 0; // a ruin's upper-floor and interior-stair parts with no `destroyed mesh`
	std::size_t partsFileUnreadable = 0; // named collision file missing or bad
	std::array<std::size_t, 4> pathModes{}; // placements by PathMode
	std::size_t gatewayPlacements = 0;
	std::size_t doors = 0; // door children placed
	std::size_t doorsWithoutCollision = 0; // door children with no collision file: no doorway
	std::size_t foliageInstances = 0;
	std::size_t foliageWithCollision = 0;
	std::size_t foliageWalkable = 0; // FOLIAGE_MESH `walkable` collisions
	std::size_t foliageCutters = 0; // `navmesh cutter` boxes (no collision)
	std::size_t furniture = 0; // interior layout pieces placed
	std::size_t furnitureWithCollision = 0; // ... that added shapes
};

struct FeaturePlacement;

// Resolves record file names (case-insensitively, under dataDir), caches
// parsed collision files and places buildings and foliage in the world.
class CollisionLibrary
{
public:
	CollisionLibrary(std::string_view dataDir, const kdata::GameData& gameData);

	// Appends the collision shapes of one building placement (terrain-relative
	// y already resolved in `placed`). Part selection follows
	// tools/building_geometry.py select_parts, with a stable hash of the
	// instance id standing in for the game's random roll.
	// Returns the building's navmesh fields, nullopt for a missing target.
	// PathMode IGNORE appends nothing.
	// `interiors` also adds the collision of the `interior` parts (floors, staircases) of a WALKABLE
	// building; on by default (interiors are seamless world space, docs/formats/NAVMESH_CACHE.md
	// "Positions on several floors"). Pass false only to compare against the old exterior-only bake.
	// `furniture` (or the record's `is interior furniture`): PROJECTED parts go in as OBSTACLE, which stays within the piece's
	// own height band; a projected cut runs through every floor, so a table on floor 1 would cut floor 0.
	std::optional<BuildingNav> addBuilding(const PlacedInstance& placed,
		std::vector<WorldShape>& out, CollisionCoverage& coverage, bool interiors = true, bool furniture = false);

	// Appends the collision of a placement's interior layout furniture (layouts.hpp): each item placed in the building's
	// frame and added as furniture. Counts go to coverage.furniture*, not the placement counts. Returns the pieces placed.
	std::size_t addFurniture(const PlacedInstance& building, const InteriorLayout& layout,
		std::vector<WorldShape>& out, CollisionCoverage& coverage);

	// Appends the collision of the building's `interior mask` parts: the indoors trigger hull (INTERIORS.md, the exe's "am I
	// indoors" test; a box in the Storm House). Nothing and false when the building has no mask or its file is unreadable.
	bool addInteriorMask(const PlacedInstance& placed, std::vector<WorldShape>& out);

	// Appends the drawn mesh of the building's `interior mask` parts (the part's `phs or mesh`, e.g. Storm_House_01_Interior_MASK.mesh): the game's
	// terrain clip in an interior (docs/reference/INTERIORS.md D2, C31), the volume of the interior test (kenshi-k16.7.596). Triangle shapes, `out`
	// untouched and false when a mask part has no readable mesh.
	bool addInteriorMaskMesh(const PlacedInstance& placed, std::vector<WorldShape>& out);

	// Appends the collision of one foliage instance, if its FOLIAGE_MESH
	// names a collision file (walkable only if `walkable`), else a box of
	// `navmesh cutter` radius times the instance scale. Returns whether it added shapes.
	bool addFoliage(const FoliageInstance& instance, std::vector<WorldShape>& out,
		CollisionCoverage& coverage);

	// Appends the collision of one map feature (features.dat) whose record names a `collision` file: placed with its pose and
	// per-axis scale, NavUse::Walkable, unfilled (a bridge is walked under as well as over, BRIDGE_FEATURE.md). False when the
	// record has no readable collision (hidden markers, render-only pieces) or the rotation is not finite.
	// A record on the solid features list (below) with a mesh and no collision file adds its drawn mesh as an open NavUse::Obstacle shell (below).
	bool addFeature(const FeaturePlacement& placement, std::vector<WorldShape>& out);
	// Solid features (kenshi-ffmi.38, user 2026-12-03: "There's no reason to be teleporting through solid rock"; "by whitelist"): a
	// MAP_FEATURES record on the list (readSolidFeatures; the constructor reads defaultSolidFeaturesPath) with a mesh and no collision
	// file cuts the ground with its drawn mesh, as an obstacle with no walkable top. The original has no body for these and walks
	// through them (the pillar at Squin's wall end, -63499, 17330; Greyshelf, 42930, 65067). The ground's band rule decides what is
	// cut: only ground inside the mesh, so a mesh under the terrain cuts nothing. A record not on the list stays as the original has
	// it: 109 records have a mesh and no collision file, many placed where a body would break the ground
	// (docs/reference/MAP_FEATURE_NOCOLLISION_STATIC.md). Set before the first gather: it changes what addFeature and featureReach return.
	void setSolidFeatures(std::vector<std::string> recordIds);
	const std::vector<std::string>& solidFeatures() const { return solidFeatures_; }
	// How far from its position a placed feature's collision can reach (the largest vertex distance of its model times the largest scale
	// axis), 0 when it has no readable collision. Lets a window gather a feature whose bound spans into it from a farther cell
	// (kenshi-k16.7.197).
	double featureReach(const FeaturePlacement& placement);
	// Forgets the parsed models (pointers from model() are invalid after it; the next use parses again).
	void dropModels() { const std::lock_guard<std::mutex> lock(modelMutex_); models_.clear(); } // the caller keeps gathers out (AreaGatherer's lock)
	// Every model file a gather has read since construction (paths as found under the data dir; survives dropModels), sorted: the nav
	// cache manifest hashes their content (kenshi-k16.7.599.1).
	std::vector<std::string> usedFiles() const { const std::lock_guard<std::mutex> lock(modelMutex_); return { usedFiles_.begin(), usedFiles_.end() }; }

private:
	// nullptr when the record names no file, the file is absent or bad.
	const CollisionModel* model(const std::string& recordPath, bool& unreadable);
	bool partHasMesh(const kdata::Record& part) const;
	// The file a feature record's shapes come from: its collision file, else for a record on the solid list its drawn mesh (`drawn` set), else "".
	std::string featureFile(const kdata::Record& record, bool& drawn) const;

	const kdata::GameData& gameData_;
	std::vector<std::string> solidFeatures_; // sorted stringIDs
	mutable std::mutex modelMutex_; // models_ and reach_: gathers run in parallel (kenshi-k16.24.14); model pointers stay valid until dropModels
	std::unordered_map<std::string, double> reach_; // collision file -> largest vertex distance (featureReach)
	std::unordered_map<std::string, std::string> files_; // lower-case relative path -> path
	std::map<std::string, std::unique_ptr<CollisionModel>> models_; // null = unreadable
	std::set<std::string> usedFiles_; // every file model() resolved (usedFiles)
};

// The planes (nx, ny, nz, d; inside: n . p <= d) of the ONE convex hull of every point of the given interior-mask shapes
// (CollisionLibrary::addInteriorMask): the mask volume of NAVMESH_GENERATOR.md section 0. Empty with fewer than 4 points.
std::vector<std::array<float, 4>> interiorMaskHull(const std::vector<WorldShape>& mask);

// The hull memo on disk (kenshi-k16.7.633; docs/formats/NAVMESH_CACHE.md "Linked navmesh image" "Key and invalidation" is the same pattern). The stamp is
// kHullPlanesVersion mixed with `dataKey` (the load order's kworld::dataHash). HAND-BUMP kHullPlanesVersion with any change to the hull scan
// (tests/kworld_hull_planes pins hullPlanesCanaryDigest and says "bump kHullPlanesVersion"). A missing, mismatched or truncated file loads
// nothing (note says why) and the scan runs: never a failed start.
constexpr std::uint32_t kHullPlanesVersion = 1;
std::size_t loadHullPlanesCache(const std::string& path, std::uint64_t dataKey, std::string& note); // entries added to the memo
bool saveHullPlanesCache(const std::string& path, std::uint64_t dataKey, std::string& err); // every memo entry
std::size_t hullPlanesLoaded(); // entries loaded from disk since start / clear
std::size_t hullPlanesScanned(); // memoised-size scans run since start / clear
std::size_t hullPlanesMemoSize();
void clearHullPlanesMemo(); // tests
std::uint64_t hullPlanesCanaryDigest(); // FNV over the plane bits of a fixed small point set

// A building's interior space: the interior mask's drawn mesh when the building has one (CollisionLibrary::addInteriorMaskMesh: the game's terrain clip,
// kenshi-k16.7.596, user 2026-12-09), else the mask's collision shapes as PARTS (one convex volume per shape: the hull of that shape's own points).
// The ONE test of what lies inside a building (kenshi-k16.7.585): the bake's interior cull and the client's art clip both call it. The one hull of
// all the points (interiorMaskHull, the carver's) reaches into open air between and beside the parts (Holy Farm: a crossbow's leg beside a house).
// The mask meshes are not closed solids (a few open edges) and not convex (stair overhangs, wings), so inside is the generalized winding number
// of the triangles about the point (|w| > 1/2), which a crack or a mixed winding does not upset.
struct InteriorMaskMesh
{
	std::vector<float> triangles; // 9 floats per triangle
	std::array<float, 3> min{}, max{};
};
struct InteriorMaskVolumes
{
	std::vector<InteriorMaskMesh> meshes; // one per mask mesh shape
	std::vector<std::vector<std::array<float, 4>>> parts; // planes (nx, ny, nz, d; inside: n . p <= d) per part, when there is no mesh
};
// A mesh mask shape (half == 0) departs from convex by this much at most to count as a part (the collision-shape fallback: its hull would cover air).
constexpr double kMaxMaskNonConvexity = 0.5;
// How far a mesh shape departs from convex: the largest, over its triangle planes, of the smaller distance a vertex lies on either side (0 = convex).
double meshShapeNonConvexity(const WorldShape& s);
// The volumes of a building: `mesh` (the placed mask mesh, null or empty: none) as the meshes, else `mask` (its collision shapes) as the parts.
InteriorMaskVolumes interiorMaskVolumes(const std::vector<WorldShape>& mask, const std::vector<WorldShape>* mesh = nullptr);
// True when the point lies inside the volumes; with a margin, also each of its six axis neighbours at that distance (the point is that deep).
bool insideInteriorMask(const InteriorMaskVolumes& volumes, const std::array<double, 3>& point, double margin = 0.0);
// Clips one triangle (3 points) against the union: appends to `outside` (triangles, 3 points each) what lies outside the volumes, and returns
// true when any of the triangle lay inside (`outside` then holds the remainder, maybe nothing); false: nothing of it is inside, `outside` is untouched.
// Parts clip exactly; a mesh splits a triangle with an inside and an outside corner (or sample) in up to 4 rounds of quarters, classed by their centroid.
bool cutTriangleOutsideInteriorMask(const InteriorMaskVolumes& volumes, const std::array<std::array<double, 3>, 3>& triangle,
	std::vector<std::array<double, 3>>& outside);

// World placement of one model: pos + R(qw, qx, qy, qz) * (scale * v).
void placeModel(const CollisionModel& model, const std::array<double, 3>& pos,
	const std::array<double, 4>& quatWxyz, double scale, NavUse use, bool fill,
	std::vector<WorldShape>& out);

// As above with a per-axis scale (map features: kenshi-k16.7.194); a negative product mirrors, the winding is flipped to match.
void placeModel(const CollisionModel& model, const std::array<double, 3>& pos,
	const std::array<double, 4>& quatWxyz, const std::array<double, 3>& scale, NavUse use, bool fill,
	std::vector<WorldShape>& out);

} // namespace kworld
