// knav_shipped_footprint (kenshi-k16.7.434): does the shipped navmesh of a zone have faces under an xz box?
//   knav_shipped_footprint < boxes.txt      one box per line: label I J X0 Z0 X1 Z1   (I,J = the zone holding the box centre)
//   a line `P label I J X Z` instead asks about one point: prints `P label X Z world_faces interior_faces y,y,..` (the y of each world
//   face over the point, interpolated over the face's fan from its first corner)
// Samples the box on a grid (at most 120 x 120) and a ring around it (the box grown by max(20 u, its own size)); prints the share of
// samples that lie inside a face of the zone's world mesh, and of its interior meshes, with the faces' y range inside the box.
// KNAV_REFPACK=FILE reads the reference pack instead. Dev tool; reads the shipped navtiles (game data), writes nothing.
#include "knav/native.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include "tool_args.hpp"

using knav::native::Mesh;

namespace
{
struct Cover
{
	int samples = 0;
	int hit = 0;
	double lo = 1e18, hi = -1e18;
};

bool inFace(const Mesh& m, const knav::native::Face& f, double px, double pz, double& lo, double& hi)
{
	bool inside = false;
	lo = 1e18;
	hi = -1e18;
	for (std::uint32_t k = 0; k < f.numEdges; ++k)
	{
		const auto& a = m.vertices[m.edges[f.startEdge + k].a];
		const auto& b = m.vertices[m.edges[f.startEdge + (k + 1) % f.numEdges].a];
		lo = std::min(lo, a[1]);
		hi = std::max(hi, a[1]);
		if ((a[2] > pz) != (b[2] > pz) && px < a[0] + (pz - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
			inside = !inside;
	}
	return inside;
}

// bounding boxes of the faces, for a quick reject
struct Boxes
{
	std::vector<std::array<double, 4>> b;
};

Boxes boxesOf(const Mesh& m)
{
	Boxes out;
	for (const knav::native::Face& f : m.faces)
	{
		std::array<double, 4> r{ 1e18, 1e18, -1e18, -1e18 };
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
		{
			const auto& a = m.vertices[m.edges[f.startEdge + k].a];
			r = { std::min(r[0], a[0]), std::min(r[1], a[2]), std::max(r[2], a[0]), std::max(r[3], a[2]) };
		}
		out.b.push_back(r);
	}
	return out;
}

Cover sample(const Mesh& m, const Boxes& bx, double x0, double z0, double x1, double z1, bool skipInner, double ix0, double iz0, double ix1, double iz1)
{
	Cover c;
	const int n = 120;
	const double sx = std::max((x1 - x0) / n, 0.5), sz = std::max((z1 - z0) / n, 0.5);
	for (double z = z0 + sz / 2; z < z1; z += sz)
		for (double x = x0 + sx / 2; x < x1; x += sx)
		{
			if (skipInner && x >= ix0 && x <= ix1 && z >= iz0 && z <= iz1)
				continue;
			++c.samples;
			for (std::size_t i = 0; i < m.faces.size(); ++i)
			{
				if (x < bx.b[i][0] || x > bx.b[i][2] || z < bx.b[i][1] || z > bx.b[i][3])
					continue;
				double lo, hi;
				if (inFace(m, m.faces[i], x, z, lo, hi))
				{
					++c.hit;
					c.lo = std::min(c.lo, lo);
					c.hi = std::max(c.hi, hi);
					break;
				}
			}
		}
	return c;
}
} // namespace

// y of a face at (px, pz) by its fan from corner 0; false when the point is outside
bool faceY(const Mesh& m, const knav::native::Face& f, double px, double pz, double& y)
{
	const auto v = [&](std::uint32_t k) -> const std::array<double, 3>& { return m.vertices[m.edges[f.startEdge + k].a]; };
	const auto& a = v(0);
	for (std::uint32_t k = 1; k + 1 < f.numEdges; ++k)
	{
		const auto& b = v(k);
		const auto& c = v(k + 1);
		const double d = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]);
		if (std::fabs(d) < 1e-12)
			continue;
		const double l1 = ((b[2] - c[2]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[2])) / d;
		const double l2 = ((c[2] - a[2]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[2])) / d;
		const double l3 = 1 - l1 - l2;
		if (l1 >= -1e-9 && l2 >= -1e-9 && l3 >= -1e-9)
		{
			y = l1 * a[1] + l2 * b[1] + l3 * c[1];
			return true;
		}
	}
	return false;
}

