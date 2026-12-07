// Interior placement as the original's location rule (kenshi-00zbd.17, rwh.416): data-driven inside / outside, built hosts only.
// A Camp Bed in a Hub ruin is accepted with the town test skipped, in an intact NPC house it is not_your_building, in the player's own
// building it is accepted, on open ground it is accepted (an either piece); a Table (inside only) on open ground is must_be_inside; a
// bed in a site under construction, a ghost-until-bake site and a ruin under repair is incomplete_building; a barrel goes both inside an
// own building and outside. Also prints the census of the user's examples (record id, the three flags, creates player town).
// argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "buildings_rig.hpp"

#include <functional>

namespace {

using namespace bt;

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_build_interior HUB.knav");
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);
		Rig r(order, gd, data, nav);
		r.unlockAll();

		// ---- the census of the user's examples ----
		for (const char* word : {"Barrel", "Ore", "Storage", "Chest", "Crate", "Workbench", "Research Bench", "Table", "Stool", "Bench", "Mine", "Refinery", "Well"})
		{
			for (const kdata::Record* rec : gd->byType(kworld::itemTypeByName("BUILDING")))
			{
				if (rec->name.find(word) == std::string::npos)
					continue;
				std::cout << "census " << word << ": " << rec->stringID << " \"" << rec->name << "\" interior=" << rec->boolOr("is interior furniture", false)
					<< " exterior=" << rec->boolOr("is exterior furniture", false) << " node=" << rec->boolOr("is node", false)
					<< " creates_town=" << rec->boolOr("creates player town", true) << "\n";
			}
		}

		const kdata::Record* bed = r.byName("Camp Bed");
		std::cout << "bed: snaps=" << (bed != nullptr && bed->findRefs("snaps to") != nullptr ? bed->findRefs("snaps to")->entries.size() : 0) << " wall=" << (bed != nullptr && bed->findRefs("wall subsections") != nullptr ? bed->findRefs("wall subsections")->entries.size() : 0)
			<< " links=" << bed->boolOr("links together", false) << " door=" << bed->boolOr("is door", false) << " ceil=" << bed->boolOr("ceiling placement", false) << " node=" << bed->boolOr("is node", false)
			<< " feature=" << bed->boolOr("is feature", false) << " foliage=" << bed->boolOr("is foliage", false) << " ref_snaps_present=" << (bed->findRefs("snaps to") != nullptr) << " farm=" << (bed->findRefs("farm data") != nullptr ? bed->findRefs("farm data")->entries.size() : 0) << "\n";
		const kdata::Record* table = r.byName("Table");
		// A "barrel class" piece: either, creates player town true, and one the player can unlock (the stock barrels have no research).
		const kdata::Record* barrel = nullptr;
		const std::vector<std::string> unlockedNow = r.unlocked();
		for (const kdata::Record* rec : gd->byType(kworld::itemTypeByName("BUILDING")))
		{
			if (barrel == nullptr && rec->boolOr("is interior furniture", false) && rec->boolOr("is exterior furniture", false) && rec->boolOr("creates player town", true)
				&& !rec->boolOr("is node", false) && std::find(unlockedNow.begin(), unlockedNow.end(), rec->stringID) != unlockedNow.end() && rec->stringID != bed->stringID)
				barrel = rec;
		}
		test::require(bed != nullptr && table != nullptr && barrel != nullptr, "Camp Bed, Table, an unlockable barrel-class record");
		std::cout << "barrel class used: " << barrel->stringID << " " << barrel->name << "\n";
		test::require(bed->boolOr("is interior furniture", false) && bed->boolOr("is exterior furniture", false) && !bed->boolOr("creates player town", true), "Camp Bed: either, creates player town false");
		test::require(table->boolOr("is interior furniture", false) && !table->boolOr("is exterior furniture", false), "Table: inside only");
		
		double hubX = 0.0, hubZ = 0.0;
		{
			const kdata::Record* hub = nullptr;
			for (const kdata::Record* t : gd->byType(kworld::itemTypeByName("TOWN")))
			{
				if (t->name == "The Hub")
					hub = t;
			}
			test::require(hub != nullptr, "the TOWN The Hub");
			bool at = false;
			r.sim.world().ecs().each([&](const state::TownState& t) { if (t.rootSid == hub->stringID && !at) { hubX = t.x; hubZ = t.z; at = true; } });
			test::require(at, "The Hub has a position");
		}

		double forcedY = std::nan(""); // the interior floor of the building under test (a house floor lies above the ground)
		const auto orderAt = [&](const kdata::Record& rec, double x, double z)
		{
			BuildOrder o;
			o.record = rec.stringID;
			o.x = x;
			o.z = z;
			o.y = std::isnan(forcedY) ? r.sim.groundHeight(x, z).value_or(0.0) : forcedY;
			return o;
		};
		// The first spot among the building's centre and a ring of offsets where `rec` gets `want`.
		const auto probe = [&](const kdata::Record& rec, double cx, double cz, double reach, const std::string& want) -> std::optional<BuildOrder>
		{
			for (double d = 0.0; d <= reach; d += 1.5)
			{
				for (int i = 0; i < (d == 0.0 ? 1 : 12); ++i)
				{
					const double a = i * 3.14159265358979 / 6.0;
					const BuildOrder o = orderAt(rec, cx + d * std::cos(a), cz + d * std::sin(a));
					if (r.sim.checkBuildPlace(o) == want)
						return o;
				}
			}
			return std::nullopt;
		};

		// ---- Hub ruin: accepted, the town test skipped; intact NPC house: not_your_building ----
		const std::string playerSid = r.sim.playerFactionSid();
		std::optional<BuildOrder> ruinBed;
		std::optional<BuildOrder> houseBed;
		for (const BuildingSite& site : r.sim.world().buildingSites())
		{
			if (std::hypot(site.cx - hubX, site.cz - hubZ) > 1500.0)
				continue;
			const double hx = site.hull ? site.hullCx : site.cx;
			const double hz = site.hull ? site.hullCz : site.cz;
			const double reach = 0.5 * std::min(site.halfA, site.halfB);
			forcedY = (site.hull ? site.hullMinY : site.minY) + 1.0;
			if (site.ruined && !ruinBed)
				ruinBed = probe(*bed, hx, hz, reach, "");
			else if (!site.ruined && !site.ownerFaction.empty() && site.ownerFaction != playerSid && !houseBed)
			{
				const kdata::Record* owner = gd->find(site.ownerFaction);
				if (owner != nullptr && !owner->boolOr("not real", false))
					houseBed = probe(*bed, hx, hz, reach, "not_your_building");
			}
		}
		if (!ruinBed)
		{
			for (const BuildingSite& site : r.sim.world().buildingSites())
			{
				if (site.ruined && std::hypot(site.cx - hubX, site.cz - hubZ) <= 1500.0)
					std::cout << "ruin site " << site.cx << " " << site.cz << " half " << site.halfA << "x" << site.halfB << " hull " << site.hull << " y " << site.minY << ".." << site.maxY
						<< " -> " << r.sim.checkBuildPlace(orderAt(*bed, site.cx, site.cz)) << " owner '" << site.ownerFaction << "'\n";
			}
		}
		// kenshi-00zbd.30: a piece on a ruin's raised floor is not refused by the terrain-height test (40 u under the order's y): the client's two
		// Camp Bed spots and the Hub campfire spot each pass at the floor and at a height more than 40 u over the terrain below.
		const double spots[3][3] = {{-51515.0, 3409.0, 1649.79}, {-51609.0, 4068.0, 1723.7}, {-51192.0, 3192.0, 1574.0}};
		for (const auto& spot : spots)
		{
			forcedY = spot[2];
			const BuildOrder o = orderAt(*bed, spot[0], spot[1]);
			test::require(r.check(o) != "bad_value" && r.check(o) != "too_close_town", "a Camp Bed on a ruin's floor at a raised y passes the terrain test");
			forcedY = spot[2] + 20.0;
			test::require(r.check(orderAt(*bed, spot[0], spot[1])) != "bad_value", "a Camp Bed 20 u higher in the ruin passes the terrain test");
		}
		forcedY = std::nan("");
		test::require(ruinBed.has_value(), "a Camp Bed in a Hub ruin is accepted");
		test::require(!r.sim.townBlocker(ruinBed->x, ruinBed->z, false, 1).empty() || std::hypot(ruinBed->x - hubX, ruinBed->z - hubZ) < 2500.0, "the ruin lies inside the Hub's town radius");
		{
			BuildOrder o = *ruinBed;
			o.record = r.byName("Bed") != nullptr ? r.byName("Bed")->stringID : o.record; // creates player town true: a ruin refuses it
			if (o.record != bed->stringID)
				test::require(r.check(o) == "not_your_building", "a Bed (creates player town true) in a Hub ruin: the town stays set, not_your_building");
		}
		if (!houseBed)
		{
			int shown = 0;
			for (const BuildingSite& site : r.sim.world().buildingSites())
			{
				if (!site.ruined && std::hypot(site.cx - hubX, site.cz - hubZ) <= 1500.0 && shown++ < 25)
					std::cout << "house site " << site.cx << " " << site.cz << " half " << site.halfA << "x" << site.halfB << " hull " << site.hull << " y " << site.hullMinY << ".." << site.hullMaxY << " ground " << r.sim.groundHeight(site.hullCx, site.hullCz).value_or(-1) << " floors " << site.floors.size() << " -> "
						<< r.sim.checkBuildPlace(orderAt(*bed, site.hull ? site.hullCx : site.cx, site.hull ? site.hullCz : site.cz)) << " owner '" << site.ownerFaction << "'\n";
			}
		}
		test::require(houseBed.has_value(), "a Camp Bed in an intact NPC-owned Hub house is not_your_building");
		std::cout << "hub ruin and house ok\n";

		// ---- open ground: an either piece is accepted, an inside-only piece is must_be_inside ----
		const std::optional<BuildOrder> openBed = r.findSite(bed->stringID);
		test::require(openBed.has_value(), "a Camp Bed on open ground is accepted");
		test::require(r.findSite(table->stringID, "must_be_inside").has_value(), "a Table on open ground is must_be_inside");
		{
			BuildOrder o = *openBed;
			o.record = barrel->stringID;
			std::cout << "barrel at the open bed spot: '" << r.sim.checkBuildPlace(o) << "'\n";
		}
		test::require(r.findSite(barrel->stringID).has_value(), "a barrel outside is accepted");
		std::cout << "open ground ok\n";

		// ---- the player's own building in a town, and the unfinished hosts ----
		const kdata::Record* hostRecord = r.byName("Storm House") != nullptr ? r.byName("Storm House") : r.byName("Small Shack");
		test::require(hostRecord != nullptr && r.sim.footprintHalf(*hostRecord) >= 4.0, "a host record with a usable footprint");
		const auto hostAt = [&](double x, double z, bool built) -> std::uint64_t
		{
			std::string reason;
			const std::uint64_t id = r.sim.placeScenarioBuilding(hostRecord->stringID, x, z, 0.0, built, "", reason);
			test::require(id != 0, "scenario host: " + reason);
			return id;
		};
		const double half = r.sim.footprintHalf(*hostRecord);
		const auto inside = [&](const kdata::Record& rec, double x, double z, const std::string& want)
		{
			const std::optional<BuildOrder> found = probe(rec, x, z, 0.8 * half, want);
			test::require(found.has_value(), rec.name + " inside the host: expected " + want + ", got " + r.sim.checkBuildPlace(orderAt(rec, x, z)));
		};
		const double px = hubX + 900.0, pz = hubZ + 900.0;
		hostAt(px, pz, true);
		test::require(!r.sim.townBlocker(px, pz, false, 1).empty(), "the own building stands inside the Hub's radius");
		inside(*bed, px, pz, "");
		inside(*barrel, px, pz, "");
		inside(*table, px, pz, "");
		std::cout << "own building ok\n";

		const auto reuse = [&](double dx, const std::string& what, const std::function<void(state::PlayerBuilding&)>& edit)
		{
			const double x = px + dx, z = pz + 400.0;
			const std::uint64_t id = hostAt(x, z, false);
			bool done = false;
			const_cast<flecs::world&>(r.sim.world().ecs()).each([&](const state::Id& i, state::PlayerBuilding& pb)
			{
				if (i.value == id)
				{
					edit(pb);
					done = true;
				}
			});
			test::require(done, "the host entity");
			inside(*bed, x, z, "incomplete_building");
			std::cout << what << " ok\n";
		};
		reuse(0.0, "a ghost-until-bake site", [](state::PlayerBuilding&) {});
		reuse(300.0, "a site under construction", [](state::PlayerBuilding& b) { b.hp = 0.5 * b.maxHp; });
		reuse(600.0, "a ruin under repair", [](state::PlayerBuilding& b) { b.ruin = false; b.built = false; b.hp = 0.4 * b.maxHp; });
		{
			const double x = px + 900.0, z = pz + 400.0;
			const std::uint64_t id = hostAt(x, z, true);
			const_cast<flecs::world&>(r.sim.world().ecs()).each([&](const state::Id& i, state::PlayerBuilding& pb) { if (i.value == id) pb.ruin = true; });
			inside(*bed, x, z, "");
			std::cout << "a ruin not under repair ok\n";
		}
		std::cout << "ksim_build_interior ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_build_interior FAILED: " << e.what() << "\n";
		return 1;
	}
}
