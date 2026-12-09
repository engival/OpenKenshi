// Tops by one rule (kenshi-k16.7.290; the original: kenshi-rwh.349): every walkable top is cut by the shadow of every shape within 18 u above it,
// whoever owns it. Synthetic fixtures on flat ground: a stair running into a roof (one building), two buildings' tops over each other, a feature on a
// feature, two foliage shapes over each other, a plank hovering over a roof. Each asks for exactly one walkable layer (or none) at named points and
// for no two top pieces over each other.

#include "knav/ground.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace
{

namespace ground = knav::ground;
using P3 = std::array<double, 3>;

// A solid over x0..x1, z0..z1 from `bottom` up to a top that runs from height hA at x0 to hB at x1; triangles wound outward.
ground::Cutter solid(double x0, double x1, double z0, double z1, double bottom, double hA, double hB, const std::string& label, bool walkable = true)
{
	ground::Cutter c;
	c.label = label;
	c.top = walkable ? ground::Cutter::Top::Zone : ground::Cutter::Top::None;
	const P3 in = { (x0 + x1) / 2, (bottom + std::min(hA, hB)) / 2, (z0 + z1) / 2 };
	const auto tri = [&](const P3& a, const P3& b, const P3& d)
	{
		const P3 u = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, w = { d[0] - a[0], d[1] - a[1], d[2] - a[2] };
		const P3 n = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
		const bool outward = n[0] * ((a[0] + b[0] + d[0]) / 3 - in[0]) + n[1] * ((a[1] + b[1] + d[1]) / 3 - in[1]) + n[2] * ((a[2] + b[2] + d[2]) / 3 - in[2]) > 0;
		c.tris.push_back(a);
		c.tris.push_back(outward ? b : d);
		c.tris.push_back(outward ? d : b);
	};
	const P3 a0 = { x0, hA, z0 }, a1 = { x1, hB, z0 }, a2 = { x1, hB, z1 }, a3 = { x0, hA, z1 };
	const P3 b0 = { x0, bottom, z0 }, b1 = { x1, bottom, z0 }, b2 = { x1, bottom, z1 }, b3 = { x0, bottom, z1 };
	for (const auto& q : { std::array<P3, 4>{ a0, a1, a2, a3 }, { b0, b1, b2, b3 }, { a0, a1, b1, b0 }, { a1, a2, b2, b1 }, { a2, a3, b3, b2 }, { a3, a0, b0, b3 } })
	{
		tri(q[0], q[1], q[2]);
		tri(q[0], q[2], q[3]);
	}
	c.min = { 1e30, 1e30, 1e30 };
	c.max = { -1e30, -1e30, -1e30 };
	for (const P3& p : c.tris)
		for (int i = 0; i < 3; ++i)
		{
			c.min[i] = std::min(c.min[i], p[i]);
			c.max[i] = std::max(c.max[i], p[i]);
		}
	return c;
}

struct Out
{
	knav::native::Mesh mesh;
	ground::Stats stats;
};

// Flat ground at y 0, 144 x 144 u; the tops stay whether or not they reach the ground (the fixtures test the cut, not the prune).
Out run(const std::vector<ground::Cutter>& cutters)
{
	ground::Grid grid;
	grid.nx = grid.nz = 9;
	grid.step = 18;
	grid.y.assign(81, 0.0);
	ground::Params params;
	params.keepLooseTops = true;
	params.topOverlapCensus = true;
	Out o;
	o.mesh = ground::generate(grid, { { 8, 8 } }, cutters, params, &o.stats);
	return o;
}

// The heights of the top faces over (x, z), lowest first.
std::vector<double> layers(const Out& o, double x, double z)
{
	std::vector<double> ys;
	for (const std::uint32_t f : o.stats.topFaceIndex)
	{
		const knav::native::Face& face = o.mesh.faces[f];
		int pos = 0, neg = 0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const P3& a = o.mesh.vertices[o.mesh.edges[face.startEdge + k].a], & b = o.mesh.vertices[o.mesh.edges[face.startEdge + k].b];
			const double side = (b[0] - a[0]) * (z - a[2]) - (b[2] - a[2]) * (x - a[0]);
			pos += side > 1e-9;
			neg += side < -1e-9;
		}
		if (pos != 0 && neg != 0)
			continue;
		// the face's plane through its first corner and the two that span the most area with it
		const P3& p0 = o.mesh.vertices[o.mesh.edges[face.startEdge].a];
		double best = 0, y = p0[1];
		for (std::uint32_t k = 1; k + 1 < face.numEdges; ++k)
		{
			const P3& p1 = o.mesh.vertices[o.mesh.edges[face.startEdge + k].a], & p2 = o.mesh.vertices[o.mesh.edges[face.startEdge + k + 1].a];
			const double det = (p1[0] - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (p1[2] - p0[2]);
			if (std::fabs(det) <= best)
				continue;
			best = std::fabs(det);
			const double u = ((x - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (z - p0[2])) / det, v = ((p1[0] - p0[0]) * (z - p0[2]) - (x - p0[0]) * (p1[2] - p0[2])) / det;
			y = p0[1] + u * (p1[1] - p0[1]) + v * (p2[1] - p0[1]);
		}
		ys.push_back(y);
	}
	std::sort(ys.begin(), ys.end());
	return ys;
}

std::vector<std::string> failures;

// Exactly one layer over the point, at `y` (within 0.2 u); y < 0: no layer at all.
void expect(const Out& o, const std::string& what, double x, double z, double y)
{
	const std::vector<double> ys = layers(o, x, z);
	std::string got;
	for (const double h : ys)
		got += (got.empty() ? "" : ", ") + std::to_string(h);
	const bool ok = y < 0 ? ys.empty() : ys.size() == 1 && std::fabs(ys[0] - y) <= 0.2;
	std::cout << "  " << (ok ? "ok  " : "FAIL") << " " << what << " at " << x << "," << z << ": layers [" << got << "], want " << (y < 0 ? std::string("none") : std::to_string(y)) << "\n";
	if (!ok)
		failures.push_back(what);
}

void noOverlap(const Out& o, const std::string& what)
{
	std::cout << "  " << what << ": " << o.stats.topSurfgen << " groups, " << o.stats.topFaces << " top faces, tops over each other within 18 u " << o.stats.topOverlapArea << " u2\n";
	if (o.stats.topOverlapArea > 0.01)
		failures.push_back(what + ": tops over each other " + std::to_string(o.stats.topOverlapArea) + " u2");
}

// Two solids with their tops 3 u apart, overlapping over x 60..70, z 50..70: the lower one ends on the upper one's outline.
void pairOf(const std::string& what, const std::string& labelA, const std::string& labelB)
{
	std::cout << what << "\n";
	const Out o = run({ solid(40, 70, 40, 70, 0, 10, 10, labelA), solid(60, 90, 50, 80, 0, 13, 13, labelB) });
	expect(o, what + ": the upper top over the overlap", 65, 60, 13);
	expect(o, what + ": the lower top beside it", 50, 50, 10);
	expect(o, what + ": the upper top beside it", 80, 70, 13);
	noOverlap(o, what);
}

} // namespace

int main()
{
	try
	{
		{
			// The stair runs from 16 u (6 u over the roof, hovering) down through the roof's plane at x 75 to the ground at x 100.
			std::cout << "a stair running into a roof (one building)\n";
			const Out o = run({ solid(40, 80, 40, 80, 0, 10, 10, "b"), solid(60, 100, 50, 60, 0, 16, 0, "b") });
			expect(o, "stair over roof: the stair where it hovers over the roof", 67, 55, 13.2);
			expect(o, "stair over roof: the roof beside the stair", 67, 70, 10);
			expect(o, "stair over roof: the roof where the stair is under it", 78, 55, 10);
			// z 57, not the stair's middle line: with tops within 2 u merged (kenshi-ffmi.64) a face diagonal runs through 90,55 and a point on an edge counts for both faces
			expect(o, "stair over roof: the stair past the roof", 90, 57, 4);
			noOverlap(o, "stair over roof");
		}
		pairOf("two buildings' tops over each other", "a", "b");
		pairOf("a feature on a feature", "feature @ 55, 55", "feature @ 75, 65");
		pairOf("two foliage shapes over each other", "foliage", "foliage");
		{
			// By kenshi-rwh.349 Q4 a plank within 18 u over a top cuts a hole of its footprint (kenshi-k16.7.251 expected none).
			std::cout << "a plank hovering 5 u over a roof (not walkable)\n";
			const Out o = run({ solid(40, 80, 40, 80, 0, 10, 10, "p"), solid(55, 65, 58, 62, 15, 16, 16, "p", false) });
			expect(o, "plank: a hole under the plank", 60, 60, -1);
			expect(o, "plank: the roof beside it", 50, 50, 10);
			noOverlap(o, "plank");
		}
		for (const std::string& failure : failures)
			std::cout << "FAILED: " << failure << "\n";
		test::require(failures.empty(), std::to_string(failures.size()) + " fixture expectations failed");
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
	std::cout << "knav_ground_tops ok\n";
	return 0;
}
