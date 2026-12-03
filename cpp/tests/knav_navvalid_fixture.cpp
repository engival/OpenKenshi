// Fixture of knav_navvalid's ctest (kenshi-k16.7.457; tools/navvalid_selftest.sh): data-free, under DIR:
//   tree_sealed/: zone 20,32, six 16 u squares in a row: 0 outside | 1 the gate door (key "g1#0") | 2 inside | 3 door of building b1 | 4 inside | 5 door of building b2
//   tree_leak/:   the same row with the gate square plain ground (a wall end that is not there): the gate shut shuts nothing
//   reviewed.tsv / generated.tsv: one enclosed town "t1" with the gate g1 (out point on square 0, in point on square 2) and the buildings b1, b2
// usage: knav_navvalid_fixture DIR
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "kworld/collision.hpp"
#include "kworld/coords.hpp"

#include <array>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace
{
constexpr int kSquares = 6;

void writeRow(const std::string& dir, bool gateDoor)
{
	const double x0 = kworld::kWorldMin + 20 * kworld::kZoneSize + 64.0, z0 = kworld::kWorldMin + 32 * kworld::kZoneSize + 64.0;
	knav::native::Mesh mesh;
	for (int s = 0; s < kSquares; ++s)
	{
		const std::uint32_t v = static_cast<std::uint32_t>(mesh.vertices.size());
		for (const auto& c : { std::array<double, 2>{ 0, 0 }, { 16, 0 }, { 16, 16 }, { 0, 16 } })
			mesh.vertices.push_back({ x0 + 16 * s + c[0], 100.0, z0 + c[1] });
		for (std::uint32_t k = 0; k < 4; ++k)
		{
			knav::native::Edge e;
			e.a = v + k;
			e.b = v + (k + 1) % 4;
			if (k == 1 && s + 1 < kSquares) { e.oppositeFace = s + 1; e.oppositeEdge = (s + 1) * 4 + 3; }
			if (k == 3 && s > 0) { e.oppositeFace = s - 1; e.oppositeEdge = (s - 1) * 4 + 1; }
			mesh.edges.push_back(e);
		}
		knav::native::Face face{ static_cast<std::uint32_t>(s * 4), 4, 0, false };
		if (s == 1 && gateDoor) { face.data = 4; face.door = kworld::doorKey("g1#0"); }
		if (s == 3) { face.data = 4; face.door = kworld::doorKey("b1#0"); }
		if (s == 5) { face.data = 4; face.door = kworld::doorKey("b2#0"); }
		mesh.faces.push_back(face);
	}
	const knav::NavConfig config = knav::configForWorldZones({ 20, 32 }, { 20, 32 });
	std::vector<knav::TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	std::filesystem::create_directories(dir);
	knav::NavMesh::fromTiles(config, knav::nativeTiles(config, { mesh }, coords)).save(dir + "/zone_20_32_test.knav");
}
} // namespace

int main(int argc, char** argv)
{
	if (argc != 2)
	{
		std::cerr << "usage: knav_navvalid_fixture DIR\n";
		return 2;
	}
	try
	{
		const std::string dir = argv[1];
		writeRow(dir + "/tree_sealed", true);
		writeRow(dir + "/tree_leak", false);
		const double x0 = kworld::kWorldMin + 20 * kworld::kZoneSize + 64.0, z = kworld::kWorldMin + 32 * kworld::kZoneSize + 72.0;
		char buf[600];
		std::ofstream(dir + "/reviewed.tsv") << "# fixture\ntown_id\tname\tenclosed\tgates_expected\tshares_walls_with\tnote\nt1\tTown One\tyes\t1\t\t\n";
		std::snprintf(buf, sizeof buf, "t1\tTown One\tg1|Gate|wall gate|%.0f,%.0f|%.0f,%.0f|t1|t1\tb1|House|%.0f,%.0f|1|Bar|1 ; b2|House|%.0f,%.0f|1|Bar|1", x0 + 40, z, x0 + 8, z, x0 + 56, z, x0 + 72, z);
		std::ofstream(dir + "/generated.tsv") << "town_id\tname\tgates\tbuildings\n" << buf << "\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_navvalid_fixture: " << e.what() << "\n";
		return 1;
	}
}
