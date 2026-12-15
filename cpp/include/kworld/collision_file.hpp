#pragma once

// Collision files as the game ships them (docs/formats/COLLISION_FORMAT.md): the shapes of one NXUSTREAM2 XML file, or
// the triangles of a drawn Ogre mesh, before any placement or classification. Part of korig, the original-data readers;
// what our bake makes of them is collision.hpp (kworld).

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace kworld {

// One shape of a collision file, actor and shape poses applied, in Ogre y-up
// axes (the z-up fold (x, y, z) -> (x, z, -y) is done), before placement.
struct CollisionShape
{
	// Boxes, capsules, spheres and convex hulls: a closed solid. Triangle
	// meshes are surfaces (their winding is whatever the cooker wrote).
	bool closed = false;
	std::vector<float> vertices; // xyz triples
	std::vector<std::uint32_t> indices; // triangle triples, outward = CCW
	// The shape's frame, folded: R = actor globalPose * shape localPose; axes holds R's columns
	// (the shape's local x, y, z) at unit length. actor is the actor's origin. half: a box's half
	// extents along those axes (0 for other kinds).
	std::array<float, 9> axes{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	std::array<float, 3> actor{};
	std::array<float, 3> half{};
};

struct CollisionModel
{
	std::vector<CollisionShape> shapes;
	std::size_t planes = 0; // infinite ground planes: skipped
};

// Parses an NXUSTREAM2 XML collision file. Throws Error when the text is
// not a collision collection or a cooked blob does not decode.
CollisionModel parseCollisionXml(std::string_view text);

// The triangles of an Ogre binary .mesh (a drawn mesh) as one open shape, every triangle-list submesh together. Throws Error when the
// bytes are not a mesh or hold no triangles. For a map feature with no collision file (the solid features list).
CollisionModel parseOgreMeshShell(std::string_view bytes);

} // namespace kworld
