// kenshi-k16.6.794 (rwh.217): a player's OPEN_DOOR / CLOSE_DOOR order is within reach at 45 u (gate leaf) / 25 u (house door) to the leaf
// pivot while walking, doubled when stopped, |dy| < 130; a lock order and a non-player never use it. Pure rule, no world.
#include "ksim/world/interact.hpp"

#include "test_util.hpp"

using namespace ksim;

int main()
{
	const auto close = static_cast<std::uint8_t>(InteractAction::Close);
	const auto open = static_cast<std::uint8_t>(InteractAction::Open);
	InteractTarget gate;
	gate.kind = InteractKind::Door;
	gate.pivotReach = 45.0;
	InteractTarget house = gate;
	house.pivotReach = 25.0;
	state::Fighter who;
	who.playerControlled = true;
	// Stopped: doubled.
	who.x = 89.0;
	test::require(doorOrderArrived(gate, who, close, 0), "gate: 89 u stopped is in reach (90)");
	who.x = 91.0;
	test::require(!doorOrderArrived(gate, who, close, 0), "gate: 91 u stopped is out");
	who.x = 49.0;
	test::require(doorOrderArrived(house, who, open, 0), "house: 49 u stopped is in reach (50)");
	who.x = 51.0;
	test::require(!doorOrderArrived(house, who, open, 0), "house: 51 u stopped is out");
	// Walking: the tight radius.
	who.route.push_back({0.0, 0.0, 500.0});
	who.routeNext = 0;
	test::require(who.walking(), "route set walks");
	who.x = 44.0;
	test::require(doorOrderArrived(gate, who, close, 0), "gate: 44 u walking is in reach (45)");
	who.x = 46.0;
	test::require(!doorOrderArrived(gate, who, close, 0), "gate: 46 u walking is out");
	who.x = 24.0;
	test::require(doorOrderArrived(house, who, close, 0), "house: 24 u walking is in reach (25)");
	who.x = 26.0;
	test::require(!doorOrderArrived(house, who, close, 0), "house: 26 u walking is out");
	// Vertical.
	who.route.clear();
	who.x = 10.0;
	who.y = 129.0;
	test::require(doorOrderArrived(gate, who, close, 0), "dy 129 is in");
	who.y = 131.0;
	test::require(!doorOrderArrived(gate, who, close, 0), "dy 131 is out");
	// No-walk case: already inside, and the rule never applies to a lock, an unrelated action or a non-player.
	who.y = 0.0;
	test::require(doorOrderArrived(gate, who, close, 0), "standing 10 u from a gate leaf closes at once");
	test::require(!doorOrderArrived(gate, who, close, kInteractFlagLock), "a lock order is not covered");
	test::require(!doorOrderArrived(gate, who, static_cast<std::uint8_t>(InteractAction::Unlock), 0), "unlock is not covered");
	who.playerControlled = false;
	test::require(!doorOrderArrived(gate, who, close, 0), "an NPC is not covered");
	return 0;
}
