// Order 97 build_work, mode 0 (BUILDINGS_SLICE.md section 10, SIMLINK orders table): a player squad given the order on a placed site
// walks there and the site's hp rises; on a damaged built building it repairs; a whole building or another faction's is bad_target; the
// SIMLINK section 11 id reasons; mode 1 (operate) and queue 1 are unsupported, a mode or queue above 1 is bad_value; a replacing order
// ends it. argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "buildings_rig.hpp"

namespace {

using namespace bt;

Buf workBody(const std::vector<std::uint64_t>& ids, std::uint64_t building, std::uint8_t mode, std::uint8_t queue)
{
	Buf b;
	b.put<std::uint16_t>(static_cast<std::uint16_t>(ids.size()));
	for (const std::uint64_t id : ids)
		b.put<std::uint64_t>(id);
	b.put<std::uint64_t>(building).put<std::uint8_t>(mode).put<std::uint8_t>(queue);
	return b;
}

void edit(Rig& r, std::uint64_t id, const std::function<void(state::PlayerBuilding&)>& change)
{
	r.sim.world().ecs().each([&](const state::Id& i, state::PlayerBuilding& b) { if (i.value == id) change(b); });
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_build_work HUB.knav");
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);
		const kdata::Record* shack = nullptr;
		for (const kdata::Record* rec : gd->byType(kworld::itemTypeByName("BUILDING")))
			if (rec->name == "Small Shack")
				shack = rec;
		test::require(shack != nullptr, "the Small Shack record");
		BuildOrder at;
		{
			Rig probe(order, gd, data, nav);
			at = probe.findSite(shack->stringID).value();
		}
		Rig r(order, gd, data, nav);
		const std::uint64_t site = r.placeOk(at);
		const std::vector<std::uint64_t> squad = r.squad.players;
		test::require(squad.size() == 2, "a squad of two");
		for (const state::BuildMaterial& row : buildings::buildingCost(*shack))
			r.sim.addMaterials(site, row.itemSid, row.need);
		for (const std::uint64_t id : squad)
		{
			r.fighter(id).x = at.x + 30.0;
			r.fighter(id).z = at.z;
			r.fighter(id).y = at.y;
		}
		r.tick(2);

		// the refusals
		test::require(r.send(97, workBody(squad, site, 2, 0)) == "bad_value", "mode 2: bad_value");
		test::require(r.send(97, workBody(squad, site, 0, 2)) == "bad_value", "queue 2: bad_value");
		test::require(r.send(97, workBody(squad, site, 1, 0)) == "unsupported", "mode 1 (operate): unsupported");
		test::require(r.send(97, workBody(squad, site, 0, 1)) == "unsupported", "queue 1: unsupported");
		test::require(r.send(97, workBody({}, site, 0, 0)) == "no_characters", "no ids: no_characters");
		test::require(r.send(97, workBody({squad[0], 987654321ull}, site, 0, 0)) == "unknown_id", "an unknown id: unknown_id");
		test::require(r.send(97, workBody(r.squad.enemies, site, 0, 0)) == "not_player_controlled", "an enemy: not_player_controlled");
		test::require(r.send(97, workBody(squad, 123456789ull, 0, 0)) == "bad_target", "an unknown building: bad_target");
		edit(r, site, [](state::PlayerBuilding& b) { b.ownerFaction += 1000; });
		test::require(r.send(97, workBody(squad, site, 0, 0)) == "bad_target", "another faction's building: bad_target");
		edit(r, site, [](state::PlayerBuilding& b) { b.ownerFaction -= 1000; });
		test::require(r.sim.constructionOrderCount() == 0, "a refused order left a task");

