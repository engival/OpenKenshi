// The crafting bench over SIMLINK (docs/formats/SIMLINK.md CRAFTING, frame 71, orders 100-103 and order 63 at a bench; kenshi-k16.6.961, approved on
// kenshi-82iy4): through an in-process Session (no socket), the frame decoded by hand from the layout in SIMLINK.md. A full-set replace (a second bench
// joins, a dismantled one drops out), the craftable list only when it is new, each order with its answer, the queue_full refusal, and a put into the
// input / a take out of the output with order 63. argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "ksim/nav/navigator.hpp"
#include "ksim/economy/crafting.hpp"
#include "ksim/economy/recipes.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"

#include <cstring>
#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;
namespace ks = ksim::simlink;

struct Cursor
{
	const std::vector<std::uint8_t>& p;
	std::size_t at = 0;
	template <typename T>
	T get()
	{
		test::require(at + sizeof(T) <= p.size(), "frame overrun");
		T v;
		std::memcpy(&v, &p[at], sizeof(T));
		at += sizeof(T);
		return v;
	}
};

// CRAFTING (type 71), decoded from the layout in SIMLINK.md.
struct Wire71
{
	struct Input
	{
		std::string item;
		std::uint16_t held = 0;
		float partial = 0, units = 0;
	};
	struct Entry
	{
		std::uint32_t uid = 0;
		std::string recipe, grade;
		float progress = 0, hours = 0;
		std::uint8_t flags = 0;
	};
	struct Bench
	{
		std::uint64_t building = 0, op = 0;
		std::uint8_t prodState = 0, repeat = 0, flags = 0;
		float skill = 0, rate = 0;
		std::vector<Input> inputs;
		std::string outItem;
		std::uint16_t outCount = 0;
		std::vector<Entry> queue;
		std::uint32_t version = 0, craftVersion = 0;
		std::vector<std::pair<std::string, std::string>> craftable;
	};
	std::uint64_t tick = 0;
	std::vector<Bench> benches;
	const Bench* find(std::uint64_t building) const
	{
		for (const Bench& b : benches)
			if (b.building == building)
				return &b;
		return nullptr;
	}
};

struct Client
{
	Simulation& sim;
	std::unique_ptr<ks::Session> session;
	std::vector<Wire71> frames;
	std::map<std::uint32_t, std::string> replies;
	std::uint32_t seq = 0;

