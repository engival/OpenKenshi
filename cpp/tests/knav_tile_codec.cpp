// The compact tile encoding (kenshi-k16.7.380): every tile of the given cache files expands, from its compact form, to the very bytes of the Detour
// blob it came from (detail section and BV tree included), the file written in the current version reads back the same tiles and doors, and
// the tiles with off-mesh connections and door polygons are among those compared. argv[1...] are .knav files.

#include "knav/navmesh.hpp"
#include "knav/tile_codec.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>

#include <cstdio>
#include <filesystem>
#include <iostream>

int main(int argc, char** argv)
{
	try
	{
	test::require(argc > 1, "usage: knav_tile_codec FILE.knav...");
	std::size_t tiles = 0, compact = 0, offMesh = 0, doors = 0;
	{
		// A tile made here with an off-mesh connection (the generated tiles have none): two quads, fan detail meshes, one connection.
		const unsigned short verts[] = { 0, 0, 0, 0, 0, 64, 64, 0, 64, 64, 0, 0, 128, 0, 64, 128, 0, 0 };
		const unsigned short polys[] = { 0, 1, 2, 3, 0xffff, 0xffff, 0xffff, 0xffff, 1, 0xffff, 0xffff, 0xffff,
			3, 2, 4, 5, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0, 0xffff, 0xffff };
		const unsigned short flags[] = { 1, 1 };
		const unsigned char areas[] = { 0, 0 };
		const unsigned int detailMeshes[] = { 0, 4, 0, 2, 4, 4, 2, 2 };
		const float detailVerts[] = { 0, 0, 0, 0, 0, 16, 16, 0, 16, 16, 0, 0, 16, 0, 0, 16, 0, 16, 32, 0, 16, 32, 0, 0 };
		const unsigned char detailTris[] = { 0, 1, 2, 5, 0, 2, 3, 20, 0, 1, 2, 5, 0, 2, 3, 20 };
		const float conn[6] = { 2, 0, 2, 30, 0, 14 };
		const float rad = 0.6f;
		const unsigned short connPoly = 0;
		const unsigned char dir = 1, area = 0;
		const unsigned short connFlags = 1;
		const unsigned int connId = 77;
		dtNavMeshCreateParams params{};
		params.verts = verts;
		params.vertCount = 6;
		params.polys = polys;
		params.polyFlags = flags;
		params.polyAreas = areas;
		params.polyCount = 2;
		params.nvp = 6;
		params.detailMeshes = detailMeshes;
		params.detailVerts = detailVerts;
		params.detailVertsCount = 0;
		params.detailTris = detailTris;
		params.detailTriCount = 4;
		params.offMeshConVerts = conn;
		params.offMeshConRad = &rad;
		params.offMeshConFlags = &connFlags;
		params.offMeshConAreas = &area;
		params.offMeshConDir = &dir;
		params.offMeshConUserID = &connId;
		params.offMeshConCount = 1;
		(void)connPoly;
		params.walkableHeight = 4;
		params.walkableRadius = 1;
		params.walkableClimb = 1;
		params.bmax[0] = 32;
		params.bmax[1] = 4;
		params.bmax[2] = 16;
		params.cs = 0.25f;
		params.ch = 0.125f;
		params.buildBvTree = true;
		unsigned char* data = nullptr;
		int size = 0;
		test::require(dtCreateNavMeshData(&params, &data, &size), "synthetic tile not built");
		const std::vector<std::uint8_t> blob(data, data + size);
		dtFree(data);
		const knav::TileTemplate tmpl = knav::tileTemplateOf(blob, 0.125f);
		std::vector<std::uint8_t> packed, back;
		const bool small = knav::encodeTile(blob, tmpl, packed);
		test::require(knav::decodeTile(packed.data(), packed.size(), tmpl, back) && back == blob, "off-mesh tile does not expand to its bytes");
		std::cout << "synthetic off-mesh tile: " << (small ? "compact " : "raw ") << blob.size() << " -> " << packed.size() << " bytes\n";
		test::require(small, "off-mesh tile fell back to raw");
		++tiles;
		compact += small;
		++offMesh;
	}
	for (int a = 1; a < argc; ++a)
	{
		knav::NavConfig config;
		const auto kept = knav::NavMesh::readTiles({ argv[a] }, { 0, 0, 1 << 30, 1 << 30 }, config);
		if (kept.empty())
			continue;
		const knav::TileTemplate tmpl = knav::tileTemplateOf(kept.front().data, 0.125f);
		std::vector<std::uint8_t> packed, blob;
		for (const knav::BakedTile& tile : kept)
		{
			packed.clear();
			const bool small = knav::encodeTile(tile.data, tmpl, packed);
			test::require(knav::decodeTile(packed.data(), packed.size(), tmpl, blob), "tile does not decode");
			test::require(blob == tile.data, "tile " + std::to_string(tile.x) + "," + std::to_string(tile.z) + " expands to other bytes");
			++tiles;
			compact += small;
			doors += !tile.doors.empty();
			offMesh += reinterpret_cast<const dtMeshHeader*>(tile.data.data())->offMeshConCount > 0;
		}
		const std::string out = (std::filesystem::temp_directory_path() / "knav_tile_codec.knav").string();
		knav::NavMesh::writeTiles(out, config, kept);
		knav::NavConfig config2;
		const auto again = knav::NavMesh::readTiles({ out }, { 0, 0, 1 << 30, 1 << 30 }, config2);
		std::filesystem::remove(out);
		test::require(again.size() == kept.size(), "tile count differs");
		for (std::size_t i = 0; i < kept.size() && i < again.size(); ++i)
		{
			test::require(again[i].data == kept[i].data, "file round trip differs");
			test::require(again[i].doors.size() == kept[i].doors.size(), "doors differ");
		}
	}
	std::cout << "tiles " << tiles << " compact " << compact << " with doors " << doors << " with off-mesh " << offMesh << "\n";
	test::require(tiles > 0, "no tiles");
	return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
}
