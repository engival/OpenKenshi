// knav_cull: the world cull's flood (ground::cullUnseeded, kenshi-k16.7.293) on hand-made windows. A component with no seed of its own stays only
// if a chain of unseeded components over the window seams reaches a seeded one; ground and tops alike; no rim keep.
#include "knav/ground.hpp"
#include "test_util.hpp"

#include <iostream>
#include <map>
#include <utility>
#include <vector>

namespace
{

// A window of flat quads, none joined to another: {x0, z0, x1, z1, y, top}.
struct Quad
{
	double x0, z0, x1, z1, y;
	bool top;
};

struct Window
{
	knav::native::Mesh mesh;
	std::vector<std::uint8_t> seeded;
	knav::ground::CullWindow cull;
};

Window make(double ox, double oz, const std::vector<Quad>& quads, const std::vector<std::uint8_t>& seeded)
{
	Window w;
	for (const Quad& q : quads)
	{
		knav::native::Face face;
		face.startEdge = static_cast<std::uint32_t>(w.mesh.edges.size());
		face.numEdges = 4;
		face.top = q.top;
		const std::uint32_t base = static_cast<std::uint32_t>(w.mesh.vertices.size());
		w.mesh.vertices.insert(w.mesh.vertices.end(), { { ox + q.x0, q.y, oz + q.z0 }, { ox + q.x0, q.y, oz + q.z1 }, { ox + q.x1, q.y, oz + q.z1 }, { ox + q.x1, q.y, oz + q.z0 } });
		for (std::uint32_t k = 0; k < 4; ++k)
		{
			knav::native::Edge edge;
			edge.a = base + k;
			edge.b = base + (k + 1) % 4;
			w.mesh.edges.push_back(edge);
		}
		w.mesh.faces.push_back(face);
	}
	w.seeded = seeded;
	return w;
}

} // namespace

int main()
{
	try
	{
		constexpr double W = 100.0;
		// The own window: 0 seeded ground; 1 a top on the east side whose chain ends on seeded ground two windows on; 2 a top on the east side
		// 20 u over what it meets (no join); 3 ground on the south side with nothing beyond (the world's edge); 4 ground on the north side
		// leading into a window that is not known; 5 a top on the west side meeting only another unseeded top that leads nowhere.
		std::map<std::pair<int, int>, Window> windows;
		windows[{ 0, 0 }] = make(0, 0, { { 10, 10, 50, 50, 0, false }, { 80, 10, 100, 20, 30, true }, { 80, 40, 100, 50, 30, true }, { 10, 90, 20, 100, 0, false },
			{ 60, 0, 70, 10, 0, false }, { 0, 60, 10, 70, 30, true } }, { 1, 0, 0, 0, 0, 0 });
		// east: 0 unseeded top across the whole window at z 12..18 (meets own 1, reaches its own east side); 1 seeded ground meeting own 2 in plan, 20 u under it
		windows[{ 1, 0 }] = make(W, 0, { { 0, 12, 100, 18, 31, true }, { 0, 40, 30, 50, 10, false } }, { 0, 1 });
		// two east: seeded ground meeting that top's end within the step
		windows[{ 2, 0 }] = make(2 * W, 0, { { 0, 0, 40, 40, 28, false } }, { 1 });
		// west: an unseeded top meeting own 5, touching nothing else
		windows[{ -1, 0 }] = make(-W, 0, { { 60, 62, 100, 68, 30, true } }, { 0 });
		for (auto& [at, w] : windows)
			w.cull = { &w.mesh, &w.seeded, nullptr, at.first * W, at.second * W, at.first * W + W, at.second * W + W };
		int fetched = 0;
		const knav::ground::CullFetch fetch = [&](int dx, int dz, knav::ground::CullWindow& out) -> int
		{
			++fetched;
			if (dz > 0)
				return 0; // the world ends south of the own window
			if (dz < 0)
				return 2; // north is not known
			const auto found = windows.find({ dx, dz });
			if (found == windows.end())
				return 0;
			out = found->second.cull;
			return 1;
		};
		Window own = windows[{ 0, 0 }];
		std::vector<std::uint8_t> seeded = own.seeded;
		const knav::ground::CullStats stats = knav::ground::cullUnseeded(own.mesh, seeded, windows[{ 0, 0 }].cull, fetch);
		std::cout << "cull: " << stats.faces << " faces dropped (tops " << stats.topArea << " u2, ground " << stats.groundArea << " u2), " << stats.windows << " windows read, "
			<< stats.capped << " undecided, " << fetched << " fetches\n";
		// kept: 0 (seeded), 1 (chain of two), 4 (undecided); dropped: 2 (20 u step), 3 (world edge), 5 (chain ends unseeded)
		test::require(own.mesh.faces.size() == 3, "three faces stay");
		test::require(stats.faces == 3, "three faces are dropped");
		test::require(stats.topArea == 200.0 + 100.0, "the tops dropped: the stepped one and the dead-end one");
		test::require(stats.groundArea == 100.0, "the ground island at the world's edge is dropped");
		test::require(stats.capped == 1, "the component leading into an unknown window is kept undecided");
		test::require(seeded == std::vector<std::uint8_t>({ 1, 1, 1 }), "every face left is marked as reaching a seed");
		test::require(own.mesh.vertices[own.mesh.edges[own.mesh.faces[1].startEdge].a][0] == 80.0 && own.mesh.faces[1].top, "the chained top stays");
		test::require(!own.mesh.faces[2].top && own.mesh.vertices[own.mesh.edges[own.mesh.faces[2].startEdge].a][0] == 60.0, "the undecided ground stays");

		// The window cap: with no window allowed beside the own one, every unseeded component that reaches a side is undecided and kept.
		Window capped = windows[{ 0, 0 }];
		seeded = capped.seeded;
		const knav::ground::CullStats none = knav::ground::cullUnseeded(capped.mesh, seeded, windows[{ 0, 0 }].cull, fetch, 0);
		test::require(none.faces == 0 && none.capped == 5 && capped.mesh.faces.size() == 6, "at the cap nothing that reaches a side is dropped");
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
	std::cout << "knav_cull ok\n";
	return 0;
}
