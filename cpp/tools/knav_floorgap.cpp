// knav_floorgap: dev tool (kenshi-k16.7.468). Bakes one zone from the game data (no cache) and lists, for a door's building, which stage holds a face
// over the door: the shapes round it (building, use, closed / solid / upper / clip, y range) and, per stage, the faces over its xz centre and over a
// grid of its hull (share covered, y of each face at the centre): every generated building's zone side and interior, the world mesh before the weld,
// after the weld, as nativeTiles got it, and the baked polygons.
// Usage: knav_floorgap ZX ZZ BUILDING_ID [DX DZ]     (BUILDING_ID like 41,35/4, the placement id up to its first '-'; its door shape gives the centre unless DX DZ is given)
// It also runs knav::surfgen on the building alone (both sides, keepIslands on and off, narrow cut off, no mask, no door paint): pieces, faces, pruned
// area, the component that holds the centre, the lowest-cornered face (surfgen's flood seed) with its slope and shape.
// Environment: FG_NOBAKE=1 skips the zone bake (the building-alone part only); FG_DROP=1 leaves out, one at a time, each shape that meets the door's
// box and reports the floor over the centre; FG_DUMP=N lists the faces near the door with shape N left out (-1: none); FG_VERTS=N prints shape N's
// vertices; FG_LBOX="x0 z0 x1 z1" lists the up-facing triangles of the local shapes in a local xz box; FG_WPTS="x z ..." gives local xz of world points.
#include "knav/area.hpp"
#include "knav/navmesh.hpp"
#include "knav/surfgen.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/heightmap.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>

using knav::native::Mesh;

