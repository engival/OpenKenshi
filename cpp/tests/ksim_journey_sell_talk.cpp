// kenshi-k16.5.50 (client k16.5.49, trails_trade_check red): journey_sell on the server's own world (the runtime mesh the server runs on, dialogue
// on). The Hub barman's resident placement (goal 86, OpenUpShopDoors, a HomePoint site with no floor of its own) took the terrain below the
// bar as its floor, so the placement snap put him outside on the ground beside the door; every route to his post then failed, and the talk
// found the barman outside his building (DC_IN_MY_BUILDING false for every root): nothing_to_say, no trade. The test loads the scenario, lets the
// barman settle, talks to him and requires him inside his building and the talk to open the trade or his reply menu (the reply menu offers the trade).
// ksim_journey is the same scenario on the Hub-only cache (no terrain outside the bar), dialogue off. argv[1]: the world bake dir (exit 77 without the mesh).

#include "ksim/dialogue/dialogue_book.hpp"
#include "trade_rig.hpp"
#include "nav_source.hpp"

#include "ksim/save/scenario_file.hpp"
#include "ksim/dev/build_paths.hpp"

namespace {

constexpr int kSeed = 5;

// SCENARIO_LOAD `name` on the rig's admin session; the answer's bead tail is returned. The load's full resend puts the Wanderer on the wire.
std::string loadScenario(Rig& e, const std::string& name)
{
	e.connect(true);
	e.members.clear();
	e.money.clear();
	Buf b;
	b.put<std::uint32_t>(7000).str(name).put<std::uint32_t>(kSeed);
	std::vector<std::uint8_t> bytes;
	ks::BinaryWriter w(bytes);
	test::require(e.session->onFrame(ks::kScenarioLoad, b.bytes.data(), b.bytes.size(), w), "SCENARIO_LOAD closed the session");
	e.collect(bytes);
	std::string bead;
	for (const Frame& frame : frames(bytes))
	{
		if (frame.type != ks::kScenarioStarted)
			continue;
		Cursor c{frame.payload};
		c.get<std::uint32_t>();
		test::require(c.get<std::uint8_t>() == 0, "SCENARIO_LOAD " + name + " was refused");
		const auto str = [&]()
		{
			const std::uint16_t n = c.get<std::uint16_t>();
			std::string s(reinterpret_cast<const char*>(&frame.payload[c.at]), n);
			c.at += n;
			return s;
		};
		str(); // error
		str(); // name
		c.get<std::uint64_t>(); // fileHash
		c.get<std::uint32_t>(); // seed
		str(); // simHash
		c.get<double>(); // startGameTime
		c.get<float>();
		c.get<float>(); // the centre tail
		bead = str();
		test::require(c.done(), "SCENARIO_STARTED has trailing bytes");
	}
	e.tick(2);
	test::require(!e.members.empty(), name + ": the Wanderer is on the wire");
	return bead;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		if (argc < 2 || !test::worldRegionReady(argv[1], ks::kHubZoneX, ks::kHubZoneZ))
		{
			std::cout << "ksim_journey_sell_talk: SKIPPED: needs the world navigation (runtime mesh or bake) for the Hub\n";
			return 77;
		}
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		std::vector<kworld::ZoneCell> hubZones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				hubZones.push_back({ks::kHubZoneX + dx, ks::kHubZoneZ + dz});
		const std::shared_ptr<MeshNavigator> nav = test::openWorldNav(argv[1], hubZones);
		const std::string base = std::string(KSIM_BINARY_DIR) + "/ksim_journey_sell_talk_test";
		fs::remove_all(base);
		Rig e(order, gd, data, nav, ks::prepareSaveDir(base + "/saves"));
		e.context.scenariosDir = KSIM_SCENARIOS_DIR;
		e.sim->enableDialogue(DialogueBook::build(e.sim->gameData())); // as the server runs
		e.sim->setReplyMenus(true);

		test::require(loadScenario(e, "journey_sell") == "kenshi-k16.20", "journey_sell: the bead on SCENARIO_STARTED");
		e.tick(200); // the residents are promoted and placed, the barman takes his first goals
		const std::uint64_t hero = e.members[0];
		flecs::entity shop;
		double best = 1e18;
		e.ecs().each([&](flecs::entity entity, const state::SquadInstance& sq, const state::TraderStock&, const state::Position& at)
		{
			const kdata::Record* t = gd->find(sq.templateSid);
			const double d = std::hypot(at.x - e.fighter(hero).x, at.z - e.fighter(hero).z);
			if (t != nullptr && t->name == "Bar blackmarket" && d < best)
			{
				best = d;
				shop = entity;
			}
		});
		test::require(shop.is_valid() && best < 400.0, "the Hub bar's squad stands by the Wanderer");
		std::uint64_t barman = 0;
		e.ecs().query_builder<const state::Id>().with<state::MemberOf>(shop).build().each([&](flecs::entity, const state::Id& id) { barman = barman == 0 || id.value < barman ? id.value : barman; });
		test::require(barman != 0 && e.sim->traderSquad(barman) != 0, "the barman is a merchant's character");
		const state::Fighter& man = e.fighter(barman);
		std::cout << "barman " << barman << " at " << man.x << "," << man.y << "," << man.z << " building " << man.building << " home " << man.homeBuilding << "\n";
		test::require(man.homeBuilding != 0 && man.building == man.homeBuilding, "the barman stands inside his own building (DC_IN_MY_BUILDING)");

		const std::size_t trades0 = e.trades.size();
		test::require(e.talk(hero, barman).empty(), "talk to the barman accepted");
		const auto menu = [&]() { return std::any_of(e.events.begin(), e.events.end(), [&](const Ev& ev) { return ev.kind == 43 && ev.a == barman && ev.b == hero; }); };
		for (int guard = 0; guard < 120 && e.trades.size() == trades0 && !menu(); ++guard)
			e.tick(10);
		test::require(e.trades.size() > trades0 || menu(), "the talk opened the barman's trade or his reply menu (not nothing_to_say)");
		std::cout << "ksim_journey_sell_talk ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_journey_sell_talk FAILED: " << e.what() << "\n";
		return 1;
	}
}
