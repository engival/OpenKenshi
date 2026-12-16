// A tile taller than Detour's BV tree can quantise (kenshi-k16.7.719): Detour clamps a query box to the tile and casts (y - bmin.y) * bvQuantFactor to
// an unsigned short, so at factor 64 everything above 1024 u over the tile's floor was found by no query (a 1072 u cliff tile of the Hub: a body on
// ground there read "off the mesh"). NavMesh now lowers such a tile's factor and rebuilds its BV tree (tile_codec capBvQuant). Two squares 1100 u
// apart in one tile at factor 64: both are found by the world-spanning radius-0 query and by a tall locate, the tile keeps its vertex cell in
// header.userId, and a tile that fits is left alone. A made mesh, no world data.

#include "knav/navmesh.hpp"
#include "knav/tile_codec.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>

#include <cmath>
#include <iostream>

namespace
{

constexpr float kCs = 1.0f / 64.0f;
constexpr float kCh = 0.125f;

// A tile 256 u square with a 10 u square at (0, floorY) and one at (20, topY).
knav::BakedTile tile(float floorY, float topY)
{
	const auto cells = [](float v, float q) { return static_cast<unsigned short>(std::lround(v / q)); };
	std::vector<unsigned short> verts;
	std::vector<unsigned short> polys;
	for (const auto& [x, y] : { std::pair{ 0.0f, floorY }, std::pair{ 20.0f, topY } })
	{
		const unsigned short y0 = cells(y - floorY, kCh);
		const unsigned short base = static_cast<unsigned short>(verts.size() / 3);
		for (const auto& [dx, dz] : { std::pair{ 0.0f, 0.0f }, std::pair{ 0.0f, 10.0f }, std::pair{ 10.0f, 10.0f }, std::pair{ 10.0f, 0.0f } })
			verts.insert(verts.end(), { cells(x + dx, kCs), y0, cells(dz, kCs) });
		for (int k = 0; k < 4; ++k)
			polys.push_back(static_cast<unsigned short>(base + k));
		polys.insert(polys.end(), { 0xffff, 0xffff });
		for (int k = 0; k < 6; ++k)
			polys.push_back(0xffff);
	}
	const unsigned char areas[2] = { 1, 1 };
	const unsigned short flags[2] = { 1, 1 };
	dtNavMeshCreateParams params{};
	params.verts = verts.data();
	params.vertCount = static_cast<int>(verts.size() / 3);
	params.polys = polys.data();
	params.polyAreas = areas;
	params.polyFlags = flags;
	params.polyCount = 2;
	params.nvp = 6;
	params.walkableHeight = 18.0f;
	params.walkableRadius = 4.0f;
	params.walkableClimb = 5.0f;
	params.bmin[0] = 0.0f;
	params.bmin[1] = floorY;
	params.bmin[2] = 0.0f;
	params.bmax[0] = 256.0f;
	params.bmax[1] = topY + 18.0f;
	params.bmax[2] = 256.0f;
	params.cs = kCs;
	params.ch = kCh;
	params.buildBvTree = true;
	unsigned char* data = nullptr;
	int size = 0;
	test::require(dtCreateNavMeshData(&params, &data, &size), "the fixture tile builds");
	knav::BakedTile out;
	out.x = 0;
	out.z = 0;
	out.data.assign(data, data + size);
	dtFree(data);
	return out;
}

knav::NavConfig config()
{
	knav::NavConfig c;
	c.tilesX = 1;
	c.tilesZ = 1;
	c.window = { 0, 0, 0, 0 };
	return c;
}

// Whether both squares are found, and the highest point seen.
bool bothFound(const knav::NavMesh& mesh, float topY)
{
	knav::NavQuery query(mesh);
	knav::Point out;
	bool low = query.nearestPointXZ({ 5.0f, 0.0f, 5.0f }, 3.0f, out);
	bool high = query.nearestPointXZ({ 25.0f, 0.0f, 5.0f }, 3.0f, out) && std::fabs(out[1] - topY) < 1.0f;
	knav::PolyLoc loc;
	return low && high && query.locate({ 25.0f, topY, 5.0f }, { 1.0f, 2000.0f, 1.0f }, loc);
}

} // namespace

int main()
{
	try
	{
		const float floorY = 100.0f;
		const knav::BakedTile tall = tile(floorY, floorY + 1100.0f);
		const auto* header = reinterpret_cast<const dtMeshHeader*>(tall.data.data());
		test::require(header->bvQuantFactor == 64.0f && (header->bmax[1] - header->bmin[1]) * header->bvQuantFactor > 65535.0f, "the fixture is over the limit");
		const knav::NavMesh mesh = knav::NavMesh::fromTiles(config(), { tall });
		const dtMeshTile* held = mesh.detour().getTileAt(0, 0, 0);
		test::require(held->header->bvQuantFactor < 64.0f, "the tall tile's BV factor is lowered");
		test::require((held->header->bmax[1] - held->header->bmin[1]) * held->header->bvQuantFactor <= 65535.0f, "the lowered factor fits");
		test::require(knav::baseBvQuant(*held->header) == 64.0f, "the vertex cell survives in the header");
		test::require(bothFound(mesh, floorY + 1100.0f), "both squares of the tall tile are found");
		// A tile that fits keeps its factor and its bytes.
		const knav::BakedTile flat = tile(floorY, floorY + 500.0f);
		const knav::NavMesh fine = knav::NavMesh::fromTiles(config(), { flat });
		test::require(fine.detour().getTileAt(0, 0, 0)->header->bvQuantFactor == 64.0f, "a tile that fits is left alone");
		test::require(bothFound(fine, floorY + 500.0f), "both squares of the short tile are found");
		// The cache round trip: the capped tile's blob encodes, decodes and caps to the same bytes.
		std::vector<std::uint8_t> capped = tall.data;
		test::require(knav::capBvQuant(capped) && !knav::capBvQuant(capped), "capBvQuant lowers once and is idempotent");
		const knav::TileTemplate tmpl = knav::tileTemplateOf(capped, 0.125f);
		test::require(tmpl.bvQuantFactor == 64.0f, "the template reads the base cell");
		std::vector<std::uint8_t> packed, back;
		test::require(knav::encodeTile(capped, tmpl, packed), "the capped tile encodes compact");
		test::require(knav::decodeTile(packed.data(), packed.size(), tmpl, back) && back == capped, "and decodes to the same bytes");
		std::cout << "knav_tall_tile OK\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_tall_tile FAILED: " << e.what() << "\n";
		return 1;
	}
}
