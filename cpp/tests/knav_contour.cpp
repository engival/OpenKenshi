// knav::contour::walkable on a made-up heightmap, no game data (kenshi-ffmi.144; helper CONTOUR_MESH.md "v2", the CHECK validation).
// A plain cut in two by a steep ridge with one narrow pass, and a mesa standing on the plain. The polygons must be convex, counter-clockwise,
// on the lattice and conforming (no edge that ends inside another polygon); the pass must stay open; no point deep inside steep ground is
// covered (deeper than the straightening's reach); no point deep inside walkable ground is left out.
#include "knav/contour.hpp"

#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <utility>
#include <vector>

using knav::contour::P2;

namespace
{

int failures = 0;

void expect(bool ok, const char* what)
{
	if (!ok)
	{
		std::printf("FAIL: %s\n", what);
		++failures;
	}
}

double cross(const P2& a, const P2& b, const P2& c)
{
	return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
}

bool inside(const std::vector<P2>& poly, const P2& p)
{
	for (std::size_t k = 0; k < poly.size(); ++k)
		if (cross(poly[k], poly[(k + 1) % poly.size()], p) < -1e-9)
			return false;
	return true;
}

int covering(const std::vector<std::vector<P2>>& polys, const P2& p)
{
	for (std::size_t i = 0; i < polys.size(); ++i)
		if (inside(polys[i], p))
			return static_cast<int>(i);
	return -1;
}

}	// namespace

