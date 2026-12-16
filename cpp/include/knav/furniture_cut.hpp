#pragma once

// The runtime furniture cut (kenshi-k16.7.664, docs/NAV_BLANK_SHELLS.md section 4): the footprints of a building's layout furniture are cut out of
// loaded Detour tiles. Nothing is re-tiled: each touched polygon loses the footprints and the rest is split into convex pieces of at most six corners
// on the tile's own lattice; the tile is rebuilt (T-junctions along the cut edges repaired, neighbours rewired, BV tree) and the caller swaps it in
// (NavMesh::replaceTiles: Detour reconnects the border links). Only area goes: nothing is simplified or added.
//
// The footprint is surfgen's cut rule (surfgen::Obstruction): a shape that rises over a polygon's plane by more than the cut base and no more than
// the character height. Which shapes are furniture to cut is the caller's (docs/formats/NAVMESH_CACHE.md "Interior furniture": OBSTACLE shapes of the
// layout children; seats, `is node` markers and lamps are already Ignore there).
//
// A footprint over a door polygon or over a doorway link edge (an edge to a polygon of the other mesh, or to a door polygon) is skipped: the door
// stays whole (design point 6.7).

#include "knav/navmesh.hpp"
#include "knav/surfgen.hpp"
#include "kworld/collision.hpp"

#include <cstddef>
#include <optional>
#include <set>
#include <vector>

namespace knav
{

struct FurnitureCutStats
{
	std::size_t tilesSeen = 0, tilesCut = 0, tilesRefused = 0; // tiles given / rebuilt / not decodable or over the polygon cap (left as they were)
	std::size_t refusedBy[4] = {}; // of those: decode / polygon winding / normalise / encode
	std::size_t pieceTiles = 0; // (furniture piece, tile) pairs whose box met a tile
	std::size_t polysTouched = 0; // source polygons that lost area
	std::size_t polysRemoved = 0; // ... of them left with nothing
	std::size_t polysMade = 0; // polygons the cut made (pieces, splits)
	std::size_t tJunctions = 0; // corners inserted into an edge (a cut edge's neighbour)
	std::size_t splits = 0; // polygons split again (over six corners, or a corner turned the wrong way)
	std::size_t linksRestored = 0, linksMatched = 0, linksFallback = 0, linksLost = 0; // by identity / by the reversed edge / by overlap / edges left a wall that had a neighbour
	std::size_t footprintsSkippedAtDoors = 0; // footprints (polygon, piece) skipped under the door rule
	std::set<const kworld::WorldShape*> skippedPieces; // the furniture shapes that lost a footprint to the door rule
	double areaRemoved = 0.0; // xz u2
	double msDecode = 0.0, msCut = 0.0, msEncode = 0.0; // per call, summed
	double msWorstTile = 0.0; // cutFurnitureMesh: the slowest tile (decode + cut + encode) and where it is
	TileCoord worstTile{};
};

// The tile after the cut of `pieces` (the shapes of the furniture that can reach it), or nothing when no piece cuts it or the tile cannot be handled
// (an off-mesh link, extra detail vertices, an unquantised vertex: stats.tilesRefused). `blank` is a tile as nativeTiles / bakeZone made it.
std::optional<BakedTile> cutFurnitureTile(const BakedTile& blank, const std::vector<const kworld::WorldShape*>& pieces, FurnitureCutStats* stats = nullptr);

// The tile decoded and encoded again with no cut: the same bytes when the codec is right (a test of the codec).
std::optional<BakedTile> recodeFurnitureTile(const BakedTile& tile);

// Every tile of `mesh` that `pieces` reach, cut and swapped in (NavMesh::replaceTiles); the tiles changed. Not safe against concurrent queries.
// The caller refreshes what is derived from the mesh (PolyComponents, CoarseGraph::update over the returned tiles).
std::vector<TileCoord> cutFurnitureMesh(NavMesh& mesh, const std::vector<const kworld::WorldShape*>& pieces, FurnitureCutStats* stats = nullptr);

} // namespace knav
