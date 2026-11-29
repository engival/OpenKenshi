// Dev-only probe (kenshi-k16.7.336): the Hub barman first-talk ask (kenshi-k16.6.184), the greeting case alone with the numbers printed.
#include "ksim/dialogue/dialogue_book.hpp"

#include "trade_rig.hpp"
#include "ksim/dev/build_paths.hpp"

namespace
{

// The barman of the nearest `Bar blackmarket` squad, and the player standing next to him.
std::uint64_t barmanOf(Rig& r, std::uint64_t me)
{
	flecs::entity squad;
	double best = 1e18;
	r.ecs().each([&](flecs::entity e, const state::SquadInstance& sq, const state::TraderStock&, const state::Position& at)
	{
		const kdata::Record* record = r.gd->find(sq.templateSid);
		const double d = std::hypot(at.x - r.fighter(me).x, at.z - r.fighter(me).z);
		if (record != nullptr && record->name == "Bar blackmarket" && d < best)
		{
			best = d;
			squad = e;
		}
	});
	test::require(squad.is_valid() && best < 400.0, "a `Bar blackmarket` squad stands in the start town's bar");
	std::uint64_t barman = 0;
	r.ecs().query_builder<const state::Id>().with<state::MemberOf>(squad).build().each([&](flecs::entity, const state::Id& id)
	{
		barman = barman == 0 ? id.value : barman;
	});
	test::require(barman != 0 && r.sim->traderSquad(barman) != 0, "the barman is a merchant's character");
	state::Fighter& hero = r.fighter(me);
	const state::Fighter& bar = r.fighter(barman);
	hero.x = bar.x + 2.0;
	hero.z = bar.z;
	hero.y = bar.y;
	hero.clearRoute();
	r.tick(3); // the session hears of the barman (menu_query needs a target in its view)
	return barman;
}

} // namespace
int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_verify_barman HUB.knav");
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);
		const std::string saveDir = ks::prepareSaveDir(std::string(KSIM_BINARY_DIR) + "/ksim_verify_barman_run/saves");
		// kenshi-k16.7.336 probe: the menu entry count, then the k16.6.169 case on its own (talk lands during the greeting).
		{
			Rig r(order, gd, data, nav, saveDir);
			r.newGame("Nobodies");
			r.sim->enableDialogue(DialogueBook::build(r.sim->gameData()));
			r.sim->setReplyMenus(true);
			const std::uint64_t me = r.members[0];
			r.tick(60);
			const std::uint64_t barman = barmanOf(r, me);
			r.menuQuery(me, barman);
			std::printf("menu_query on the barman: entries %u (the test wants 1)\n", r.menuReplies.back().entries);
		}
		{
			Rig r(order, gd, data, nav, saveDir);
			r.newGame("Wanderer");
			r.sim->enableDialogue(DialogueBook::build(r.sim->gameData()));
			r.sim->setReplyMenus(true);
			const std::uint64_t me = r.members[0];
			r.tick(60);
			const state::Fighter start = r.fighter(me);
			const std::uint64_t barman = barmanOf(r, me);
			r.fighter(me).x = start.x;
			r.fighter(me).y = start.y;
			r.fighter(me).z = start.z;
			const std::string refused = r.talk(me, barman);
			std::printf("talk during greeting: refusal '%s'\n", refused.c_str());
			r.tick(300);
			int menus = 0;
			for (const Ev& e : r.events)
				if (e.kind == 43 && e.a == barman && e.b == me)
					++menus;
			std::printf("talk during greeting: REPLY_MENU (event 43) barman->player count %d: %s\n", menus, menus > 0 ? "OPENS" : "DOES NOT OPEN");
			return menus > 0 ? 0 : 1;
		}
	}
	catch (const std::exception& f)
	{
		std::printf("FAIL %s\n", f.what());
		return 1;
	}
}