int main()
{
	// 18 u samples from -18 to 522: the box 0..512 (2 x 2 tiles) and one sample round it
	constexpr int n = 31;
	constexpr double step = 18, origin = -18;
	std::vector<double> y(static_cast<std::size_t>(n) * n, 100.0);
	for (int j = 0; j < n; ++j)
		for (int i = 0; i < n; ++i)
		{
			const double x = origin + i * step, z = origin + j * step;
			double& h = y[static_cast<std::size_t>(j) * n + i];
			// the ridge: z 108 .. 144, 100 u high, but for the pass (samples x 360 .. 414)
			if (z >= 108 && z <= 144 && !(x >= 360 && x <= 414))
				h += 100;
			// the mesa: radius 60 round (150, 330), 150 u high
			if (std::hypot(x - 150, z - 330) <= 60)
				h += 150;
		}
	const knav::contour::Heights heights{ n, n, origin, origin, step, y.data() };
	knav::contour::Params prm;
	knav::contour::Stats st;
	const std::vector<std::vector<P2>> polys = knav::contour::walkable(heights, 0, 0, 512, 512, prm, &st);
	std::printf("squares %zu (clean %zu, mixed %zu), polygons %zu, tol reduced %zu, corners added %zu, eaten %.1f u2\n", st.squares, st.clean, st.mixed,
		st.polygons, st.tolReduced, st.cornersAdded, st.eaten);
	expect(st.squares == 4, "four tile squares");
	expect(st.bridgeFailed == 0 && st.forcedEars == 0 && st.brokenLoops == 0, "no bridge failure, forced ear or broken loop");

	// convex, counter-clockwise, on the lattice
	bool convex = true, lattice = true;
	for (const std::vector<P2>& p : polys)
		for (std::size_t k = 0; k < p.size(); ++k)
		{
			convex = convex && cross(p[k], p[(k + 1) % p.size()], p[(k + 2) % p.size()]) >= -1e-9;
			for (const double c : p[k])
				lattice = lattice && std::fabs(c * 64 - std::round(c * 64)) < 1e-6;
		}
	expect(convex, "every polygon convex and counter-clockwise");
	expect(lattice, "every corner on the 1/64 u lattice");

	// no two polygons over each other (a point strictly inside two)
	std::size_t twice = 0;
	for (double z = 1; z < 512; z += 2)
		for (double x = 1; x < 512; x += 2)
		{
			int n = 0;
			for (const std::vector<P2>& p : polys)
			{
				bool in = true;
				for (std::size_t k = 0; k < p.size() && in; ++k)
					in = cross(p[k], p[(k + 1) % p.size()], { x, z }) > 1e-6;
				n += in;
			}
			twice += n > 1;
		}
	expect(twice == 0, "no two polygons overlap");

	// conforming: an edge with no twin is a wall, so the ground just outside it is no other polygon's (a T-junction would leave one there)
	std::set<std::pair<std::pair<long long, long long>, std::pair<long long, long long>>> edges;
	const auto key = [](const P2& p) { return std::make_pair(std::llround(p[0] * 64), std::llround(p[1] * 64)); };
	for (const std::vector<P2>& p : polys)
		for (std::size_t k = 0; k < p.size(); ++k)
			edges.insert({ key(p[k]), key(p[(k + 1) % p.size()]) });
	std::size_t open = 0;
	for (const std::vector<P2>& p : polys)
		for (std::size_t k = 0; k < p.size(); ++k)
		{
			const P2& a = p[k], & b = p[(k + 1) % p.size()];
			if (edges.count({ key(b), key(a) }))
				continue;
			const double dx = b[0] - a[0], dz = b[1] - a[1], len = std::hypot(dx, dz);
			const P2 out = { (a[0] + b[0]) / 2 + dz / len * 0.05, (a[1] + b[1]) / 2 - dx / len * 0.05 };
			if (out[0] > 0 && out[0] < 512 && out[1] > 0 && out[1] < 512 && covering(polys, out) >= 0)
				++open;
		}
	std::printf("edges with ground across but no twin: %zu\n", open);
	expect(open == 0, "the polygons conform");

	// the pass: the ground south of the ridge and north of it are one piece over shared edges, through the gap
	const int south = covering(polys, { 387, 60 }), north = covering(polys, { 387, 200 });
	expect(south >= 0 && north >= 0, "both ends of the pass are walkable");
	if (south >= 0 && north >= 0)
	{
		std::map<std::pair<std::pair<long long, long long>, std::pair<long long, long long>>, int> owner;
		for (std::size_t i = 0; i < polys.size(); ++i)
			for (std::size_t k = 0; k < polys[i].size(); ++k)
				owner[{ key(polys[i][k]), key(polys[i][(k + 1) % polys[i].size()]) }] = static_cast<int>(i);
		std::vector<int> seen(polys.size(), 0), stack = { south };
		seen[south] = 1;
		while (!stack.empty())
		{
			const int f = stack.back();
			stack.pop_back();
			for (std::size_t k = 0; k < polys[f].size(); ++k)
			{
				const auto twin = owner.find({ key(polys[f][(k + 1) % polys[f].size()]), key(polys[f][k]) });
				if (twin != owner.end() && !seen[twin->second])
				{
					seen[twin->second] = 1;
					stack.push_back(twin->second);
				}
			}
		}
		expect(seen[north] != 0, "the pass is open: north and south joined");
		// and only through the pass: a point on the ridge's flank away from it is not covered (its top, 36 u wide, is flat: walkable)
		expect(covering(polys, { 100, 99 }) < 0, "the ridge's flank is not walkable");
	}

	// deep points (every point of a 5 u ring the same as the centre: past the 4 u straightening): steep ones uncovered, walkable ones covered
	std::size_t bridged = 0, eaten = 0, deepSteep = 0, deepWalk = 0;
	for (double z = 6; z < 507; z += 2)
		for (double x = 6; x < 507; x += 2)
		{
			const bool steep = knav::contour::steepAt(heights, prm, x, z);
			bool deep = true;
			for (int r = 0; r < 16 && deep; ++r)
			{
				const double a = r * 3.14159265358979 / 8;
				deep = knav::contour::steepAt(heights, prm, x + 5 * std::cos(a), z + 5 * std::sin(a)) == steep;
			}
			if (!deep)
				continue;
			const bool covered = covering(polys, { x, z }) >= 0;
			if (steep)
			{
				++deepSteep;
				bridged += covered;
			} else {
				++deepWalk;
				eaten += !covered;
			}
		}
	std::printf("deep steep points %zu (covered %zu), deep walkable points %zu (left out %zu)\n", deepSteep, bridged, deepWalk, eaten);
	expect(deepSteep > 1000 && deepWalk > 10000, "the scene has both kinds");
	expect(bridged == 0, "no steep ground bridged");
	expect(eaten == 0, "no walkable ground eaten");

	std::printf(failures ? "knav_contour: %d failed\n" : "knav_contour: ok\n", failures);
	return failures ? 1 : 0;
}
