// A world task's walk to a use point seeds the snap with the point's own y (positions rule 2, kenshi-k16.7.398): a character told to
// pull from a container on an upper floor (the Hub bar's upper floor, 66 u over the lower one) routes to that floor, not the
// floor nearest the terrain under it. The same call serves the item, machine, box and shop-keeper walks; the container goal is driven here
// through a direct state::Routine on a built world squad member (as ksim_empty_machine does).
// argv[1]: the Hub navmesh bake (KSIM_NAVWORLD).
#include "ksim/core/clock.hpp"
#include "ksim/combat/combat_data.hpp"
#include "ksim/core/command.hpp"
#include "ksim/economy/inventory_grid.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/ai/routines.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/core/simulation.hpp"

#include "kdata/gamedata.hpp"
#include "knav/walk.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <cmath>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "nav_source.hpp"
#include "sim_access.hpp"

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

constexpr double kSpawnX = -48880.0;
constexpr double kSpawnZ = -823.0;
// The Hub bar's upper floor (ksim_fight_levels): floor y about 1646, the lower floor about 1580.
constexpr double kBarX = -51181.0;
constexpr double kBarZ = 2639.0;

flecs::entity entityOf(Simulation& sim, std::uint64_t id)
{
	flecs::entity found;
	ecsOf(sim).each([&](flecs::entity e, const state::Id& i)
	{
		if (i.value == id)
			found = e;
	});
	return found;
}

// One storage box: a state::Container entity (interact.hpp; SIMLINK.md section 13) with its contents.
std::uint64_t makeBox(Simulation& sim, std::uint64_t id, const std::string& recordSid, const std::string& ownerSid,
	const std::vector<std::pair<std::string, std::uint32_t>>& contents, double x, double y, double z)
{
	state::Container container;
	container.recordSid = recordSid;
	container.ownerSid = ownerSid;
	container.x = x;
	container.y = y;
	container.z = z;
	container.useX = x;
	container.useY = y;
	container.useZ = z;
	state::Inventory stock;
	stock.version = 1;
	stock.gridW = 8;
	stock.gridH = 10;
	for (const auto& [item, count] : contents)
		stock.add(item, count);
	flecs::entity entity = ecsOf(sim).entity();
	entity.set<state::Id>(state::Id{id});
	entity.set<state::Container>(std::move(container));
	entity.set<state::Inventory>(std::move(stock));
	return id;
}

std::vector<std::uint64_t> membersOf(Simulation& sim, flecs::entity squad)
{
	std::vector<std::uint64_t> found;
	ecsOf(sim).query_builder<const state::Id>().with<state::MemberOf>(squad).build().each(
		[&](flecs::entity, const state::Id& id) { found.push_back(id.value); });
	std::sort(found.begin(), found.end());
	return found;
}

struct Game
{
	std::shared_ptr<const CombatData> combat;
	std::shared_ptr<MeshNavigator> mesh;
	std::unique_ptr<Simulation> sim;

	explicit Game(const std::string& bake)
	{
		std::vector<kworld::ZoneCell> hubZones;
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				hubZones.push_back({simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz});
		mesh = test::openWorldNav(bake, hubZones);
		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, "");
		SpawnOptions options;
		options.seed = 1;
		sim = std::make_unique<Simulation>(Simulation::newGame(KENSHI_DATA, order, options, nullptr, RegionConfig{}));
		sim->markPristine();
		combat = CombatData::build(*sim->gameData(), KENSHI_DATA);
		CombatSettings settings;
		settings.substeps = 2;
		sim->enableCombat(combat, settings);
		sim->enableNavigation(mesh);
		std::string sid;
		for (const kdata::Record* record : sim->gameData()->byType(kworld::itemTypeByName("NEW_GAME_STARTOFF")))
			if (record->name == "Wanderer")
				sid = record->stringID;
		sim->enqueue(Command::newGame(sid, "Tester", 1));
		sim->run(3);
		for (const CombatArena::Member& member : sim->combat()->members())
			if (member.fighter.playerControlled)
				player = member.id;
	}

	std::uint64_t player = 0;

	void tick(int n = 1)
	{
		for (int i = 0; i < n; ++i)
			sim->run(1);
	}
};