		// BUILD on the unbuilt site: both walk there, the hp rises, it completes
		test::require(r.send(97, workBody(squad, site, 0, 0)).empty(), "97 mode 0 on a site was refused");
		r.tick(2);
		test::require(r.sim.constructionOrderCount() == 2, "both members hold a construction order");
		bool rose = false;
		bool medic = false; // kenshi-k16.6.900: a builder in reach plays "medic" looped from its arrival tick; none while walking
		for (int i = 0; i < 4000 && !r.building(site)->built; ++i)
		{
			r.tick(1);
			rose = rose || r.building(site)->hp > 0.0;
			for (const std::uint64_t id : squad)
			{
				const std::optional<Simulation::CaptureAction> act = r.sim.buildAction(id);
				if (act)
				{
					test::require(act->clip == "medic" && act->loop && act->start > 0, "the build clip is not medic, looped, from a tick");
					test::require(std::hypot(r.fighter(id).x - at.x, r.fighter(id).z - at.z) < 45.0, "a build clip while walking");
					medic = true;
				}
			}
		}
		test::require(medic, "no builder played the build clip");
		test::require(rose && r.building(site)->built, "the squad did not walk to the site and build it");
		for (const std::uint64_t id : squad)
			test::require(std::hypot(r.fighter(id).x - at.x, r.fighter(id).z - at.z) < 45.0, "a builder stands away from the site");
		r.tick(5);
		test::require(r.sim.constructionOrderCount() == 0, "the orders did not end with the building");
		for (const std::uint64_t id : squad)
			test::require(!r.sim.buildAction(id), "the build clip outlived the order");

		// a whole building: bad_target; a damaged one: REPAIR
		test::require(r.send(97, workBody(squad, site, 0, 0)) == "bad_target", "a built, whole building: bad_target");
		edit(r, site, [](state::PlayerBuilding& b) { b.built = false; b.broken = true; b.hp = b.maxHp * 0.5; });
		r.tick(2);
		test::require(r.send(97, workBody(squad, site, 0, 0)).empty(), "97 on a damaged built building was refused");
		r.tick(2);
		test::require(r.sim.constructionOrderCount() == 2, "the repair orders are not held");
		const double before = r.building(site)->hp;
		bool repaired = false;
		for (int i = 0; i < 4000 && !repaired; ++i)
		{
			r.tick(1);
			repaired = r.building(site)->built;
		}
		test::require(repaired && r.building(site)->hp > before, "the damaged building was not repaired");

		// a replacing order ends it
		r.tick(5);
		test::require(r.sim.constructionOrderCount() == 0, "the repair orders did not end with the repair");
		edit(r, site, [](state::PlayerBuilding& b) { b.built = false; b.broken = true; b.hp = b.maxHp * 0.5; });
		test::require(r.send(97, workBody({squad[0]}, site, 0, 0)).empty(), "the second order was refused");
		r.tick(2);
		test::require(r.sim.constructionOrderCount() == 1, "no order held before the replacing one");
		Buf stop;
		stop.put<std::uint16_t>(1).put<std::uint64_t>(squad[0]).put<std::uint8_t>(0);
		const std::string stopped = r.send(4, stop);
		test::require(stopped.empty(), "stop was refused: " + stopped);
		r.tick(2);
		test::require(r.sim.constructionOrderCount() == 0, "a replacing order left the construction order running");

		// 97 building 0 (kenshi-00zbd.6): the newest site this session placed by 91 since its last such 97; each use clears it
		// a site near the first: the nearest free ground on a ring step outward (the headroom window refuses ground that
		// varies more than ~20 u across the shack's footprint, so each ring is sampled at 48 angles, not 8, and every search starts at the first site)
		const auto nearSite = [&](double from, int turn) -> std::optional<BuildOrder>
		{
			BuildOrder o = at;
			for (double d = from; d < 1500.0; d += 10.0)
			{
				for (int k = 0; k < 48; ++k)
				{
					o.x = at.x + d * std::cos((k + turn * 6) * 0.1308997);
					o.z = at.z + d * std::sin((k + turn * 6) * 0.1308997);
					const std::optional<double> y = r.sim.groundHeight(o.x, o.z);
					if (!y)
						continue;
					o.y = *y;
					if (r.sim.checkBuildPlace(o).empty())
						return o;
				}
			}
			return std::nullopt;
		};
		const std::optional<BuildOrder> found = nearSite(60.0, 0);
		test::require(found.has_value(), "a second site");
		const BuildOrder other = *found;
		test::require(r.send(97, workBody(squad, 0, 0, 0)) == "bad_target", "97 building 0 with no new 91: bad_target");
		std::set<std::uint64_t> known = r.buildingIds();
		test::require(r.place(other).empty(), "the second 91 was refused");
		test::require(r.send(97, workBody(squad, 0, 0, 0)).empty(), "97 building 0 after a 91 was refused");
		test::require(r.send(97, workBody(squad, 0, 0, 0)) == "bad_target", "a second 97 building 0 with no new 91: bad_target");
		r.tick(2);
		std::uint64_t second = 0;
		for (const std::uint64_t id : r.buildingIds())
			if (known.count(id) == 0)
				second = id;
		test::require(second != 0 && second != site, "the second site was not made");
		test::require(r.sim.constructionOrderCount() == 2, "the 97 building 0 set no tasks");

