// Dev-only probe (kenshi-k16.7.336, ksim's comment of 2026-11-29): route a character from the street into each interior of a zone (default the
// Hub, 20,32) on the whole-world runtime mesh, and report per building: routes / no route, and where the route stops. The interiors, their
// floor-0 goal (the centroid of the largest shipped face within 2.5 u of the lowest floor) and the nearest street point come from the shipped
// tile; the routing is ours (the shared zone cache). Two street starts: A = the zone's largest outdoor face, B = the outdoor face nearest the interior.
// argv[1] = navworld (unused), argv[2] = zone x, argv[3] = zone z, argv[4] = interiors.tsv of the navcheck (adds its reach / shut columns)
#include "ksim/nav/navigator.hpp"

#include "knav/native.hpp"
#include "kworld/coords.hpp"

#include "nav_source.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

using namespace ksim;

namespace {

struct Poly { double cx = 0, cy = 0, cz = 0, area = 0; };

Poly polyOf(const knav::native::Mesh& m, const knav::native::Face& f)
{
	Poly p;
	double ax = 0, az = 0;
	std::vector<std::array<double, 3>> v;
	for (unsigned k = 0; k < f.numEdges; ++k)
		v.push_back(m.vertices[m.edges[f.startEdge + k].a]);
	for (std::size_t i = 0; i < v.size(); ++i)
	{
		const auto& a = v[i];
		const auto& b = v[(i + 1) % v.size()];
		p.cx += a[0]; p.cy += a[1]; p.cz += a[2];
		ax += a[0] * b[2] - b[0] * a[2];
		(void)az;
	}
	p.area = std::fabs(ax) * 0.5;
	p.cx /= v.size(); p.cy /= v.size(); p.cz /= v.size();
	return p;
}

} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	test::require(argc >= 4, "usage: ksim_verify_interiors NAVWORLD zx zz [interiors.tsv]");
	const int zx = std::atoi(argv[2]), zz = std::atoi(argv[3]);
	std::map<unsigned long long, std::string> flags;
	if (argc > 4)
	{
		std::ifstream in(argv[4]);
		std::string line;
		while (std::getline(in, line))
		{
			std::istringstream ls(line);
			std::string x, z, id, hash, ours, ship, ratio, reach, shut;
			std::getline(ls, x, '\t'); std::getline(ls, z, '\t'); std::getline(ls, id, '\t'); std::getline(ls, hash, '\t'); std::getline(ls, ours, '\t');
			std::getline(ls, ship, '\t'); std::getline(ls, ratio, '\t'); std::getline(ls, reach, '\t'); std::getline(ls, shut, '\t');
			if (x == std::to_string(zx) && z == std::to_string(zz))
				flags[std::strtoull(id.c_str(), nullptr, 16)] = "ratio " + ratio + " reach " + reach + " shut " + shut + (std::atof(reach.c_str()) < 0.95 ? "  [int_cut]" : "");
		}
	}
	const auto meshes = knav::native::loadTile(knav::native::navtilesDir(KENSHI_DATA), zx, zz);
	test::require(!meshes.empty(), "the shipped tile has meshes");
	const knav::native::Mesh& world = meshes.front();
	std::vector<Poly> outdoor;
	for (const auto& f : world.faces)
		outdoor.push_back(polyOf(world, f));
	// A: the street at the zone's centre of interest (argv[5], argv[6]; the Hub: -50979 2932): the largest outdoor face within 150 u of it, else the zone's largest face
	const double hx = argc > 6 ? std::atof(argv[5]) : 0.0, hz = argc > 6 ? std::atof(argv[6]) : 0.0;
	Poly big;
	for (const Poly& o : outdoor)
		if (argc > 6 ? std::hypot(o.cx - hx, o.cz - hz) < 150.0 && o.area > big.area : o.area > big.area)
			big = o;
	if (argc > 7) { big = Poly{}; big.cx = hx; big.cy = std::atof(argv[7]); big.cz = hz; } // argv[5..7]: an explicit street start x z y
	std::printf("zone %d,%d: %zu shipped meshes; street start A (%.1f %.1f %.1f) area %.0f u2\n", zx, zz, meshes.size() - 1, big.cx, big.cy, big.cz, big.area);
	const double cxw = big.cx;
	(void)cxw;
	const auto nav = [&]
	{
		std::vector<kworld::ZoneCell> zones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				zones.push_back({ zx + dx, zz + dz });
		return test::openWorldNav(argv[1], zones);
	}();
	int total = 0, okA = 0, okB = 0;
	std::vector<std::pair<std::string, Poly>> steps; // every interior's door step
	for (std::size_t mi = 1; mi < meshes.size(); ++mi)
	{
		const knav::native::Mesh& m = meshes[mi];
		std::vector<Poly> faces;
		double minY = 1e18, minX = 1e18, maxX = -1e18, minZ = 1e18, maxZ = -1e18;
		for (const auto& f : m.faces)
		{
			faces.push_back(polyOf(m, f));
			minY = std::min(minY, faces.back().cy);
		}
		Poly goal;
		for (const Poly& p : faces)
		{
			minX = std::min(minX, p.cx); maxX = std::max(maxX, p.cx); minZ = std::min(minZ, p.cz); maxZ = std::max(maxZ, p.cz);
			if (p.cy < minY + 2.5 && p.area > goal.area)
				goal = p;
		}
		if (faces.empty() || goal.area <= 0.0)
			continue;
		const unsigned long long id = std::strtoull(m.info.c_str(), nullptr, 16);
		// B: nearest outdoor face centre at least 15 u outside the interior's face bbox
		const Poly* near = nullptr;
		double best = 1e18;
		for (const Poly& o : outdoor)
		{
			if (o.cx > minX - 15 && o.cx < maxX + 15 && o.cz > minZ - 15 && o.cz < maxZ + 15)
				continue;
			const double d = std::hypot(o.cx - goal.cx, o.cz - goal.cz);
			if (d < best && o.area > 4.0) { best = d; near = &o; }
		}
		// B: the door step: the outdoor face centre nearest the midpoint of the interior's streaming-link (door) edges
		{
			double bx = 0, bz = 0, by = 0, nn = 0;
			for (const auto& e : m.edges)
				if (e.linked)
				{
					const auto& a = m.vertices[e.a];
					const auto& b2 = m.vertices[e.b];
					bx += a[0] + b2[0]; bz += a[2] + b2[2]; by += a[1] + b2[1]; nn += 2;
				}
			if (nn > 0)
			{
				bx /= nn; bz /= nn; by /= nn;
				double bd = 1e18;
				for (const Poly& o : outdoor)
				{
					// the largest outdoor face within 40 u (a street or plaza, not a doorstep sliver or a wall top), else the nearest
					const double d = std::hypot(o.cx - bx, o.cz - bz) + std::fabs(o.cy - by);
					const double score = d < 40.0 && o.area > 60.0 ? -o.area : d;
					if (score < bd) { bd = score; near = &o; }
				}
				std::printf("   door (link) midpoint (%.1f %.1f %.1f), street face score %.1f\n", bx, by, bz, bd);
			} else {
				std::printf("   no streaming-link edge in the shipped interior\n");
			}
		}
		const std::string flag = flags.count(id) ? flags[id] : "";
		std::printf("interior %s  floor-0 goal (%.1f %.1f %.1f) face %.0f u2, %zu faces  %s\n", m.info.substr(0, m.info.find(';')).c_str(), goal.cx, goal.cy, goal.cz, goal.area, faces.size(), flag.c_str());
		++total;
		for (int variant = 0; variant < 2; ++variant)
		{
			const Poly& st = variant == 0 ? big : (near ? *near : big);
			const Route r = nav->routeFrom({ st.cx, st.cy, st.cz }, goal.cx, goal.cz, std::optional<double>(goal.cy), false, 4.0);
			const char* tag = variant == 0 ? "A" : "B";
			if (!r.found)
			{
				std::printf("   %s from (%.0f %.0f): NO ROUTE (%s)\n", tag, st.cx, st.cz, std::string(r.check).c_str());
				continue;
			}
			const double end = std::hypot(r.points.back().x - goal.cx, r.points.back().z - goal.cz), dy = r.heights.back() - goal.cy;
			double len = 0.0;
			for (std::size_t i = 1; i < r.points.size(); ++i)
				len += std::hypot(r.points[i].x - r.points[i - 1].x, r.points[i].z - r.points[i - 1].z);
			const bool inside = end < 6.0 && std::fabs(dy) < 6.0 && !r.approach;
			std::printf("   %s from (%.0f %.0f): %s, %zu pts, %.0f u (straight %.0f), ends %.1f u from the goal (dy %.1f)%s\n", tag, st.cx, st.cz, inside ? "ROUTES" : "STOPS SHORT", r.points.size(), len,
				std::hypot(st.cx - goal.cx, st.cz - goal.cz), end, dy, r.approach ? ", approach" : "");
			if (!inside)
				std::printf("      stops at (%.1f %.1f %.1f)\n", r.points.back().x, r.heights.back(), r.points.back().z);
			(variant == 0 ? okA : okB) += inside ? 1 : 0;
		}
		if (near)
			steps.push_back({ m.info.substr(0, m.info.find(';')), *near });
	}
	// the door steps among themselves: does the street join them (a step routes to every other step)?
	for (const auto& a : steps)
	{
		int reached = 0;
		std::string missing;
		for (const auto& b : steps)
		{
			if (&a == &b)
				continue;
			const Route r = nav->routeFrom({ a.second.cx, a.second.cy, a.second.cz }, b.second.cx, b.second.cz, std::optional<double>(b.second.cy), false, 4.0);
			const bool ok = r.found && !r.approach && std::hypot(r.points.back().x - b.second.cx, r.points.back().z - b.second.cz) < 6.0;
			reached += ok ? 1 : 0;
			if (!ok)
				missing += " " + b.first;
		}
		std::printf("door step of %s routes to %d of %zu other door steps; not:%s\n", a.first.c_str(), reached, steps.size() - 1, missing.c_str());
	}
	std::printf("SUMMARY zone %d,%d: %d interiors; route reaches the floor-0 goal from A %d, from B %d\n", zx, zz, total, okA, okB);
	return 0;
}
