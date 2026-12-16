// The ground navmesh generator (knav/ground.hpp, kenshi-k16.7.186) on zone 46.16 (Heft) and a 800 u patch of it: invariants of the output, and the
// face counts and wall times reported (not asserted) against the prototype's table (docs/reference/GROUND_NAVGEN.md). Never graded against the
// shipped mesh (user 2026-11-24).

#include "knav/contour.hpp"
#include "knav/ground.hpp"
#include "kworld/coords.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

#include <iomanip>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace
{

using P3 = std::array<double, 3>;
namespace ground = knav::ground;

constexpr double kMergeTolerance = 1e-4; // the generator's vertex merge
constexpr double kSlopeSlackDeg = 0.5;

struct Run
{
	knav::native::Mesh mesh;
	ground::Stats stats;
	ground::CutterCounts counts;
	std::vector<ground::Cutter> cutters;
	ground::Grid grid;
	double msGather = 0, msTotal = 0;
};

std::vector<P3> corners(const knav::native::Mesh& mesh, const knav::native::Face& f)
{
	std::vector<P3> c;
	for (std::uint32_t k = 0; k < f.numEdges; ++k)
		c.push_back(mesh.vertices[mesh.edges[f.startEdge + k].a]);
	return c;
}

Run build(const std::string& dataDir, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1)
{
	Run r;
	ground::Params params;
	const auto t0 = std::chrono::steady_clock::now();
	r.mesh = ground::generateBox(dataDir, terrain, x0, z0, x1, z1, params, {}, true, &r.stats, &r.counts, &r.msGather);
	r.msTotal = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	r.grid = ground::makeGrid(terrain, x0, z0, x1, z1, params.stride);
	r.cutters = ground::gatherCutters(dataDir, terrain, r.grid.x0, r.grid.z0, r.grid.x0 + (r.grid.nx - 1) * r.grid.step, r.grid.z0 + (r.grid.nz - 1) * r.grid.step);
	return r;
}

// The ground under (x, z): the 36 u grid's own triangle (the diagonal along the smaller height step, as the generator splits its cells).
double groundAt(const ground::Grid& g, double x, double z)
{
	if (ground::Params{}.contour && !g.fine.empty())
	{
		// the contour ground's terrain, W: the 18 u samples, each cell split on its b - c diagonal (ground.cpp terrainAt, kworld::Heightmap::groundHeight;
		// the a - d split read here before 73c8452c5 put a seam surface up to ~5 u over the ground on a slope and counted its face as under a cutter)
		const double hs = g.step / 2, fx = (x - g.fineX0) / hs, fz = (z - g.fineZ0) / hs;
		const int i = std::clamp(static_cast<int>(std::floor(fx)), 0, g.fineNx - 2), j = std::clamp(static_cast<int>(std::floor(fz)), 0, g.fineNz - 2);
		const double u = std::clamp(fx - i, 0.0, 1.0), w = std::clamp(fz - j, 0.0, 1.0);
		const auto at = [&](int di, int dj) { return g.fine[static_cast<std::size_t>(j + dj) * g.fineNx + i + di]; };
		const double a = at(0, 0), b = at(1, 0), c = at(0, 1), d = at(1, 1);
		return u + w <= 1 ? a + u * (b - a) + w * (c - a) : d + (1 - u) * (c - d) + (1 - w) * (b - d);
	}
	const double fx = (x - g.x0) / g.step, fz = (z - g.z0) / g.step;
	const int i = std::clamp(static_cast<int>(std::floor(fx)), 0, g.nx - 2), j = std::clamp(static_cast<int>(std::floor(fz)), 0, g.nz - 2);
	const double u = std::clamp(fx - i, 0.0, 1.0), v = std::clamp(fz - j, 0.0, 1.0);
	const double h00 = g.at(i, j), h10 = g.at(i + 1, j), h01 = g.at(i, j + 1), h11 = g.at(i + 1, j + 1);
	if (std::fabs(h00 - h11) <= std::fabs(h10 - h01)) // diagonal (0,0)-(1,1)
		return u >= v ? h00 + u * (h10 - h00) + v * (h11 - h10) : h00 + u * (h11 - h01) + v * (h01 - h00);
	return u + v <= 1 ? h00 + u * (h10 - h00) + v * (h01 - h00) : h11 + (1 - u) * (h01 - h11) + (1 - v) * (h10 - h11);
}

// The solid spans of a cutter over (x, z): vertical hits on its triangles; an odd count is open at the bottom.
// Whether a horizontal ray from (x, z) at some height in y0..y1, along axis (0 = x, 1 = z) towards dir, meets a triangle of the cutter: the generator's
// side-ray rule for the odd-hit closure (kenshi-k16.7.498, kenshi-ffmi.49), written again from its text.
bool sideRay(const ground::Cutter& c, double x, double z, double y0, double y1, int axis, int dir)
{
	const int perp = 1 - axis;
	const double at = perp ? z : x, from = axis ? z : x;
	for (std::size_t t = 0; t + 2 < c.tris.size(); t += 3)
	{
		// the triangle cut by the plane perp = at: a segment of points (along the axis, y)
		std::vector<std::array<double, 2>> pts;
		for (int e = 0; e < 3; ++e)
		{
			const P3 &a = c.tris[t + e], &b = c.tris[t + (e + 1) % 3];
			const double da = (perp ? a[2] : a[0]) - at, db = (perp ? b[2] : b[0]) - at;
			const double ca = axis ? a[2] : a[0], cb = axis ? b[2] : b[0];
			if (std::fabs(da) <= 1e-9)
				pts.push_back({ ca, a[1] });
			else if (da * db < 0 && std::fabs(db) > 1e-9)
				pts.push_back({ ca + da / (da - db) * (cb - ca), a[1] + da / (da - db) * (b[1] - a[1]) });
		}
		if (pts.empty())
			continue;
		std::sort(pts.begin(), pts.end());
		std::array<double, 2> p = pts.front(), q = pts.back();
		// clip the segment to the band, then look for a part on the ray's side
		if (std::fabs(q[1] - p[1]) > 1e-12)
		{
			const double s0 = std::clamp((y0 - p[1]) / (q[1] - p[1]), 0.0, 1.0), s1 = std::clamp((y1 - p[1]) / (q[1] - p[1]), 0.0, 1.0);
			const double sa = std::min(s0, s1), sb = std::max(s0, s1);
			const double ya = p[1] + sa * (q[1] - p[1]), ca = p[0] + sa * (q[0] - p[0]), cb = p[0] + sb * (q[0] - p[0]);
			if (ya < y0 - 1e-9 || ya > y1 + 1e-9)
				continue;
			if (dir > 0 ? std::max(ca, cb) >= from : std::min(ca, cb) <= from)
				return true;
		} else if (p[1] >= y0 && p[1] <= y1 && ((dir > 0 && q[0] >= from) || (dir < 0 && p[0] <= from)))
			return true;
	}
	return false;
}

bool blocks(const ground::Cutter& c, double x, double z, double lo, double hi, std::vector<double>* seen = nullptr)
{
	if (x < c.min[0] || x > c.max[0] || z < c.min[2] || z > c.max[2])
		return false;
	std::vector<double> own;
	std::vector<double>& hits = seen ? *seen : own;
	hits.clear();
	for (std::size_t t = 0; t + 2 < c.tris.size(); t += 3)
	{
		const P3 &a = c.tris[t], &b = c.tris[t + 1], &d = c.tris[t + 2];
		const double det = (b[0] - a[0]) * (d[2] - a[2]) - (b[2] - a[2]) * (d[0] - a[0]);
		if (std::fabs(det) < 1e-12)
			continue;
		const double l1 = ((x - a[0]) * (d[2] - a[2]) - (z - a[2]) * (d[0] - a[0])) / det;
		const double l2 = ((b[0] - a[0]) * (z - a[2]) - (b[2] - a[2]) * (x - a[0])) / det;
		if (l1 < 0 || l2 < 0 || l1 + l2 > 1)
			continue;
		hits.push_back(a[1] + l1 * (b[1] - a[1]) + l2 * (d[1] - a[1]));
	}
	std::sort(hits.begin(), hits.end());
	if (c.projected && !hits.empty())
		return true;
	if (c.label == "foliage" || c.label.rfind("feature @", 0) == 0) // the rwh293 band only: no solid inferred from parity or pairs (kenshi-k16.7.261)
	{
		for (const double h : hits)
			if (h > lo && h < hi)
				return true;
		return false;
	}
	if (hits.empty() || hits.front() >= hi) // nothing at or below the band: an overhead feature whose open bottom the odd count below would reach down to the ground (52.52 patch, kenshi-k16.7.216)
		return false;
	// a shell open at the bottom closes only where it also encloses the point sideways (a lone open sheet closes nothing under it)
	if (hits.size() % 2 && sideRay(c, x, z, lo, hi, 0, 1) && sideRay(c, x, z, lo, hi, 0, -1) && sideRay(c, x, z, lo, hi, 1, 1) && sideRay(c, x, z, lo, hi, 1, -1))
		hits.insert(hits.begin(), -1e30);
	for (std::size_t k = 0; k + 1 < hits.size(); k += 2)
		if (hits[k] < hi && hits[k + 1] > lo)
			return true;
	for (const double h : hits)
		if (h > lo && h < hi)
			return true;
	return false;
}

void invariants(const char* name, const Run& r)
{
	const knav::native::Mesh& m = r.mesh;
	std::size_t underCutter = 0, needleUnder = 0, nonConvex = 0, slivers = 0, steep = 0, topSteep = 0;
	double worstSlope = 0, worstTopSlope = 0;
	test::require(!m.faces.empty(), std::string(name) + ": the ground has faces");
	std::set<std::uint32_t> tops(r.stats.topFaceIndex.begin(), r.stats.topFaceIndex.end());
	for (std::uint32_t fi = 0; fi < m.faces.size(); ++fi)
	{
		const knav::native::Face& f = m.faces[fi];
		const std::vector<P3> c = corners(m, f);
		test::require(c.size() >= 3, "a face has three corners or more");
		if (tops.count(fi))
		{
			// a walkable top (section 12): convex, at most the building slope (60 degrees), over the terrain by the cut rule
			double nx = 0, ny = 0, nz = 0, minTurn = 0, maxTurn = 0;
			for (std::size_t k = 0; k < c.size(); ++k)
			{
				const P3 &a = c[k], &b = c[(k + 1) % c.size()], &d = c[(k + 2) % c.size()];
				// the corner's distance from the chord of its neighbours, signed by the turn: a corner another face's border put on this edge lies
				// within the cut's corner tolerance (1e-3 u) of the edge's line, on either side (kenshi-k16.7.291)
				const double chord = std::hypot(d[0] - a[0], d[2] - a[2]);
				const double turn = ((b[0] - a[0]) * (d[2] - b[2]) - (b[2] - a[2]) * (d[0] - b[0])) / (chord > 1e-9 ? chord : 1.0);
				minTurn = std::min(minTurn, turn);
				maxTurn = std::max(maxTurn, turn);
				nx += (a[1] - b[1]) * (a[2] + b[2]);
				ny += (a[2] - b[2]) * (a[0] + b[0]);
				nz += (a[0] - b[0]) * (a[1] + b[1]);
			}
			if (!(minTurn >= -2e-3 || maxTurn <= 2e-3))
			{
				std::cout << "  non-convex top " << fi << ", turns " << minTurn << " .. " << maxTurn << ", " << c.size() << " corners:";
				for (const P3& p : c)
					std::cout << " (" << p[0] << "," << p[1] << "," << p[2] << ")";
				std::cout << "\n";
			}
			test::require(minTurn >= -2e-3 || maxTurn <= 2e-3, "a top is convex (no corner more than 2e-3 u inside the chord of its neighbours)");
			const double slope = std::acos(std::fabs(ny) / std::sqrt(nx * nx + ny * ny + nz * nz)) * 180.0 / 3.14159265358979;
			// A corner on the seam with the ground is the ground's vertex, up to cutBase (0.1 u) under the top's plane (kenshi-k16.7.291): over a
			// face under 1 u wide that reads as a steeper face than the plane it was cut from. The limit is asserted on the wider ones.
			double twice = 0, around = 0;
			for (std::size_t k = 0; k < c.size(); ++k)
			{
				const P3 &a = c[k], &b = c[(k + 1) % c.size()];
				twice += a[0] * b[2] - b[0] * a[2];
				around += std::hypot(b[0] - a[0], b[2] - a[2]);
			}
			if (std::fabs(twice) / around >= 1.0)
			{
				worstTopSlope = std::max(worstTopSlope, slope);
				topSteep += slope > 60 + kSlopeSlackDeg ? 1 : 0;
			}
			continue;
		}
		// no repeated corner, no edge under the merge tolerance
		for (std::size_t k = 0; k < c.size(); ++k)
		{
			const P3 &a = c[k], &b = c[(k + 1) % c.size()];
			if (std::hypot(a[0] - b[0], a[2] - b[2]) <= kMergeTolerance)
			{
				std::cout << std::setprecision(12) << "  short edge in face " << fi << " (" << c.size() << " corners, corner " << k << ") at " << a[0] << " " << a[1] << " " << a[2] << " -> " << b[0] << " " << b[1] << " " << b[2] << ":";
				for (const P3& p : c)
					std::cout << " (" << p[0] << "," << p[2] << ")";
				std::cout << std::setprecision(6) << "\n";
			}
			test::require(std::hypot(a[0] - b[0], a[2] - b[2]) > kMergeTolerance, "no edge under the merge tolerance (no repeated corner next to itself)");
			for (std::size_t l = k + 1; l < c.size(); ++l)
				test::require(std::hypot(a[0] - c[l][0], a[2] - c[l][2]) > kMergeTolerance, "no corner repeats in a face");
		}
		// convex
		double cx = 0, cy = 0, cz = 0, nx = 0, ny = 0, nz = 0, minTurn = 0, maxTurn = 0, area2 = 0, perimeter = 0;
		for (std::size_t k = 0; k < c.size(); ++k)
		{
			const P3 &a = c[k], &b = c[(k + 1) % c.size()], &d = c[(k + 2) % c.size()];
			// the corner's distance from the chord of its neighbours, signed by the turn: a corner another face's border put on this edge (conform) lies
			// within the cut's corner tolerance (1e-3 u) of the edge's line, on either side (kenshi-k16.7.291)
			const double chord = std::hypot(d[0] - a[0], d[2] - a[2]);
			const double turn = ((b[0] - a[0]) * (d[2] - b[2]) - (b[2] - a[2]) * (d[0] - b[0])) / (chord > 1e-9 ? chord : 1.0);
			area2 += a[0] * b[2] - b[0] * a[2];
			perimeter += std::hypot(b[0] - a[0], b[2] - a[2]);
			minTurn = std::min(minTurn, turn);
			maxTurn = std::max(maxTurn, turn);
			cx += a[0];
			cy += a[1];
			cz += a[2];
			nx += (a[1] - b[1]) * (a[2] + b[2]);
			ny += (a[2] - b[2]) * (a[0] + b[0]);
			nz += (a[0] - b[0]) * (a[1] + b[1]);
		}
		if (!(minTurn >= -1e-3 || maxTurn <= 1e-3))
		{
			std::cout << "  non-convex ground face " << fi << ", turns " << minTurn << " .. " << maxTurn << ", area " << std::fabs(area2) / 2 << ":";
			for (const P3& p : c)
				std::cout << " (" << p[0] << "," << p[1] << "," << p[2] << ")";
			std::cout << "\n";
			++nonConvex;
		}
		cx /= c.size();
		cy /= c.size();
		cz /= c.size();
		const double slope = std::acos(std::fabs(ny) / std::sqrt(nx * nx + ny * ny + nz * nz)) * 180.0 / 3.14159265358979;
		// A thin face (inradius under 0.02 u) has no slope worth measuring: its corners lie almost on one line, seam vertices among them. Counted.
		// The bound was 0.25 u from kenshi-k16.7.297 (the 52,52 patch had a face of 0.13 u at 46 degrees) to kenshi-k16.7.307.
		if (std::fabs(area2) / perimeter < 0.02)
			slivers += slope > 40 + kSlopeSlackDeg ? 1 : 0;
		else
			worstSlope = std::max(worstSlope, slope);
		// The contour ground (Params::contour) has no height test: its corners lie on the terrain and the face's own plane may be steeper than the
		// terrain under it (the client projects). Its rule is the terrain's: no face wider than the straightening's reach (4 u) whose centre is steep.
		const bool contourGround = ground::Params{}.contour && !r.grid.fine.empty();
		const bool steepFace = contourGround
			? std::fabs(area2) / perimeter >= 4.0 && knav::contour::steepAt({ r.grid.fineNx, r.grid.fineNz, r.grid.fineX0, r.grid.fineZ0, r.grid.step / 2, r.grid.fine.data() },
				knav::contour::Params{}, cx, cz)
			: slope > 40 + kSlopeSlackDeg && std::fabs(area2) / perimeter >= 0.02;
		if (steepFace)
		{
			++steep;
			std::cout << "  steep ground face " << fi << ", " << slope << " deg, area " << std::fabs(area2) / 2 << ", inradius~ " << std::fabs(area2) / perimeter << ":";
			for (const P3& p : c)
				std::cout << " (" << p[0] << "," << p[1] << "," << p[2] << ")";
			std::cout << "\n";
		}
		// no face under a cutter between ground + 0.1 and + 18, at its centre. The ground is the grid's own height there, not the simplified face's: the
		// shapes are cut into the terrain before the simplifier runs (kenshi-k16.7.297; kenshi-k16.7.291 cut them into the simplified ground and read
		// the face's plane here, D17).
		const double g = groundAt(r.grid, cx, cz);
		for (const ground::Cutter& cut : r.cutters)
			if (blocks(cut, cx, cz, g + 0.1, g + 18))
			{
				// a needle (inradius under 1 u: the simplifier's border rule moves an outline by about that) can reach under the cutter it abuts
				if (std::fabs(area2) / perimeter < 1.0)
				{
					++needleUnder;
					break;
				}
				if (++underCutter <= 5)
				{
					std::vector<double> hs;
					blocks(cut, cx, cz, g + 0.1, g + 18, &hs);
					std::cout << "  under a cutter: face of " << c.size() << " corners, centre " << cx << " " << cz << ", face plane " << cy << ", grid ground " << g
						<< ", cutter " << cut.label << " min y " << cut.min[1] << " max y " << cut.max[1] << (cut.projected ? " projected" : "") << ", hits:";
					for (const double h : hs)
						std::cout << " " << h;
					std::cout << ", corners:";
					for (const P3& p : c)
						std::cout << " (" << p[0] << "," << p[1] << "," << p[2] << ")";
					std::cout << "\n";
				}
				break;
			}
	}
	std::cout << name << ": tops " << tops.size() << ", worst top slope " << worstTopSlope << " deg\n";
	test::require(topSteep == 0, std::string(name) + ": no top over 60 degrees");
	std::cout << name << ": worst face slope " << worstSlope << " deg, faces over 40 deg " << steep << " (and " << slivers << " thin, inradius < 0.02 u)" << ", face centres under a cutter " << underCutter << " (needles, inradius < 1 u: " << needleUnder << ")\n";
	test::require(nonConvex == 0, std::string(name) + ": faces are convex (no corner more than 1e-3 u inside the chord of its neighbours)");
	test::require(steep == 0, std::string(name) + ": no face over 40 degrees");
	test::require(underCutter == 0, std::string(name) + ": no face under a cutter between ground + 0.1 and + 18 u");
}

void report(const char* name, const Run& r, const char* prototype)
{
	const ground::Stats& s = r.stats;
	std::cout << name << ": grid " << r.grid.nx << " x " << r.grid.nz << ", walkable tris " << s.walkableTris << ", cutters " << r.cutters.size() << " (building shapes "
		<< r.counts.buildingShapes << ", mask " << r.counts.maskShapes << ", foliage " << r.counts.foliage << ", doors skipped " << r.counts.doorsSkipped << "), ground tris cut "
		<< s.cutGroundTris << ", pieces kept / dropped " << s.piecesKept << " / " << s.piecesDropped << ", trimmed tips " << s.trimmedTips << " (" << s.trimmedArea << " u2, "
		<< s.culled.size() << " tris), faces " << r.mesh.faces.size() << " (tops " << s.topFaces << ", dropped " << s.topDroppedFaces << ", links " << s.topLinks
		<< ", ms tops " << s.msTops << " + link " << s.msLink << ")" << "\n  ms: gather " << r.msGather << ", cut " << s.msCut << ", trim " << s.msTrim << ", simplify " << s.msSimplify
		<< ", total " << r.msTotal << "; prototype: " << prototype << "\n";
}

} // namespace

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		const auto zoneBox = [](int zi, int zj, double& x0, double& z0) { x0 = kworld::kWorldMin + zi * kworld::kZoneSize; z0 = kworld::kWorldMin + zj * kworld::kZoneSize; };

		// The slope rule cuts a too steep grid triangle beside a walkable one on the samples between the grid's (Params::slopeRefine, kenshi-ffmi.34).
		// A made-up 9 x 9 grid of 36 u: flat to row 3; from row 3 to the half row after it a 30 degree foot, then 59 degrees up to row 4 and a wall
		// beyond. On the grid's samples the triangles of row 3 are 48 degrees and go whole; cut, their foot (18 u deep) stays.
		{
			ground::Grid grid;
			grid.nx = grid.nz = 9;
			grid.step = 36;
			const auto height = [](int j2) { return j2 <= 6 ? 0.0 : j2 == 7 ? 18 * std::tan(30 * 3.14159265358979 / 180) : 40.0 * (j2 - 6) / 2; };	// by half row
			for (int j = 0; j < 9; ++j)
				for (int i = 0; i < 9; ++i)
					grid.y.push_back(height(2 * j));
			for (int j = 0; j < 17; ++j)
				for (int i = 0; i < 17; ++i)
					grid.half.push_back(height(j));
			const auto run = [&](bool refine, ground::Stats& stats)
			{
				ground::Params params;
				params.slopeRefine = refine;
				return ground::generate(grid, { { 144.0, 54.0 } }, {}, params, &stats);
			};
			const auto areaOf = [&](const knav::native::Mesh& mesh, bool& covered, double& worst)
			{
				double area = 0;
				covered = false;
				worst = 0;
				for (const auto& f : mesh.faces)
				{
					const std::vector<P3> c = corners(mesh, f);
					bool in = true;
					for (std::size_t k = 0; k < c.size(); ++k)
					{
						const P3 &a = c[k], &b = c[(k + 1) % c.size()];
						area += (a[0] * b[2] - b[0] * a[2]) / 2;
						in = in && ((b[0] - a[0]) * (117.0 - a[2]) - (b[2] - a[2]) * (150.0 - a[0])) * ((b[0] - a[0]) * (c[(k + 2) % c.size()][2] - a[2]) - (b[2] - a[2]) * (c[(k + 2) % c.size()][0] - a[0])) >= 0;
					}
					covered = covered || in;
					for (std::size_t k = 1; k + 1 < c.size(); ++k)
					{
						const P3 u{ c[k][0] - c[0][0], c[k][1] - c[0][1], c[k][2] - c[0][2] }, w{ c[k + 1][0] - c[0][0], c[k + 1][1] - c[0][1], c[k + 1][2] - c[0][2] };
						const P3 n{ u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
						const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
						if (len > 1)
							worst = std::max(worst, std::acos(std::min(1.0, std::fabs(n[1]) / len)) * 180 / 3.14159265358979);
					}
				}
				return std::fabs(area);
			};
			ground::Stats off, on;
			const knav::native::Mesh plain = run(false, off), cut = run(true, on);
			bool coveredOff, coveredOn;
			double worstOff, worstOn;
			const double areaOff = areaOf(plain, coveredOff, worstOff), areaOn = areaOf(cut, coveredOn, worstOn);
			std::cout << "slope foot: area " << areaOff << " -> " << areaOn << " u2, " << on.slopeRefined << " steep triangles kept a part (" << on.slopeRefinedArea << " u2), "
				<< on.slopeRefinedWalkable << " walkable ones cut (" << on.slopeRefinedLost << " u2 lost), steepest " << worstOff << " -> " << worstOn << " deg\n";
			test::require(std::fabs(areaOff - 8 * 3 * 36.0 * 36.0) < 1 && !coveredOff, "slope foot: without the rule the ground ends on grid row 3");
			test::require(off.slopeRefined == 0 && on.slopeRefined >= 12, "slope foot: the too steep triangles of row 3 keep a part");
			// the foot is 8 cells wide; the rule leaves the two triangles on the window rim whole
			test::require(areaOn >= areaOff + 6 * 36.0 * 18.0 && areaOn <= areaOff + 8 * 36.0 * 18.0 + 1, "slope foot: the 18 u foot joins the ground, and nothing past it");
			test::require(coveredOn, "slope foot: a point 9 u into the foot is on the ground");
			test::require(worstOn <= 40.0 + kSlopeSlackDeg, "slope foot: no face is over the slope limit");
		}

		double x0, z0;
		zoneBox(46, 16, x0, z0);
		const Run zone = build(dataDir, terrain, x0, z0, x0 + kworld::kZoneSize, z0 + kworld::kZoneSize);
		report("zone 46.16", zone, "1930 cutters, 3730 ground tris cut, 57523 / 72252 pieces, 49 tips, 1811 faces; cut 374, trim 161, simplify 711 ms");
		invariants("zone 46.16", zone);

		// the Heft patch: +-400 u around the slaver camp longhouse
		const Run heft = build(dataDir, terrain, 68339 - 400, -71264 - 400, 68339 + 400, -71264 + 400);
		report("Heft patch", heft, "273 cutters, 559 ground tris cut, 7645 / 9781 pieces, 9 tips, 202 faces; cut 39, simplify 84 ms");
		invariants("Heft patch", heft);

		// a steep band across a tile square of zone 23.11 narrows to a point at (-38178, -94500): the lattice snap joined the outline's two corners
		// there (0.006 u apart) and earclip on the pinched ring laid triangles across the band, over each other (w185 fold_area, kenshi-ffmi.144).
		// Zone 8,33 (-109098, 7902): a thin hole touches its ring at a corner; split off and bridged again elsewhere it folded (the split is for
		// lobes only). Zones 24,28, 21,9, 16,16, 51,34, 29,40, 34,12, 9,49: a hole touching its ring at a corner was bridged from another hole
		// corner to that one, through the hole, and one triangle came out twice (w185 run on 3a5af9e28). The squares' contour polygons must not
		// overlap.
		struct PinchCase
		{
			const char* name;
			double sx, sz;
			bool split;
		};
		for (const PinchCase& pc : { PinchCase{ "zone 23.11 pinch", -38400, -94720, true }, PinchCase{ "zone 8.33 hole pinch", -109312, 7680, false },
			PinchCase{ "zone 24.28 touching hole", -34048, -14592, false }, PinchCase{ "zone 21.9 touching hole", -48128, -103424, false },
			PinchCase{ "zone 16.16 touching hole", -70144, -69888, false }, PinchCase{ "zone 51.34 touching hole", 90368, 9984, false },
			PinchCase{ "zone 29.40 touching hole", -9728, 39680, false }, PinchCase{ "zone 34.12 touching hole", 12032, -90368, false },
			PinchCase{ "zone 9.49 touching hole", -103168, 81152, false } })
		{
			const double sx = pc.sx, sz = pc.sz;
			ground::Params gp;
			const ground::Grid g = ground::makeGrid(terrain, sx - 512, sz - 512, sx + 768, sz + 768, gp.stride);
			const knav::contour::Heights h{ g.fineNx, g.fineNz, g.fineX0, g.fineZ0, g.step / 2, g.fine.data() };
			knav::contour::Params cp;
			cp.slopeDeg = gp.contourSlopeDeg;
			cp.tol = gp.contourTol;
			cp.tile = gp.contourTile;
			cp.tileX0 = cp.tileZ0 = kworld::kWorldMin;
			knav::contour::Stats cs;
			const auto polys = knav::contour::walkable(h, sx, sz, sx + 256, sz + 256, cp, &cs);
			const auto strictly = [](const std::vector<knav::contour::P2>& q, double x, double z)
			{
				for (std::size_t k = 0; k < q.size(); ++k)
				{
					const auto& a = q[k], & b = q[(k + 1) % q.size()];
					if ((b[0] - a[0]) * (z - a[1]) - (b[1] - a[1]) * (x - a[0]) <= 1e-6)
						return false;
				}
				return true;
			};
			std::size_t twice = 0;
			for (double z = sz + 0.5; z < sz + 256; z += 1)
				for (double x = sx + 0.5; x < sx + 256; x += 1)
				{
					int n = 0;
					for (const auto& q : polys)
						n += strictly(q, x, z);
					twice += n > 1;
				}
			std::cout << pc.name << ": " << polys.size() << " polygons, " << cs.pinches << " pinches split, " << twice << " sample points under two polygons\n";
			if (pc.split)
				test::require(cs.pinches >= 1, std::string(pc.name) + ": the snapped outline is two lobes touching (the case is still here)");
			test::require(twice == 0, std::string(pc.name) + ": no two contour polygons overlap");
		}

		// a dense patch of zone 52.52, map features standing in each other (kenshi-k16.7.212): a part of a face that a cut leaves whole is one face.
		// Before, every cut line stayed as an edge: this patch came out in slivers and the zone had 31 tiles over the polygon cap.
		{
			const Run dense = build(dataDir, terrain, 94177 - 600, 94434 - 600, 94177 + 600, 94434 + 600);
			report("zone 52.52 patch", dense, "");
			invariants("zone 52.52 patch", dense);
			std::size_t small = 0;
			double area = 0;
			for (const auto& f : dense.mesh.faces)
			{
				const std::vector<P3> c = corners(dense.mesh, f);
				double a2 = 0;
				for (std::size_t k = 0; k < c.size(); ++k)
					a2 += c[k][0] * c[(k + 1) % c.size()][2] - c[(k + 1) % c.size()][0] * c[k][2];
				small += std::fabs(a2) < 2;
				area += std::fabs(a2) / 2;
			}
			// the small ground faces: on the border (an edge with no face across) or inside
			{
				const auto key = [](const P3& p) { return std::make_pair(std::llround(p[0] * 1000), std::llround(p[2] * 1000)); };
				std::map<std::pair<std::pair<long long, long long>, std::pair<long long, long long>>, int> edges;
				for (const auto& f : dense.mesh.faces)
				{
					const std::vector<P3> c = corners(dense.mesh, f);
					for (std::size_t k = 0; k < c.size(); ++k)
					{
						auto a = key(c[k]), b = key(c[(k + 1) % c.size()]);
						++edges[a < b ? std::make_pair(a, b) : std::make_pair(b, a)];
					}
				}
				std::size_t inner = 0, border = 0;
				for (std::size_t fi = 0; fi < dense.mesh.faces.size(); ++fi)
				{
					const std::vector<P3> c = corners(dense.mesh, dense.mesh.faces[fi]);
					double a2 = 0;
					for (std::size_t k = 0; k < c.size(); ++k)
						a2 += c[k][0] * c[(k + 1) % c.size()][2] - c[(k + 1) % c.size()][0] * c[k][2];
					if (std::fabs(a2) >= 2 || std::count(dense.stats.topFaceIndex.begin(), dense.stats.topFaceIndex.end(), (std::uint32_t)fi))
						continue;
					bool open = false;
					for (std::size_t k = 0; k < c.size(); ++k)
					{
						auto a = key(c[k]), b = key(c[(k + 1) % c.size()]);
						open = open || edges[a < b ? std::make_pair(a, b) : std::make_pair(b, a)] < 2;
					}
					(open ? border : inner)++;
				}
				std::cout << "    small ground faces: " << border << " with a border edge, " << inner << " inside\n";
			}
			std::cout << "  " << dense.mesh.faces.size() << " faces, " << small << " under 1 u2, area " << area << " u2, " << dense.stats.topFaces << " tops (" << dense.stats.topArea << " u2), "
				<< dense.stats.topPieces << " top pieces\n";
			// pins of the grid ground's bake: 736 faces (93 under 1 u2), 1,155,540 u2, tops 136,960 u2; the fragmenting cut made 3,817 faces of the same
			// patch. The contour ground (Params::contour) has no simplifier after the cut: the cut's fragments along the rocks stay (2026-12-14: 3,347 faces,
			// 1,027 under 1 u2, 609 of the small ground ones on the border, 366 inside; 2 thin, inradius < 0.02 u), 1,184,940 u2, tops 133,200 u2.
			if (ground::Params{}.contour)
			{
				test::require(dense.mesh.faces.size() <= 3700, "zone 52.52 patch, contour ground: the faces stay near the pin (3,347)");
				test::require(small * 3 <= dense.mesh.faces.size(), "zone 52.52 patch, contour ground: under a third of the faces are below 1 u2");
			} else {
				test::require(dense.mesh.faces.size() <= 1200, "zone 52.52 patch: a face a cut leaves whole stays one face (736 faces, 3817 when every cut line stayed)");
				test::require(small * 5 <= dense.mesh.faces.size(), "zone 52.52 patch: under a fifth of the faces are below 1 u2");
			}
			test::require(area >= 1.14e6 && dense.stats.topArea >= 130000, "zone 52.52 patch: the walkable area stays (1,155,540 u2, tops 136,960 u2)");
		}

		// rim vertices of both neighbouring windows: zone 47.16 shares x = 46.16's east edge, 46.17 its south edge
		for (const int dz : { 0, 1 })
		{
			double nx0, nz0;
			zoneBox(46 + (dz ? 0 : 1), 16 + dz, nx0, nz0);
			const Run nb = build(dataDir, terrain, nx0, nz0, nx0 + kworld::kZoneSize, nz0 + kworld::kZoneSize);
			const double edge = dz ? z0 + kworld::kZoneSize : x0 + kworld::kZoneSize;
			const int axis = dz ? 2 : 0;
			const auto rim = [&](const Run& run)
			{
				std::set<std::array<long long, 3>> out;
				for (const P3& v : run.mesh.vertices)
					if (std::fabs(v[axis] - edge) < 1e-6)
						out.insert({ std::llround(v[0] * 1000), std::llround(v[1] * 1000), std::llround(v[2] * 1000) });
				return out;
			};
			knav::native::Mesh sa = zone.mesh, sb = nb.mesh;
			const std::size_t inserted = knav::ground::stitchRims(sa, sb, axis, edge);
			const auto a = rim(zone), b = rim(nb);
			Run za = zone, zb = nb;
			za.mesh = sa;
			zb.mesh = sb;
			const auto sta = rim(za), stb = rim(zb);
			std::cout << "  stitched: " << inserted << " vertices inserted; rim vertices now " << sta.size() << " / " << stb.size() << "\n";
			// a T-junction: a vertex of one window on the seam that lies strictly inside a boundary edge of the other
			const auto tjunctions = [&](const knav::native::Mesh& m, const knav::native::Mesh& o)
			{
				const int other = axis == 0 ? 2 : 0;
				std::size_t n = 0;
				std::vector<std::array<double, 3>> rimV;	// the ends of boundary edges on the seam line
				for (const auto& e : m.edges)
					for (const std::uint32_t x : { e.a, e.b })
						if (e.oppositeEdge < 0 && std::fabs(m.vertices[x][axis] - edge) <= 1e-6)
							rimV.push_back(m.vertices[x]);
				std::set<std::pair<long long, long long>> own;	// o's own vertices on the line: a vertex it already has is no junction (a sliver of two of its surfaces)
				for (const auto& x : o.vertices)
					if (std::fabs(x[axis] - edge) <= 1e-6)
						own.insert({ std::llround(x[0] * 100), std::llround(x[2] * 100) });
				for (const auto& v : rimV)
				{
					if (own.count({ std::llround(v[0] * 100), std::llround(v[2] * 100) }))
						continue;
					for (const auto& e : o.edges)
					{
						const auto& u = o.vertices[e.a], & w = o.vertices[e.b];
						if (e.oppositeEdge >= 0 || std::fabs(u[axis] - edge) > 1e-6 || std::fabs(w[axis] - edge) > 1e-6)
							continue;
						const double lo = std::min(u[other], w[other]) + 1e-3, hi = std::max(u[other], w[other]) - 1e-3;
						const double t = (v[other] - u[other]) / (w[other] - u[other]);
						if (v[other] > lo && v[other] < hi && std::fabs(u[1] + t * (w[1] - u[1]) - v[1]) <= 5.0)
						{
							++n;
							break;
						}
					}
				}
				return n;
			};
			const std::size_t before = tjunctions(zone.mesh, nb.mesh) + tjunctions(nb.mesh, zone.mesh), after = tjunctions(sa, sb) + tjunctions(sb, sa);
			std::cout << "  T-junctions across the seam: " << before << " -> " << after << "\n";
			test::require(after == 0, "after stitchRims no T-junction across the seam between two neighbouring windows");
			std::cout << "rim " << (dz ? "46.16 / 46.17" : "46.16 / 47.16") << ": " << a.size() << " vertices vs " << b.size() << "\n";
			std::size_t shared = 0, onlyA = 0, onlyB = 0;
			for (const auto& v : a)
				(b.count(v) ? shared : onlyA)++;
			for (const auto& v : b)
				onlyB += a.count(v) ? 0 : 1;
			std::cout << "  shared " << shared << ", only in 46.16 " << onlyA << ", only in the neighbour " << onlyB << "\n";
			if (std::getenv("KNAV_DBG"))
			{
				std::cout << std::setprecision(10);
				for (const auto& v : a)
					if (!b.count(v))
						std::cout << "    only A " << v[0] / 1000.0 << " " << v[1] / 1000.0 << " " << v[2] / 1000.0 << " terrain " << groundAt(zone.grid, v[0] / 1000.0, v[2] / 1000.0) << " / " << groundAt(nb.grid, v[0] / 1000.0, v[2] / 1000.0) << "\n";
				for (const auto& v : b)
					if (!a.count(v))
						std::cout << "    only B " << v[0] / 1000.0 << " " << v[1] / 1000.0 << " " << v[2] / 1000.0 << " terrain " << groundAt(zone.grid, v[0] / 1000.0, v[2] / 1000.0) << " / " << groundAt(nb.grid, v[0] / 1000.0, v[2] / 1000.0) << "\n";
			}
			// Not all identical (every rim sample stays now; what differs is the cut points and clipped tops, which exist only where a window's own
			// ground or top is kept there); stitchRims (kenshi-k16.7.188 item 4) closes the T-junctions, asserted above.
			// 75 % since kenshi-k16.7.297 (120 of 151): a top's piece is cut per terrain triangle, and where the cut's line meets the rim is each window's own.
			// The contour ground (Params::contour): its own corners on the seam are the same in both windows (the mask's crossings on the tile line); the
			// rest is each window's: the tops' corners (a building top 170 u up at 0.02 u apart) and the cut's points, its terrain-cell splits among them
			// (every 18 u along the seam where a cut leaves fragments). 46.16 / 47.16 on 2026-12-14: 47 shared of 67 / 80.
			const std::size_t pin = ground::Params{}.contour && !zone.grid.fine.empty() ? 65 : 75;
			test::require(shared > 0 && shared * 100 >= std::min(a.size(), b.size()) * pin, "two neighbouring windows share at least 75 % (contour ground: 65 %) of their rim vertices");
		}
		std::cout << "knav_ground ok\n";
	}
	catch (const std::exception& e)
	{
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