// A built world squad (the bare build: no squad AI, as the slaver test's fixture A) and a carrier member.
struct Squad
{
	flecs::entity entity;
	std::vector<std::uint64_t> members;
	std::string factionSid;
	std::uint64_t carrier = 0;
};

Squad placeSquad(Game& game)
{
	Simulation& sim = *game.sim;
	Squad squad;
	squad.entity = sim.placeWildernessSquad("3387-gamedata.base", kSpawnX, kSpawnZ);
	test::require(squad.entity.is_valid(), "the wilderness squad was placed");
	for (int i = 0; i < 400; ++i)
	{
		sim.run(1);
		squad.members = membersOf(sim, squad.entity);
		const bool built = !squad.members.empty()
			&& std::all_of(squad.members.begin(), squad.members.end(), [&](std::uint64_t id) { return sim.combat()->find(id) != nullptr; });
		if (built)
			break;
	}
	test::require(!squad.members.empty(), "the world squad has members");
	for (std::uint64_t id : squad.members)
		test::require(sim.combat()->find(id) != nullptr, "every squad member was built into the arena (a member with no ground under it is skipped)");
	const state::SquadInstance* instance = squad.entity.get<state::SquadInstance>();
	test::require(instance != nullptr && instance->faction.id != 0, "the placed squad has a faction");
	if (const state::FactionState* faction = ecsOf(sim).entity(instance->faction.id).get<state::FactionState>())
		squad.factionSid = faction->templateSid;
	test::require(!squad.factionSid.empty(), "the squad's faction has a record");
	squad.carrier = squad.members.front();
	return squad;
}



}

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: knav_walk_world_point NAVWORLD");
		if (!test::worldRegionReady(std::string(argv[1]), simlink::kHubZoneX, simlink::kHubZoneZ))
		{
			std::cout << "knav_walk_world_point: SKIPPED: needs the world navmesh bake (pass its directory)\n";
			return 77;
		}
		Game game(argv[1]);
		Simulation& sim = *game.sim;
		sim.run(200);
		Squad squad = placeSquad(game);
		std::string boxSid;
		for (const kdata::Record& record : sim.gameData()->records())
			if (record.type == kworld::itemTypeByName("BUILDING") && record.boolOr("has inventory", false))
			{
				boxSid = record.stringID;
				break;
			}
		test::require(!boxSid.empty(), "a storage BUILDING exists in the data");

		// A spot with a walkable floor 40 u or more above another one: the bar's upper floor over its lower floor.
		std::optional<knav::Position> upper;
		std::optional<knav::Position> lower;
		for (double dz = -60.0; dz <= 60.0 && !upper; dz += 6.0)
			for (double dx = -60.0; dx <= 60.0 && !upper; dx += 6.0)
			{
				const auto hi = game.mesh->walker().snap({kBarX + dx, 1646.0, kBarZ + dz}, 5.0);
				const auto lo = game.mesh->walker().snap({kBarX + dx, 1580.0, kBarZ + dz}, 5.0);
				if (hi && lo && hi->y - lo->y > 40.0)
				{
					upper = hi;
					lower = lo;
				}
			}
		test::require(upper && lower, "the bar has an upper floor over a lower one");
		std::printf("upper floor y %.1f, lower y %.1f at (%.0f, %.0f)\n", upper->y, lower->y, upper->x, upper->z);

		// The box stands on the upper floor; the member stands on the lower one, 30-70 u away horizontally (so the horizontal reach test
		// does not count it as arrived), carrying a resource so the selector sends it to a box of its faction.
		std::optional<knav::Position> start;
		for (double r = 30.0; r <= 70.0 && !start; r += 8.0)
			for (int k = 0; k < 16 && !start; ++k)
			{
				const double ang = k * 0.3927;
				const auto at = game.mesh->walker().snap({upper->x + r * std::cos(ang), 1580.0, upper->z + r * std::sin(ang)}, 4.0);
				if (at && upper->y - at->y > 40.0 && std::hypot(at->x - upper->x, at->z - upper->z) > 25.0)
					start = at;
			}
		test::require(start.has_value(), "a lower-floor start 30+ u from the box");
		std::string iron;
		for (const kdata::Record& record : sim.gameData()->records())
			if (record.type == kworld::itemTypeByName("ITEM") && record.name == "Raw Iron")
				iron = record.stringID;
		test::require(!iron.empty(), "Raw Iron exists in the data");
		const std::uint64_t box = makeBox(sim, 9100, boxSid, squad.factionSid, {{iron, 4}}, upper->x, upper->y, upper->z);
		{
			flecs::entity actor = entityOf(sim, squad.carrier);
			state::Inventory pack;
			if (const state::Inventory* packed = actor.get<state::Inventory>())
				pack = *packed;
			state::Inventory::Entry entry;
			entry.itemSid = iron;
			entry.count = 3;
			test::require(grid::autoplace(pack, grid::Rules(*sim.gameData()), entry) == 0, "the resource did not fit the pack");
			++pack.version;
			actor.set<state::Inventory>(std::move(pack));
		}
		if (state::Fighter* me = fighterOf(sim, game.player))
		{
			me->x = start->x + 20.0;
			me->z = start->z + 20.0;
			me->y = start->y;
			me->clearRoute();
		}
		state::Fighter& f = *fighterOf(sim, squad.carrier);
		CombatArena::endFollow(f);
		f.x = start->x;
		f.y = start->y;
		f.z = start->z;
		f.clearRoute();
		f.forwardSpeed = 0.0;
		f.lateralSpeed = 0.0;
		while ((sim.clockTick() + 1) % Simulation::kSquadIntervalTicks == 0)
			sim.run(1);
		// A town resident (SquadRoutine) keeps a pull goal; a wilderness squad's package has no row for it and the window test ends it.
		squad.entity.set<state::SquadRoutine>(state::SquadRoutine{0, 0});
		state::Routine routine;
		routine.goal = routines::task::LootContainer; // 284: walk to a storage box and pull from it
		routine.since = sim.clockTick();
		// The goal is forced, not scored: its timer is a full period out, so a look before the task's own first step cannot score it
		// away (since k16.6.232 the run-up can end on any tick; a look 5 ticks on picked StayInHome before the walk began).
		routine.nextScore = routines::scorePhase(sim.clockTick() + routines::kScoreIntervalTicks, squad.carrier);
		routine.chainTarget = box;
		entityOf(sim, squad.carrier).set<state::Routine>(routine);
		bool routed = false;
		double endY = 0.0;
		for (int t = 0; t < 600 && !routed; ++t)
		{
			sim.run(1);
			const state::Fighter& g = *fighterOf(sim, squad.carrier);
			if (g.walking())
			{
				routed = true;
				endY = g.route.back().y;
			}
		}
		if (!routed)
		{
			const state::Fighter& g = *fighterOf(sim, squad.carrier);
			const state::Routine* now = entityOf(sim, squad.carrier).get<state::Routine>();
			std::printf("not routed: at (%.0f %.1f %.0f) goal %d\n", g.x, g.y, g.z, now != nullptr ? static_cast<int>(now->goal) : -1);
		}
		test::require(routed, "the member took a route to the box");
		std::printf("the route ends at y %.1f\n", endY);
		test::require(std::fabs(endY - upper->y) < 10.0,
			"the walk to an upper-floor container routes to that floor (route end y " + std::to_string(endY) + ", floor " + std::to_string(upper->y) + ")");
		std::cout << "knav_walk_world_point ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_walk_world_point: " << e.what() << "\n";
		return 1;
	}
}
