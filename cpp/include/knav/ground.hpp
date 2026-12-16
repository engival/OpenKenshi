#pragma once
// knav::ground: a bespoke terrain navmesh generator (kenshi-ffmi.2), no Recast, no voxels. The terrain is a height grid, one level by
// construction, so the job is 2.5D:
//   1. the grid as triangles (2 per cell, always split on the (i,j)-(i+1,j+1) diagonal, as the original), the walkable ones kept (slope <= 40 deg, the original's
//      zone setting, navbake_static C42);
//   2. greedy vertex removal, cheapest first: an inner vertex goes when every original sample it covered stays within `heightError` of the
//      new surface; a border vertex (walkable / not) by the original's border rule (rwh291): projected cap area under `borderArea`
//      (concave: `concaveArea`) and height off the chord within `borderHeight`, plus the same sample check;
//   3. planar merge of the triangles into convex polygons (Hertel-Mehlhorn, normals within `planarCos`);
//   4. seed pruning: a component survives if it holds a seed point (the original's 3x3 probe grid per zone, C31 / C42). One that holds none but
//      touches the rim is undecided and stays (Stats::faceSeeded 0): cullUnseeded follows it over the neighbouring windows (kenshi-k16.7.293).
// The window rim is pre-simplified on its own samples (Douglas-Peucker, `heightError`) so two neighbouring windows keep the same rim vertices.
// The order (kenshi-k16.7.297; docs/reference/GROUND_NAVGEN.md "Simplify after the join"): the terrain grid is built (step 1); the tops' faces are
// made (one surfgen call per cluster of walkable shapes, section 12 step 1); then the tops' pieces and the obstacles (Cutter, below) are cut into
// the terrain: each touched ground triangle splits into convex pieces along the pieces' and cutters' xz edges and the lines where their planes
// cross ground + cutBase / + characterHeight, each piece kept or dropped by its centre, T-junctions repaired, the pieces re-triangulated. A top
// face stays where it is more than cutBase over the terrain (computed once), and the ground is cut along the kept pieces' own edges, so the two
// borders are one line and share its vertices (where the two meet within cutBase: one vertex; where the top hovers: the same xz, a step in
// height). The simplifier (step 2) runs after, on the joined mesh: every seam vertex is fixed, so an edge with ground on one side and a top on the
// other is never a border it moves. A runtime rebake of a zone (a building placed or removed) runs the same code on the zone's window.
// Walkable tops of objects (section 12): linked to the ground and each other by the original's edge matcher (real steps only), pruned to what
// reaches the ground. Buildings' zone-side surfaces (surfgen) join as prebuilt tops (zoneSideCutter): the same insertion, prune to ground or seam.
//
// HARD RULE (user 2026-11-26, kenshi-k16.7.225): the walkable faces of one object (its tops, a building's zone side and interior floors)
// cover at most 2 x 2 zone cells (4608 u each). So a zone plus its 8 neighbours always holds every walkable face of every object that
// touches the zone. The rule is about walkable faces, not collision: an object that only blocks (cuts the ground, no walkable face) may be
// any size, and the cutter code must not assume a bound. Measured by tools/zone_span_audit.py over the shipped world, on whole collision
// footprints, which bound the walkable faces: every collision object stays within 2 x 2 (the widest is 6.6 k, Bones_Town_Ribs). The only
// 3 x 2 object is render-only (the Ashland Skylink). Code may rely on the rule. A mod that breaks it is to be refused at the bake, not
// handled (the check, on walkable faces: kenshi-k16.7.226).
#include <tuple>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "knav/native.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/heightmap.hpp"

namespace knav::solid
{
struct Solid;	// knav/special/convex_solid.hpp
}

