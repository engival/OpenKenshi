// knav_side_overlap: dev tool (kenshi-k16.7.500). Per generated building, the plan overlap between its interior mesh and its zone side (the
// tops the zone keeps), the two sides one building's surface should never hold at once (kenshi-ffmi.50). Runs knav::generateBuildings per zone
// on the game data (no ground, no cut: the zone side is as the generator made it, before the ground pass drops any of it).
//   knav_side_overlap [--eps U2] [--dy U] [--all] [--hull ID X0 X1 Z Y0 Y1] [--owners] [--box I0 J0 I1 J1] [--threads N]
// --hull ID X0 X1 Z Y0 Y1: instead, for building ID (the --box zone), prints per 1 u in x along the line z, y running linearly Y0 -> Y1, whether the point
// is inside the building's interior-mask hull (the rwh.381 gather rule: inside = interior side, outside = zone side).
// --owners: reads lines "I J X Z Y" on stdin (a fold of a baked tile: zone, point, height) and prints the buildings of that zone whose interior mesh has a
// face under the point within 2 u in y, and whether their zone side does too (--box is ignored).
// One line per building with an overlap (--all: every building): zone, building id, overlap area (u2, triangle pairs over --eps u2 whose heights at the overlap's
// centre are within --dy, default 18 = characterHeight), pair count, interior and zone-side area. Then a total.
#include "knav/area.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/heightmap.hpp"
#include "knav_mesh_scan.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <vector>
#include "tool_args.hpp"

