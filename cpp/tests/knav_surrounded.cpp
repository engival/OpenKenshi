// ground::removeSurroundedVertices (knav/ground.hpp, kenshi-ffmi.31) on made-up meshes, no game data:
//  - a vertex in the middle of a fan of ground faces goes when it is within the height tolerance of the faces that replace it, and stays when not;
//  - a vertex on a wall stays;
//  - a seam vertex between ground and a top goes when it is on the chord of its seam neighbours, each side keeps its class, and stays when off it;
//  - a straight corner two faces share along one line goes and leaves both faces whole;
//  - two faces of one class over one shared edge become one when the union is convex (a corner a hair inside its neighbours' line is straight);
//  - the mesh that comes back is paired both ways, covers the same area and keeps its wall edges.

#include "knav/ground.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <utility>
#include <vector>

namespace {

using knav::native::Mesh;

int failures = 0;

void expect(bool ok, const char* what)
{
	if (!ok)
	{
		std::cerr << "FAIL: " << what << "\n";
		++failures;
	}
}

struct Poly
{
	std::vector<int> corners;
	bool top = false;
};

// A mesh of polygons over shared vertices; edges on the same two vertices running opposite ways are paired.
Mesh make(const std::vector<std::array<double, 3>>& vertices, const std::vector<Poly>& polys)
{
	Mesh m;
	m.vertices = vertices;
	std::map<std::pair<int, int>, std::size_t> at;
	for (const Poly& p : polys)
	{
		knav::native::Face face;
		face.startEdge = static_cast<std::uint32_t>(m.edges.size());
		face.numEdges = static_cast<std::uint16_t>(p.corners.size());
		face.top = p.top;
		for (std::size_t k = 0; k < p.corners.size(); ++k)
		{
			knav::native::Edge e;
			e.a = static_cast<std::uint32_t>(p.corners[k]);
			e.b = static_cast<std::uint32_t>(p.corners[(k + 1) % p.corners.size()]);
			at[{ p.corners[k], p.corners[(k + 1) % p.corners.size()] }] = m.edges.size();
			m.edges.push_back(e);
		}
		m.faces.push_back(face);
	}
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		for (std::uint32_t k = 0; k < m.faces[f].numEdges; ++k)
		{
			knav::native::Edge& e = m.edges[m.faces[f].startEdge + k];
			const auto twin = at.find({ static_cast<int>(e.b), static_cast<int>(e.a) });
			if (twin == at.end())
				continue;
			e.oppositeEdge = static_cast<std::int32_t>(twin->second);
			for (std::size_t g = 0; g < m.faces.size(); ++g)
				if (twin->second >= m.faces[g].startEdge && twin->second < m.faces[g].startEdge + m.faces[g].numEdges)
					e.oppositeFace = static_cast<std::int32_t>(g);
		}
	return m;
}

double area(const Mesh& m, bool top)
{
	double sum = 0;
	for (const knav::native::Face& face : m.faces)
	{
		if (face.top != top)
			continue;
		double twice = 0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const knav::native::Edge& e = m.edges[face.startEdge + k];
			twice += m.vertices[e.a][0] * m.vertices[e.b][2] - m.vertices[e.b][0] * m.vertices[e.a][2];
		}
		sum += std::fabs(twice) / 2;
	}
	return sum;
}

std::size_t walls(const Mesh& m)
{
	std::size_t n = 0;
	for (std::size_t e = 0; e < m.edges.size(); ++e)
		n += m.wall(e);
	return n;
}

bool holds(const Mesh& m, double x, double z)
{
	for (const auto& v : m.vertices)
		if (std::fabs(v[0] - x) < 1e-9 && std::fabs(v[2] - z) < 1e-9)
			return true;
	return false;
}

// A 10 u square of four triangles round a middle vertex at height `h`.
Mesh fan(double h)
{
	return make({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 }, { 5, h, 5 } }, { { { 0, 4, 1 } }, { { 1, 4, 2 } }, { { 2, 4, 3 } }, { { 3, 4, 0 } } });
}

