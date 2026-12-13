// mesh_edit (src/knav/mesh_edit.hpp, kenshi-k16.7.645): a face split in a session keeps every link by name.
//  - twins: a neighbour over the same two vertices takes the split vertex itself, and its two stretches pair crosswise with the piece edges;
//  - a partner at another height with its own vertices (a step link): split at its own point, at its own height;
//  - a partner that ends within minPart of the split: left whole, the stretch overlapping it most keeps it;
//  - a streaming-link edge split is counted; the cut line pairs by vertex ids; components and asymmetry unchanged.

#include "mesh_edit.hpp"
#include "test_util.hpp"

#include <cmath>
#include <iostream>
#include <vector>

namespace
{

using knav::mesh_edit::P3;

knav::native::Mesh faces(const std::vector<P3>& verts, const std::vector<std::vector<std::uint32_t>>& loops)
{
	knav::native::Mesh m;
	m.info = "test";
	m.vertices = verts;
	for (const auto& loop : loops)
	{
		knav::native::Face f;
		f.startEdge = static_cast<std::uint32_t>(m.edges.size());
		f.numEdges = static_cast<std::uint16_t>(loop.size());
		for (std::size_t i = 0; i < loop.size(); ++i)
		{
			knav::native::Edge e;
			e.a = loop[i];
			e.b = loop[(i + 1) % loop.size()];
			m.edges.push_back(e);
		}
		m.faces.push_back(f);
	}
	return m;
}

void pair(knav::native::Mesh& m, std::size_t x, std::size_t y)
{
	const auto faceOf = [&](std::size_t e)
	{
		for (std::size_t f = 0; f < m.faces.size(); ++f)
			if (e >= m.faces[f].startEdge && e < m.faces[f].startEdge + m.faces[f].numEdges)
				return static_cast<std::int32_t>(f);
		return -1;
	};
	m.edges[x].oppositeEdge = static_cast<std::int32_t>(y);
	m.edges[y].oppositeEdge = static_cast<std::int32_t>(x);
	m.edges[x].oppositeFace = faceOf(y);
	m.edges[y].oppositeFace = faceOf(x);
}

// face 0 = square 0-1-2-3 (x 0..10, z 0..10), cut at x = 5: the line crosses edge 0 (0 -> 1) at t 0.5 and edge 2 (2 -> 3) at t 0.5
knav::mesh_edit::Stats cutSquare(knav::native::Mesh& m)
{
	knav::mesh_edit::Session s(m);
	const std::uint32_t x0 = s.vertexOnEdge(0, 0.5), x2 = s.vertexOnEdge(2, 0.5);
	knav::mesh_edit::Piece left, right;
	left.verts = { 0, x0, x2, 3 };
	left.src = { { 0, 0.0, 0.5 }, { -1 }, { 2, 0.5, 1.0 }, { 3, 0.0, 1.0 } };
	right.verts = { x0, 1, 2, x2 };
	right.src = { { 0, 0.5, 1.0 }, { 1, 0.0, 1.0 }, { 2, 0.0, 0.5 }, { -1 } };
	s.replaceFace(0, { left, right });
	return s.commit();
}

void mutual(const knav::native::Mesh& m, const char* what)
{
	for (std::size_t e = 0; e < m.edges.size(); ++e)
		if (m.edges[e].oppositeEdge >= 0)
			test::require(m.edges[static_cast<std::size_t>(m.edges[e].oppositeEdge)].oppositeEdge == static_cast<std::int32_t>(e), what);
}

std::size_t pairs(const knav::native::Mesh& m)
{
	std::size_t n = 0;
	for (const knav::native::Edge& e : m.edges)
		n += e.oppositeEdge >= 0;
	return n / 2;
}

} // namespace