namespace knav::ground
{

struct Grid
{
	int nx = 0, nz = 0;			// samples
	double x0 = 0, z0 = 0, step = 18;	// world position of sample (0, 0), spacing
	std::vector<double> y;		// nx * nz heights, row-major in z
	double at(int i, int j) const { return y[(std::size_t)j * nx + i]; }
	// The samples at half the step, (2 nx - 1) * (2 nz - 1) of them, when the source has them (makeGrid with an even stride); empty: none. What the
	// slope rule cuts a too steep triangle by (Params::slopeRefine).
	std::vector<double> half;
	double halfAt(int i2, int j2) const { return half[(std::size_t)j2 * (2 * nx - 1) + i2]; }
	// The contour ground's samples (Params::contour, kenshi-ffmi.144): the same half-step samples with one more all round where the heightmap has
	// them (the slope mask's central differences then agree across a window's rim), fineNx * fineNz from fineX0, fineZ0, spacing step / 2.
	// Empty: none (a hand-made grid; the generator then builds the grid triangles).
	std::vector<double> fine;
	int fineNx = 0, fineNz = 0;
	double fineX0 = 0, fineZ0 = 0;
};

// An obstacle the ground is cut by: one collision shape (a building part, a mask box, a rock), world triangles. The ground under it is
// removed where any of its solid spans reaches into (ground + cutBase, ground + characterHeight): hits on its triangles straight above /
// below the point, paired into spans, an odd count meaning a shell open at the bottom (a rock), each hit also a span of its own.
// `projected`: the xz cover cuts at every height (NavUse::Projected).
// `top`: the walkable tops it keeps (NAVMESH_GENERATOR.md section 12, kenshi-k16.7.197). Zone: the up-facing faces of a Walkable shape
// (a no-mask building's walkable parts, walkable foliage, a map feature: kept by the seed prune only). The triangles of a closed solid are wound outward.
// Every cutter but a prebuilt one also cuts the tops under it (Params::topClusters).
struct Cutter
{
	enum class Top { None, Zone };
	std::vector<std::array<double, 3>> tris;	// 3 points per triangle
	bool projected = false;
	Top top = Top::None;
	std::string label;	// where it came from (a building id, "foliage", "feature @ x, z"): the report's key
	// A building's zone side from surfgen (zoneSideCutter): faces already cut and linked as surfgen does. They keep their tops (terrain cut, links,
	// prune like any top) but cut nothing: not the ground (the building's own shapes did), not another top. A top component that touches one of
	// `seam` (the segments where the zone side meets the interior) stays too, though it reaches no ground.
	bool prebuilt = false;
	std::vector<std::array<std::array<double, 3>, 2>> seam;
	std::array<double, 3> min{}, max{};
	// The building's interior-mask carver (rwh381, the exe's 1403c4390): one convex solid per mask shape, as the exe hulls each shape alone (rwh406:
	// the carve is their union, an L or V mask keeps its hollow). Set, the cutter has no triangles: the ground is cut along each solid's planes and
	// the part inside any is removed, no height window (kenshi-ffmi.161, user 2026-12-15: "Proper cuts only"; the exe drops a whole piece by its
	// centre, which on the contour ground's large polygons takes or leaves tens of units). `min` / `max` are the box of all the shapes.
	std::shared_ptr<const std::vector<solid::Solid>> carve;
	// The same building's interior space by its mask parts (kworld::interiorMaskVolumes), what the interior cull tests against (kenshi-k16.7.585).
	std::shared_ptr<const kworld::InteriorMaskVolumes> maskParts;
	// An interior's floor (interiorFloorCutter): its doorway edges (`linked`, no face across). The ground this cutter leaves beside one is that edge's other side (the
	// world ring's vertices are the interior's own, rwh.383), so the ground's border vertices on it stay through the simplifier as a top's seam does.
	std::vector<std::array<std::array<double, 3>, 2>> outline;
};

// What owns a piece of border: a building's shapes, the terrain, a map feature, foliage (the original's path material: building 1, terrain and
// other physics shapes -1). By a cutter's label as cuttersOfArea sets it.
enum class Material { Terrain, Building, Feature, Foliage };
Material materialOfLabel(const std::string& label);

struct Params
{
	// The contour ground (user 2026-12-13/14, kenshi-ffmi.143 / .144; helper CONTOUR_MESH.md "v2"): the ground is the heightmap's walkable part as
	// convex polygons on the nav tile squares (knav/contour.hpp), not the grid triangles. No height test: every corner takes the terrain's height
	// (the 18 u samples, Grid::fine), the client projects onto the surface. The cut and the tops read the same terrain; the polygons merge back
	// within their own piece only, a ground face that shares no edge with anything goes, and the ground takes no simplifier. Off, or a Grid with
	// no fine samples: the grid triangles and the rules below (slopeDeg .. trimAfterSimplify), as before.
	bool contour = true;
	double contourSlopeDeg = 40.5;
	double contourTol = 4;
	double contourTile = 256;	// the nav tile: the contour's squares, from kworld::kWorldMin
	// The contour ground after the cut (kenshi-ffmi.144): an inner vertex of one contour piece goes when the surface without it stays within this of
	// its height, then the piece's edges flip to the Delaunay choice. The cut's lines left long chains of points that the merge could only fan to, and
	// Detour's A* (nodes at portal middles) took the fans' corridors: Hub routes ran 4.6 % long at p90 against the grid ground. 0: off.
	double contourFlatten = 4;
	// The contour ground's border after the cut (Gen::simplifyContour): the simplifier's rules, and a point goes only within this of the line
	// between its neighbours (xz). The cut left every outline's chain of points; the 100 u2 corner rule alone shut passages a body fit through.
	double contourBorderDepth = 0.5;
	double slopeDeg = 40;
	// A grid triangle over the slope limit that has a walkable neighbour (across an edge) is not dropped whole: it is cut in four on its edges' middle
	// samples (Grid::half: the terrain between the grid's samples) and the pieces within the limit stay, so the ground reaches to where the terrain
	// turns steep and not to the grid line before it (user 2026-12-01, kenshi-ffmi.34: the slope cull was "too blocky"; a hole beside a Squin
	// building's stair). A middle sample on a walkable neighbour's edge splits that neighbour too. Where the sample tips a part of that
	// neighbour over the limit, the neighbour is cut in four by the same rule and loses its too steep parts (the grid called it walkable, the terrain
	// between its samples is not); that goes one triangle far, no further: beyond it a middle point sits on the walkable triangle's own plane.
	// A dropped triangle beside a kept part is cut the same way, and so on: the kept ground ends where the terrain between the samples turns steep.
	// A triangle on the window rim is never cut (the neighbouring window keeps the same rim vertices).
	bool slopeRefine = true;
	// The original's stage 0x11 (rwh.374 / rwh.375, kenshi-k16.7.414): the ground keeps no interior vertex, no sample height rule. The loops are
	// simplified (the border rules below), then every inner vertex is thrown away and the edges that are not on a border flip to the Delaunay
	// choice of the loop vertices. Off: the sample rule (heightError) removes inner vertices one by one, as before.
	bool loopOnly = false;	// off: measured at 4,8 + 10,4 it left the ground slivers where they were (GROUND_NAVGEN Log, kenshi-k16.7.414)
	double heightError = 15;	// inner vertices: max vertical distance of any covered sample to the simplified surface
	double borderArea = 100;	// border vertices: projected cap area (u2), convex corner; measured on the shipped tiles (kenshi-ffmi.23): rwh291's global block, 100 u2 / 15 u, not the job override's 10 u2 / 1 u
	double borderDepth = 0;		// convex corner: its distance (xz) to the chord that replaces it, at most; 0: no bound (ours, not the original's: 1.5 u until kenshi-k16.7.334, off since the shipped outline is nearer without it)
	double concaveArea = 1.5;	// concave corner (the shipped outline fits 0.15 .. 1.5 u2 and not 3 or more, kenshi-k16.7.334; the settings read 0.15 Havok, UNSURE which unit)
	double borderHeight = 15;	// vertical distance of the border vertex to its chord, convex and concave (FUN_140de3df0 / FUN_140de5740: block + 0x1c)
	double loopShrink = 0.75;	// a convex removal is undone when the border loop's area drops to this share of it or flips sign (FUN_140de3df0)
	double corridorMin = 4;		// a removal that narrows a corridor of the loop's own stretches from <= corridorMax to under corridorMin is undone (FUN_140de1e10)
	double corridorMax = 6;
	// The border rule by material (kenshi-k16.7.244; the original's one simplifier over the merged mesh, rwh335 / TOPS_SIMPLIFIER): a terrain loop with a
	// vertex within `rimBand` u of the window rim takes `rimBorderArea` / `rimBorderHeight` instead of borderArea / borderHeight. Off: borderArea /
	// borderHeight everywhere. A building's own faces keep their corners (the seam is fixed, a top's outline drops only collinear corners); the ground
	// beside a building's wall is a terrain loop (kenshi-k16.7.334).
	bool materialRule = true;
	double buildingTol = 0.01;	// a seam vertex under no top corner: its height off the chord, at most, to go
	double topCollinearTol = 1e-4;	// the same for a top face's outline vertex: tight, the tops must stay convex (a looser drop made a top 4e-4 reflex)
	double rimBand = 10;
	double rimBorderArea = 10;
	double rimBorderHeight = 1;
	bool areaOrder = true;		// border removals go smallest cap area first, after the inner ones (the original, FUN_140df1c50); off: by height error with the inner ones (before kenshi-k16.7.231)
	double planarCos = 0.99;	// merge: polygon normals at least this aligned
	bool keepRim = true;		// a component with no seed that reaches the window rim stays, undecided (Stats::faceSeeded 0), for cullUnseeded; off: it is dropped here
	int stride = 2;				// the caller's sampling: fullmap.tif every 2nd sample is the original's 36 u zone grid
	double cutBase = 0.1;		// cutters: the span over the ground that blocks (knav surfgen's cutBase / characterHeight)
	double characterHeight = 18;
	// Spike trim (after the cut, before the simplifier): a convex outline corner sharper than `trimAngleDeg` is cut across where it is
	// `trimWidth` wide, the tip dropped (a gap between two collision shapes that no character fits). 0 = off.
	double trimWidth = 2;
	double trimAngleDeg = 30;
	double trimMaxDepth = 60;	// a needle (angle near 0) is cut at most this far from its tip
	bool trimAfterSimplify = true;	// the same trim again after the simplifier: it makes new tips (kenshi-ffmi.10, Heft's 28 x 0.9 u needle)
	// Walkable tops (section 12 steps 1-5)
	double topSlopeDeg = 60;	// surfgen's building slope limit
	double featureSlopeDeg = 40;	// a map feature's top: the generic Havok slope limit (kenshi-rwh.338: no filter, every feature triangle is an input; the prune keeps what links to a seed)
	double matchSeparation = 2;	// the edge matcher of surfgen.hpp (Settings::matchSeparationMax / matchStep / matchOverlap)
	double matchStep = 5;
	double matchOverlap = 0.2;	// a link's least length, unless it is a whole edge
	double matchAlignDeg = 5;	// the two edges run against each other within this in xz (the original's edge matcher, kinspect rwh.346)
	double matchSlopeDeg = 60;	// their slopes along the edge differ by at most this
	double matchOverhang = 0.1;	// one edge lies at most this far behind the other (inside its face)
	// The insertion (kenshi-k16.7.291, order of kenshi-k16.7.297): a top stays where it is more than cutBase over the terrain; the ground then goes
	// wherever a kept top piece lies within characterHeight of it, cut along the piece's own edges; the simplifier runs after, on the joined mesh.
	double seamTol = 0.02;		// a shape's cut line this close to a corner its owner's top faces made passes through that corner (surfgen puts a top's outline on its lattice, a step or two off the shape's own edge). 0.05 kept 0.6 M u2 of ground inside zone 52,52's rocks (ours / shipped 1.075 -> 1.114)
	double seamPlane = 0.11;	// a surface of a shape whose owner has tops, at most cutBase + this over the terrain, does not cut the ground (its top was the ground's there: surfgen puts pieces within 0.1 u of one plane on it, so the shape's own triangle can read that much higher than the top did)
	bool fixWholeRim = true;	// no rim sample goes by the inner rule: two neighbouring windows then keep the same rim vertices (no T-junction across the seam)
	// Tops by one rule (kenshi-k16.7.290, the original: kenshi-rwh.349): one surfgen call per group of walkable shapes, every shape near a member an obstacle, so a top is
	// cut by the shadow of everything within characterHeight above it, whoever owns it. A group is a building's walkable shapes; with topClusters also every
	// walkable shape (building, feature, foliage) whose box meets a member's in xz and within characterHeight in y, so two owners' tops are one mesh where they meet.
	bool topClusters = true;
	bool topOverlapCensus = false;	// measure Stats::topOverlapArea (tests and reports; the bake does not need it)
	bool simplifyTops = true;	// the tops of map features and walkable foliage take the ground's vertex removal (kenshi-k16.7.346); a building's top stays as it is
	double scrapArea = 1296;	// a plain patch under this area (one cell) hung on refined ground counts as refined for the prune; no safe value above one cell: 2592 rejoins the 36,36 island (kenshi-ffmi.113, k16.7.411)
	int scrapPasses = 6;	// how often the scrap rule repeats (a flagged patch can free its neighbour)
	bool keepLooseTops = false;	// debug: tops that reach no ground stay, so a viewer or a test can see what the prune would drop
	// debug (the helper's viewer, kenshi-ffmi.24): called after each stage of generate with the stage's name and polygons in world coordinates.
	// Stages: "grid" (every triangle of the height grid), "slope" (the grid triangles, or with slopeRefine their parts, the slope test dropped), "cut", "trim", "simplify", "retrim"
	// (the live ground after each), "tops" (the walkable top polygons), "pruned" (the faces the prune dropped). Empty: no snapshots.
	using Poly = std::vector<std::array<double, 3>>;
	std::function<void(const char* stage, const std::vector<Poly>& polys)> onStage;
	bool stageTops = false;	// debug (kenshi-ffmi.57): a snapshot of the live ground is followed by onStage("+tops", the top polygons as they are then)
};

struct Stats
{
	std::size_t cells = 0, walkableTris = 0, rimKept = 0, removed = 0, trisAfter = 0, faces = 0, components = 0, droppedComponents = 0,
		droppedFaces = 0;
	std::size_t slopeRefined = 0;	// slopeRefine: grid triangles over the slope limit that kept a part
	double slopeRefinedArea = 0;	// the xz area of those parts (before the cut)
	std::size_t slopeRefinedWalkable = 0;	// walkable grid triangles cut in four beside them (a middle sample tipped a part over the limit)
	double slopeRefinedLost = 0;	// the xz area of their parts over the limit, dropped
	double maxError = 0;		// the largest sample error accepted
	std::size_t rimLoops = 0, terrainLoops = 0;	// the simplifier's border loops by rule (materialRule)
	std::size_t topCollinearDropped = 0;	// materialRule: collinear outline vertices dropped from building tops
	std::size_t removedRim = 0, removedTerrain = 0;	// border removals by rule
	std::size_t refusedLoop = 0, refusedCorridor = 0, refusedDepth = 0;	// convex removals a guard refused, counted per evaluation (a vertex is evaluated more than once)
	std::size_t flattened = 0, flips = 0;	// loopOnly / contourFlatten: inner vertices thrown away, Delaunay flips
	std::size_t unpinned = 0;	// contourFlatten: vertices straight on the line between two contour pieces thrown away (Gen::unpinSeam)
	std::size_t refusedGround = 0;	// concave removals refused because the cap would lie over other ground (kenshi-k16.7.307), per evaluation
	double msGrid = 0, msSimplify = 0, msMerge = 0, msPrune = 0;
	std::size_t cutters = 0, cutGroundTris = 0, piecesKept = 0, piecesDropped = 0, cutVertices = 0, tjunctions = 0, slivers = 0, clipFailed = 0;
	double msCut = 0;
	std::size_t trimmedTips = 0, trimSkipped = 0;
	double trimmedArea = 0, msTrim = 0;
	std::size_t postTrimmedTips = 0;	// of trimmedTips / trimmedArea: the pass after the simplifier
	double postTrimmedArea = 0;
	std::vector<std::array<std::array<double, 3>, 3>> culled;	// the trim's dropped triangles, world
	// Walkable tops
	std::size_t topSimplified = 0, topStuckJunction = 0, topVertsStuck = 0, topVertsFree = 0;	// simplifyTops: corners removed, T-junction hits, corners the pass leaves / may take
	std::size_t topShapes = 0, topTris = 0, topPieces = 0, topFaces = 0, topLinks = 0, topDroppedFaces = 0;
	std::size_t conformed = 0;	// corners put into another face's boundary edge they lie on (the seam's T-junctions, before the links)
	std::size_t topForeignCut = 0;	// prebuilt (zone side) face cuts that a solid of another building made (kenshi-k16.7.234)
	double topArea = 0, topDroppedArea = 0;	// xz, of the output faces / of the faces the prune dropped
	double msTops = 0, msLink = 0;
	std::map<std::string, double> topDropped;	// dropped xz area per Cutter::label
	std::map<std::string, double> topKept;	// kept xz area per Cutter::label
	std::vector<std::string> underTerrain;	// the shapes of walkable objects that lie wholly under the terrain (the Pontoon Bridge outliers): reported, inert
	// Params::topOverlapCensus: the tops as tops() leaves them (before any link, merge or weld): xz area where two pieces lie over each other within
	// characterHeight, the pairs, and those pairs, largest first. The invariant of the one rule: 0. An overlap narrower than 0.1 u (area over its
	// longest reach) is noise, summed in topOverlapNoise: surfgen closes cracks under 0.04 u in each surface's region on its own.
	struct TopOverlap
	{
		double area, x, z, apart;
		std::string a, b;	// the two pieces' labels
	};
	double topOverlapArea = 0, topOverlapNoise = 0;
	double topThinTrim = 0;	// strips under 0.1 u wide that the lower of two tops of different sources gave up (kenshi-k16.7.322)
	std::size_t topThinTrimPairs = 0;
	double topOverlapZoneSide = 0;	// overlaps inside one prebuilt top (a masked building's zone side as its own surfgen call left it): not in topOverlapArea
	std::size_t topOverlapPairs = 0;
	std::vector<TopOverlap> topOverlaps;
	std::vector<std::uint32_t> topFaceIndex;	// the output mesh's faces that are tops
	// pairs of the output mesh's faces with edges that meet the matcher's rule (linkTops), whether that stretch got the link or not: one
	// component for a prune (a stretch of an edge links once)
	std::vector<std::array<std::uint32_t, 2>> topTouching;
	std::size_t topSurfgen = 0;		// surfgen calls of step 1: one per group of walkable shapes
	std::size_t topGroupMax = 0;	// walkable shapes in the largest group
	double msTopGroups = 0;		// of msTops: step 1
	// per face of the output mesh: 1 = its component holds a seed on a ground face or meets an interior seam; 0 = it stays only because it reaches the
	// window rim (undecided: cullUnseeded)
	std::vector<std::uint8_t> faceSeeded;
	// Params::contour
	std::size_t contourSquares = 0, contourMixed = 0, contourPolygons = 0, contourTolReduced = 0, contourBroken = 0;	// broken: bridge failures, forced ears, broken loops (0)
	double contourEaten = 0;	// walkable area the straightening gave up, u2
	std::size_t contourUnlinked = 0;	// ground faces dropped: no shared edge, no link, no rim
};

// Seeds: xz points. Output in world coordinates; rim edges are marked `linked` (a seam to the next window). Cutters in the order given
// (bigger first splits less).
native::Mesh generate(const Grid& grid, const std::vector<std::array<double, 2>>& seeds, const std::vector<Cutter>& cutters, const Params& params,
	Stats* stats = nullptr);

// Dev report: the material of every wall edge of `m` (an edge with no opposite and no link; others Terrain) of a mesh made from `cutters`. A top face's
// wall is its top cutter's; a ground face's wall is the cutter whose span takes the ground out just beyond it, else the terrain's.
// `owner` (optional): per edge, the index in `cutters` of the one that decided it, -1 for the terrain's.
std::vector<Material> wallMaterials(const native::Mesh& m, const std::vector<Cutter>& cutters, const Params& params, std::vector<int>* owner = nullptr);

// A made wall's strip (label wallstrip, docs/MADE_WALL.md) gives way to another walkable top a little over it. The strip is prebuilt and joins no
// group; a walkable solid cuts a top only where it rises over 2 u (kTopMergeHeight), and the wall's own boxes cut the tops under the strip, so a
// placed piece's top or a building's zone side from 0.01 to 2 u over the strip lay double on it (the Hub: the wall's end under the top of
// 20,32/4400-Newwworld-INGAME, 2.5 u2, 0.04 u apart). There the other top is the walkway and the strip's part under it is taken out. Call it once
// the zone sides are among the cutters.
void wallStripsGiveWay(std::vector<Cutter>& cutters);

// A surfgen zone-side mesh (surfgen::Side::Zone, world coordinates) as a prebuilt top cutter: the faces fanned into up-facing triangles, the
// `linked` boundary edges (the seam to the interior) as `seam`.
Cutter zoneSideCutter(const native::Mesh& zoneSide, const std::string& label);

// A building's interior mesh as a cutter of the ground: its floor triangles as a slab of `reach` over and under them. A triangle with a corner outside
// `hull` (the mask carver's planes; a floor kept past it, rwh.383) takes `outsideReach` instead: the ground under it is the carver's to cut, not left folded.
// The mesh's `linked` boundary edges (the doorways: the seam to the world) are its `outline`.
Cutter interiorFloorCutter(const native::Mesh& interior, const std::string& label, double reach, const std::vector<std::array<float, 4>>* hull = nullptr,
	double outsideReach = 0.0);

// Two neighbouring windows' meshes meet on the line coordinate `edge` of axis `axis` (0: x, 2: z). Every vertex of one on that line that lies inside a
// boundary edge of the other on it is inserted there (the height along that edge), both ways: no T-junction across the seam, the rim vertex sets equal
// in xz. Returns the vertices inserted. (Each window's cut points on the rim exist only where its own ground is kept; the grid samples are the same.)
std::size_t stitchRims(native::Mesh& a, native::Mesh& b, int axis, double edge);

// The world cull (kenshi-k16.7.293, owner design on kenshi-k16.7.226): a component of `world` that holds no seed (Stats::faceSeeded 0) stays only if it
// reaches seeded ground through the windows around it. The flood follows the component's boundary edges on the window's box into the neighbour on
// that side (stretches of the same line that overlap, heights within the matcher's 5 u step), on through that window's own unseeded components, as
// far as they go: a deck or a ground island that crosses a seam is one component, and both zones decide it alike. A component that reaches none is
// dropped from `world`, ground and tops alike (the original keeps a region only if it holds a seed: rwh158 section 3; ours also keeps what a seed
// reaches across a seam). No rim keep. Call after stitchRims, before weldMesh. `seeded` (the own window's faceSeeded) is updated: the faces kept
// are 1, the vector follows the faces left.
struct CullWindow
{
	const native::Mesh* mesh = nullptr;
	const std::vector<std::uint8_t>* seeded = nullptr;	// Stats::faceSeeded of that mesh
	const std::vector<std::array<std::uint32_t, 2>>* touching = nullptr;	// Stats::topTouching: joined like opposite edges
	double x0 = 0, z0 = 0, x1 = 0, z1 = 0;	// the window's box
};
struct CullStats
{
	std::size_t faces = 0;	// dropped
	std::size_t windows = 0;	// windows read beside the own one
	std::size_t capped = 0;	// components kept undecided: the flood met a window it could not have (unknown, or past maxWindows)
	double topArea = 0, groundArea = 0;	// xz area dropped
	double keptArea = 0;	// xz area of the faces with no seed in their own window that stay: a neighbour's seed reaches them
};
// The window dx, dz zones from the own one: 1 = `out` filled (it must stay valid for the call), 0 = there is none (outside the world), 2 = not known
// (what reaches it stays undecided and is kept).
using CullFetch = std::function<int(int dx, int dz, CullWindow& out)>;
CullStats cullUnseeded(native::Mesh& world, std::vector<std::uint8_t>& seeded, const CullWindow& own, const CullFetch& fetch, int maxWindows = 24);

struct WeldStats
{
	std::size_t welded = 0; // vertices that were a second copy of one position
	std::size_t moved = 0; // vertices moved to another position: none, there is no cluster weld (kenshi-k16.7.291; asserted 0 by knav_cutover)
	std::size_t declared = 0; // boundary edge pairs declared opposite with their ends apart (up to grid), no vertex moved
	std::size_t split = 0; // vertices inserted into a boundary edge they lie on
	std::size_t cutRefused = 0; // faces whose cuts would have made them cross themselves: left uncut
	std::size_t paired = 0; // boundary edge pairs that became opposites (counted once per pair)
};

// The pairing pass over a window's mesh (kenshi-k16.7.189; no weld since kenshi-k16.7.291: it moves no vertex; no face dropped since
// kenshi-k16.7.306: a thin face on the lattice is a face). Vertices at one position are one; every vertex lying on another face's boundary edge
// (xz distance <= `on`, the edge's height there within `on`; not a `linked` rim edge, not an edge with an opposite; once per face) splits that
// edge; boundary edges that then run over the same two vertices pair up as opposites, and so do those whose ends are within `on` of each other
// (declared). The generator makes its seams on shared vertices, so `on` is the cut's own tolerance, not a reach: what is left to split are the
// points the door cut and the rim stitch put on a neighbour's edge. Generic: no building case. Faces keep their order (a face left with fewer
// than three edges is dropped).
// `step` (kenshi-ffmi.144): a ground edge and a top edge are declared with their ends up to `step` apart in height (the contour ground stands at
// the terrain's height, a top beside it at its own; a sliver of ground along a top's border met it 0.1 - 0.3 u off and stayed a wall both sides).
WeldStats weldMesh(native::Mesh& m, double on = 1e-3, double onHeight = 1e-3, double step = 0);

struct LatticeStats
{
	std::size_t moved = 0; // vertices whose xz was off the lattice
	std::size_t joined = 0; // vertices that became a copy of another (one lattice point, heights within `meet`)
	std::size_t inserted = 0; // corners led into an edge that passed through their lattice cell
	std::size_t pinched = 0; // faces split where such a corner was their own (a neck thinner than a lattice step)
	std::size_t dropped = 0; // faces (or the parts of a split one) left with no area
	std::size_t flipped = 0; // ... or wound the other way (the small lobe of an outline that crossed itself; no other is expected)
	std::size_t onTileLine = 0; // corners made where an edge crosses a tile line
	std::size_t columned = 0; // corners moved onto the corner of the linked edge across (within `join`), before the rounding
	std::size_t turned = 0; // rings an edge was led through a corner in because a ring turned over there (kenshi-k16.7.307)
	std::size_t nearCorners = 0; // corners of unlinked faces within `join` of another's, made one column (kenshi-k16.7.307)
	std::size_t shortEdges = 0; // edges under `join` long whose two ends were made one column (kenshi-k16.7.307)
	std::size_t ledToLink = 0; // ends of a linked edge led into the edge across
	std::size_t nearEdges = 0; // corners within `join` of an edge that passes outside their lattice cell: in its way too (kenshi-k16.7.310; an edge and a corner at any two heights, counted before the `layer` test)
	std::size_t nearOneSide = 0; // runs with such corners on both sides of their line: led through the nearest one's side only (kenshi-ffmi.144)
	std::size_t acrossTile = 0; // pairs whose two parts lie in two tiles (a step beside a tile line): unpaired, walls of their tiles (kenshi-ffmi.144)
	std::size_t earsCut = 0; // corners a face gave up to the sliver triangle that lay over them
	std::size_t crossed = 0; // corners made where a face's outline crossed itself on the lattice
	std::size_t linkSnapped = 0; // doorway corners moved onto the other mesh's (LatticeLinks::snap)
	std::size_t seamTaken = 0; // corners put where the other mesh's pass put its copy of them (LatticeLinks::moved)
	std::size_t linkLed = 0; // corners made on a streaming-link edge where the other mesh has one
	std::size_t pairedAcross = 0; // edge pairs made opposites over one xz run at two heights (a spike between them went)
	std::vector<std::pair<std::int64_t, std::int64_t>> lineAt; // lattice points of the corners this pass made (tile lines, doorways): a later pass's `prior` (kenshi-k16.7.541)
	double areaIn = 0, areaOut = 0; // xz area of the faces before and after
};

// The generator's lattice (kenshi-k16.7.300): every corner of the mesh on the tile's own xz grid (`cell`, the world's multiples of it), made here so
// the tile converter rounds nothing. Rounding alone folds a face thinner than a step over its neighbour, so the mesh is snap-rounded: corners on one
// lattice point within `meet` in height are one vertex; an edge that passes through the lattice cell of another corner (heights within `layer`
// there) is led through it, in every face that holds the edge (within `meet` the corner itself, further apart a corner of the edge's own height
// over it); a face that such a corner is its own is split there, and what has no area left goes. No edge then passes within half a step of a
// corner it does not hold, so no face lies over another. Opposites stay where both edges stay; the parts of a split edge pair up by their corners.
// Since kenshi-k16.7.306 (docs/reference/GROUND_NAVGEN.md "The converter changes nothing"): every edge over one run of the lattice is led through
// the same corners, whichever face holds it; the outline is made simple by lattice point, so a spike between two corners of one point at two
// heights goes and the edges across it pair up; an outline that crosses itself gets a corner at the crossing and splits into its lobes; a sliver
// triangle that lies over a neighbour's corner takes that corner from it.
// `tiles` (kenshi-k16.7.306): an edge that crosses a tile line gets a corner on it, at the lattice point nearest the crossing (the same point for
// every face that holds the edge), so the tile converter cuts a face at its own corners and computes no crossing.
struct TileLines
{
	double size = 0;	// the tile's side (u); 0: none
	double x0 = 0, z0 = 0;	// a tile corner (the lines are x0 + i * size, z0 + j * size)
};
// `join` (kenshi-k16.7.306): the corners two linked (opposite) edges end on, within this of each other in xz, are one point of the plan at any
// height, and an end of one within this of the other edge is a point of that edge (0.04 u: the crack surfgen closes, twice its weld).
// Since kenshi-k16.7.310 any corner within `join` of an edge, between its ends and within `layer` in height, is a point of that edge.
// `links` (kenshi-k16.7.306): the corners the other mesh has on the doorway (an interior against the zone's mesh: two meshes, each with its own
// copy of the doorway's corners, up to 0.3 u apart, and its own run of the doorway edge). A corner of this mesh's streaming-link edges within
// `snap` of one takes its place (the nearest; every copy of the corner on its xz with it); one of them within `on` of a streaming-link edge of
// this mesh, between its ends and within `level` in height, becomes a corner of that edge. The zone's mesh is done first with the interiors'
// corners and no snap, then each interior with the zone's: the two then end their doorway edges on the same lattice points, and the tile
// converter's own link snap and split find nothing to do.
struct LatticeLinks
{
	std::vector<std::array<double, 3>> corners;
	// the other mesh's streaming-link edges (the ends of `corners`, edge by edge): a corner is led into an edge of this mesh only as the end of an edge
	// that runs along it. Empty: every corner counts.
	std::vector<std::array<std::array<double, 3>, 2>> edges;
	// where the other mesh's pass put a corner the two meshes were made with (from, to): this mesh's copy of it goes there too, before anything else
	std::vector<std::array<std::array<double, 3>, 2>> moved;
	double snap = 0;
	double on = 0.4;
	double level = 3.0;
};
// The corners of a mesh's streaming-link edges, but those of an edge along a tile line (a zone seam).
std::vector<std::array<double, 3>> linkCorners(const native::Mesh& m, const TileLines& tiles);
// The same edges, each as its two ends.
std::vector<std::array<std::array<double, 3>, 2>> linkEdges(const native::Mesh& m, const TileLines& tiles);
// Whether an edge a -> b runs along the line of direction (dx, dz) rather than across it (nearer parallel than square, in xz).
inline bool runsAlong(const std::array<double, 3>& a, const std::array<double, 3>& b, double dx, double dz)
{
	return std::fabs((b[0] - a[0]) * dx + (b[2] - a[2]) * dz) >= std::fabs((b[0] - a[0]) * dz - (b[2] - a[2]) * dx);
}
// `groundY` (kenshi-k16.7.532, helper rule kenshi-k16.7.530 (a)): a corner made where an edge of a ground face crosses a tile line takes the ground's own
// height at its point, not the edge's interpolated one (a simplified face is up to Params::heightError off the ground: two windows and two tiles then put one
// y on one point, and a long face over a bay no longer lifts the sea). Only for an edge of a face that is no top and no door, with no link and no top across it:
// those must meet the other mesh. Empty: every corner interpolates.
// `prior` (kenshi-k16.7.541): LatticeStats::lineAt of an earlier pass over this mesh. Its corners count as already on their tile line for the one-step
// guard, though removeSurroundedVertices dropped them between: pass 2 would else cross the line 1-3 steps along and leave a 1/64 u stub beside the old corner.
LatticeStats latticeMesh(native::Mesh& m, double cell, double meet = 0.101, double layer = 1.0, const TileLines& tiles = {}, double join = 0.04, const LatticeLinks* links = nullptr,
	const std::function<double(double, double)>& groundY = {}, const std::vector<std::pair<std::int64_t, std::int64_t>>* prior = nullptr);

// Edges whose opposite's opposite is not themselves, or whose oppositeFace is not the face holding the opposite edge: an invariant of a mesh the weld
// returns (kenshi-k16.7.228), 0.
std::size_t oppositeAsymmetry(const native::Mesh& m);

// After weldMesh (kenshi-k16.7.247): on a ground face (a top keeps its outline: dropping there opened shared edges), a vertex that only one face holds, between two wall edges of that face, and within `tol` (xz) and `tolY` (height)
// of the chord of its neighbours, is no corner: the original's border rule keeps none (building loops: collinear only). It leaves the face (the
// face keeps three vertices at least; faces keep their order). A vertex another face holds stays (the weld put it there). Returns the vertices dropped.
// A vertex on a line of `tiles` stays: it is where the tile converter cuts the edge.
std::size_t dropCollinearWallVertices(native::Mesh& m, double tol = 0.01, double tolY = 0.05, const TileLines& tiles = {});

// A vertex that walkable faces surround on every side is no corner the mesh needs (kenshi-ffmi.31, user 2026-12-01: "points that are surrounded
// on all sides by navmesh ... should be deleted"; the mesh need not be at the exact ground height). Run on the finished zone mesh (on the
// lattice, paired, doors painted). A vertex goes when every edge at it is an ordinary shared edge on the same two vertices (no wall, no
// streaming link, no step pair) and the hole it leaves, ear clipped and merged into convex faces of at most `maxCorners`, has fewer faces and
// no new needle (a face under `needle` wide), or as many faces with the thinnest needle wider. Faces of one class (data, top, door) round it: the
// vertex and every vertex removed there before stay within the class's height tolerance of the new faces. Two classes (a seam, e.g. ground
// against a top): only within `seam` (xz) of the chord of its two seam neighbours and the tolerance of the chord's height; each side is
// re-partitioned on its own and the seam becomes one shared edge, so no T-junction is made. More classes: it stays. No new triangle is steeper
// than `slopeDeg` unless the faces it replaces were. The outline of every hole is untouched (walls, links and area are as before, but the
// seam's up to `seam` u2 per u).
// Then the edges nothing needs (user 2026-12-01, the quick version: "I don't think we need the exact game recipe to make common sense
// optimizations"): two faces of one class with exactly one ordinary shared edge become one face when the union is convex with at most
// `maxCorners` corners and, for every fan the tile could read the union by (one from each corner), the surface along the edge that goes (its
// middle and quarter points) and every vertex removed there before stay within the class's tolerance, and no fan triangle is steeper than the
// walkable slope or than the two faces were. Longest shared edge first; the two steps alternate until neither finds anything.
// New edges may cross a tile line off the lattice: run latticeMesh and weldMesh after when `removed` > 0.
struct SurroundedParams
{
	double groundHeight = 1.0;	// height tolerance of a ground vertex (the simplifier's own sample bound is 15 u)
	double topHeight = 0.25;	// of a top's or a door face's
	double seam = 0.15;	// a seam vertex's distance from its chord (xz)
	double straight = 0.02;	// a straight corner of two faces along one line: its distance from the chord (the lattice's rounding, 1/64 u)
	double needle = 1.0;	// a face narrower than this is a needle
	double slopeDeg = 40.0;
	std::size_t maxCorners = 6;	// Detour's
	std::size_t maxRing = 48;	// a hole with more corners is left (it cannot come out with fewer faces)
	// The nudge (off without tile lines, or with nudge 0): a wall point on a tile line slides along it onto the line of the wall segment next to it,
	// when that moves it at most `nudge` and the segment's far corner is within `nudgeReach` of the tile line. The new place is on the `lattice`.
	TileLines tiles;
	double nudge = 0.25;
	double nudgeReach = 4.0;
	double lattice = 1.0 / 64.0;
};
struct SurroundedStats
{
	std::size_t merged = 0;	// pairs of faces made one across their shared edge
	std::size_t removed = 0, straight = 0, rounds = 0;	// vertices removed in all; those that were a straight corner of two faces along one line
	std::size_t facesBefore = 0, facesAfter = 0;
	std::size_t nudged = 0, wallCorners = 0;	// wall points slid along a tile line, and the wall corners that then went
	double nudgeArea = 0;	// ground the nudges gave up (u2, plan)
};
SurroundedStats removeSurroundedVertices(native::Mesh& m, const SurroundedParams& prm = {});

// What gatherCutters collected.
struct CutterCounts
{
	std::size_t buildingShapes = 0, maskShapes = 0, foliage = 0, features = 0, doorsSkipped = 0;
	std::size_t cullTris = 0, cullSolids = 0;	// upward triangles of another building's solids cut inside an interior mask hull, and the solids hit (cuttersOfArea)
	std::vector<std::tuple<std::string, std::string, std::size_t>> culled;	// per cut solid: its label, the building whose hull cut it, the triangles
	std::size_t lowWalkable = 0;	// walkable foliage within the climb of the terrain: left to the ground (cuttersOfArea)
};

// The original's zone height grid over the world box: fullmap.tif every `stride` samples (2: 36 u), the samples covering [x0, x1] x [z0, z1].
Grid makeGrid(const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1, int stride);

// The cutters over the world box: every gathered shape of the zones it touches (buildings' collision shapes but their doors, the buildings'
// interior-mask shapes, foliage, map features' collision), biggest xz cover first.
std::vector<Cutter> gatherCutters(const std::string& dataDir, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1,
	CutterCounts* counts = nullptr);

// The same from an area already gathered (the runtime bake's: it holds the placements the data files do not). Walkable foliage whose every
// vertex lies within the climb (5 u) of the full-detail terrain under it is no cutter (kenshi-ffmi.14: a fallen log level with the ground).
std::vector<Cutter> cuttersOfArea(const kworld::AreaGeometry& area, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1,
	CutterCounts* counts = nullptr);

// The whole job over a world box: grid, a 3 x 3 seed grid (the original's per-zone probes) plus `extraSeeds`, cutters (`cut`), generate.
// `msGather` receives the cutter gather's wall time. `extra`: cutters added after the gathered ones (zoneSideCutter).
native::Mesh generateBox(const std::string& dataDir, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1, const Params& params,
	const std::vector<std::array<double, 2>>& extraSeeds, bool cut, Stats* stats = nullptr, CutterCounts* counts = nullptr, double* msGather = nullptr,
	const std::vector<Cutter>* extra = nullptr);

} // namespace knav::ground