	Client(Simulation& s, ks::ServerContext& context)
		: sim(s)
		, session(std::make_unique<ks::Session>(s, context))
	{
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
		for (std::size_t at = 0; at < bytes.size();)
		{
			std::uint32_t len = 0;
			std::uint16_t type = 0;
			std::memcpy(&len, &bytes[at], 4);
			std::memcpy(&type, &bytes[at + 4], 2);
			const std::vector<std::uint8_t> payload(bytes.begin() + static_cast<std::ptrdiff_t>(at + 6), bytes.begin() + static_cast<std::ptrdiff_t>(at + 4 + len));
			at += 4 + len;
			Cursor c{payload};
			if (type == ks::kEvent)
			{
				c.at = 8;
				const std::uint16_t kind = c.get<std::uint16_t>();
				if (kind != 9 && kind != 10)
					continue;
				const std::uint32_t clientSeq = c.get<std::uint32_t>();
				if (kind == 9)
					replies[clientSeq] = "";
				else if (kind == 10)
					replies[clientSeq] = session->strings().text(c.get<std::uint32_t>());
				continue;
			}
			if (type != ks::kCrafting)
				continue;
			Wire71 w;
			w.tick = c.get<std::uint64_t>();
			const std::uint16_t n = c.get<std::uint16_t>();
			for (std::uint16_t i = 0; i < n; ++i)
			{
				Wire71::Bench b;
				b.building = c.get<std::uint64_t>();
				b.prodState = c.get<std::uint8_t>();
				b.repeat = c.get<std::uint8_t>();
				b.op = c.get<std::uint64_t>();
				b.skill = c.get<float>();
				b.rate = c.get<float>();
				for (std::uint8_t k = c.get<std::uint8_t>(); k > 0; --k)
				{
					Wire71::Input in;
					in.item = session->strings().text(c.get<std::uint32_t>());
					in.held = c.get<std::uint16_t>();
					in.partial = c.get<float>();
					in.units = c.get<float>();
					b.inputs.push_back(std::move(in));
				}
				b.outItem = session->strings().text(c.get<std::uint32_t>());
				b.outCount = c.get<std::uint16_t>();
				for (std::uint16_t k = c.get<std::uint16_t>(); k > 0; --k)
				{
					Wire71::Entry e;
					e.uid = c.get<std::uint32_t>();
					e.recipe = session->strings().text(c.get<std::uint32_t>());
					e.grade = session->strings().text(c.get<std::uint32_t>());
					e.progress = c.get<float>();
					e.hours = c.get<float>();
					e.flags = c.get<std::uint8_t>();
					b.queue.push_back(std::move(e));
				}
				b.version = c.get<std::uint32_t>();
				b.craftVersion = c.get<std::uint32_t>();
				b.flags = c.get<std::uint8_t>();
				if ((b.flags & 1) != 0)
				{
					for (std::uint16_t k = c.get<std::uint16_t>(); k > 0; --k)
					{
						const std::string recipe = session->strings().text(c.get<std::uint32_t>());
						b.craftable.emplace_back(recipe, session->strings().text(c.get<std::uint32_t>()));
					}
				}
				w.benches.push_back(std::move(b));
			}
			test::require(c.at == payload.size(), "CRAFTING has trailing bytes");
			frames.push_back(std::move(w));
		}
	}

	// `ticks` sim ticks (20 = one sim-second); the CRAFTING frames sent meanwhile land in `frames`.
	void run(int ticks)
	{
		for (int i = 0; i < ticks; ++i)
		{
			sim.run(1);
			std::vector<std::uint8_t> bytes;
			ks::BinaryWriter w(bytes);
			session->sendTick(w, false);
			parse(bytes);
		}
	}