// KNAV_REFPACK=FILE: the original's regenerated meshes (the reference pack) in place of the shipped tiles (a stale tile is no reference)
std::vector<Mesh> loadZone(const std::string& dir, int i, int j)
{
	const char* pack = std::getenv("KNAV_REFPACK");
	return pack != nullptr ? knav::native::loadRefPackZone(pack, i, j) : knav::native::loadTile(dir, i, j);
}

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_shipped_footprint < QUERIES (lines on stdin: \"P label zx zz x z\" ...)");
	const std::string dir = knav::native::navtilesDir(std::string(KENSHI_DATA));
	std::map<std::pair<int, int>, std::vector<Mesh>> zones;
	std::string line;
	std::cout << "label\tzone\tbox\tworld_in\tworld_ring\tinterior_in\tworld_y_in\n";
	while (std::getline(std::cin, line))
	{
		std::istringstream is(line);
		std::string label;
		if (line.rfind("P ", 0) == 0)
		{
			std::string tag;
			int pi, pj;
			double px, pz;
			is >> tag >> label >> pi >> pj >> px >> pz;
			auto zt = zones.find({ pi, pj });
			if (zt == zones.end())
				zt = zones.emplace(std::make_pair(pi, pj), loadZone(dir, pi, pj)).first;
			int nw = 0, ni = 0;
			std::ostringstream ys;
			for (const Mesh& m : zt->second)
				for (const knav::native::Face& f : m.faces)
				{
					double y;
					if (!faceY(m, f, px, pz, y))
						continue;
					if (m.interior())
						++ni;
					else {
						ys << (nw++ ? "," : "") << y;
					}
				}
			std::cout << "P\t" << label << '\t' << px << '\t' << pz << '\t' << nw << '\t' << ni << '\t' << ys.str() << '\n';
			continue;
		}
		int zi, zj;
		double x0, z0, x1, z1;
		if (!(is >> label >> zi >> zj >> x0 >> z0 >> x1 >> z1))
			continue;
		auto it = zones.find({ zi, zj });
		if (it == zones.end())
			it = zones.emplace(std::make_pair(zi, zj), loadZone(dir, zi, zj)).first;
		const double g = std::max(20.0, std::max(x1 - x0, z1 - z0));
		Cover inW, ring, inI;
		for (const Mesh& m : it->second)
		{
			const Boxes bx = boxesOf(m);
			if (!m.interior())
			{
				inW = sample(m, bx, x0, z0, x1, z1, false, 0, 0, 0, 0);
				ring = sample(m, bx, x0 - g, z0 - g, x1 + g, z1 + g, true, x0, z0, x1, z1);
			} else {
				const Cover c = sample(m, bx, x0, z0, x1, z1, false, 0, 0, 0, 0);
				inI.samples = c.samples;
				inI.hit = std::max(inI.hit, c.hit);
			}
		}
		const auto pct = [](const Cover& c) { return c.samples ? 100.0 * c.hit / c.samples : -1.0; };
		std::cout << label << '\t' << zi << ',' << zj << '\t' << x0 << ',' << z0 << ',' << x1 << ',' << z1 << '\t' << pct(inW) << '\t' << pct(ring) << '\t' << pct(inI) << '\t';
		if (inW.hit)
			std::cout << inW.lo << ".." << inW.hi;
		std::cout << '\n';
	}
	return 0;
}
