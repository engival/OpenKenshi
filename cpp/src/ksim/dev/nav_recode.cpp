// nav_recode (dev tool, kenshi-k16.7.380): rewrites every *.knav of a cache tree in the current file version (compact tiles) into another
// directory, and checks each tile's expansion against the blob it came from, byte for byte.
//   nav_recode IN_TREE OUT_TREE [THREADS]
// Prints tile counts (compact / raw), bytes in and out, and the bytes per part of the compact form.
#include "knav/navmesh.hpp"
#include "knav/tile_codec.hpp"
#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>
#include "../../../tools/tool_args.hpp"

int main(int argc, char** argv)
{
	tool_args(argc, argv, "nav_recode IN_TREE OUT_TREE [THREADS] | --time TREE", { "--time" });
	if (argc < 3)
	{
		std::fprintf(stderr, "usage: nav_recode IN_TREE OUT_TREE [THREADS]\n");
		return 2;
	}
	namespace fs = std::filesystem;
	if (std::string(argv[1]) == "--time")
	{
		// nav_recode --time TREE: reads every file serially into memory (the resident load's read and expand), prints wall seconds and peak RSS.
		const auto began = std::chrono::steady_clock::now();
		std::vector<knav::BakedTile> all;
		for (const auto& entry : fs::recursive_directory_iterator(argv[2]))
			if (entry.is_regular_file() && entry.path().extension() == ".knav")
			{
				knav::NavConfig config;
				for (auto& tile : knav::NavMesh::readTiles({ entry.path().string() }, { 0, 0, 1 << 30, 1 << 30 }, config))
					all.push_back(std::move(tile));
			}
		std::uint64_t bytes = 0;
		for (const auto& tile : all)
			bytes += tile.data.size();
		std::ifstream status("/proc/self/status");
		for (std::string line; std::getline(status, line);)
			if (line.rfind("VmHWM", 0) == 0 || line.rfind("VmRSS", 0) == 0)
				std::printf("%s\n", line.c_str());
		std::printf("tiles %zu blob bytes %llu load %.1f s\n", all.size(), (unsigned long long)bytes,
			std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
		return 0;
	}
	std::vector<fs::path> files;
	for (const auto& entry : fs::recursive_directory_iterator(argv[1]))
		if (entry.is_regular_file() && entry.path().extension() == ".knav")
			files.push_back(entry.path());
	fs::create_directories(argv[2]);
	const int threads = argc > 3 ? std::atoi(argv[3]) : 4;
	std::atomic<std::size_t> next{ 0 };
	std::atomic<std::uint64_t> pHeader{ 0 }, pVerts{ 0 }, pPolys{ 0 }, pTris{ 0 }, pOff{ 0 };
	std::atomic<std::uint64_t> tiles{ 0 }, compact{ 0 }, bad{ 0 }, bytesIn{ 0 }, bytesOut{ 0 }, blobBytes{ 0 };
	std::mutex print;
	std::vector<std::thread> pool;
	for (int t = 0; t < threads; ++t)
		pool.emplace_back([&]
		{
			for (std::size_t i = next++; i < files.size(); i = next++)
			{
				try
				{
					knav::NavConfig config;
					auto kept = knav::NavMesh::readTiles({ files[i].string() }, { 0, 0, 1 << 30, 1 << 30 }, config);
					const fs::path out = fs::path(argv[2]) / files[i].filename();
					knav::NavMesh::writeTiles(out.string(), config, kept);
					// verify through the loader: the re-read tiles equal the originals
					knav::NavConfig config2;
					const auto again = knav::NavMesh::readTiles({ out.string() }, { 0, 0, 1 << 30, 1 << 30 }, config2);
					bool same = again.size() == kept.size();
					for (std::size_t k = 0; same && k < kept.size(); ++k)
						same = again[k].data == kept[k].data && again[k].x == kept[k].x && again[k].z == kept[k].z && again[k].doors.size() == kept[k].doors.size();
					if (!same)
					{
						++bad;
						std::lock_guard lock(print);
						std::printf("MISMATCH %s\n", files[i].c_str());
					}
					if (!kept.empty())
					{
						const knav::TileTemplate tmpl = knav::tileTemplateOf(kept.front().data, 0.125f);
						std::vector<std::uint8_t> scratch;
						knav::TileParts parts;
						for (const auto& tile : kept)
						{
							scratch.clear();
							if (knav::encodeTile(tile.data, tmpl, scratch, &parts))
								++compact;
						}
						pHeader += parts.header; pVerts += parts.verts; pPolys += parts.polys; pTris += parts.detailTris; pOff += parts.offMesh;
					}
					tiles += kept.size();
					for (const auto& tile : kept)
						blobBytes += tile.data.size();
					bytesIn += fs::file_size(files[i]);
					bytesOut += fs::file_size(out);
				} catch (const std::exception& e) {
					++bad;
					std::lock_guard lock(print);
					std::printf("ERROR %s: %s\n", files[i].c_str(), e.what());
				}
			}
		});
	for (auto& th : pool)
		th.join();
	std::printf("compact %llu; bytes by part: header %llu verts %llu polys %llu detail tris %llu off-mesh %llu\n", (unsigned long long)compact.load(), (unsigned long long)pHeader.load(),
		(unsigned long long)pVerts.load(), (unsigned long long)pPolys.load(), (unsigned long long)pTris.load(), (unsigned long long)pOff.load());
	std::printf("files %zu tiles %llu blob bytes %llu; in %llu out %llu (%.1f%%); bad %llu\n", files.size(), (unsigned long long)tiles.load(), (unsigned long long)blobBytes.load(),
		(unsigned long long)bytesIn.load(), (unsigned long long)bytesOut.load(), bytesIn ? 100.0 * (double)bytesOut / (double)bytesIn : 0.0, (unsigned long long)bad.load());
	return bad ? 1 : 0;
}
