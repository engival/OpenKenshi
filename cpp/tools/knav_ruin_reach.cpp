// knav_ruin_reach: dev tool (kenshi-k16.7.503, measure only). Per ruined building (a placement with a shape of kworld::WorldShape::boundary, the test surfgen's `ruin`
// uses), which objects of knav_navcheck's uses.tsv stand inside it in plan, and whether the shipped mesh and ours reach each.
//   knav_ruin_reach USES_TSV OUT_DIR [ZX0 ZZ0 ZX1 ZZ1]
// A ruin's footprint is the xz convex hull of its boundary shapes' vertices. Writes OUT_DIR/ruins.tsv (one row per ruin: id, zone, record, hull box and area,
// objects inside, shipped reaches, ours reaches, ours misses) and OUT_DIR/ruin_objects.tsv (one row per object inside a ruin). Zones: every cell with a row in
// USES_TSV unless a cell range is given (ruins with no object are then listed too, so give the whole range for the full list).
#include "knav/area.hpp"
#include "kworld/collision.hpp"
#include "kworld/heightmap.hpp"
#include "tool_args.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace
{
using P = std::array<double, 2>;

double cross(const P& o, const P& a, const P& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); }

std::vector<P> hull(std::vector<P> pts)
{
	std::sort(pts.begin(), pts.end());
	pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
	if (pts.size() < 3)
		return pts;
	std::vector<P> h(2 * pts.size());
	std::size_t k = 0;
	for (std::size_t i = 0; i < pts.size(); ++i)
	{
		while (k >= 2 && cross(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
		h[k++] = pts[i];
	}
	for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i)
	{
		while (k >= t && cross(h[k - 2], h[k - 1], pts[i - 1]) <= 0) --k;
		h[k++] = pts[i - 1];
	}
	h.resize(k - 1);
	return h;
}

double area(const std::vector<P>& h)
{
	double a = 0;
	for (std::size_t i = 0; i < h.size(); ++i)
		a += h[i][0] * h[(i + 1) % h.size()][1] - h[(i + 1) % h.size()][0] * h[i][1];
	return std::fabs(a) / 2;
}

bool inside(const std::vector<P>& h, double x, double z)
{
	for (std::size_t i = 0; i < h.size(); ++i)
		if (cross(h[i], h[(i + 1) % h.size()], { x, z }) < 0)
			return false;
	return h.size() >= 3;
}

struct Use { std::string line, instance, record, function, ours, ship, hash; int x, z; double ux, uy, uz; };
} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_ruin_reach USES_TSV OUT_DIR [ZX0 ZZ0 ZX1 ZZ1]   (see the file header; kenshi-k16.7.503)");
	if (argc != 3 && argc != 7)
	{
		std::cerr << "usage: knav_ruin_reach USES_TSV OUT_DIR [ZX0 ZZ0 ZX1 ZZ1]\n";
		return 2;
	}
	try
	{
		std::vector<Use> uses;
		std::set<std::pair<int, int>> cells;
		std::ifstream in(argv[1]);
		for (std::string line; std::getline(in, line);)
		{
			std::vector<std::string> f;
			std::stringstream ss(line);
			for (std::string c; std::getline(ss, c, '\t');)
				f.push_back(c);
			if (f.size() < 12 || f[0] == "x")
				continue;
			Use u{ line, f[2], f[3], f[4], f[9], f[10], f[11], std::atoi(f[0].c_str()), std::atoi(f[1].c_str()), std::atof(f[6].c_str()), std::atof(f[7].c_str()), std::atof(f[8].c_str()) };
			uses.push_back(u);
			cells.insert({ u.x, u.z });
		}
		if (argc == 7)
		{
			cells.clear();
			for (int x = std::atoi(argv[3]); x <= std::atoi(argv[5]); ++x)
				for (int z = std::atoi(argv[4]); z <= std::atoi(argv[6]); ++z)
					cells.insert({ x, z });
		}
		const std::string dataDir = KENSHI_DATA;
		const auto terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		std::ofstream ruins(std::string(argv[2]) + "/ruins.tsv"), objs(std::string(argv[2]) + "/ruin_objects.tsv");
		ruins << "ruin\tzx\tzz\trecord\tx\tz\thull_u2\tobjects\tship_reach\tours_reach\tours_miss\tship_not\tboth_not\tstale_objects\tbox_x0\tbox_z0\tbox_x1\tbox_z1\tobjects_in_all_shapes_hull\tnearest_object_to_box\n";
		objs << "ruin\tzx\tzz\trecord\twhere\tinstance\trecord\tfunction\tux\tuy\tuz\tours\tship\tzone_hash\n";
		std::size_t seen = 0;
		for (const auto& [cx, cz] : cells)
		{
			const kworld::ZoneCell cell{ cx, cz };
			const knav::AreaGeometry zone = knav::gatherArea(dataDir, terrain, cell, cell);
			for (const auto& b : zone.buildings)
			{
				if (b.id.rfind(std::to_string(cx) + "," + std::to_string(cz) + "/", 0) != 0 || !b.shapes)
					continue;
				std::vector<P> pts, all;
				for (const auto& s : *b.shapes)
					for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
					{
						all.push_back({ s.vertices[i], s.vertices[i + 2] });
						if (s.boundary)
							pts.push_back(all.back());
					}
				if (pts.empty())
					continue;
				++seen;
				const std::vector<P> h = hull(pts), hAll = hull(all);
				double bx0 = 1e18, bz0 = 1e18, bx1 = -1e18, bz1 = -1e18, near = 1e18;
				for (const P& p : h)
					bx0 = std::min(bx0, p[0]), bx1 = std::max(bx1, p[0]), bz0 = std::min(bz0, p[1]), bz1 = std::max(bz1, p[1]);
				int nAll = 0;
				for (const Use& u : uses)
				{
					near = std::min(near, std::hypot(std::clamp(u.ux, bx0, bx1) - u.ux, std::clamp(u.uz, bz0, bz1) - u.uz));
					nAll += inside(hAll, u.ux, u.uz);
				}
				int n = 0, ship = 0, ours = 0, miss = 0, shipNot = 0, bothNot = 0, stale = 0;
				for (const Use& u : uses)
				{
					const bool inHull = inside(h, u.ux, u.uz);
					if (!inHull)
					{
						// in the hull's box but outside the ring: listed, not counted
						if (u.ux >= bx0 && u.ux <= bx1 && u.uz >= bz0 && u.uz <= bz1)
							objs << std::flush << b.id << "\t" << cx << "\t" << cz << "\t" << b.placed.buildingID << "\tbox-only\t\t" << u.record << "\t" << u.function << "\t" << static_cast<long long>(u.ux) << "\t" << static_cast<long long>(u.uy) << "\t" << static_cast<long long>(u.uz) << "\t" << u.ours << "\t" << u.ship << "\t" << u.hash << "\n";
						continue;
					}
					const bool s = u.ship == "ok", o = u.ours == "ok";
					++n, ship += s, ours += o, miss += s && !o, shipNot += !s, bothNot += !s && !o, stale += u.hash != "CURRENT";
					objs << std::flush << b.id << "\t" << cx << "\t" << cz << "\t" << b.placed.buildingID << "\tin-hull\t" << u.instance << "\t" << u.record << "\t" << u.function << "\t"
						<< static_cast<long long>(u.ux) << "\t" << static_cast<long long>(u.uy) << "\t" << static_cast<long long>(u.uz) << "\t" << u.ours << "\t" << u.ship << "\t" << u.hash << "\n";
				}
				ruins << std::flush << b.id << "\t" << cx << "\t" << cz << "\t" << b.placed.buildingID << "\t" << static_cast<long long>(b.placed.x) << "\t" << static_cast<long long>(b.placed.z) << "\t" << static_cast<long long>(area(h)) << "\t" << n << "\t" << ship << "\t" << ours << "\t" << miss << "\t" << shipNot << "\t" << bothNot << "\t" << stale << "\t" << static_cast<long long>(bx0) << "\t" << static_cast<long long>(bz0) << "\t" << static_cast<long long>(bx1) << "\t" << static_cast<long long>(bz1) << "\t" << nAll << "\t" << static_cast<long long>(near) << "\n";
			}
		}
		std::cerr << "ruins: " << seen << "\n";
	} catch (const std::exception& e) {
		std::cerr << "knav_ruin_reach: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