	std::string order(std::uint16_t kind, const std::function<void(ks::BinaryWriter&)>& body)
	{
		std::vector<std::uint8_t> frame;
		ks::BinaryWriter w(frame);
		w.begin(ks::kOrder);
		w.u32("clientSeq", ++seq);
		w.u16("kind", kind);
		body(w);
		w.end();
		std::vector<std::uint8_t> out;
		ks::BinaryWriter reply(out);
		test::require(session->onFrame(ks::kOrder, frame.data() + 6, frame.size() - 6, reply), "an order kicked the client");
		parse(out);
		const std::uint32_t mine = seq;
		run(2);
		test::require(replies.count(mine) == 1, "order " + std::to_string(kind) + " got no answer");
		return replies[mine];
	}
	std::string queue(std::uint64_t building, const std::string& recipe, const std::string& grade, std::uint16_t count)
	{
		return order(100, [&](ks::BinaryWriter& w) { w.u64("building", building); w.str("recipe", recipe); w.str("grade", grade); w.u16("count", count); });
	}
	std::string unqueue(std::uint64_t building, std::uint32_t uid)
	{
		return order(101, [&](ks::BinaryWriter& w) { w.u64("building", building); w.u32("uid", uid); });
	}
	std::string move(std::uint64_t building, std::uint32_t uid, std::uint16_t index)
	{
		return order(102, [&](ks::BinaryWriter& w) { w.u64("building", building); w.u32("uid", uid); w.u16("index", index); });
	}
	std::string repeat(std::uint64_t building, std::uint8_t on)
	{
		return order(103, [&](ks::BinaryWriter& w) { w.u64("building", building); w.u8("on", on); });
	}
	std::string transfer(std::uint64_t who, std::uint64_t building, const std::string& item, std::uint16_t count, std::uint8_t take)
	{
		return order(63, [&](ks::BinaryWriter& w) { w.u64("id", who); w.u64("container", building); w.str("item", item); w.u16("count", count); w.u8("take", take); });
	}
};

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_crafting_wire HUB.knav");
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);
		SpawnOptions spawn;
		spawn.seed = 7;
		Simulation sim = Simulation::newGame(KENSHI_DATA, order, spawn);
		ks::ServerContext context;
		context.gameData = gd;
		context.dataHash = ks::dataHash(order);
		CombatSettings settings;
		settings.substeps = 2;
		sim.enableCombat(data, settings);
		sim.enableNavigation(nav);
		ks::spawnSquad(sim, *gd, *data, context);
		sim.run(5);

		flecs::world& ecs = const_cast<flecs::world&>(sim.world().ecs());
		std::uint64_t faction = 0;
		ecs.each([&](flecs::entity entity, const state::PlayerFaction&)
		{
			faction = entity.get<state::Id>()->value;
			state::PlayerFaction value = *entity.get<state::PlayerFaction>();
			for (const kdata::Record* record : gd->byType(kworld::itemTypeByName("RESEARCH")))
				if (!record->boolOr("REMOVED", false))
					value.research.push_back(record->stringID);
			entity.set<state::PlayerFaction>(std::move(value));
		});
		test::require(faction != 0, "a player faction");
		const std::uint64_t who = sim.playerSquads().squads.at(0).members.at(0);
		const state::Fighter& me = *sim.combat()->find(who);

		// A bench record whose cheapest item recipe has an ingredient.
		const kdata::Record* building = nullptr;
		recipes::Craftable what;
		double bestHours = 1e9;
		const double k = crafting::productionSpeedK(*gd);
		for (const kdata::Record* candidate : gd->byType(kworld::itemTypeByName("BUILDING")))
		{
			const kdata::Record* f = crafting::benchFunctionality(*gd, *candidate);
			if (f == nullptr || candidate->boolOr("REMOVED", false))
				continue;
			for (const recipes::Craftable& c : recipes::craftable(*gd, *f, sim.researchState()))
			{
				const state::CraftEntry entry{1, crafting::kItem, c.sid, c.grade, 0.0};
				const double hours = crafting::workHours(*gd, entry, k);
				if (c.kind == research::Kind::Item && hours > 0.0 && hours < bestHours && !crafting::slotsOf(*gd, *f, entry).empty())
				{
					building = candidate;
					what = c;
					bestHours = hours;
				}
			}
		}
		test::require(building != nullptr, "the data has no bench with an item recipe");
		const auto place = [&]() -> std::uint64_t
		{
			state::PlayerBuilding pb;
			pb.recordSid = building->stringID;
			pb.ownerFaction = faction;
			pb.x = me.x + 6.0;
			pb.z = me.z;
			pb.y = me.y;
			pb.built = true;
			pb.hp = pb.maxHp = 100.0;
			flecs::entity entity = state::createInstance(ecs);
			const std::uint64_t id = entity.get<state::Id>()->value;
			entity.set<state::PlayerBuilding>(std::move(pb));
			return id;
		};
		const auto entityOf = [&](std::uint64_t id)
		{
			flecs::entity found;
			ecs.each([&](flecs::entity e, const state::Id& i) { if (i.value == id) found = e; });
			return found;
		};

		// Connect with no bench: no CRAFTING frame.
		Client client(sim, context);
		client.run(25);
		test::require(client.frames.empty(), "no CRAFTING frame while the faction has no bench");

		const std::uint64_t a = place();
		// A fresh built bench is in the set before any order: empty queue, its craftable list, interact resolves it.
		client.run(25);
		test::require(!client.frames.empty() && client.frames.back().find(a) != nullptr, "a fresh built bench is in CRAFTING with no order");
		test::require(client.frames.back().find(a)->queue.empty() && !client.frames.back().find(a)->craftable.empty(), "an untouched bench: empty queue, craftable list present");
		test::require(sim.craftBench(a).has_value() && sim.isCraftBench(a), "the bench component is attached without an order");
		const Wire71::Bench untouched = *client.frames.back().find(a);
		test::require((untouched.flags & 1) != 0, "the untouched bench carries its list on its first frame");
		client.frames.clear();
		// The orders and their answers (each runs 2 ticks).
		test::require(client.queue(a, what.sid, what.grade, 2).empty(), "craft_queue 2 copies is applied");
		test::require(client.queue(a, "no-such-record", "", 1) == "not_allowed", "an unknown recipe is not_allowed");
		test::require(client.queue(a, what.sid, what.grade, 0) == "bad_value", "count 0 is bad_value");
		test::require(client.queue(a, what.sid, what.grade, 101) == "bad_value", "count above the queue limit is bad_value");
		test::require(client.queue(999999999, what.sid, what.grade, 1) == "bad_target", "a building that is not a bench is bad_target");
		test::require(client.queue(a, what.sid, what.grade, 99) == "queue_full", "98 free slots: 99 more copies is queue_full, nothing queued");
		test::require(sim.craftBench(a)->queue.size() == 2, "a refused queue order changed nothing");
		client.run(25);
		test::require(!client.frames.empty(), "a CRAFTING frame after the first queue order");
		const Wire71 first = client.frames.back();
		test::require(first.benches.size() == 1, "one bench in the set");
		const Wire71::Bench bench = first.benches[0];
		test::require(bench.building == a && bench.queue.size() == 2 && bench.queue[0].recipe == what.sid && (bench.queue[0].flags & 1) != 0 && (bench.queue[1].flags & 1) == 0, "the queue: two entries, the front flagged");
		test::require(bench.queue[0].uid != bench.queue[1].uid && bench.repeat == 0 && bench.op == 0, "distinct uids, no repeat, no operator");
		test::require((bench.flags & 1) == 0 && bench.craftVersion == untouched.craftVersion && untouched.craftVersion >= 1, "the list was sent with the first frame, not again after the first order");
		bool listed = false;
		for (const auto& [recipe, grade] : untouched.craftable)
			listed = listed || (recipe == what.sid && grade == what.grade);
		test::require(listed, "the craftable list holds the queued recipe");
		test::require(!bench.inputs.empty() && bench.inputs[0].units > 0.0f, "the front's input slots are listed with units per product");

		// A second bench joins: the frame is the full set; the first bench carries no list again.
		client.frames.clear();
		const std::uint64_t b = place();
		test::require(client.queue(b, what.sid, what.grade, 1).empty(), "craft_queue on the second bench");
		client.run(25);
		test::require(!client.frames.empty() && client.frames.back().benches.size() == 2, "the frame is the full set: two benches");
		const Wire71::Bench* again = client.frames.back().find(a);
		const Wire71::Bench* fresh = client.frames.back().find(b);
		test::require(again != nullptr && fresh != nullptr, "both benches are in the frame");
		test::require((again->flags & 1) == 0 && again->craftVersion == untouched.craftVersion && again->craftable.empty(), "the first bench's list is not resent: craftVersion unchanged, bit0 clear");
		test::require((fresh->flags & 1) != 0 && !fresh->craftable.empty(), "the new bench's list follows");

		// Move, unqueue, repeat.
		const std::uint32_t front = bench.queue[0].uid;
		const std::uint32_t second = bench.queue[1].uid;
		test::require(client.move(a, front, 0xFFFF).empty(), "craft_move to the end");
		test::require(client.move(a, front, 50) == "bad_value", "an index past the queue is bad_value");
		test::require(client.move(a, 424242, 0) == "bad_target", "an unknown uid is bad_target");
		client.run(25);
		test::require(client.frames.back().find(a)->queue[0].uid == second, "the move put the other entry in front");
		test::require(client.unqueue(a, front).empty(), "craft_unqueue");
		test::require(client.unqueue(a, front) == "bad_target", "unqueue of a gone uid is bad_target");
		test::require(client.repeat(a, 2) == "bad_value", "repeat 2 is bad_value");
		test::require(client.repeat(a, 1).empty(), "craft_repeat on");
		client.run(25);
		test::require(client.frames.back().find(a)->repeat == 1 && client.frames.back().find(a)->queue.size() == 1, "the frame shows repeat on and the queue of one");

		// Order 63 at the bench: a put into the input, a take out of the output.
		const std::vector<crafting::Want> wants = sim.craftInputsWanted(a);
		test::require(!wants.empty(), "the queue wants an input");
		const crafting::Want want = wants.front();
		const std::uint16_t put = static_cast<std::uint16_t>(std::min<std::uint32_t>(2, want.upTo));
		flecs::entity mine = entityOf(who);
		{
			state::Inventory pack = *mine.get<state::Inventory>();
			pack.add(want.item, 3);
			++pack.version;
			mine.set<state::Inventory>(std::move(pack));
		}
		test::require(client.transfer(who, a, "no-such-record", 1, 0) == "not_allowed", "a put of an item the queue does not want is not_allowed");
		test::require(client.transfer(who, a, want.item, 0, 0) == "bad_value", "count 0 is bad_value");
		test::require(client.transfer(who, a, want.item, put, 0).empty(), "order 63 put: units into the input");
		test::require(sim.craftBench(a)->in.carried(want.item) == put, "the input grid holds them");
		test::require(mine.get<state::Inventory>()->carried(want.item) == 3u - put, "and the pack gave them up");
		client.run(25);
		bool held = false;
		for (const Wire71::Input& in : client.frames.back().find(a)->inputs)
			held = held || (in.item == want.item && in.held >= put);
		test::require(held, "the frame's held count shows the input");
		test::require(client.transfer(who, a, want.item, 1, 1) == "not_allowed", "a take of an item the output does not hold is not_allowed");
		{
			flecs::entity box = entityOf(a);
			state::CraftBench state = *box.get<state::CraftBench>();
			state::InventoryEntry made;
			made.itemSid = what.sid;
			made.count = 2;
			test::require(grid::autoplace(state.out, grid::Rules(*gd), made) == 0, "the output grid takes a made item");
			++state.out.version;
			box.set<state::CraftBench>(std::move(state));
		}
		const std::uint32_t carried = mine.get<state::Inventory>()->carried(what.sid);
		test::require(client.transfer(who, a, what.sid, 2, 1).empty(), "order 63 take: the output into the pack");
		test::require(mine.get<state::Inventory>()->carried(what.sid) == carried + 2 && sim.craftBench(a)->out.carried(what.sid) == 0, "the units crossed");
		client.run(25);
		test::require(client.frames.back().find(a)->outCount == 0, "the frame's outCount reads 0 after the take");

		// A dismantled bench drops out of the next full set.
		client.frames.clear();
		{
			flecs::entity gone = entityOf(b);
			state::PlayerBuilding pb = *gone.get<state::PlayerBuilding>();
			pb.dismantled = true;
			gone.set<state::PlayerBuilding>(std::move(pb));
		}
		client.run(25);
		test::require(!client.frames.empty() && client.frames.back().benches.size() == 1 && client.frames.back().find(b) == nullptr, "the dismantled bench is not in the next set");

		// Nothing changes, nothing is sent (the front does not advance: no operator).
		client.frames.clear();
		client.run(60);
		test::require(client.frames.empty(), "no frame while nothing changed");

		// A late client gets the whole set and a list for every bench.
		Client late(sim, context);
		test::require(late.frames.size() == 1 && late.frames[0].benches.size() == 1 && (late.frames[0].benches[0].flags & 1) != 0, "a client that connects gets the set with the list");
		std::cout << "crafting wire: " << client.seq << " orders, " << bench.craftable.size() << " craftables listed\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_crafting_wire: FAILED: " << e.what() << "\n";
		return 1;
	}
}
