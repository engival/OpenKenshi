// kenshi-k16.6.863: the client cage_putin_check case B on the sim: select the Wanderer, lift the KO'd Sleeper (order 60 action 8), then the put-in (action 9) on the Heft shop cage key; the Sleeper ends in the cage.

#include "ksim/net/simlink.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/world/interact.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "scenario_rig.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;
namespace ks = ksim::simlink;

template <typename T>
T at(const std::vector<std::uint8_t>& b, std::size_t pos)
{
	T v;
	std::memcpy(&v, b.data() + pos, sizeof(T));
	return v;
}

struct End
{
	std::uint64_t who = 0;
	std::uint64_t target = 0;
	std::uint8_t action = 0;
	std::uint8_t result = 0;
};

struct Wire
{
	Simulation& sim;
	std::unique_ptr<ks::Session> session;
	std::uint32_t seq = 0;
	std::vector<End> ends;
	std::map<std::uint32_t, std::string> replies;

	Wire(Simulation& s, ks::ServerContext& context)
		: sim(s)
	{
		session = std::make_unique<ks::Session>(sim, context);
		std::vector<std::uint8_t> bytes;
		ks::BinaryWriter w(bytes);
		session->begin(w);
		std::vector<std::uint8_t> hello;
		ks::BinaryWriter h(hello);
		h.begin(ks::kHello);
		h.u32("magic", ks::kMagic);
		h.u16("protocol", ks::kProtocol);
		h.u8("role", 0);
		h.u64("dataHash", context.dataHash);
		h.str("name", "test");
		h.end();
		test::require(session->onFrame(ks::kHello, hello.data() + 6, hello.size() - 6, w), "hello refused");
		session->sendTick(w, true);
		parse(bytes);
	}

	void parse(const std::vector<std::uint8_t>& bytes)
	{
		for (std::size_t p = 0; p < bytes.size();)
		{
			const std::uint32_t len = at<std::uint32_t>(bytes, p);
			const std::uint16_t type = at<std::uint16_t>(bytes, p + 4);
			const std::vector<std::uint8_t> body(bytes.begin() + static_cast<long>(p) + 6, bytes.begin() + static_cast<long>(p) + 4 + len);
			p += 4 + len;
			if (type != ks::kEvent)
				continue;
			const std::uint16_t kind = at<std::uint16_t>(body, 8);
			if (kind == 9)
				replies[at<std::uint32_t>(body, 10)] = "";
			else if (kind == 10)
				replies[at<std::uint32_t>(body, 10)] = session->strings().text(at<std::uint32_t>(body, 14));
			else if (kind == 13)
				ends.push_back({at<std::uint64_t>(body, 10), at<std::uint64_t>(body, 18), body[26], body[27]});
		}
	}

	// Order 1 (move), flags 0: an ordinary order (clears the queue), so a later queue=1 order waits behind it.
	void moveTo(std::uint64_t who, double x, double z)
	{
		std::vector<std::uint8_t> frame;
		ks::BinaryWriter w(frame);
		w.begin(ks::kOrder);
		w.u32("clientSeq", ++seq);
		w.u16("kind", 1);
		w.u16("n", 1);
		w.u64("id", who);
		w.f32("x", static_cast<float>(x));
		w.f32("z", static_cast<float>(z));
		w.f32("y", 0.0f);
		w.u8("flags", 0);
		w.end();
		std::vector<std::uint8_t> out;
		ks::BinaryWriter reply(out);
		test::require(session->onFrame(ks::kOrder, frame.data() + 6, frame.size() - 6, reply), "a move order kicked the client");
		parse(out);
	}

	void run(int ticks)
	{
		for (int i = 0; i < ticks; ++i)
		{
			sim.tick();
			std::vector<std::uint8_t> bytes;
			ks::BinaryWriter w(bytes);
			session->sendTick(w, false);
			parse(bytes);
		}
	}

	// Order 60 (interact): the reply's reason, "" when applied.
	std::string interact(std::uint64_t who, std::uint64_t target, std::uint8_t action, std::uint8_t queue = 0)
	{
		std::vector<std::uint8_t> frame;
		ks::BinaryWriter w(frame);
		w.begin(ks::kOrder);
		w.u32("clientSeq", ++seq);
		w.u16("kind", 60);
		w.u16("n", 1);
		w.u64("id", who);
		w.u64("target", target);
		w.u8("action", action);
		w.u8("queue", queue);
		w.end();
		std::vector<std::uint8_t> out;
		ks::BinaryWriter reply(out);
		test::require(session->onFrame(ks::kOrder, frame.data() + 6, frame.size() - 6, reply), "an order kicked the client");
		parse(out);
		const std::uint32_t mine = seq;
		run(2);
		test::require(replies.count(mine) == 1, "an order got no answer");
		return replies[mine];
	}
};

}

int main(int argc, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/cage_shop.kscen"));
		const std::string world = argc > 1 ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_cage_putin_shop: SKIPPED: needs the world navmesh bake with the Heft region (pass its directory)\n";
			return 77;
		}
		scenario_rig::Rig rig(file, world);
		Simulation& sim = rig.sim;
		rig.context.dataHash = 0;
		sim.newWorld();
		sim.run(1);
		const scenario::Placed placed = scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 3);
		const std::uint64_t wanderer = placed.idOf.at(1);
		const std::uint64_t sleeper = placed.idOf.at(7);
		const auto fighter = [&](std::uint64_t id) -> state::Fighter& { return *const_cast<CombatArena*>(sim.combat())->find(id); };
		Wire wire(sim, rig.context);
		wire.run(2);
		const auto show = [&](const char* what)
		{
			const state::Fighter& s = fighter(sleeper);
			std::cout << what << ": sleeper at " << s.x << "," << s.z << " cage " << s.cageBuilding << " carriedBy " << s.carriedBy << " building " << s.building << "\n";
		};
		const std::string lift = wire.interact(wanderer, sleeper, 8);
		std::cout << "lift reply '" << lift << "'\n";
		test::require(lift.empty(), "the lift order was refused: " + lift);
		// The client's right click comes ~0.9 s after the lift order, as likely mid-lift as after it.
		const int delay = std::getenv("PUTIN_DELAY") != nullptr ? std::atoi(std::getenv("PUTIN_DELAY")) : -1;
		for (int i = 0; i < (delay >= 0 ? delay : 1500) && (delay >= 0 || fighter(wanderer).carrying != sleeper); ++i)
			wire.run(1);
		show("after lift");
		std::cout << "carrying " << fighter(wanderer).carrying << " at wanderer " << fighter(wanderer).x << "," << fighter(wanderer).z << "\n";
		test::require(delay >= 0 || fighter(wanderer).carrying == sleeper, "the lift never attached the body (cancelled?)");
		constexpr std::uint64_t kHeftCage = 3893074017808827376ull;
		const std::string put = wire.interact(wanderer, kHeftCage, 9);
		std::cout << "put-in reply '" << put << "'\n";
		test::require(put.empty(), "the put-in was refused: " + put);
		for (int i = 0; i < 1800 && fighter(sleeper).cageBuilding != kHeftCage; ++i)
			wire.run(1);
		show("after put-in");
		test::require(fighter(sleeper).cageBuilding == kHeftCage && fighter(wanderer).carrying == 0, "the Sleeper is not in the shop cage");
		std::cout << "ksim_cage_putin_shop: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_cage_putin_shop: " << e.what() << "\n";
		return 1;
	}
}