		// a frame whose 91 fails: bad_target, never the older site
		const std::string failed = r.place(at);
		test::require(!failed.empty(), "a placement on the first site was not refused");
		test::require(r.send(97, workBody(squad, 0, 0, 0)) == "bad_target", "a failed 91 then 97 building 0: bad_target");

		// the marker belongs to one run of 91s ended by the 97: 91 ok, no 97; then 91 refused + 97 0 -> bad_target (never message 1's site)
		const std::optional<BuildOrder> fourth = nearSite(60.0, 3);
		test::require(fourth.has_value(), "a fourth site");
		test::require(r.place(*fourth).empty(), "message 1's 91 was refused");
		test::require(!r.place(at).empty(), "message 2's 91 was not refused");
		test::require(r.send(97, workBody(squad, 0, 0, 0)) == "bad_target", "a refused 91 after an older message's 91: bad_target");
		// a bare 97 building 0 with no 91 of its own is refused too
		test::require(r.send(97, workBody(squad, 0, 0, 0)) == "bad_target", "97 building 0 with no 91 of its own: bad_target");
		r.tick(2);
		// a 91 that passes the order check but fails when applied (the same spot twice in one frame): the 97 orders nobody
		const std::optional<BuildOrder> fifth = nearSite(60.0, 5);
		test::require(fifth.has_value(), "a fifth site");
		const std::size_t tasks = r.sim.constructionOrderCount();
		known = r.buildingIds();
		test::require(r.place(*fifth).empty(), "the first 91 of the pair was refused");
		test::require(r.place(*fifth).empty(), "the twin 91 was refused at order time (it must fail only when applied)");
		test::require(r.send(97, workBody(squad, 0, 0, 0)).empty(), "97 building 0 after the twin 91 was refused at order time");
		r.tick(2);
		std::size_t made5 = 0;
		for (const std::uint64_t id : r.buildingIds())
			made5 += known.count(id) == 0;
		test::require(made5 == 1, "the twin 91 made a second site");
		test::require(r.sim.constructionOrderCount() == tasks, "the 97 after a failed-at-apply 91 ordered somebody");

		// the 91 and its 97 0 in different frames and ticks: the 97 still orders the site
		const std::optional<BuildOrder> sixth = nearSite(60.0, 6);
		test::require(sixth.has_value(), "a sixth site");
		Buf stopAll; // clear the running tasks so a new one shows in the count
		stopAll.put<std::uint16_t>(static_cast<std::uint16_t>(squad.size()));
		for (const std::uint64_t id : squad)
			stopAll.put<std::uint64_t>(id);
		stopAll.put<std::uint8_t>(0);
		test::require(r.send(4, stopAll).empty(), "stop of the squad was refused");
		r.tick(2);
		const std::size_t before6 = r.sim.constructionOrderCount();
		test::require(before6 == 0, "the squad's tasks did not end");
		test::require(r.place(*sixth).empty(), "the 91 of the split run was refused");
		r.tick(3);
		test::require(r.send(97, workBody({squad[1]}, 0, 0, 0)).empty(), "97 building 0 a few ticks after its 91 was refused");
		r.tick(1);
		test::require(r.sim.constructionOrderCount() > before6, "the 97 building 0 a tick after its 91 ordered nobody");

		// 91 ok, then another order: the run is broken, 97 building 0 is bad_target
		const std::optional<BuildOrder> seventh = nearSite(60.0, 7);
		test::require(seventh.has_value(), "a seventh site");
		test::require(r.place(*seventh).empty(), "the 91 before a stop was refused");
		r.send(4, stop);
		test::require(r.send(97, workBody(squad, 0, 0, 0)) == "bad_target", "91, a stop, 97 building 0: bad_target");
		r.tick(2);

