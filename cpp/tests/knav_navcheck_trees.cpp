// The whole-world navmesh check's test trees (kenshi-k16.7.329; tools/navcheck_selftest.sh runs the check over them). Two hand-made cache
// trees under DIR, data-free:
//   wA_test: zone 20,32 = two 16 u squares sharing an edge (512 u2, one component); zone 21,32 = one square
//   wC_cross: zones 20,32 and 21,32 each two squares at their shared border (a row of four across it; the named routes' multi-zone test)
//   wB_test: zone 20,32 = the same squares with a wall between them (the shared edge open, two components); zone 21,32 not baked
// usage: knav_navcheck_trees DIR
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "kworld/coords.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace
{
// `squares` 16 u squares in a row from the zone's corner + 64 u, at y 100; `wall`: no opposite across the shared edges
void writeZone(const std::string& dir, int zx, int zz, int squares, bool wall, double start = 64.0, bool seamRight = false, bool seamLeft = false)
{
	const double x0 = kworld::kWorldMin + zx * kworld::kZoneSize + start, z0 = kworld::kWorldMin + zz * kworld::kZoneSize + 64.0;
	knav::native::Mesh mesh;
	for (int s = 0; s < squares; ++s)
	{
		const std::uint32_t v = static_cast<std::uint32_t>(mesh.vertices.size());
		for (const auto& c : { std::array<double, 2>{ 0, 0 }, { 16, 0 }, { 16, 16 }, { 0, 16 } })
			mesh.vertices.push_back({ x0 + 16 * s + c[0], 100.0, z0 + c[1] });
		for (std::uint32_t k = 0; k < 4; ++k)
		{
			knav::native::Edge e;
			e.a = v + k;
			e.b = v + (k + 1) % 4;
			// edge 1 is the square's +x side, edge 3 its -x side: opposite the neighbour square's other one
			if (!wall && k == 1 && s + 1 < squares) { e.oppositeFace = s + 1; e.oppositeEdge = (s + 1) * 4 + 3; }
			if (!wall && k == 3 && s > 0) { e.oppositeFace = s - 1; e.oppositeEdge = (s - 1) * 4 + 1; }
			// a zone seam is a streaming link (Edge::linked), which the tile builder makes a portal on the tile line
			e.linked = (seamRight && k == 1 && s + 1 == squares) || (seamLeft && k == 3 && s == 0);
			mesh.edges.push_back(e);
		}
		mesh.faces.push_back({ static_cast<std::uint32_t>(s * 4), 4, 0 });
	}
	const knav::NavConfig config = knav::configForWorldZones({ zx, zz }, { zx, zz });
	std::vector<knav::TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	std::filesystem::create_directories(dir);
	knav::NavMesh::fromTiles(config, knav::nativeTiles(config, { mesh }, coords)).save(dir + "/zone_" + std::to_string(zx) + "_" + std::to_string(zz) + "_test.knav");
}
} // namespace

int main(int argc, char** argv)
{
	if (argc != 2)
	{
		std::cerr << "usage: knav_navcheck_trees DIR\n";
		return 2;
	}
	try
	{
		const std::string dir = argv[1];
		writeZone(dir + "/wA_test", 20, 32, 2, false);
		writeZone(dir + "/wA_test", 21, 32, 1, false);
		writeZone(dir + "/wB_test", 20, 32, 2, true);
		writeZone(dir + "/wC_cross", 20, 32, 2, false, kworld::kZoneSize - 32.0, true, false);
		writeZone(dir + "/wC_cross", 21, 32, 2, false, 0.0, false, true);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_navcheck_trees: " << e.what() << "\n";
		return 1;
	}
}
