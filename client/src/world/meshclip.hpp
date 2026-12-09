#pragma once
#include <array>
#include <cstdint>
#include <vector>

// A mesh clipped against interior-mask hulls (kenshi-k16.2.565, kenshi-ffmi.92 rule 2: "no art" for another building inside a building's interior
// space). Each hull is the convex volume {p : n . p <= d for every plane} of one building's interior mask (kworld::interiorMaskHull), here already in
// the clipped mesh's own frame (the part's mesh units, before the instance transform). What lies inside any hull is cut away; the rest is kept whole.
struct MeshClip
{
	std::vector<std::vector<std::array<float, 4>>> hulls;	// planes (nx, ny, nz, d), outward normals, any length
};

// Clips one submesh's triangles. `verts`: whole vertices of `stride` floats (position first, normal at 3, uv at 6, packed RGBA8 colour at 8, tangent xyzw at 9;
// stride 13 is the building vertex), `tris`: a triangle list indexing them. Triangles wholly outside every hull stay as they are; the others are split on
// the hull planes and only the outside pieces are appended (new vertices at the end of `verts`). Returns the number of input triangles it cut or dropped.
size_t clipTriangles(const MeshClip& clip, int stride, std::vector<float>& verts, std::vector<uint32_t>& tris);

// Dev-only switches (KCLIENT_DEV_TOOLS builds; always false otherwise), each read once: KCLIENT_NO_INTERIOR_CLIP=1 turns the clip off (a before / after shot),
// KCLIENT_CLIP_LOG=1 logs each pair and each cut mesh to stderr.
bool clipDisabled();
bool clipLog();
bool clipRebuild();	// dev-only: KCLIENT_CLIP_REBUILD=1 ignores the cached pair list