int main()
{
	try
	{
		{
			// twins: face 1 = 1-0-4-5 below the square (z -10..0), its edge 1 -> 0 over the square's two vertices
			knav::native::Mesh m = faces({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 }, { 0, 0, -10 }, { 10, 0, -10 } }, { { 0, 1, 2, 3 }, { 1, 0, 4, 5 } });
			pair(m, 0, 4);
			const knav::mesh_edit::Stats st = cutSquare(m);
			test::require(m.faces.size() == 3 && m.faces[2].numEdges == 5, "twins: the neighbour takes the split vertex");
			test::require(m.vertices.size() == 8, "twins: one vertex per crossing, shared");
			test::require(st.pairsLost == 0 && st.partsUnpaired == 0 && st.cutLinesUnpaired == 0 && st.asymmetry == 0, "twins: every link carried");
			test::require(st.componentsBefore == 1 && st.componentsAfter == 1 && pairs(m) == 3, "twins: one component, the cut line and two stretches paired");
			mutual(m, "twins: mutual");
		}
		{
			// a step partner: face 1's edge 0.5 u up and 0.01 u off in z, its own vertices, paired by name
			knav::native::Mesh m = faces({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 }, { 10, 0.5, -0.01 }, { 0, 0.5, -0.01 }, { 0, 0.5, -10 }, { 10, 0.5, -10 } },
				{ { 0, 1, 2, 3 }, { 4, 5, 6, 7 } });
			pair(m, 0, 4);
			const knav::mesh_edit::Stats st = cutSquare(m);
			test::require(m.faces[2].numEdges == 5 && st.facesTouched == 1, "step: the partner is split too");
			const P3& at = m.vertices.back();
			test::require(std::fabs(at[0] - 5) < 1e-9 && std::fabs(at[1] - 0.5) < 1e-9 && std::fabs(at[2] + 0.01) < 1e-9, "step: at its own point and height");
			test::require(st.pairsLost == 0 && st.partsUnpaired == 0 && st.asymmetry == 0 && st.componentsAfter == 1 && pairs(m) == 3, "step: both stretches paired");
			mutual(m, "step: mutual");
		}
		{
			// a partner ending 0.02 u past the split (x 0..5.02): left whole, it pairs with the left stretch
			knav::native::Mesh m = faces({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 }, { 5.02, 0, 0 }, { 0, 0, -10 }, { 5.02, 0, -10 } }, { { 0, 1, 2, 3 }, { 4, 0, 5, 6 } });
			pair(m, 0, 4);
			const knav::mesh_edit::Stats st = cutSquare(m);
			test::require(m.faces[2].numEdges == 4 && st.facesTouched == 0, "near end: the partner stays whole");
			test::require(st.pairsLost == 0 && st.partsUnpaired == 1 && st.asymmetry == 0 && st.componentsAfter == 1, "near end: one stretch keeps it");
			const knav::native::Edge& left = m.edges[m.faces[0].startEdge];
			test::require(left.oppositeFace == 2, "near end: the left stretch (the larger overlap) keeps the partner");
			mutual(m, "near end: mutual");
		}
		{
			// a streaming-link edge (no partner) split: counted, flags and the linked bit kept
			knav::native::Mesh m = faces({ { 0, 0, 0 }, { 10, 0, 0 }, { 10, 0, 10 }, { 0, 0, 10 } }, { { 0, 1, 2, 3 } });
			m.edges[0].linked = true;
			m.edges[0].flags = 3;
			m.faces[0].floor = 2;
			const knav::mesh_edit::Stats st = cutSquare(m);
			test::require(st.linkedSplit == 1 && st.asymmetry == 0 && st.componentsAfter == 1, "linked: counted");
			for (const knav::native::Face& f : m.faces)
			{
				test::require(f.floor == 2, "pieces copy the face");
				test::require(m.edges[f.startEdge].linked && m.edges[f.startEdge].flags == 3, "stretches copy the edge");
			}
		}
		std::cout << "knav_mesh_edit: ok\n";
	} catch (const std::exception& e) {
		std::cerr << "knav_mesh_edit: FAIL: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