// Ground (two faces fanning onto the seam's middle vertex) against a top (two faces), the seam along x = 5 with its middle vertex `off` to the side.
Mesh seam(double off)
{
	return make({ { 0, 0, 0 }, { 5, 0, 0 }, { 5 + off, 0, 5 }, { 5, 0, 10 }, { 0, 0, 10 }, { 10, 0, 0 }, { 10, 0, 10 } },
		{ { { 0, 4, 2 } }, { { 0, 2, 1 } }, { { 4, 3, 2 } }, { { 1, 2, 5 }, true }, { { 2, 6, 5 }, true }, { { 2, 3, 6 }, true } });
}

void same(const Mesh& before, const Mesh& after, const char* name)
{
	expect(knav::ground::oppositeAsymmetry(after) == 0, name);
	expect(std::fabs(area(before, false) + area(before, true) - area(after, false) - area(after, true)) < 1e-9, name);
	expect(walls(before) == walls(after), name);
}

} // namespace

int main()
{
	{
		Mesh m = fan(0.3);
		const Mesh before = m;
		const knav::ground::SurroundedStats st = knav::ground::removeSurroundedVertices(m);
		expect(st.removed == 1 && m.faces.size() == 1 && m.faces[0].numEdges == 4 && m.vertices.size() == 4, "fan: the middle vertex goes, one quad is left");
		same(before, m, "fan: paired, same area, same walls");
	}
	{
		Mesh m = fan(3.0);
		expect(knav::ground::removeSurroundedVertices(m).removed == 0 && m.faces.size() == 4, "fan: a middle vertex 3 u over the faces round it stays");
	}
	{
		// the same fan with one triangle missing: the middle vertex is on a wall
		Mesh m = make({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 }, { 5, 0, 5 } }, { { { 0, 4, 1 } }, { { 1, 4, 2 } }, { { 2, 4, 3 } } });
		expect(knav::ground::removeSurroundedVertices(m).removed == 0 && holds(m, 5, 5), "a vertex on a wall stays");
	}
	{
		Mesh m = seam(0.05);
		const Mesh before = m;
		const knav::ground::SurroundedStats st = knav::ground::removeSurroundedVertices(m);
		expect(st.removed == 1 && !holds(m, 5.05, 5), "seam: the vertex 0.05 u off the chord goes");
		expect(std::fabs(area(m, false) - 50) < 1e-9 && std::fabs(area(m, true) - 50) < 1e-9, "seam: it is the chord now, each side keeps its class");
		expect(m.faces.size() < before.faces.size(), "seam: fewer faces");
		same(before, m, "seam: paired, same area, same walls");
	}
	{
		Mesh m = seam(0.5);
		expect(knav::ground::removeSurroundedVertices(m).removed == 0, "seam: a vertex 0.5 u off the chord stays");
	}
	{
		// two quads side by side (ground and a top, so they stay two), the edge between them led through a middle corner 1/128 u off the line
		Mesh m = make({ { 0, 0, 0 }, { 5, 0, 0 }, { 5 + 1.0 / 128, 0, 5 }, { 5, 0, 10 }, { 0, 0, 10 }, { 10, 0, 0 }, { 10, 0, 10 } },
			{ { { 0, 4, 3, 2, 1 } }, { { 1, 2, 3, 6, 5 }, true } });
		const Mesh before = m;
		const knav::ground::SurroundedStats st = knav::ground::removeSurroundedVertices(m);
		expect(st.removed == 1 && st.straight == 1 && m.faces.size() == 2 && m.faces[0].numEdges == 4 && m.faces[1].numEdges == 4, "a straight corner of two faces goes, both stay");
		expect(knav::ground::oppositeAsymmetry(m) == 0 && walls(before) == walls(m), "straight corner: paired, same walls");
	}
	{
		// two triangles of one flat square, all four corners on walls: the diagonal goes
		Mesh m = make({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0.2, 10 }, { 0, 0, 10 } }, { { { 0, 2, 1 } }, { { 0, 3, 2 } } });
		const Mesh before = m;
		const knav::ground::SurroundedStats st = knav::ground::removeSurroundedVertices(m);
		expect(st.merged == 1 && st.removed == 0 && m.faces.size() == 1 && m.faces[0].numEdges == 4, "merge: two triangles of a flat square are one face");
		same(before, m, "merge: paired, same area, same walls");
	}
	{
		// the same with one corner 3 u up (a fold along the diagonal), and with a ground and a top triangle
		Mesh fold = make({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 3, 10 }, { 0, 0, 10 } }, { { { 0, 2, 1 } }, { { 0, 3, 2 } } });
		fold.vertices[1][1] = -3;
		expect(knav::ground::removeSurroundedVertices(fold).merged == 0 && fold.faces.size() == 2, "merge: a fold of 3 u stays two faces");
		Mesh classes = make({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 } }, { { { 0, 2, 1 } }, { { 0, 3, 2 }, true } });
		expect(knav::ground::removeSurroundedVertices(classes).merged == 0 && classes.faces.size() == 2, "merge: ground and top stay two faces");
	}
	{
		// a triangle and a quad whose union has one wall corner 1/128 u inside the line of its neighbours (lattice rounding): the union would be
		// non-convex, which Detour cannot take (a 0.01 u dent broke raycast on route hub_720815, kenshi-k16.7.389), so two faces stay; a corner exactly
		// on the line is straight and merges
		const auto pair = [](double in)
		{
			return make({ { 0, 0, 0 }, { 5, 0, in }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 } }, { { { 0, 4, 1 } }, { { 1, 4, 3, 2 } } });
		};
		Mesh m = pair(1.0 / 128);
		expect(knav::ground::removeSurroundedVertices(m).merged == 0 && m.faces.size() == 2, "merge: a corner 1/128 u inside the line is a corner, the union stays two faces (strictly convex)");
		Mesh flat = pair(0.0);
		const Mesh before = flat;
		const knav::ground::SurroundedStats st = knav::ground::removeSurroundedVertices(flat);
		expect(st.merged == 1 && flat.faces.size() == 1 && flat.faces[0].numEdges == 5 && holds(flat, 5, 0), "merge: a corner exactly on the line is straight, one face of five corners");
		same(before, flat, "merge over a straight corner: paired, same area, same walls");
		Mesh bent = pair(0.5);
		expect(knav::ground::removeSurroundedVertices(bent).merged == 0 && bent.faces.size() == 2, "merge: a corner 0.5 u inside the line stays a corner, two faces");
	}
	{
		// the nudge: a wall runs (0,0) -> (7,3.5) -> (8,4.2) -> (9,4.9), the tile line x = 8 crosses it 1 u past the bend. The point on the tile line
		// slides 0.2 u to (8,4), on the first segment's line; the bend is then no corner and goes. With the nudge off nothing moves.
		const auto wall = []() { return make({ { 0, 0, 0 }, { 7, 0, 3.5 }, { 8, 0, 4.2 }, { 9, 0, 4.9 }, { 12, 0, -6 }, { 0, 0, -6 } }, { { { 0, 1, 2, 3, 4, 5 } } }); };
		knav::ground::SurroundedParams prm;
		prm.tiles = { 8.0, 0.0, 0.0 };
		Mesh m = wall();
		const double before = area(m, false);
		const knav::ground::SurroundedStats st = knav::ground::removeSurroundedVertices(m, prm);
		expect(st.nudged == 1 && st.wallCorners == 1 && holds(m, 8, 4) && !holds(m, 8, 4.2) && !holds(m, 7, 3.5), "nudge: the point on the tile line slides onto the wall's line, the bend goes");
		expect(m.faces.size() == 1 && m.faces[0].numEdges == 5 && walls(m) == 5, "nudge: one face of five wall edges");
		expect(area(m, false) < before && before - area(m, false) < 0.25 && std::fabs(before - area(m, false) - st.nudgeArea) < 1e-9, "nudge: ground is given up, under 0.25 u2, as counted");
		prm.nudge = 0;
		Mesh off = wall();
		expect(knav::ground::removeSurroundedVertices(off, prm).nudged == 0 && holds(off, 8, 4.2) && holds(off, 7, 3.5), "nudge off: nothing moves");
	}
	if (failures != 0)
		return EXIT_FAILURE;
	std::cout << "knav_surrounded: ok\n";
	return EXIT_SUCCESS;
}
