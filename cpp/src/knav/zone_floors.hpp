#pragma once
// The zone bake's floor label (docs/formats/NAVMESH_CACHE.md "Floor label", kenshi-ffmi.126): private to knav's sources.
#include "knav/native.hpp"

#include "kworld/collision_area.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace knav
{

struct FloorLabelStats
{
	std::size_t parts = 0, stairsParts = 0; // building parts with a floor, of them stairs
	std::size_t facesCut = 0, facesUncut = 0; // faces split at a 70 % line / spanning one but left whole (the plane crosses the outline more than twice)
	// the cut's link carry (mesh_edit::Stats, summed over the meshes): faces left whole that took a corner from a split partner; source pairs with no
	// pair left (0); stretches and cut lines with no partner; streaming-link edges split; opposite asymmetry (0); face components added (0)
	std::size_t facesTouched = 0, pairsLost = 0, partsUnpaired = 0, linkedSplit = 0, asymmetry = 0, componentsLost = 0;
	std::size_t stairTops = 0; // faces tagged stairTop
	std::size_t outdoorsOnPart = 0; // faces over a part but outside its building's interior-mask volume
	std::size_t byFloor[6]{}; // faces by label: [0] outdoors, [1 + N] floor N
};

// a generated interior and the id of its building (AreaBuilding::id; empty: every building's parts, as for the world mesh)
struct FloorMesh
{
	native::Mesh* mesh = nullptr;
	std::string owner;
};

// The original's floor under every face (exe auto floor 140801630, part loader 14055f6e0; kinspect camera_rts.md section 6). First the faces
// a stairs part's 70 % line crosses (the interiors' faces, the world mesh's tops) are cut at that line. Then each face takes, from a ray down from
// 10 u over its centre, the highest building part with a floor it hits (WorldShape::floor, ::partIndex): a floor part gives its floor, a stairs part its
// floor, or floor + 1 and stairTop over the 70 % line. No part, or a centre outside the part's building's interior-mask volume (its entrance
// steps): outdoors, -1. The world mesh takes every building's parts; an interior only its own building's (the Hub's wall 20,33/66 reaches into
// the Watchtower's first flight and labelled a long face of it floor 0 from its centre, kenshi-k16.7.651). The cut goes through mesh_edit (links
// carried by name, no weld needed; door faces are never cut). Call it before the interiors' doorway corners are gathered for the lattice: a cut
// can put a corner on a doorway edge.
FloorLabelStats labelFloors(native::Mesh& world, const std::vector<FloorMesh>& interiors, const kworld::AreaGeometry& area);

} // namespace knav
