// kenshi-m80i: a character on the shut leaf of Heft's Defensive Gate IV (the leaf locked on it, the crew present), ordered to a point 36 u west /
// 35 u north of it: it steps off the side of the leaf and walks to the target, never along the leaf strip and out the long way round. (The client's
// Occupant stood 6.5 u east of the leaf, on the inside ground: the shut leaf is between it and the target, so its long way round is the route.)
#include "ksim/core/simulation.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/world/interact.hpp"

#include "scenario_rig.hpp"
#include "sim_access.hpp"
#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>

using namespace ksim;
namespace ks = ksim::simlink;

int main(int argc, char** argv)
{
	try
	{
		const scenario::File file = scenario::parseFile(ksim::dev::srcPath("../scenarios/gate_heft_occupant.kscen"));
		const std::string world = argc > 1 ? argv[1] : "";
		if (world.empty() || !scenario_rig::hasRegion(file, world))
		{
			std::cout << "ksim_gate_walkoff: SKIPPED: needs the world navmesh bake with the Heft region (pass its directory)\n";
			return 77;
		}
		const bool trace = std::getenv("KSIM_WALKOFF_TRACE") != nullptr;
		const double gx = 67190.1, gz = -72206.6, tx = 67154.0, tz = -72171.0;
		scenario_rig::Rig rig(file, world);
		Simulation& sim = rig.sim;
		sim.newWorld();
		sim.run(1);
		scenario::apply(sim, *rig.gameData, *rig.combatData, rig.context, file, 3);
		sim.run(40);
		std::uint64_t door = 0;
		double best = 1e18;
		ecsOf(sim).each([&](const state::Id& id, const state::Door& d)
		{
			const double dist = std::hypot(d.x - gx, d.z - gz);
			if (dist < best) { best = dist; door = id.value; }
		});
		test::require(door != 0 && best < 100.0, "no door at the gateway");
		std::vector<std::uint64_t> players;
		ecsOf(sim).each([&](const state::Id& id, const state::Fighter& f) { if (f.playerControlled) players.push_back(id.value); });
		std::sort(players.begin(), players.end());
		test::require(players.size() == 2, "expected the Wanderer and the Occupant");
		const std::uint64_t wanderer = players[0], occupant = players[1];
		ks::Session session(sim, rig.context);
		std::vector<std::uint8_t> bytes;
		ks::BinaryWriter w(bytes);
		session.begin(w);
		std::vector<std::uint8_t> hello;
		ks::BinaryWriter h(hello);
		h.begin(ks::kHello);
		h.u32("magic", ks::kMagic);
		h.u16("protocol", ks::kProtocol);
		h.u8("role", 0);
		h.u64("dataHash", rig.context.dataHash);
		h.str("name", "test");
		h.end();
		test::require(session.onFrame(ks::kHello, hello.data() + 6, hello.size() - 6, w), "hello refused");
		session.sendTick(w, true);
		std::uint32_t seq = 1;
		const auto send = [&](std::uint16_t kind, const std::function<void(ks::BinaryWriter&)>& body)
		{
			std::vector<std::uint8_t> fr;
			ks::BinaryWriter fw(fr);
			fw.begin(ks::kOrder);
			fw.u32("clientSeq", seq++);
			fw.u16("kind", kind);
			body(fw);
			fw.end();
			std::vector<std::uint8_t> ro;
			ks::BinaryWriter rw(ro);
			test::require(session.onFrame(ks::kOrder, fr.data() + 6, fr.size() - 6, rw), "an order kicked the client");
		};
		// The Occupant stands in the gateway; the Wanderer closes the gate.
		state::Fighter* occ = fighterOf(sim, occupant);
		occ->x = gx;
		occ->z = gz;
		occ->y = 1279.0;
		send(60, [&](ks::BinaryWriter& f) { f.u16("n", 1); f.u64("id", wanderer); f.u64("target", door); f.u8("action", static_cast<std::uint8_t>(InteractAction::Close)); f.u8("queue", 0); });
		const auto doorState = [&]
		{
			int s = -1;
			ecsOf(sim).each([&](const state::Id& id, const state::Door& d) { if (id.value == door) s = d.state; });
			return s;
		};
		int t = 0;
		for (; t < 2400 && doorState() != 2; ++t)
			sim.tick();
		std::cout << "door " << door << " state " << doorState() << " after " << t << " ticks\n";
		test::require(doorState() == 2, "the gate never shut and locked");
		sim.run(20);
		send(1, [&](ks::BinaryWriter& f) { f.u16("n", 1); f.u64("id", occupant); f.f32("x", float(tx)); f.f32("z", float(tz)); f.f32("y", 1262.0f); f.u8("flags", ks::kMoveYValid); });
		const state::Fighter* o = sim.combat()->find(occupant);
		if (trace)
			ecsOf(sim).each([&](const state::Id& id, const state::Door& d)
			{
				if (std::hypot(d.x - 67175.0, d.z + 72160.0) < 150.0)
					std::cout << "door " << id.value << " at " << d.x << "," << d.z << " state " << int(d.state) << "\n";
			});
		const double start = std::hypot(o->x - tx, o->z - tz);
		double worst = start;
		for (int i = 0; i < 120; ++i)
		{
			sim.tick();
			const double d = std::hypot(o->x - tx, o->z - tz);
			worst = std::max(worst, d);
			if (trace && i % 10 == 0)
				std::cout << "t " << i << " pos " << o->x << "," << o->z << " dist " << d << " door " << doorState() << " route " << o->route.size() << " next " << o->routeNext << "\n";
		}
		const double after2s = std::hypot(o->x - tx, o->z - tz);
		std::cout << "start " << start << " u from the target, after 2 s " << after2s << ", worst " << worst << "\n";
		test::require(worst < start + 10.0, "the occupant walked away from its target (worst " + std::to_string(worst) + " u from it, start " + std::to_string(start) + ")");
		test::require(after2s < start, "the occupant is no closer to its target after 2 s");
		std::cout << "ksim_gate_walkoff: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_gate_walkoff: FAILED: " << e.what() << "\n";
		return 1;
	}
}
