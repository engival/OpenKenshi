// kworld_interior_volumes: kworld::interiorMaskVolumes takes the interior mask's drawn mesh as the volume (kenshi-k16.7.596): inside by the winding number,
// a crack or a notch (non-convex) handled, a triangle cut by it; the collision-shape fallback keeps its non-convex skip. Synthetic shapes, no game data.
#include "kworld/collision.hpp"
#include "test_util.hpp"

#include <cmath>
#include <iostream>
#include <string>

namespace {

// a mesh shape (half 0): an axis box lo..hi as 12 triangles
kworld::WorldShape box(std::array<float, 3> lo, std::array<float, 3> hi)
{
	kworld::WorldShape s;
	for (int c = 0; c < 8; ++c)
		s.vertices.insert(s.vertices.end(), { c & 1 ? hi[0] : lo[0], c & 2 ? hi[1] : lo[1], c & 4 ? hi[2] : lo[2] });
	s.indices = { 0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6, 0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3 };
	return s;
}

void append(kworld::WorldShape& to, const kworld::WorldShape& from)
{
	const std::uint32_t base = static_cast<std::uint32_t>(to.vertices.size() / 3);
	to.vertices.insert(to.vertices.end(), from.vertices.begin(), from.vertices.end());
	for (std::uint32_t i : from.indices)
		to.indices.push_back(base + i);
}

} // namespace

int main()
{
	try
	{
		// an L as a mesh: two boxes (an arm along x, one along z), a notch of air between them
		kworld::WorldShape ell = box({ 0, 0, 0 }, { 20, 5, 4 });
		append(ell, box({ 0, 0, 4 }, { 4, 5, 20 }));
		test::require(kworld::meshShapeNonConvexity(ell) > kworld::kMaxMaskNonConvexity, "the L is non-convex");
		const std::vector<kworld::WorldShape> mesh{ ell };
		const kworld::InteriorMaskVolumes volumes = kworld::interiorMaskVolumes({}, &mesh);
		test::require(volumes.meshes.size() == 1 && volumes.parts.empty(), "a mesh makes a mesh volume");
		test::require(kworld::insideInteriorMask(volumes, { 10, 2, 2 }), "the x arm is inside");
		test::require(kworld::insideInteriorMask(volumes, { 2, 2, 12 }), "the z arm is inside");
		test::require(!kworld::insideInteriorMask(volumes, { 12, 2, 12 }), "the notch of the L (air) is not inside, where its hull would hold it");
		test::require(!kworld::insideInteriorMask(volumes, { 10, 9, 2 }), "over the roof is not inside");
		test::require(kworld::insideInteriorMask(volumes, { 10, 2, 2 }, 1.0) && !kworld::insideInteriorMask(volumes, { 10, 4.5, 2 }, 1.0), "a margin asks for depth");
		// a crack: one triangle of the roof missing: a point under it is still inside by the winding number
		kworld::WorldShape cracked = box({ 0, 0, 0 }, { 10, 5, 10 });
		cracked.indices.resize(cracked.indices.size() - 6);	// the last two triangles (the +x face)
		const std::vector<kworld::WorldShape> crackedList{ cracked };
		test::require(kworld::insideInteriorMask(kworld::interiorMaskVolumes({}, &crackedList), { 5, 2.5, 5 }), "a cracked mesh still holds its middle");
		// a triangle cut by the mesh: half in the x arm (x 0..20, z 0..4): a flat triangle at y 2, z -4..2 over x 5..9
		std::vector<std::array<double, 3>> outside;
		const bool entered = kworld::cutTriangleOutsideInteriorMask(volumes, { { { 5, 2, -4 }, { 9, 2, -4 }, { 5, 2, 2 } } }, outside);
		test::require(entered && !outside.empty(), "a triangle straddling the wall is cut");
		double area = 0;
		for (std::size_t t = 0; t + 2 < outside.size(); t += 3)
		{
			const auto& a = outside[t];
			const auto& b = outside[t + 1];
			const auto& c = outside[t + 2];
			area += std::abs((b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2])) / 2;
			test::require(!kworld::insideInteriorMask(volumes, { (a[0] + b[0] + c[0]) / 3, 2, (a[2] + b[2] + c[2]) / 3 }), "a kept piece lies outside");
		}
		test::require(area > 9.5 && area < 11.5, "the kept part of the triangle is the outside part, 12 less the 1.33 inside, within the quarter grid: " + std::to_string(area));
		std::vector<std::array<double, 3>> none;
		test::require(!kworld::cutTriangleOutsideInteriorMask(volumes, { { { 30, 2, 30 }, { 32, 2, 30 }, { 30, 2, 32 } } }, none) && none.empty(), "a triangle far away is not entered");
		// no mesh: the mask's collision shapes, a non-convex mesh shape is no part and a box-kind stays
		const kworld::InteriorMaskVolumes fallback = kworld::interiorMaskVolumes({ box({ 0, 0, 0 }, { 10, 5, 10 }), ell });
		test::require(fallback.meshes.empty() && fallback.parts.size() == 1, "without a mesh the non-convex collision shape is no part");
		test::require(kworld::insideInteriorMask(fallback, { 5, 2, 5 }), "the fallback box holds its middle");
		kworld::WorldShape boxed = ell;
		boxed.half = { 1, 1, 1 };
		test::require(kworld::interiorMaskVolumes({ boxed }).parts.size() == 1, "a box-kind mask shape (half set) stays a part");
		std::cout << "kworld_interior_volumes: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "kworld_interior_volumes: FAILED: " << e.what() << "\n";
		return 1;
	}
}
