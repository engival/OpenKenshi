// knav_tile_height_scan DIR: counts the baked tiles of a cache tree (zone_*.knav under DIR) whose extent times the vertex cell's quantisation passes
// Detour's BV range (65535; kenshi-k16.7.719, knav::capBvQuant), per axis, and lists the worst. Reads tiles only; writes nothing.
#include "knav/navmesh.hpp"
#include "knav/tile_codec.hpp"
#include "tool_args.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_tile_height_scan DIR   (a nav cache tree: zone_*.knav files)");
	if (argc < 2)
	{
		std::fprintf(stderr, "usage: knav_tile_height_scan DIR\n");
		return 2;
	}
	long tiles = 0, over[3] = { 0, 0, 0 }, anyOver = 0, notCapped = 0, files = 0;
	struct Row { double extent; int x, z; float base; };
	std::vector<Row> worst;
	for (const auto& entry : std::filesystem::directory_iterator(argv[1]))
	{
		const std::string name = entry.path().filename().string();
		if (name.rfind("zone_", 0) != 0 || entry.path().extension() != ".knav")
			continue;
		++files;
		knav::NavConfig config;
		for (const knav::BakedTile& tile : knav::NavMesh::readTiles({ entry.path().string() }, { 0, 0, 100000, 100000 }, config))
		{
			dtMeshHeader h;
			std::memcpy(&h, tile.data.data(), sizeof h);
			const float base = knav::baseBvQuant(h);
			++tiles;
			bool bad = false;
			for (int k = 0; k < 3; ++k)
			{
				if ((h.bmax[k] - h.bmin[k]) * base > 65533.0f)
				{
					++over[k];
					bad = true;
				}
			}
			anyOver += bad;
			// The decoded tile must already fit (the codec caps it).
			notCapped += (h.bmax[1] - h.bmin[1]) * h.bvQuantFactor > 65535.0f;
			if (bad)
				worst.push_back({ h.bmax[1] - h.bmin[1], tile.x, tile.z, base });
		}
	}
	std::sort(worst.begin(), worst.end(), [](const Row& a, const Row& b) { return a.extent > b.extent; });
	std::printf("%ld files, %ld tiles; over the BV range: %ld (x %ld, y %ld, z %ld); still over after the cap: %ld\n", files, tiles, anyOver, over[0], over[1], over[2], notCapped);
	for (std::size_t i = 0; i < worst.size() && i < 15; ++i)
		std::printf("  tile %d,%d y extent %.1f u at factor %.0f (limit %.1f)\n", worst[i].x, worst[i].z, worst[i].extent, worst[i].base, 65533.0 / worst[i].base);
	return 0;
}
