// The one use-node pick of every object kind (kenshi-k16.6.918, audit kenshi-k16.6.910 gaps 2 + 5): nearest the character, blocked nodes
// skipped, position and facing from the node. A two-node piece with a character on each side picks the near node; the facing is node.q x forward.

#include "ksim/ai/routines.hpp"

#include "test_util.hpp"

#include <cmath>
#include <cstdio>

using namespace ksim::routines;

int main()
{
	try
	{
		const std::vector<BedNode> nodes{{-11.0, 0.0, 0.0, 1.0, 0.0}, {11.0, 0.0, 0.0, -1.0, 0.0}};
		test::require(pickUseNode(nodes, -20.0, 3.0).index == 0, "a character on the left takes the left node");
		test::require(pickUseNode(nodes, 20.0, -3.0).index == 1, "a character on the right takes the right node");
		const UsePick right = pickUseNode(nodes, 9.0, 0.0);
		test::require(right.index == 1 && right.node.faceX == -1.0, "the pick returns the node's position and facing");
		const std::vector<bool> leftBlocked{true, false};
		test::require(pickUseNode(nodes, -20.0, 0.0, &leftBlocked).index == 1, "a blocked node is skipped");
		const std::vector<bool> all{true, true};
		test::require(pickUseNode(nodes, 20.0, 0.0, &all).index == 0, "all blocked: node 0");
		test::require(pickUseNode({}, 0.0, 0.0).index == kNoNode, "no nodes: no pick");
		// useNodeFrames' facing is node.q x forward in the placement's frame: a placement turned 90 deg about Y faces +Z toward +X.
		const double h = std::sqrt(0.5);
		const std::array<double, 4> turned{h, 0.0, h, 0.0};
		const std::array<double, 3> ahead = rotate(turned, {0.0, 0.0, 1.0});
		test::require(std::fabs(ahead[0] - 1.0) < 1e-9 && std::fabs(ahead[2]) < 1e-9, "a quarter turn about Y takes +Z to +X");
		std::puts("ksim_use_node_pick ok");
		return 0;
	} catch (const std::exception& e) {
		std::fprintf(stderr, "ksim_use_node_pick: %s\n", e.what());
		return 1;
	}
}
