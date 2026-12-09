#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace kwall
{

// One collision shape of a PhysX .xml file as triangles, in the file's own frame folded to Ogre axes ((x, y, z) -> (x, z, -y):
// the files are z-up). Boxes, capsules and spheres are tessellated; convex hulls and triangle meshes come from their cooked data.
struct ColShape
{
	std::string name;			// actor name and shape type ("wall convex")
	std::vector<float> pos;		// 3 per vertex
	std::vector<uint32_t> idx;	// triangle list
};

// Appends the file's shapes. planes = the infinite planes skipped. False with err filled in on a missing or malformed file.
bool colxml_load(const std::string& path, std::vector<ColShape>& shapes, int& planes, std::string& err);

}	// namespace kwall
