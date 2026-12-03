// knav_hkt_dump: dev tool (kenshi-k16.7.138). Reads shipped navtiles and prints each mesh's scalar header members
// (erosionRadius, ...) or its boundary edges.
//   knav_hkt_dump scalars I0 J0 I1 J1     one line per mesh: tile, info, faces, then name=value
//   knav_hkt_dump faces I J [INFO]       every face's vertex ring in nav_faces.tsv columns (face_id n x y z ...), world coords, for tools/nav_stair_coverage.py
//   knav_hkt_dump facedata I J           per face-data value: faces flat at y=100 (the sea plane) and others, with polygon area (u2, xz)
//   knav_hkt_dump gaps I J               per mesh: interior shared edges whose two sides' ends differ in xz (> 0.25 u) or in y (> 0.05 u), with the first few
//   knav_hkt_dump mesh I J               every face of every mesh of the tile: mesh, face data, vertex ring with a wall flag per edge (for a sliver / straight-vertex census by material)
//   knav_hkt_dump edges I J [INFO]        boundary (wall) edges of the meshes of tile I.J (the one whose info holds INFO), world coords
#include "knav/native.hpp"

#include <cmath>
#include <cstdio>
#include <map>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include "tool_args.hpp"

// KNAV_REFPACK=FILE: the original's regenerated meshes (the reference pack) in place of the shipped tile
static std::vector<knav::native::Mesh> loadZone(const std::string& dir, int i, int j)
{
	if (const char* pack = std::getenv("KNAV_REFPACK"))
		return knav::native::loadRefPackZone(pack, i, j);
	return knav::native::loadTile(dir, i, j);
}

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_hkt_dump MODE ARGS... (modes: scalars edges faces facedata gaps mesh; see the source header)");
	try
	{
		if (argc < 6 && !(argc >= 4 && (std::string(argv[1]) == "edges" || std::string(argv[1]) == "faces" || std::string(argv[1]) == "facedata" || std::string(argv[1]) == "gaps" || std::string(argv[1]) == "mesh")))
			return 2;
		const std::string dir = knav::native::navtilesDir(KENSHI_DATA);
		const std::string mode = argv[1];
		if (mode == "scalars")
		{
			for (int j = std::atoi(argv[3]); j <= std::atoi(argv[5]); ++j)
				for (int i = std::atoi(argv[2]); i <= std::atoi(argv[4]); ++i)
					for (const knav::native::Mesh& m : knav::native::loadTile(dir, i, j))
					{
						std::printf("%d.%d\t%s\t%zu", i, j, m.info.c_str(), m.faces.size());
						for (const auto& [k, v] : m.scalars)
							std::printf("\t%s=%g", k.c_str(), v);
						std::printf("\n");
					}
		} else if (mode == "facedata") {
			std::map<std::pair<int, bool>, std::pair<std::size_t, double>> tally;
			for (const knav::native::Mesh& m : loadZone(dir, std::atoi(argv[2]), std::atoi(argv[3])))
				for (const knav::native::Face& face : m.faces)
				{
					bool flat = true;
					double twice = 0.0;
					for (std::uint32_t e = face.startEdge; e < face.startEdge + face.numEdges; ++e)
					{
						const auto& a = m.vertices[m.edges[e].a];
						const auto& b = m.vertices[m.edges[e].b];
						flat = flat && std::fabs(a[1] - 100.0) < 0.01;
						twice += a[0] * b[2] - b[0] * a[2];
					}
					auto& [n, area] = tally[{ face.data, flat }];
					++n;
					area += std::fabs(twice) * 0.5;
				}
			for (const auto& [key, v] : tally)
				std::printf("data=%d flat100=%d faces=%zu area=%.0f\n", key.first, int(key.second), v.first, v.second);
		} else if (mode == "gaps") {
			for (const knav::native::Mesh& m : loadZone(dir, std::atoi(argv[2]), std::atoi(argv[3])))
			{
				std::size_t shared = 0, xzApart = 0, yApart = 0, shown = 0;
				for (std::size_t e = 0; e < m.edges.size(); ++e)
				{
					const knav::native::Edge& ed = m.edges[e];
					if (ed.oppositeEdge < 0 || (std::size_t)ed.oppositeEdge < e)
						continue;
					const knav::native::Edge& op = m.edges[(std::size_t)ed.oppositeEdge];
					const auto& a = m.vertices[ed.a], & b = m.vertices[ed.b], & c = m.vertices[op.a], & d = m.vertices[op.b];
					const double xz = std::max(std::hypot(a[0] - d[0], a[2] - d[2]), std::hypot(b[0] - c[0], b[2] - c[2]));
					const double y = std::max(std::fabs(a[1] - d[1]), std::fabs(b[1] - c[1]));
					++shared;
					xzApart += xz > 0.25;
					yApart += y > 0.05;
					if ((xz > 0.25 || y > 0.05) && shown++ < 6)
						std::printf("  edge (%.2f %.2f %.2f)-(%.2f %.2f %.2f) vs (%.2f %.2f %.2f)-(%.2f %.2f %.2f): xz %.2f y %.2f\n", a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2], d[0], d[1], d[2], xz, y);
				}
				std::printf("%d.%d\t%s\tshared edges %zu, xz apart %zu, y apart %zu\n", m.tileX, m.tileZ, m.info.empty() ? "world" : m.info.c_str(), shared, xzApart, yApart);
			}
		} else if (mode == "faces") {
			std::printf("# face_id vertex_count then x y z per vertex (knav_hkt_dump faces)\n");
			const std::string want = argc > 4 ? argv[4] : "";
			for (const knav::native::Mesh& m : loadZone(dir, std::atoi(argv[2]), std::atoi(argv[3])))
			{
				if (!want.empty() && m.info.find(want) == std::string::npos)
					continue;
				for (std::size_t f = 0; f < m.faces.size(); ++f)
				{
					std::printf("%zu\t%d", f, int(m.faces[f].numEdges));
					for (std::uint32_t e = m.faces[f].startEdge; e < m.faces[f].startEdge + m.faces[f].numEdges; ++e)
					{
						const auto& a = m.vertices[m.edges[e].a];
						std::printf("\t%.4f\t%.4f\t%.4f", a[0], a[1], a[2]);
					}
					std::printf("\n");
				}
			}
		} else if (mode == "mesh") {
			std::printf("# mesh (world or the interior's info), face data, vertex_count, then x y z wall per vertex (wall: 1 = the edge that starts there has no face across)\n");
			for (const knav::native::Mesh& m : loadZone(dir, std::atoi(argv[2]), std::atoi(argv[3])))
				for (const knav::native::Face& face : m.faces)
				{
					std::printf("%s\t%d\t%d", m.info.empty() ? "world" : m.info.c_str(), face.data, int(face.numEdges));
					for (std::uint32_t e = face.startEdge; e < face.startEdge + face.numEdges; ++e)
					{
						const auto& a = m.vertices[m.edges[e].a];
						std::printf("\t%.4f\t%.4f\t%.4f\t%d", a[0], a[1], a[2], int(m.wall(e)));
					}
					std::printf("\n");
				}
		} else {
			const std::string want = argc > 4 ? argv[4] : "";
			for (const knav::native::Mesh& m : loadZone(dir, std::atoi(argv[2]), std::atoi(argv[3])))
			{
				if (!want.empty() && m.info.find(want) == std::string::npos)
					continue;
				for (std::size_t e = 0; e < m.edges.size(); ++e)
				{
					if (!m.wall(e))
						continue;
					const auto& a = m.vertices[m.edges[e].a];
					const auto& b = m.vertices[m.edges[e].b];
					std::printf("%s\t%.3f %.3f %.3f\t%.3f %.3f %.3f\n", m.info.empty() ? "world" : m.info.c_str(), a[0], a[1], a[2], b[0], b[1], b[2]);
				}
			}
		}
	} catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 1; }
	return 0;
}
