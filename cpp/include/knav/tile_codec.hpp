// Compact on-disk encoding of one Detour tile blob (.knav version 5, kenshi-k16.7.380). The disk form holds only what
// dtCreateNavMeshData cannot rebuild: no link slots, BV tree or detail section, vertices as the quantised u16 cells the
// blob was made from. decodeTile expands it to the same bytes as the blob it came from. docs/formats/NAVMESH_CACHE.md.
#pragma once

#include <DetourNavMesh.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace knav
{

// The header fields that are one value for a whole file (the bake's config), taken from its first tile.
struct TileTemplate
{
	float walkableHeight = 0;
	float walkableRadius = 0;
	float walkableClimb = 0;
	float bvQuantFactor = 0; // 1 / cell size
	float cellHeight = 0; // the y quantum (not in the header; the encoder tries the tile's own y steps against it)
	bool operator==(const TileTemplate&) const = default;
};

// The template a blob implies (its header; cellHeight 0.125 unless `cellHeight` says otherwise).
TileTemplate tileTemplateOf(const std::vector<std::uint8_t>& blob, float cellHeight);

// Detour reads a tile's BV tree through unsigned shorts at header.bvQuantFactor: a box is clamped to the tile and then cast, so a tile whose extent
// in any axis times the factor passes 0xffff (1024 u at 64) wraps for every box that reaches its upper part and the polygons up there are found by
// no query (kenshi-k16.7.719: a 1072 u cliff tile). capBvQuant lowers such a tile's factor to the largest that fits and rebuilds its BV tree; the
// cell the tile's vertices lie on stays the factor it was made at, kept in header.userId (as float bits) once lowered. baseBvQuant reads it back.
// Idempotent; false when the tile needed nothing.
float baseBvQuant(const dtMeshHeader& h);
bool capBvQuant(std::vector<std::uint8_t>& blob);
bool bvNeedsCap(const std::vector<std::uint8_t>& blob); // capBvQuant would change it

// Bytes of a compact tile by part (dev census).
struct TileParts
{
	std::uint64_t header = 0, verts = 0, polys = 0, detailTris = 0, offMesh = 0;
};

// Appends the encoded tile to `out`. A tile the compact form cannot hold byte-exactly is stored raw (first byte 0). Returns
// whether it went compact.
bool encodeTile(const std::vector<std::uint8_t>& blob, const TileTemplate& tmpl, std::vector<std::uint8_t>& out, TileParts* parts = nullptr);

// Expands an encoded tile (as encodeTile wrote it) to the Detour blob. False on malformed input.
bool decodeTile(const std::uint8_t* data, std::size_t size, const TileTemplate& tmpl, std::vector<std::uint8_t>& blob);

} // namespace knav
