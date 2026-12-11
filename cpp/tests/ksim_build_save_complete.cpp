// kenshi-00zbd.12: a construction site with its materials, ordered built by 97 mode 0, saved mid-build and loaded (in place), completes at the
// same tick as an unsaved twin run. A difference is a save bug (a construction order, task or site field the save drops).
// argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "buildings_rig.hpp"
#include "build_altitude.hpp"

#include <memory>
#include <sstream>

namespace {

using namespace bt;
using namespace ksim;

Buf workBody(const std::vector<std::uint64_t>& ids, std::uint64_t building)
{
	Buf b;
	b.put<std::uint16_t>(static_cast<std::uint16_t>(ids.size()));
	for (const std::uint64_t id : ids)
		b.put<std::uint64_t>(id);
	b.put<std::uint64_t>(building).put<std::uint8_t>(0).put<std::uint8_t>(0);
	return b;
}

struct Result
{
	std::uint64_t done = 0; // clock tick the site was built at
	double hpAtSave = 0.0;
	std::size_t ordersAfterLoad = 0;
};

Result run(const kworld::LoadOrder& order, const std::shared_ptr<const kdata::GameData>& gd, const std::shared_ptr<const CombatData>& data,
	const std::shared_ptr<MeshNavigator>& nav, const kdata::Record& shack, const BuildOrder& at, int save)
{
	Rig r(order, gd, data, nav);
	const std::uint64_t site = r.placeOk(at);
	for (const state::BuildMaterial& row : buildings::buildingCost(shack))
		r.sim.addMaterials(site, row.itemSid, row.need);
	const std::vector<std::uint64_t> squad = r.squad.players;
	for (const std::uint64_t id : squad)
	{
		r.fighter(id).x = at.x + 30.0;
		r.fighter(id).z = at.z;
		r.fighter(id).y = at.y;
	}
	r.tick(2);
	test::require(r.send(97, workBody(squad, site)).empty(), "97 mode 0 on the stocked site was refused");
	Result res;
	bool saved = false;
	for (int i = 0; i < 6000 && !r.building(site)->built; ++i)
	{
		r.tick(1);
		if (save && !saved && r.building(site)->hp > 0.0 && !r.building(site)->built)
		{
			for (int k = 0; k < 40 && !r.building(site)->built; ++k)
				r.tick(1); // a little way into the build
			test::require(!r.building(site)->built, "the site was built before the save point");
			res.hpAtSave = r.building(site)->hp;
			std::ostringstream out;
			r.sim.save(out);
			std::istringstream in(out.str());
			if (save == 1)
			{
				r.sim.reload(in);
			} else {
				Simulation fresh = Simulation::restore(World::load(KENSHI_DATA), in, {}, false, nullptr, gd); // a restart's load
				r.session.reset(); // it holds the old sim
				std::destroy_at(&r.sim);
				std::construct_at(&r.sim, std::move(fresh));
				r.sim.enableCombat(data, Rig::settings());
				r.sim.enableNavigation(nav);
				r.dec = ::simlink::SimLinkDecoder(); // a restarted client: a new connection starts a new decode
				r.connect();
			}
			res.ordersAfterLoad = r.sim.constructionOrderCount();
			saved = true;
		}
	}
	test::require(r.building(site)->built, std::string(save != 0 ? "saved" : "unsaved") + " run: the site was never built");
	test::require(!save || saved, "the save point was never reached");
	res.done = r.sim.clockTick();
	return res;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_build_save_complete HUB.knav");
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
			test::require(test::settleBuildAltitude(probe.sim, at).empty(), "the site's altitude");
		}
		const Result plain = run(order, gd, data, nav, *shack, at, 0);
		for (const int how : {1, 2})
		{
			const char* const name = how == 1 ? "reload" : "fresh";
			const Result saved = run(order, gd, data, nav, *shack, at, how);
			std::cout << name << ": unsaved done at tick " << plain.done << "; saved at hp " << saved.hpAtSave << ", orders after load "
				<< saved.ordersAfterLoad << ", done at tick " << saved.done << "\n";
			test::require(saved.ordersAfterLoad > 0, std::string(name) + ": no construction order after the load");
			test::require(saved.done == plain.done, std::string(name) + ": the saved run completed at tick " + std::to_string(saved.done) + ", the unsaved at " + std::to_string(plain.done));
		}
		std::cout << "ksim_build_save_complete: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_build_save_complete: FAILED: " << e.what() << "\n";
		return 1;
	}
}