namespace
{
using knav::scan::P2;

struct Tri
{
	std::array<P2, 3> xz;
	std::array<double, 3> y;
	double x0, x1, z0, z1;
};

std::vector<Tri> trisOf(const knav::native::Mesh& m)
{
	std::vector<Tri> out;
	for (const auto& f : m.faces)
		for (std::uint32_t k = 1; k + 1 < f.numEdges; ++k)
		{
			const std::uint32_t ix[3] = { m.edges[f.startEdge].a, m.edges[f.startEdge + k].a, m.edges[f.startEdge + k + 1].a };
			Tri t{};
			for (int c = 0; c < 3; ++c)
				t.xz[c] = { m.vertices[ix[c]][0], m.vertices[ix[c]][2] }, t.y[c] = m.vertices[ix[c]][1];
			const double det = (t.xz[1][0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1]);
			if (std::abs(det) < 1e-9)
				continue;
			if (det < 0)
				std::swap(t.xz[1], t.xz[2]), std::swap(t.y[1], t.y[2]);
			t.x0 = std::min({ t.xz[0][0], t.xz[1][0], t.xz[2][0] }); t.x1 = std::max({ t.xz[0][0], t.xz[1][0], t.xz[2][0] });
			t.z0 = std::min({ t.xz[0][1], t.xz[1][1], t.xz[2][1] }); t.z1 = std::max({ t.xz[0][1], t.xz[1][1], t.xz[2][1] });
			out.push_back(t);
		}
	return out;
}

double yAt(const Tri& t, const P2& p)
{
	const double det = (t.xz[1][0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1]);
	const double u = ((p[0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (p[1] - t.xz[0][1])) / det;
	const double v = ((t.xz[1][0] - t.xz[0][0]) * (p[1] - t.xz[0][1]) - (p[0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1])) / det;
	return t.y[0] + u * (t.y[1] - t.y[0]) + v * (t.y[2] - t.y[0]);
}

double area(const std::vector<Tri>& v)
{
	double a = 0;
	for (const Tri& t : v)
		a += std::abs((t.xz[1][0] - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (t.xz[1][1] - t.xz[0][1])) / 2;
	return a;
}
} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_side_overlap [--eps U2] [--dy U] [--all] [--hull ID X0 X1 Z Y0 Y1] [--owners] [--box I0 J0 I1 J1] [--threads N]   (default box: every zone 0 0 .. 15 15)", { "--eps", "--dy", "--all", "--hull", "--owners", "--box", "--threads" });
	try
	{
		double eps = 0.01, maxDy = 18, hx0 = 0, hx1 = 0, hz = 0, hy0 = 0, hy1 = 0;
		std::string hullId;
		bool owners = false;
		bool all = false;
		int i0 = 0, j0 = 0, i1 = 15, j1 = 15, threads = 4;
		for (int i = 1; i < argc; ++i)
		{
			const std::string a = argv[i];
			if (a == "--eps" && i + 1 < argc) eps = std::atof(argv[++i]);
			else if (a == "--dy" && i + 1 < argc) maxDy = std::atof(argv[++i]);
			else if (a == "--all") all = true;
			else if (a == "--owners") owners = true;
			else if (a == "--hull" && i + 6 < argc) { hullId = argv[i + 1]; hx0 = std::atof(argv[i + 2]); hx1 = std::atof(argv[i + 3]); hz = std::atof(argv[i + 4]); hy0 = std::atof(argv[i + 5]); hy1 = std::atof(argv[i + 6]); i += 6; }
			else if (a == "--threads" && i + 1 < argc) threads = std::atoi(argv[++i]);
			else if (a == "--box" && i + 4 < argc) { i0 = std::atoi(argv[i + 1]); j0 = std::atoi(argv[i + 2]); i1 = std::atoi(argv[i + 3]); j1 = std::atoi(argv[i + 4]); i += 4; }
		}
		const std::string dataDir = KENSHI_DATA;
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const auto covers = [](const std::vector<Tri>& v, double x, double z, double y)
		{
			for (const Tri& t : v)
				if (x >= t.x0 && x <= t.x1 && z >= t.z0 && z <= t.z1)
				{
					const double d1 = (x - t.xz[1][0]) * (t.xz[0][1] - t.xz[1][1]) - (t.xz[0][0] - t.xz[1][0]) * (z - t.xz[1][1]);
					const double d2 = (x - t.xz[2][0]) * (t.xz[1][1] - t.xz[2][1]) - (t.xz[1][0] - t.xz[2][0]) * (z - t.xz[2][1]);
					const double d3 = (x - t.xz[0][0]) * (t.xz[2][1] - t.xz[0][1]) - (t.xz[2][0] - t.xz[0][0]) * (z - t.xz[0][1]);
					if (d1 >= -1e-6 && d2 >= -1e-6 && d3 >= -1e-6 && std::abs(yAt(t, { x, z }) - y) <= 2)
						return true;
				}
			return false;
		};
		if (owners)
		{
			int oi, oj;
			double ox, oz, oy;
			while (std::scanf("%d %d %lf %lf %lf", &oi, &oj, &ox, &oz, &oy) == 5)
			{
				const kworld::ZoneCell cell{ oi, oj };
				const knav::AreaGeometry zone = knav::gatherArea(dataDir, terrain, cell, cell);
				std::printf("%d,%d %.0f,%.0f y %.0f:", oi, oj, ox, oz, oy);
				for (const knav::GeneratedBuilding& g : knav::generateBuildings(zone, nullptr, threads))
					if (covers(trisOf(g.interior), ox, oz, oy))
						std::printf(" %s (zone side %s)", g.building->id.c_str(), covers(trisOf(g.zoneSide), ox, oz, oy) ? "also" : "not");
				std::printf("\n");
			}
			return 0;
		}
		std::size_t buildings = 0, hit = 0, pairsAll = 0;
		double areaAll = 0;
		for (int zi = i0; zi <= i1; ++zi)
			for (int zj = j0; zj <= j1; ++zj)
			{
				const kworld::ZoneCell cell{ zi, zj };
				const knav::AreaGeometry zone = knav::gatherArea(dataDir, terrain, cell, cell);
				for (const kworld::AreaBuilding& b : zone.buildings)
					if (!hullId.empty() && b.mask && b.id.rfind(hullId, 0) == 0)
					{
						const auto planes = kworld::interiorMaskHull(*b.mask);
						std::printf("hull of %s: %zu planes\n", b.id.c_str(), planes.size());
						for (double x = hx0; x <= hx1; x += 1)
						{
							const double y = hy0 + (hy1 - hy0) * (x - hx0) / (hx1 - hx0);
							bool in = true;
							for (const auto& pl : planes)
								in = in && pl[0] * x + pl[1] * y + pl[2] * hz <= pl[3];
							std::printf("x %.0f y %.1f %s\n", x, y, in ? "inside (interior)" : "outside (zone)");
						}
					}
				if (!hullId.empty())
					continue;
				for (const knav::GeneratedBuilding& g : knav::generateBuildings(zone, nullptr, threads))
				{
					++buildings;
					const std::vector<Tri> in = trisOf(g.interior), top = trisOf(g.zoneSide);
					std::size_t pairs = 0;
					double sum = 0, cx = 0, cz = 0, ylo = 1e18, yhi = -1e18;
					for (const Tri& a : in)
						for (const Tri& b : top)
						{
							if (a.x1 <= b.x0 || b.x1 <= a.x0 || a.z1 <= b.z0 || b.z1 <= a.z0)
								continue;
							P2 at{};
							const double ar = knav::scan::clippedArea({ a.xz.begin(), a.xz.end() }, { b.xz.begin(), b.xz.end() }, at);
							if (ar <= eps)
								continue;
							const double ya = yAt(a, at), yb = yAt(b, at);
							if (std::abs(ya - yb) > maxDy)
								continue;
							++pairs;
							sum += ar;
							if (pairs == 1) { cx = at[0]; cz = at[1]; }
							ylo = std::min({ ylo, ya, yb });
							yhi = std::max({ yhi, ya, yb });
						}
					if (!pairs && !all)
						continue;
					++hit;
					pairsAll += pairs;
					areaAll += sum;
					std::printf("%d,%d\t%s\toverlap %.2f u2\tpairs %zu\tinterior %.0f u2\tzone side %.0f u2\ty %.0f..%.0f\tfirst at %.0f,%.0f\n", zi, zj, g.building->id.c_str(), sum, pairs, area(in), area(top), ylo, yhi, cx, cz);
				}
			}
		std::printf("total: %zu buildings generated, %zu with interior/zone-side overlap, %zu triangle pairs, %.2f u2\n", buildings, hit, pairsAll, areaAll);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_side_overlap: " << e.what() << "\n";
		return 1;
	}
}
