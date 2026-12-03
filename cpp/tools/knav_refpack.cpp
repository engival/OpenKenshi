// knav_refpack (kenshi-k16.7.337): pack the original's regenerated per-zone navmesh (kinspect's harvest, one zone<I>.<J>.knm per zone)
// into one whole-world reference pack, the source `knav_navcheck --ref` reads in place of the shipped navtiles.
//   knav_refpack HARVEST_DIR OUT.knrp      prints a census: zones, meshes, interiors, faces
// The pack and the harvest are game-derived: they stay under the dev scratch dir, never in the repo. Format: docs/formats/NAVMESH_CACHE.md "Reference pack".
#include "knav/native.hpp"
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
#include "tool_args.hpp"

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_refpack HARVEST_DIR OUT.knrp");
	if (argc != 3)
	{
		std::cerr << "usage: knav_refpack HARVEST_DIR OUT.knrp\n";
		return 2;
	}
	try
	{
		std::vector<std::string> blobs(64 * 64);
		std::size_t zones = 0, meshes = 0, interiors = 0, faces = 0;
		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(argv[1]))
		{
			const std::string name = entry.path().filename().string();
			int i = 0, j = 0, n = 0;
			if (std::sscanf(name.c_str(), "zone%d.%d.knm%n", &i, &j, &n) != 2 || static_cast<std::size_t>(n) != name.size() || i < 0 || j < 0 || i > 63 || j > 63)
				continue;
			std::ifstream in(entry.path(), std::ios::binary);
			std::string blob{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
			for (const knav::native::Mesh& mesh : knav::native::parseKnm(blob.data(), blob.size(), name)) // reject a file that does not read
			{
				++meshes;
				interiors += mesh.interior() ? 1 : 0;
				faces += mesh.faces.size();
			}
			blobs[static_cast<std::size_t>(j) * 64 + static_cast<std::size_t>(i)] = std::move(blob);
			++zones;
		}
		knav::native::writeRefPack(argv[2], blobs);
		std::cout << "knav_refpack: " << zones << " zones, " << meshes << " meshes (" << interiors << " interiors), " << faces << " faces -> " << argv[2] << "\n";
	} catch (const std::exception& e) {
		std::cerr << "knav_refpack: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
