// The whole-world navmesh check's test trees (kenshi-k16.7.329; tools/navcheck_selftest.sh runs the check over them). Two hand-made cache
// trees under DIR, data-free:
//   wA_test: zone 20,32 = two 16 u squares sharing an edge (512 u2, one component); zone 21,32 = one square
//   wC_cross: zones 20,32 and 21,32 each two squares at their shared border (a row of four across it; the named routes' multi-zone test)
//   wB_test: zone 20,32 = the same squares with a wall between them (the shared edge open, two components); zone 21,32 not baked
//   wG_split / wH_merged: one 32 x 16 u wall outline, as two squares and as one six-vertex face (two corners on the long walls): the straight counts must agree (kenshi-k16.7.390)
//   wN_nonplanar: one 16 u quad with a corner 200 u up (heights 100..300): the outline's fan plane and the detail triangles disagree at a point (kenshi-k16.7.392)
//   wE_test / wF_test: wA_test / wB_test with the squares tagged as object tops (kTopFlag; the doodad class attributes tops only, kenshi-k16.7.387)
//   wI_foldint_small / wI_foldint_big / wI_foldgnd_small: one 2 u square over another (the second a face of mesh 1 = interior, or of mesh 0)
//     overlapping 0.25 u2 / 0.5 u2 / 0.25 u2: the fold counts apart only for an interior side under 0.3 u2 (kenshi-ffmi.53, kenshi-k16.7.505)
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
void writeZone(const std::string& dir, int zx, int zz, int squares, bool wall, double start = 64.0, bool seamRight = false, bool seamLeft = false, bool top = false)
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
		mesh.faces.push_back({ static_cast<std::uint32_t>(s * 4), 4, 0, top });
	}
	const knav::NavConfig config = knav::configForWorldZones({ zx, zz }, { zx, zz });
	std::vector<knav::TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	std::filesystem::create_directories(dir);
	knav::NavMesh::fromTiles(config, knav::nativeTiles(config, { mesh }, coords)).save(dir + "/zone_" + std::to_string(zx) + "_" + std::to_string(zz) + "_test.knav");
}
// two 2 u squares at one height, the second shifted so they overlap 2 * overlapX u2 (the tile grid is 0.125 u); `interior`: the second is a face of mesh 1 (an interior), else a face of mesh 0
void writeFold(const std::string& dir, int zx, int zz, double overlapX, bool interior)
{
	const double x0 = kworld::kWorldMin + zx * kworld::kZoneSize + 64.0, z0 = kworld::kWorldMin + zz * kworld::kZoneSize + 64.0;
	std::array<knav::native::Mesh, 2> meshes;
	for (int s = 0; s < 2; ++s)
	{
		knav::native::Mesh& mesh = meshes[interior ? static_cast<std::size_t>(s) : 0];
		const std::uint32_t v = static_cast<std::uint32_t>(mesh.vertices.size());
		const double ox = x0 + s * (2.0 - overlapX);
		for (const auto& c : { std::array<double, 2>{ 0, 0 }, { 2, 0 }, { 2, 2 }, { 0, 2 } })
			mesh.vertices.push_back({ ox + c[0], 100.0, z0 + c[1] });
		const std::uint32_t e0 = static_cast<std::uint32_t>(mesh.edges.size());
		for (std::uint32_t k = 0; k < 4; ++k)
		{
			knav::native::Edge e;
			e.a = v + k;
			e.b = v + (k + 1) % 4;
			mesh.edges.push_back(e);
		}
		mesh.faces.push_back({ e0, 4, 0, false });
	}
	const knav::NavConfig config = knav::configForWorldZones({ zx, zz }, { zx, zz });
	std::vector<knav::TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	std::filesystem::create_directories(dir);
	std::vector<knav::native::Mesh> list = { meshes[0] };
	if (interior)
		list.push_back(meshes[1]);
	knav::NavMesh::fromTiles(config, knav::nativeTiles(config, list, coords)).save(dir + "/zone_" + std::to_string(zx) + "_" + std::to_string(zz) + "_test.knav");
}
// the 32 x 16 u outline of two squares as ONE face: the squares' shared edge is no edge, its two end points are collinear vertices of the long walls
void writeMerged(const std::string& dir, int zx, int zz)
{
	const double x0 = kworld::kWorldMin + zx * kworld::kZoneSize + 64.0, z0 = kworld::kWorldMin + zz * kworld::kZoneSize + 64.0;
	knav::native::Mesh mesh;
	for (const auto& c : { std::array<double, 2>{ 0, 0 }, { 16, 0 }, { 32, 0 }, { 32, 16 }, { 16, 16 }, { 0, 16 } })
		mesh.vertices.push_back({ x0 + c[0], 100.0, z0 + c[1] });
	for (std::uint32_t k = 0; k < 6; ++k)
	{
		knav::native::Edge e;
		e.a = k;
		e.b = (k + 1) % 6;
		mesh.edges.push_back(e);
	}
	mesh.faces.push_back({ 0, 6, 0, false });
	const knav::NavConfig config = knav::configForWorldZones({ zx, zz }, { zx, zz });
	std::vector<knav::TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	std::filesystem::create_directories(dir);
	knav::NavMesh::fromTiles(config, knav::nativeTiles(config, { mesh }, coords)).save(dir + "/zone_" + std::to_string(zx) + "_" + std::to_string(zz) + "_test.knav");
}
// one 16 u quad, three corners at y 100 and the -x/+z one at 300: not planar, so the outline and the detail triangles give different heights inside it
void writeNonPlanar(const std::string& dir, int zx, int zz)
{
	const double x0 = kworld::kWorldMin + zx * kworld::kZoneSize + 64.0, z0 = kworld::kWorldMin + zz * kworld::kZoneSize + 64.0;
	knav::native::Mesh mesh;
	for (const auto& c : { std::array<double, 3>{ 0, 100, 0 }, { 16, 100, 0 }, { 16, 100, 16 }, { 0, 300, 16 } })
		mesh.vertices.push_back({ x0 + c[0], c[1], z0 + c[2] });
	for (std::uint32_t k = 0; k < 4; ++k)
	{
		knav::native::Edge e;
		e.a = k;
		e.b = (k + 1) % 4;
		mesh.edges.push_back(e);
	}
	mesh.faces.push_back({ 0, 4, 0, false });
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
		writeZone(dir + "/wE_test", 20, 32, 2, false, 64.0, false, false, true);
		writeZone(dir + "/wE_test", 21, 32, 1, false, 64.0, false, false, true);
		writeZone(dir + "/wF_test", 20, 32, 2, true, 64.0, false, false, true);
		// wA's squares with a wall between them keep their ends on the long walls; wG / wH: one outline (the squares' shared edge open), split and merged
		writeZone(dir + "/wG_split", 20, 32, 2, false);
		writeMerged(dir + "/wH_merged", 20, 32);
		writeNonPlanar(dir + "/wN_nonplanar", 20, 32);
		writeFold(dir + "/wI_foldint_small", 20, 32, 0.125, true);
		writeFold(dir + "/wI_foldint_big", 20, 32, 0.25, true);
		writeFold(dir + "/wI_foldgnd_small", 20, 32, 0.125, false);
		writeZone(dir + "/wC_cross", 20, 32, 2, false, kworld::kZoneSize - 32.0, true, false);
		writeZone(dir + "/wC_cross", 21, 32, 2, false, 0.0, false, true);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_navcheck_trees: " << e.what() << "\n";
		return 1;
	}
}