namespace
{
// y of each face of `m` over (px, pz), as "y0..y1@data"
std::string over(const Mesh& m, double px, double pz, int& count)
{
	std::string out;
	count = 0;
	for (const knav::native::Face& f : m.faces)
	{
		bool inside = false;
		double lo = 1e18, hi = -1e18;
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
		{
			const auto& a = m.vertices[m.edges[f.startEdge + k].a];
			const auto& b = m.vertices[m.edges[f.startEdge + (k + 1) % f.numEdges].a];
			lo = std::min(lo, a[1]);
			hi = std::max(hi, a[1]);
			if ((a[2] > pz) != (b[2] > pz) && px < a[0] + (pz - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
				inside = !inside;
		}
		if (inside)
		{
			++count;
			out += (f.door ? " door" + std::to_string(f.door % 100000) : std::string()) + " " + std::to_string(lo) + ".." + std::to_string(hi) + "@" + std::to_string(f.data) + (f.top ? "t" : "");
		}
	}
	return out;
}

// share of a grid over [x0,x1] x [z0,z1] covered by some face of m
double share(const Mesh& m, double x0, double z0, double x1, double z1)
{
	int hit = 0, total = 0;
	for (int i = 0; i < 20; ++i)
		for (int j = 0; j < 20; ++j)
		{
			int c = 0;
			over(m, x0 + (x1 - x0) * (i + 0.5) / 20, z0 + (z1 - z0) * (j + 0.5) / 20, c);
			hit += c > 0;
			++total;
		}
	return static_cast<double>(hit) / total;
}

// connected pieces of a mesh over matched edges: area (xz), y range, xz box, whether one holds the point, the lowest corner
void components(const char* label, const Mesh& m, double cx, double cz)
{
	std::vector<int> comp(m.faces.size(), -1);
	int n = 0;
	for (std::size_t f0 = 0; f0 < m.faces.size(); ++f0)
	{
		if (comp[f0] >= 0)
			continue;
		double area = 0, ylo = 1e18, yhi = -1e18, bx0 = 1e18, bz0 = 1e18, bx1 = -1e18, bz1 = -1e18, lowx = 0, lowz = 0;
		int faces = 0, holds = 0;
		std::vector<std::size_t> stack{ f0 };
		comp[f0] = n;
		while (!stack.empty())
		{
			const std::size_t f = stack.back();
			stack.pop_back();
			++faces;
			const auto& face = m.faces[f];
			double twice = 0;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& e = m.edges[face.startEdge + k];
				const auto& a = m.vertices[e.a];
				const auto& b = m.vertices[m.edges[face.startEdge + (k + 1) % face.numEdges].a];
				twice += a[0] * b[2] - b[0] * a[2];
				if (a[1] < ylo)
					ylo = a[1], lowx = a[0], lowz = a[2];
				yhi = std::max(yhi, a[1]);
				bx0 = std::min(bx0, a[0]);
				bx1 = std::max(bx1, a[0]);
				bz0 = std::min(bz0, a[2]);
				bz1 = std::max(bz1, a[2]);
				if (e.oppositeFace >= 0 && comp[static_cast<std::size_t>(e.oppositeFace)] < 0)
				{
					comp[static_cast<std::size_t>(e.oppositeFace)] = n;
					stack.push_back(static_cast<std::size_t>(e.oppositeFace));
				}
			}
			area += std::fabs(twice) / 2;
		}
		// does a face of this piece hold the point?
		for (std::size_t f = 0; f < m.faces.size(); ++f)
			if (comp[f] == n)
			{
				const auto& face = m.faces[f];
				bool inside = false;
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const auto& a = m.vertices[m.edges[face.startEdge + k].a];
					const auto& b = m.vertices[m.edges[face.startEdge + (k + 1) % face.numEdges].a];
					if ((a[2] > cz) != (b[2] > cz) && cx < a[0] + (cz - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
						inside = !inside;
				}
				holds += inside;
			}
		std::cout << "    " << label << " piece " << n << ": " << faces << " faces " << static_cast<int>(area) << " u2 y " << ylo << ".." << yhi << " x " << static_cast<int>(bx0) << ".." << static_cast<int>(bx1) << " z " << static_cast<int>(bz0) << ".." << static_cast<int>(bz1) << " lowest corner " << static_cast<int>(lowx) << "," << static_cast<int>(lowz) << (holds ? " HOLDS THE DOOR CENTRE" : "") << "\n";
		++n;
	}
}

void report(const char* label, const Mesh& m, double cx, double cz, double x0, double z0, double x1, double z1)
{
	int c = 0;
	const std::string ys = over(m, cx, cz, c);
	std::cout << "  " << label << " (" << m.faces.size() << " faces): " << c << " over the centre" << ys << "; hull grid covered " << share(m, x0, z0, x1, z1) << "\n";
}
} // namespace

int main(int argc, char** argv)
{
	if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h"))
	{
		std::cout << "usage: knav_floorgap ZX ZZ BUILDING_ID [DX DZ]\n"
			"Bakes zone ZX,ZZ in process and lists, stage by stage, the faces over a door of building BUILDING_ID (like 41,35/4); also runs\n"
			"surfgen on the building alone. Env: FG_NOBAKE, FG_DROP, FG_DUMP, FG_VERTS, FG_LBOX, FG_WPTS (see the file header; kenshi-k16.7.468).\n";
		return 0;
	}
	if (argc < 4)
	{
		std::cerr << "usage: knav_floorgap ZX ZZ BUILDING_ID [DX DZ]\n";
		return 2;
	}
	try
	{
		const kworld::ZoneCell cell{ std::atoi(argv[1]), std::atoi(argv[2]) };
		const std::string id = argv[3];
		const std::string dataDir = KENSHI_DATA;
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const knav::AreaGeometry area = knav::gatherArea(dataDir, terrain, cell, cell);
		double x0 = 1e18, z0 = 1e18, x1 = -1e18, z1 = -1e18, ylo = 1e18, yhi = -1e18;
		for (const auto& b : area.buildings)
			if ((b.id == id || b.id.rfind(id + "-", 0) == 0) && b.shapes)
				for (const auto& s : *b.shapes)
					if (s.use == kworld::NavUse::Door)
					{
						x0 = std::min<double>(x0, s.min[0]);
						x1 = std::max<double>(x1, s.max[0]);
						z0 = std::min<double>(z0, s.min[2]);
						z1 = std::max<double>(z1, s.max[2]);
						ylo = std::min<double>(ylo, s.min[1]);
						yhi = std::max<double>(yhi, s.max[1]);
						std::cout << "doorKey(" << b.id << "#0) = " << kworld::doorKey(b.id + "#0") << "\n";
						std::cout << "door shape of " << id << " key " << s.door << " box x " << s.min[0] << ".." << s.max[0] << " y " << s.min[1] << ".." << s.max[1] << " z " << s.min[2] << ".." << s.max[2] << "\n";
					}
		for (const auto& b : area.buildings)
			if (b.id == id || b.id.rfind(id + "-", 0) == 0)
			{
				int uses[4] = {};
				for (std::size_t i = 0; b.shapes && i < b.shapes->size(); ++i)
					++uses[static_cast<int>((*b.shapes)[i].use)];
				std::cout << "building " << id << ": shapes " << (b.shapes ? b.shapes->size() : 0) << " walkable/obstacle/projected/door " << uses[0] << "/" << uses[1] << "/" << uses[2] << "/" << uses[3] << " mask " << (b.mask ? b.mask->size() : 0) << " at " << b.placed.x << "," << b.placed.y << "," << b.placed.z << "\n";
			}
		if (x0 > x1)
		{
			std::cerr << "no door shape in " << id << "\n";
			return 1;
		}
		double cx = (x0 + x1) / 2, cz = (z0 + z1) / 2;
		if (argc >= 6)
			cx = std::atof(argv[4]), cz = std::atof(argv[5]);
		std::cout << "centre " << cx << " " << cz << " hull box " << x0 << "," << z0 << " .. " << x1 << "," << z1 << "\n";
		std::cout << "shapes whose xz box holds the centre or meets the hull box and y within 60 of the door (building, use, closed solid upper clip carve; y):\n";
		auto list = [&](const std::string& owner, const std::vector<kworld::WorldShape>& shapes)
		{
			for (const auto& s : shapes)
				if (s.max[0] >= x0 && s.min[0] <= x1 && s.max[2] >= z0 && s.min[2] <= z1 && s.max[1] >= ylo - 60 && s.min[1] <= yhi + 60)
					std::cout << "  " << owner << " use " << static_cast<int>(s.use) << (s.closed ? " closed" : "") << (s.solid ? " solid" : "") << (s.upperPart ? " upper" : "") << (s.keepInside ? " clip" : "") << (s.carveTerrain ? " carve" : "") << (s.boundary ? " boundary" : "") << (s.furniture ? " furniture" : "") << " y " << s.min[1] << ".." << s.max[1] << " x " << s.min[0] << ".." << s.max[0] << " z " << s.min[2] << ".." << s.max[2] << " tris " << s.indices.size() / 3 << "\n";
		};
		for (const auto& b : area.buildings)
			if (b.shapes)
				list(b.id, *b.shapes);
		if (area.features)
			list("features", *area.features);
		if (area.foliage)
			list("foliage", *area.foliage);

		for (const auto& b : area.buildings)
			if (b.id == id || b.id.rfind(id + "-", 0) == 0)
			{
				std::cout << "triangles of the building's own shapes over the centre (shape #, use, closed solid, y, normal y):\n";
				for (std::size_t i = 0; b.shapes && i < b.shapes->size(); ++i)
				{
					const auto& sh = (*b.shapes)[i];
					for (std::size_t t = 0; t + 2 < sh.indices.size(); t += 3)
					{
						const float* v[3] = { &sh.vertices[sh.indices[t] * 3], &sh.vertices[sh.indices[t + 1] * 3], &sh.vertices[sh.indices[t + 2] * 3] };
						const double d = (v[1][0] - v[0][0]) * (v[2][2] - v[0][2]) - (v[1][2] - v[0][2]) * (v[2][0] - v[0][0]);
						if (std::fabs(d) < 1e-9)
							continue;
						const double l1 = ((cx - v[0][0]) * (v[2][2] - v[0][2]) - (cz - v[0][2]) * (v[2][0] - v[0][0])) / d;
						const double l2 = ((v[1][0] - v[0][0]) * (cz - v[0][2]) - (v[1][2] - v[0][2]) * (cx - v[0][0])) / d;
						if (l1 < 0 || l2 < 0 || l1 + l2 > 1)
							continue;
						const double y = v[0][1] + l1 * (v[1][1] - v[0][1]) + l2 * (v[2][1] - v[0][1]);
						// normal y of the triangle (cross product of its edges)
						const double ax = v[1][0] - v[0][0], ay = v[1][1] - v[0][1], az = v[1][2] - v[0][2], bx = v[2][0] - v[0][0], by = v[2][1] - v[0][1], bz = v[2][2] - v[0][2];
						const double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
						std::cout << "  #" << i << " use " << static_cast<int>(sh.use) << (sh.closed ? " closed" : "") << (sh.solid ? " solid" : "") << (sh.keepInside ? " clip" : "") << " y " << y << " ny " << ny / std::sqrt(nx * nx + ny * ny + nz * nz) << "\n";
					}
				}
				if (const char* lb = std::getenv("FG_LBOX"))
				{
					double q0, q1, q2, q3;
					std::sscanf(lb, "%lf %lf %lf %lf", &q0, &q1, &q2, &q3);
					std::cout << "up-facing triangles (<= 60 deg) of the local shapes inside the local xz box " << lb << ":\n";
					const auto& ls = b.localShapes ? *b.localShapes : *b.shapes;
					for (std::size_t i = 0; i < ls.size(); ++i)
						for (std::size_t t = 0; t + 2 < ls[i].indices.size(); t += 3)
						{
							const float* v[3] = { &ls[i].vertices[ls[i].indices[t] * 3], &ls[i].vertices[ls[i].indices[t + 1] * 3], &ls[i].vertices[ls[i].indices[t + 2] * 3] };
							const double cxl = (v[0][0] + v[1][0] + v[2][0]) / 3, czl = (v[0][2] + v[1][2] + v[2][2]) / 3;
							if (std::max({ v[0][0], v[1][0], v[2][0] }) < q0 || std::min({ v[0][0], v[1][0], v[2][0] }) > q2 || std::max({ v[0][2], v[1][2], v[2][2] }) < q1 || std::min({ v[0][2], v[1][2], v[2][2] }) > q3)
								continue;
							const double ax = v[1][0] - v[0][0], ay = v[1][1] - v[0][1], az = v[1][2] - v[0][2], bx = v[2][0] - v[0][0], by = v[2][1] - v[0][1], bz = v[2][2] - v[0][2];
							const double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
							const double l = std::sqrt(nx * nx + ny * ny + nz * nz);
							if (l < 1e-9 || ny / l < 0.3)
								continue;
							std::cout << "  shape #" << i << " use " << static_cast<int>(ls[i].use) << (ls[i].closed ? " closed" : "") << (ls[i].solid ? " solid" : "") << (ls[i].keepInside ? " clip" : "") << " tri " << t / 3 << " slope " << std::acos(ny / l) * 180 / 3.14159265 << " y " << (v[0][1] + v[1][1] + v[2][1]) / 3 << " at " << cxl << "," << czl << "\n";
						}
				}
				if (const char* wp = std::getenv("FG_WPTS"))
				{
					double v[8]{};
					const int n = std::sscanf(wp, "%lf %lf %lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) / 2;
					const double qw = b.placed.qw, qx = b.placed.qx, qy = b.placed.qy, qz = b.placed.qz;
					std::string out;
					for (int k = 0; k < n; ++k)
					{
						// local = conj(q) * (world - origin), the xz of it (yaw-only placements)
						const double dx = v[2 * k] - b.placed.x, dy = 0.0, dz = v[2 * k + 1] - b.placed.z;
						const double tx = 2 * (-qy * dz - -qz * dy), ty = 2 * (-qz * dx - -qx * dz), tz = 2 * (-qx * dy - -qy * dx);
						const double lx = dx + qw * tx + (-qy * tz - -qz * ty), lz = dz + qw * tz + (-qx * ty - -qy * tx);
						out += std::to_string(lx) + " " + std::to_string(lz) + " ";
					}
					std::cout << "local xz of the world points: " << out << " (set FG_PT to it)\n";
				}
				if (const char* sv = std::getenv("FG_VERTS"))
				{
					const auto& sh = (*b.shapes)[static_cast<std::size_t>(std::atol(sv))];
					std::cout << "vertices of shape #" << sv << " (world x z y), indices " << sh.indices.size() << ":";
					for (std::size_t i = 0; i + 2 < sh.vertices.size(); i += 3)
						std::cout << " (" << sh.vertices[i] << "," << sh.vertices[i + 2] << "," << sh.vertices[i + 1] << ")";
					std::cout << "\n";
				}
				if (const char* d2 = std::getenv("FG_DUMP"))
				{
					const long drop = std::atol(d2); // -1: nothing left out
					const bool local = b.localShapes && b.localMask;
					for (int side = 0; side < 2; ++side)
					{
						knav::surfgen::Input in;
						if (local)
							in.pose = knav::surfgen::Input::poseOf(b.placed);
						const auto& src = local ? *b.localShapes : *b.shapes;
						for (std::size_t i = 0; i < src.size(); ++i)
							if (static_cast<long>(i) != drop)
								in.shapes.push_back(&src[i]);
						for (const auto& sh : local ? *b.localMask : *b.mask)
							in.mask.push_back(&sh);
						in.side = side ? knav::surfgen::Side::Zone : knav::surfgen::Side::Interior;
						knav::surfgen::Settings st;
						st.keepIslands = true;
						const Mesh m = knav::surfgen::generate(in, st);
						std::cout << "faces meeting the door box (" << (side ? "zone" : "interior") << ", left out #" << drop << "):\n";
						for (const auto& fc : m.faces)
						{
							bool near = false;
							for (std::uint32_t k = 0; k < fc.numEdges; ++k)
							{
								const auto& a = m.vertices[m.edges[fc.startEdge + k].a];
								near = near || (a[0] > x0 - 15 && a[0] < x1 + 15 && a[2] > z0 - 15 && a[2] < z1 + 15);
							}
							if (!near)
								continue;
							std::cout << "  data " << fc.data << (fc.door ? " door" : "") << " :";
							for (std::uint32_t k = 0; k < fc.numEdges; ++k)
							{
								const auto& a = m.vertices[m.edges[fc.startEdge + k].a];
								std::cout << " (" << a[0] << "," << a[2] << "," << a[1] << ")";
							}
							std::cout << "\n";
						}
					}
				}
				if (std::getenv("FG_DROP"))
				{
					std::cout << "floor over the centre when one shape is left out (keepIslands, both sides; shapes whose world box meets the door hull box):\n";
					const bool local = b.localShapes && b.localMask;
					for (std::size_t drop = 0; drop < b.shapes->size(); ++drop)
					{
						const auto& w = (*b.shapes)[drop];
						if (w.use == kworld::NavUse::Door || w.max[0] < x0 || w.min[0] > x1 || w.max[2] < z0 || w.min[2] > z1)
							continue;
						for (int side = 0; side < 2; ++side)
						{
							knav::surfgen::Input in;
							if (local)
								in.pose = knav::surfgen::Input::poseOf(b.placed);
							const auto& src = local ? *b.localShapes : *b.shapes;
							for (std::size_t i = 0; i < src.size(); ++i)
								if (i != drop)
									in.shapes.push_back(&src[i]);
							for (const auto& sh : local ? *b.localMask : *b.mask)
								in.mask.push_back(&sh);
							in.side = side ? knav::surfgen::Side::Zone : knav::surfgen::Side::Interior;
							knav::surfgen::Settings st;
							st.keepIslands = true;
							const Mesh m = knav::surfgen::generate(in, st);
							int c = 0;
							const std::string ys = over(m, cx, cz, c);
							std::cout << "  without #" << drop << " (" << (w.closed ? "closed " : "") << (w.solid ? "solid " : "") << (w.keepInside ? "clip " : "") << "y " << w.min[1] << ".." << w.max[1] << ") " << (side ? "zone" : "interior") << ": " << c << " over centre" << ys << "; hull covered " << share(m, x0, z0, x1, z1) << "\n";
						}
					}
				}
				std::cout << "surfgen on this building alone (shapes in the world frame; pieces / faces / dropped faces / door faces; faces over the centre):\n";
				for (int variant = 0; variant < 10; ++variant)
				{
					knav::surfgen::Input in;
					const bool local = b.localShapes && b.localMask;
					if (local)
						in.pose = knav::surfgen::Input::poseOf(b.placed);
					for (const auto& sh : local ? *b.localShapes : *b.shapes)
						in.shapes.push_back(&sh);
					if (variant != 4)
						for (const auto& sh : local ? *b.localMask : *b.mask)
							in.mask.push_back(&sh);
					in.side = (variant & 1) ? knav::surfgen::Side::Zone : knav::surfgen::Side::Interior;
					in.paintDoors = variant != 5;
					knav::surfgen::Settings st;
					st.keepIslands = (variant >= 2 && variant != 4 && variant < 8) || variant == 6;
					if (variant >= 6)
						st.minPassage = 0;
					knav::surfgen::Report r;
					try
					{
						const Mesh m = knav::surfgen::generate(in, st, &r);
						int c = 0;
						const std::string ys = over(m, cx, cz, c);
						std::cout << "  variant " << variant << (in.side == knav::surfgen::Side::Zone ? " zone" : " interior") << (st.keepIslands ? " keepIslands" : "") << (variant == 4 ? " no mask" : "") << (variant == 5 ? " no door paint" : "") << ": pieces " << r.pieces << " faces " << r.faces << " dropped " << r.droppedFaces << " (" << r.droppedArea << " u2) doorFaces " << r.doorFaces << " tri failures " << r.triangulationFailures << " narrow cuts " << r.narrowCuts << " | over centre " << c << ys << "; hull covered " << share(m, x0, z0, x1, z1) << " | components " << r.components << " seedFaces " << r.seedFaces.size() << " reachedShare " << r.reachedShare << " seedSuspect " << r.seedSuspect;
						for (std::size_t k = 0; k < r.componentAreas.size() && k < 6; ++k)
							std::cout << (k ? "," : " areas ") << static_cast<int>(r.componentAreas[k]);
						for (const auto& q : r.narrowQuads)
							for (std::size_t t = 0; t + 2 < q.size(); t += 3)
							{
								const double d = (q[t + 1][0] - q[t][0]) * (q[t + 2][2] - q[t][2]) - (q[t + 1][2] - q[t][2]) * (q[t + 2][0] - q[t][0]);
								if (std::fabs(d) < 1e-9)
									continue;
								const double l1 = ((cx - q[t][0]) * (q[t + 2][2] - q[t][2]) - (cz - q[t][2]) * (q[t + 2][0] - q[t][0])) / d;
								const double l2 = ((q[t + 1][0] - q[t][0]) * (cz - q[t][2]) - (q[t + 1][2] - q[t][2]) * (cx - q[t][0])) / d;
								if (l1 >= 0 && l2 >= 0 && l1 + l2 <= 1)
									std::cout << " narrow-cut tri over centre y " << q[t][1] << "/" << q[t + 1][1] << "/" << q[t + 2][1];
							}
						std::cout << "\n";
						if (variant == 2 || variant == 3)
						{
							// the lowest-cornered face of the mesh (the seed of surfgen step 9 when it is on this side): its slope and the shape that supplied it
							std::size_t low = SIZE_MAX;
							double lowY = 1e18;
							for (std::size_t f = 0; f < m.faces.size(); ++f)
								for (std::uint32_t k = 0; k < m.faces[f].numEdges; ++k)
									if (m.vertices[m.edges[m.faces[f].startEdge + k].a][1] < lowY)
										lowY = m.vertices[m.edges[m.faces[f].startEdge + k].a][1], low = f;
							if (low != SIZE_MAX)
							{
								const auto& fc = m.faces[low];
								const auto& p0 = m.vertices[m.edges[fc.startEdge].a];
								const auto& p1 = m.vertices[m.edges[fc.startEdge + 1].a];
								const auto& p2 = m.vertices[m.edges[fc.startEdge + 2].a];
								const double ax = p1[0] - p0[0], ay = p1[1] - p0[1], az = p1[2] - p0[2], bx = p2[0] - p0[0], by = p2[1] - p0[1], bz = p2[2] - p0[2];
								const double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
								const double slope = std::acos(std::fabs(ny) / std::sqrt(nx * nx + ny * ny + nz * nz)) * 180 / 3.14159265;
								std::cout << "    lowest corner of the mesh: y " << lowY << " in a face with corner0 " << p0[0] << "," << p0[2] << " slope " << slope << " deg";
								if (low < r.faceShape.size())
								{
									const auto& sh = *(b.localShapes && b.localMask ? b.localShapes : b.shapes);
									if (r.faceShape[low] < sh.size())
										std::cout << ", supplied by shape #" << r.faceShape[low] << " (use " << static_cast<int>(sh[r.faceShape[low]].use) << (sh[r.faceShape[low]].closed ? " closed" : "") << (sh[r.faceShape[low]].solid ? " solid" : "") << " local y " << sh[r.faceShape[low]].min[1] << ".." << sh[r.faceShape[low]].max[1] << " tris " << sh[r.faceShape[low]].indices.size() / 3 << ")";
								}
								std::cout << "\n";
							}
							for (std::size_t f = 0; f < m.faces.size(); ++f)
							{
								const auto& fc = m.faces[f];
								const auto& p0 = m.vertices[m.edges[fc.startEdge].a];
								const auto& p1 = m.vertices[m.edges[fc.startEdge + 1].a];
								const auto& p2 = m.vertices[m.edges[fc.startEdge + 2].a];
								const double ax = p1[0] - p0[0], ay = p1[1] - p0[1], az = p1[2] - p0[2], bx = p2[0] - p0[0], by = p2[1] - p0[1], bz = p2[2] - p0[2];
								const double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
								const double slope = std::acos(std::fabs(ny) / std::sqrt(nx * nx + ny * ny + nz * nz)) * 180 / 3.14159265;
								if (slope > 48)
									std::cout << "    steep face (" << slope << " deg) corner0 " << p0[0] << "," << p0[1] << "," << p0[2] << " corners " << fc.numEdges << "\n";
							}
							components(variant == 2 ? "interior" : "zone", m, cx, cz);
						}
					} catch (const std::exception& e) { std::cout << "  variant " << variant << " threw " << e.what() << "\n"; }
				}
			}
		if (std::getenv("FG_NOBAKE"))
			return 0;
		const knav::NavConfig config = knav::configForWorldZones(cell, cell);
		const auto seeds = knav::zoneBakeSeeds(terrain, area, knav::readSeedsDef(dataDir + "/navtiles"), cell, config.waterLevel);
		knav::ZoneGenReport rep;
		rep.wantWelded = true;
		const auto tiles = knav::bakeZone(config, terrain, area, seeds, 4, &rep);
		std::cout << "stages (faces over the centre, y range, @faceData; t = a top):\n";
		report("preWeldWorld", rep.preWeldWorld, cx, cz, x0, z0, x1, z1);
		report("weldedWorld", rep.weldedWorld, cx, cz, x0, z0, x1, z1);
		report("finalWorld", rep.finalWorld, cx, cz, x0, z0, x1, z1);
		for (std::size_t i = 0; i < rep.finalMeshes.size(); ++i)
			if (i)
				report(("finalMeshes[" + std::to_string(i) + "] " + rep.finalMeshes[i].info).c_str(), rep.finalMeshes[i], cx, cz, x0, z0, x1, z1);
		const auto gen = knav::generateBuildings(area, nullptr, 4, &config);
		for (const auto& g : gen)
		{
			if (g.max[0] < x0 - 20 || g.min[0] > x1 + 20 || g.max[1] < z0 - 20 || g.min[1] > z1 + 20)
				continue;
			report((g.building->id + " zoneSide").c_str(), g.zoneSide, cx, cz, x0, z0, x1, z1);
			report((g.building->id + " interior").c_str(), g.interior, cx, cz, x0, z0, x1, z1);
		}
		const knav::NavMesh mesh = knav::NavMesh::fromTiles(config, tiles);
		int polys = 0;
		for (const knav::BakedTile& baked : mesh.tiles())
		{
			const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
			if (!tile)
				continue;
			for (int p = 0; p < tile->header->polyCount; ++p)
			{
				const dtPoly& poly = tile->polys[p];
				bool inside = false;
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
					if ((a[2] > cz) != (b[2] > cz) && cx < a[0] + (cz - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
						inside = !inside;
				}
				if (inside)
				{
					++polys;
					std::cout << "  baked poly tile " << baked.x << "," << baked.z << " #" << p << " area " << static_cast<int>(poly.getArea()) << " y " << tile->verts[poly.verts[0] * 3 + 1] << "\n";
				}
			}
		}
		std::cout << "  baked polys over the centre: " << polys << "\n";
	}
	catch (const std::exception& e)
	{
		std::cerr << "knav_floorgap: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