		// paused: the 91 makes its site with no tick, the 97 sets the task at once, the character works only after the resume (it stands in reach: the walk itself is the 97 test's)
		const std::optional<BuildOrder> third = nearSite(60.0, 1);
		test::require(third.has_value(), "a third site");
		r.send(4, stop); // no-op stop order for squad[0]; clears nothing the test needs
		r.tick(2);
		known = r.buildingIds();
		r.context.paused = true;
		const std::uint64_t stamp = r.sim.clockTick();
		const auto stock = [&](std::uint64_t id)
		{
			for (const state::BuildMaterial& row : buildings::buildingCost(*shack))
				r.sim.addMaterials(id, row.itemSid, row.need);
		};
		const std::string pausedPlace = r.place(*third);
		test::require(pausedPlace.empty(), "the paused 91 was refused: " + pausedPlace);
		std::uint64_t made = 0;
		for (const std::uint64_t id : r.buildingIds())
			if (known.count(id) == 0)
				made = id;
		test::require(made != 0, "the paused 91 made no site (BUILDING 47) before the resume");
		r.fighter(squad[1]).x = third->x + 30.0;
		r.fighter(squad[1]).z = third->z;
		r.fighter(squad[1]).y = third->y;
		const double x0 = r.fighter(squad[1]).x, z0 = r.fighter(squad[1]).z;
		stock(made); // a site that holds its materials is built
		test::require(r.send(97, workBody({squad[1]}, 0, 0, 0)).empty(), "the paused 97 building 0 was refused");
		test::require(r.sim.clockTick() == stamp, "the clock moved while paused");
		test::require(r.sim.constructionOrderCount() >= 1, "the paused 97 set no task");
		test::require(r.fighter(squad[1]).x == x0 && r.fighter(squad[1]).z == z0, "the character moved while paused");
		test::require(r.building(made)->hp == 0.0, "the site was built while paused");
		r.context.paused = false;
		bool worked = false;
		for (int i = 0; i < 600 && !worked; ++i)
		{
			r.tick(1);
			worked = r.building(made)->hp > 0.0;
		}
		test::require(worked, "the character did not build the new site after the resume");

		// kenshi-00zbd.19: the site holds nothing; the builder carries the cost in its pack. 91 + 97 building 0 in one go: it adds the
		// materials from the pack (consumed), hp rises and the site completes.
		{
			const std::optional<BuildOrder> pk = nearSite(60.0, 8);
			test::require(pk.has_value(), "a pack site");
			const std::set<std::uint64_t> knownBefore = r.buildingIds();
			test::require(r.place(*pk).empty(), "the pack site's 91 was refused");
			r.tick(3);
			const std::uint64_t builder = squad[0];
			flecs::entity actor;
			r.sim.world().ecs().each([&](flecs::entity e, const state::Id& i, const state::Inventory&) { if (i.value == builder) actor = e; });
			test::require(actor.is_valid(), "the builder has an inventory");
			state::Inventory pack = *actor.get<state::Inventory>();
			for (const state::BuildMaterial& row : buildings::buildingCost(*shack))
			{
				for (std::uint32_t n = 0; n < 3; ++n) // the pack's grid holds three of the shack's bulky material; the site is stocked with the rest
				{
					state::Inventory::Entry entry;
					entry.itemSid = row.itemSid;
					entry.count = 1;
					entry.slot = state::Inventory::kCarried;
					pack.items.push_back(std::move(entry));
				}
			}
			++pack.version;
			actor.set<state::Inventory>(std::move(pack));
			r.fighter(builder).x = pk->x + 30.0;
			r.fighter(builder).z = pk->z;
			r.fighter(builder).y = pk->y;
			test::require(r.send(97, workBody({builder}, 0, 0, 0)).empty(), "the pack site's 97 building 0 was refused");
			r.tick(3);
			std::uint64_t packSite = 0;
			for (const std::uint64_t id : r.buildingIds())
				if (knownBefore.count(id) == 0)
					packSite = id;
			test::require(packSite != 0, "the pack site was not made");
			for (const state::BuildMaterial& row : buildings::buildingCost(*shack))
				r.sim.addMaterials(packSite, row.itemSid, row.need - 3);
			bool packRose = false;
			for (int i = 0; i < 4000 && !r.building(packSite)->built; ++i)
			{
				r.tick(1);
				packRose = packRose || r.building(packSite)->hp > 0.0;
			}
			test::require(packRose && r.building(packSite)->built, "the builder did not add its pack's materials and build the site");
			std::uint32_t left = 0;
			for (const state::Inventory::Entry& entry : actor.get<state::Inventory>()->items)
				for (const state::BuildMaterial& row : buildings::buildingCost(*shack))
					left += entry.slot == state::Inventory::kCarried && entry.itemSid == row.itemSid ? entry.count : 0;
			test::require(left == 0, "the pack's materials were not consumed");
		}
		std::cout << "ksim_build_work: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_build_work: FAILED: " << e.what() << "\n";
		return 1;
	}
}
