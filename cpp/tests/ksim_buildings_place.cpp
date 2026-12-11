// Player buildings, Phase 1 (docs/reference/BUILDINGS_SLICE.md sections 2, 3, 12, 13): orders 90 build_check / 91 build_place with the
// checks the slice builds, the entity (hp 0, the record's materials, a PlayerTown), BUILDING 47 decoded by the client's own decoder
// (its trailing-bytes check catches layout drift), save, load and continue.
// argv[1]: the Hub navmesh cache (`knav_bake`, ctest fixture knav_cache).

#include "buildings_rig.hpp"
#include "hub_point.hpp"

#include <sstream>

namespace {

using namespace bt;

bool near(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc == 2, "usage: ksim_buildings_place HUB.knav");
		const kworld::LoadOrder order = kworld::vanillaLoadOrder(KENSHI_DATA);
		const auto gd = std::make_shared<const kdata::GameData>(kworld::loadMergedGameData(order));
		const std::shared_ptr<const CombatData> data = CombatData::build(*gd, KENSHI_DATA);
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::load(argv[1]);

		// ---- no player faction: no_faction, before anything else ----
		{
			SpawnOptions options;
			options.seed = 7;
			Simulation bare = Simulation::newGame(KENSHI_DATA, order, options);
			BuildOrder o;
			o.record = "4092-TwoStorey.mod";
			test::require(bare.checkBuildPlace(o) == "no_faction", "no faction: no_faction");
			std::cout << "no faction ok\n";
		}

		Rig r(order, gd, data, nav);
		test::require(r.buildingFrames == 0 && r.buildingIds().empty(), "connect: no BUILDING frame while there are no buildings");
		const kdata::Record* shack = r.byName("Small Shack");
		test::require(shack != nullptr, "the Small Shack record");
		const std::vector<std::string> unlocked = r.unlocked();
		test::require(std::find(unlocked.begin(), unlocked.end(), shack->stringID) != unlocked.end(), "the Small Shack is unlocked at the start");

		const std::optional<BuildOrder> found = r.findSite(shack->stringID);
		test::require(found.has_value(), "a valid Small Shack site exists in the scan");
		BuildOrder site = *found;
		std::cout << "site " << site.x << " " << site.y << " " << site.z << "\n";

		// ---- the refusals ----
		{
			const kdata::Record* wind = r.byName("Wind Generator");
			test::require(wind != nullptr && std::find(unlocked.begin(), unlocked.end(), wind->stringID) == unlocked.end(), "the Wind Generator is not unlocked at the start");
			BuildOrder o = site;
			o.record = wind->stringID;
			test::require(r.check(o) == "locked", "a locked record");
			o = site;
			o.record = "no-such-record";
			test::require(r.check(o) == "locked", "an unknown record is locked too");
			o = site;
			o.floor = 4;
			test::require(r.check(o) == "bad_value", "floor 4");
			o = site;
			o.qw = 0.0;
			test::require(r.check(o) == "bad_value", "a zero quaternion");
			o = site;
			o.y += 100.0;
			test::require(r.check(o) == "bad_value", "a site 100 above the ground");
			o = site;
			o.x = 400000.0;
			test::require(r.check(o) == "bad_value", "outside the world");
			// A record whose placement tests are not built is refused, never accepted: a mine, a well, a farm (furniture places since kenshi-00zbd.17: ksim_build_interior).
			for (const char* name : {"Stone Mine", "Well", "Vegetable Farm S"})
			{
				const kdata::Record* rec = r.byName(name);
				test::require(rec != nullptr, std::string("the ") + name + " record");
				o = site;
				o.record = rec->stringID;
				test::require(r.check(o) == "unsupported_site", std::string(name) + " is unsupported_site");
			}
			// Near a town: refused as unsupported_site until Q2 / Q3 are answered.
			double tx = 0.0, tz = 0.0;
			bool haveTown = false;
			r.sim.world().ecs().each([&](const state::TownState& t) { if (!haveTown && (t.x != 0.0 || t.z != 0.0)) { tx = t.x; tz = t.z; haveTown = true; } });
			test::require(haveTown, "a town to stand next to");
			o = site;
			o.x = tx + 100.0;
			o.z = tz;
			o.y = *r.sim.groundHeight(o.x, o.z);
			test::require(r.check(o) == "too_close_town", "100 units from a town: too_close_town");
			std::cout << "refusals ok\n";
		}

		// ---- the town test on the exe's live probes (item50_buildings.md), the radius, the ground and the slope rules ----
		{
			namespace bd = ksim::buildings;
			std::uint64_t faction = 0;
			r.sim.world().ecs().each([&](const state::Id& i, const state::PlayerFaction&) { faction = i.value; });
			const auto townAt = [&](const std::string& name, const kdata::Record*& rec, double& x, double& z)
			{
				rec = nullptr;
				for (const kdata::Record* t : gd->byType(kworld::itemTypeByName("TOWN")))
				{
					if (t->name == name)
						rec = t;
				}
				test::require(rec != nullptr, "the TOWN " + name);
				bool at = false;
				r.sim.world().ecs().each([&](const state::TownState& t) { if (t.rootSid == rec->stringID && !at) { x = t.x; z = t.z; at = true; } });
				test::require(at, name + " has a position");
			};
			// Along some direction the nearest town stays the one tested, so the boundary is exact there.
			const auto probe = [&](const std::string& town, const std::string& recordName, double blocked, double clear)
			{
				const kdata::Record* t = nullptr;
				double tx = 0.0, tz = 0.0;
				townAt(town, t, tx, tz);
				const kdata::Record* rec = r.byName(recordName);
				test::require(rec != nullptr, recordName);
				const bool creates = rec->boolOr("creates player town", true);
				for (int i = 0; i < 64; ++i)
				{
					const double a = i * 3.14159265358979 / 32.0;
					const std::string inside = r.sim.townBlocker(tx + blocked * std::cos(a), tz + blocked * std::sin(a), creates, faction);
					const std::string outside = r.sim.townBlocker(tx + clear * std::cos(a), tz + clear * std::sin(a), creates, faction);
					if (inside == t->stringID && outside.empty())
						return;
				}
				throw test::Failure(recordName + " vs " + town + ": no direction blocks at " + std::to_string(blocked) + " and clears at " + std::to_string(clear));
			};
			probe("Stoat", "Wind Generator", 6200.0, 6300.0); // TOWN, mult 1: 2500 x 2.5 = 6250
			probe("Stoat", "Campfire", 2400.0, 2600.0); // `creates player town` false: 2500 x 1.0
			probe("Ravaged Hamlet", "Wind Generator", 1900.0, 2100.0); // POI: the 2000 floor
			probe("Ravaged Hamlet", "Campfire", 400.0, 500.0); // flag false: 437.5, no floor
			test::require(!r.byName("Campfire")->boolOr("creates player town", true) && r.byName("Wind Generator")->boolOr("creates player town", true), "the probes' flags");
			test::require(bd::townRadius(2, 1.0) == 2500.0 && bd::townRadius(2, 0.05) == 2500.0 && bd::townRadius(2, 10.0) == 12500.0 && bd::townRadius(2, 0.2) == 500.0, "radius = base x clamped mult (below 0.1 reads 1.0)");
			test::require(bd::townRadius(3, 1.0) == 937.5 && bd::townRadius(4, 1.0) == 875.0 && bd::townRadius(9, 1.0) == 437.5 && bd::townRadius(0, 1.0) == 1250.0
				&& bd::townRadius(8, 1.0) == 0.0 && bd::townRadius(10, 1.0) == 0.0, "the base by type");
			test::require(bd::townBlocks(4, 875.0, 1999.0, true) && !bd::townBlocks(4, 875.0, 2001.0, true) && bd::townBlocks(9, 437.5, 1999.0, true) && bd::townBlocks(9, 437.5, 436.0, false) && !bd::townBlocks(9, 437.5, 500.0, false)
				&& !bd::townBlocks(8, 5000.0, 1.0, true), "RUINS / POI use k 1.0 with the 2000 floor; a marker never blocks");
			const bd::TownShape one = bd::playerTownShape({{100.0, 200.0}});
			test::require(one.x == 100.0 && one.z == 200.0 && one.radius == 1000.0, "one building: its own centre, radius clamped up to 1000");
			const bd::TownShape two = bd::playerTownShape({{0.0, 0.0}, {3000.0, 0.0}});
			test::require(two.x == 1500.0 && two.radius == 1700.0, "the mean centre and max(dist) + 200");
			test::require(bd::playerTownShape({{0.0, 0.0}, {100000.0, 0.0}}).radius == 20000.0 && bd::playerTownShape({}).radius == 2500.0, "radius clamps to 20000; no buildings reads 2500");
			// Q4: only LAND parts are tested, at 98.0
			test::require(bd::groundBlocked(1, 97.9) && !bd::groundBlocked(1, 98.0) && !bd::groundBlocked(0, -50.0) && !bd::groundBlocked(2, -50.0) && bd::groundBlocked(1, 0.0), "ground: LAND needs Y >= 98");
			// Q5: normal.y >= 0.2 always; with `match slope` a tilt above max slope refuses; without it the tilt is clamped
			const double flat[4] = {5, 5, 5, 5};
			const double mild[4] = {0, 0, 10, 10}; // tilt atan(10 / 20) = 26.6 degrees
			const double steep[4] = {0, 0, 100, 100}; // normal.y 0.196
			test::require(!bd::slopeBlocked(flat, 10, 10, true, 25) && bd::slopeBlocked(mild, 10, 10, true, 25) && !bd::slopeBlocked(mild, 10, 10, false, 25)
				&& !bd::slopeBlocked(mild, 10, 10, true, 30) && bd::slopeBlocked(steep, 10, 10, false, 25), "slope: match slope refuses above max slope, otherwise only normal.y < 0.2 does");
			test::require(near(bd::builderFactor(1), 1.0, 1e-12) && near(bd::builderFactor(2), 1.75, 1e-12) && near(bd::builderFactor(3), 2.3125, 1e-12) && near(bd::builderFactor(4), 2.734375, 1e-12)
				&& bd::builderFactor(100) < 4.0 && bd::builderFactor(0) == 0.0, "builders add with a 0.75^k damping");
			test::require(r.buildingIds().empty() && r.buildingFrames == 0, "checks change nothing");
			std::cout << "town and ground ok\n";
		}


		namespace bd = ksim::buildings;
		// ---- the headroom window on planar slopes (kenshi-00zbd.3, .32; kenshi-l40al): a Storm House, each part's own box ----
		{
			const kdata::Record* storm = gd->find("3384-TwoStorey.mod");
			test::require(storm != nullptr, "the Storm House record 3384-TwoStorey.mod");
			const std::vector<bd::HeadroomPart> parts = r.sim.footprintParts(*storm);
			test::require(!parts.empty(), "the Storm House has parts with affects footprint and collision");
			const double scale = storm->floatOr("scale", 1.0f);
			const double tol = storm->floatOr("vertical position tolerance", 0.0f);
			std::cout << "storm: parts " << parts.size() << " max slope " << storm->floatOr("max slope", 45.0f) << " match " << storm->boolOr("match slope", false) << " tol " << tol << " scale " << scale << "\n";
			// The old reading: every part boxed by the record's union box.
			std::vector<bd::HeadroomPart> unioned = parts;
			for (bd::HeadroomPart& u : unioned)
			{
				u.minX = u.minZ = 1e9;
				u.maxX = u.maxZ = -1e9;
				for (const bd::HeadroomPart& p : parts)
				{
					u.minX = std::min(u.minX, p.minX);
					u.maxX = std::max(u.maxX, p.maxX);
					u.minZ = std::min(u.minZ, p.minZ);
					u.maxZ = std::max(u.maxZ, p.maxZ);
				}
			}
			for (const bd::HeadroomPart& p : parts)
				std::cout << "  part above " << p.above << " fv " << p.footprintVertical << " ground type " << p.groundType << " box x " << p.minX << ".." << p.maxX << " z " << p.minZ << ".." << p.maxZ << " y " << p.minY << ".." << p.maxY << "\n";
			// A planar slope of `deg` along x; the ghost plane is tilted by min(deg, max slope) (the client's tilt, slope factor 1).
			const auto windowOn = [&](const std::vector<bd::HeadroomPart>& boxes, const kdata::Record& rec, double deg)
			{
				const double rad = 3.14159265358979323846 / 180.0;
				const double slope = std::tan(deg * rad);
				const double phi = (rec.boolOr("match slope", false) ? deg : std::min(deg, static_cast<double>(rec.floatOr("max slope", 45.0f)))) * rad;
				const double rot[3][3] = {{std::cos(phi), -std::sin(phi), 0.0}, {std::sin(phi), std::cos(phi), 0.0}, {0.0, 0.0, 1.0}};
				const double origin[3] = {0.0, 300.0, 0.0};
				return bd::headroomWindow(boxes, origin, rot, [&](double x, double) { return 300.0 + slope * x; }, rec.floatOr("scale", 1.0f), rec.floatOr("vertical position tolerance", 0.0f));
			};
			const auto red = [&](const std::vector<bd::HeadroomPart>& boxes, const kdata::Record& rec, double deg) { return bd::headroomBlocked(windowOn(boxes, rec, deg)); };
			const auto bound = [&](const std::vector<bd::HeadroomPart>& boxes)
			{
				double deg = 0.0;
				while (deg < 60.0 && !red(boxes, *storm, deg))
					deg += 0.05;
				return deg;
			};
			const bd::HeadroomWindow flatWindow = windowOn(parts, *storm, 0.0);
			const bd::HeadroomWindow flatUnion = windowOn(unioned, *storm, 0.0);
			std::cout << "storm planar bound: per part " << bound(parts) << " deg, union box " << bound(unioned) << " deg; flat L " << flatWindow.lower << " U " << flatWindow.upper << " (union L " << flatUnion.lower << " U " << flatUnion.upper << ")\n";
			test::require(bound(parts) > 22.0 && bound(parts) < 24.5 && bound(parts) > bound(unioned), "Storm House: the per-part boxes (23.3 degrees) bound the slope above the union box (21.8)");
			for (const double deg : {15.0, 25.0, 35.0})
			{
				const bd::HeadroomWindow w = windowOn(parts, *storm, deg);
				std::cout << "  slope " << deg << ": L " << w.lower << " U " << w.upper << "\n";
			}
			// max slope 9999 in the record copy: the ghost lies on the plane, green at 60 (S1 limit 78.5)
			kdata::Record slopeless = *storm;
			const float big = 9999.0f;
			kdata::FieldFloat field;
			field.key = "max slope";
			std::memcpy(field.value.data(), &big, 4);
			slopeless.floats.push_back(field);
			test::require(slopeless.floatOr("max slope", 0.0f) == 9999.0f, "the record copy carries max slope 9999");
			test::require(!red(parts, slopeless, 60.0), "max slope 9999: green at 60 degrees");
			// one-sided records: the tolerance fallback decides (sign: signed tol first, -|tol| second); a flat origin, a ramp of ground
			const std::vector<bd::HeadroomPart> belowOnly = {{false, -45.0, 0, -10, 10, 0, 1, -10, 10}};
			const std::vector<bd::HeadroomPart> aboveOnly = {{true, 0.0, 0, -10, 10, 0, 1, -10, 10}};
			const double flatRot[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
			const double zero[3] = {0.0, 300.0, 0.0};
			const auto ramp = [](double, double z) { return z > 0.0 ? 400.0 : 300.0; }; // ground 100 above the plane on the +z corners
			// below-only: U = min rel + 45 = 45; L = max rel - tol = 100 - tol: tol 60 passes, 20 does not
			test::require(!bd::headroomBlocked(bd::headroomWindow(belowOnly, zero, flatRot, ramp, 1.0, 60.0)) && bd::headroomBlocked(bd::headroomWindow(belowOnly, zero, flatRot, ramp, 1.0, 20.0)),
				"below-only: relief 100 over the plane: a tolerance of 60 passes (L = 100 - 60 <= U = 45), 20 does not");
			test::require(!bd::headroomBlocked(bd::headroomWindow(belowOnly, zero, flatRot, ramp, 1.0, 0.0)), "below-only: no tolerance, no fallback side: unbounded");
			// above-only: L = rel at fv 0 = 100; U = min rel + |tol| = 0 + |tol|: |tol| 150 passes, 50 does not, the sign is dropped on the U side
			test::require(!bd::headroomBlocked(bd::headroomWindow(aboveOnly, zero, flatRot, ramp, 1.0, -150.0)) && bd::headroomBlocked(bd::headroomWindow(aboveOnly, zero, flatRot, ramp, 1.0, -50.0)),
				"above-only: -|tol| widens the up side");
			std::cout << "headroom ok\n";
		}

		// ---- a real slope, end to end (kenshi-00zbd.35, .34): a vanilla Storm House is not_level there, the same house with max slope 9999 is valid ----
		{
			r.unlockAll();
			const kdata::Record* storm = gd->find("3384-TwoStorey.mod");
			const std::vector<bd::HeadroomPart> parts = r.sim.footprintParts(*storm);
			const std::vector<std::string> open = r.unlocked();
			test::require(std::find(open.begin(), open.end(), storm->stringID) != open.end(), "the Storm House is unlocked with every research");
			// The same data with `max slope` 9999 on the Storm House, in a second simulation of the same world.
			kdata::GameData patched = *gd;
			kdata::Record& copy = const_cast<kdata::Record&>(*patched.find(storm->stringID));
			const float big = 9999.0f;
			kdata::FieldFloat field;
			field.key = "max slope";
			std::memcpy(field.value.data(), &big, 4);
			copy.floats.push_back(field);
			test::require(copy.floatOr("max slope", 0.0f) == 9999.0f, "the patched record carries max slope 9999");
			const std::shared_ptr<const kdata::GameData> patchedData = std::make_shared<const kdata::GameData>(std::move(patched));
			std::ostringstream saved;
			r.sim.save(saved);
			std::istringstream in(saved.str());
			Simulation slopeless = Simulation::restore(World::load(KENSHI_DATA), in, {}, false, nullptr, patchedData);
			slopeless.enableCombat(data, Rig::settings());
			slopeless.enableNavigation(nav);
			double ux0 = 1e9, ux1 = -1e9, uz0 = 1e9, uz1 = -1e9;
			for (const bd::HeadroomPart& p : parts)
			{
				ux0 = std::min(ux0, p.minX);
				ux1 = std::max(ux1, p.maxX);
				uz0 = std::min(uz0, p.minZ);
				uz1 = std::max(uz1, p.maxZ);
			}
			const double rad = 3.14159265358979323846 / 180.0;
			struct Ghost
			{
				BuildOrder order;
				bd::HeadroomWindow window;
				double theta = 0.0;
				double ground = 0.0;
			};
			// The client's ghost at (x, z): tilted from up toward the terrain normal (the four corner heights of the union box) by at most `maxSlope`
			// degrees, its altitude pulled into the headroom window (within the 40 u the terrain test allows).
			const auto ghostAt = [&](double x, double z, double maxSlope) -> std::optional<Ghost>
			{
				double h[4];
				const double cx[4] = {ux0, ux1, ux1, ux0};
				const double cz[4] = {uz0, uz0, uz1, uz1};
				for (int i = 0; i < 4; ++i)
				{
					const std::optional<double> g = r.sim.groundHeight(x + cx[i], z + cz[i]);
					if (!g)
						return std::nullopt;
					h[i] = *g;
				}
				const double a = ux1 - ux0, b = uz1 - uz0;
				const double d1[3] = {a, h[2] - h[0], b}, d2[3] = {-a, h[3] - h[1], b};
				double n[3] = {d1[1] * d2[2] - d1[2] * d2[1], d1[2] * d2[0] - d1[0] * d2[2], d1[0] * d2[1] - d1[1] * d2[0]};
				const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
				const double sign = n[1] < 0.0 ? -1.0 / len : 1.0 / len;
				for (double& c : n)
					c *= sign;
				Ghost ghost;
				ghost.theta = std::acos(std::min(n[1], 1.0));
				const double tilt = std::min(ghost.theta, maxSlope * rad);
				const double axisLen = std::hypot(n[2], n[0]);
				BuildOrder& o = ghost.order;
				o.record = storm->stringID;
				o.x = x;
				o.z = z;
				if (axisLen > 1e-9 && tilt > 0.0)
				{
					o.qw = std::cos(tilt / 2.0);
					o.qx = n[2] / axisLen * std::sin(tilt / 2.0);
					o.qz = -n[0] / axisLen * std::sin(tilt / 2.0);
				}
				ghost.ground = *r.sim.groundHeight(x, z);
				const double w = o.qw, qx = o.qx, qz = o.qz; // qy is 0: the tilt axis lies in the plane
				const double rot[3][3] = {{1.0 - 2.0 * qz * qz, -2.0 * w * qz, 2.0 * qx * qz}, {2.0 * w * qz, 1.0 - 2.0 * (qx * qx + qz * qz), -2.0 * w * qx}, {2.0 * qx * qz, 2.0 * w * qx, 1.0 - 2.0 * qx * qx}};
				const double origin[3] = {x, ghost.ground, z};
				ghost.window = bd::headroomWindow(parts, origin, rot, [&](double px, double pz) { return std::max(100.0, r.sim.groundHeight(px, pz).value_or(0.0)); },
					storm->floatOr("scale", 1.0f), storm->floatOr("vertical position tolerance", 0.0f));
				const double lo = std::max(ghost.window.lower, -39.0), hi = std::min(ghost.window.upper, 39.0);
				o.y = ghost.ground + (lo <= hi ? 0.5 * (lo + hi) : 0.0);
				return ghost;
			};
			std::optional<Ghost> vanillaGhost, freeGhost;
			for (double step : {1500.0, 500.0})
			{
				for (double z = -60000.0; z < 60000.0 && !freeGhost; z += step)
				{
					for (double x = -60000.0; x < 60000.0 && !freeGhost; x += step)
					{
						const std::optional<Ghost> v = ghostAt(x, z, storm->floatOr("max slope", 45.0f));
						const std::optional<Ghost> f = ghostAt(x, z, 9999.0);
						if (v && f && v->theta > 12.0 * rad && v->theta < 40.0 * rad && r.sim.checkBuildPlace(v->order) == "not_level" && slopeless.checkBuildPlace(f->order).empty())
						{
							vanillaGhost = v;
							freeGhost = f;
						}
					}
				}
				if (freeGhost)
					break;
			}
			test::require(freeGhost.has_value(), "a sloped spot where the vanilla Storm House is not_level and max slope 9999 is valid");
			const BuildOrder& v = vanillaGhost->order;
			const BuildOrder& f = freeGhost->order;
			std::cout << "slope site " << f.x << " " << f.z << ": terrain tilt " << freeGhost->theta / rad << " deg; vanilla (tilt clamped to max slope) window L " << vanillaGhost->window.lower << " U " << vanillaGhost->window.upper
				<< "; max slope 9999 window L " << freeGhost->window.lower << " U " << freeGhost->window.upper << "\n";
			test::require(vanillaGhost->window.lower > vanillaGhost->window.upper, "the vanilla window is empty there (L > U)");
			// The client's tilt follows `max slope`, so the two records send different orders for one spot; the sim judges the plane it is sent.
			test::require(slopeless.checkBuildPlace(f).empty() && slopeless.checkBuildPlace(v) == "not_level", "max slope 9999: valid with the full-tilt order, the clamped-tilt order is still red");
			// kenshi-00zbd.34: an order outside [L, U] by more than the slack is refused even within the terrain test's 40 u; inside it passes.
			const bd::HeadroomWindow& w = freeGhost->window;
			int outside = 0;
			if (w.lower > -39.0 && w.lower < 1e17)
			{
				BuildOrder o = f;
				o.y = freeGhost->ground + w.lower - 3.0;
				test::require(slopeless.checkBuildPlace(o) == "bad_value", "an order 3 u below L: bad_value");
				o.y = freeGhost->ground + w.lower + 0.5;
				test::require(slopeless.checkBuildPlace(o).empty(), "an order 0.5 u above L is inside the window");
				++outside;
			}
			if (w.upper < 39.0 && w.upper > -1e17)
			{
				BuildOrder o = f;
				o.y = freeGhost->ground + w.upper + 3.0;
				test::require(slopeless.checkBuildPlace(o) == "bad_value", "an order 3 u above U: bad_value");
				++outside;
			}
			test::require(outside > 0, "the window has a bound inside the terrain tolerance to test against");
			std::cout << "slope ok\n";
		}

		// ---- overlap with a doorless world building (kenshi-00zbd.40): the original's PhysX overlap covers every world building ----
		{
			const auto& sites = r.sim.world().buildingSites();
			const auto& placements = r.sim.world().placements();
			const auto doored = [&](const kworld::PlacedInstance& p)
			{
				return std::any_of(sites.begin(), sites.end(), [&](const BuildingSite& s) { return std::fabs(s.originX - p.x) < 1.0 && std::fabs(s.originZ - p.z) < 1.0; });
			};
			BuildOrder o = site;
			bool found = false;
			for (const kworld::PlacedInstance& p : placements)
			{
				if (doored(p) || std::fabs(p.x) > 55000.0 || std::fabs(p.z) > 55000.0)
					continue;
				const std::optional<double> y = r.sim.groundHeight(p.x, p.z);
				if (!y)
					continue;
				o.x = p.x;
				o.z = p.z;
				o.y = *y;
				if (r.check(o) != "overlap")
					continue;
				// walk east until clear: the first free spot must follow an overlapping one
				bool clear = false;
				for (double d = 5.0; d < 800.0 && !clear; d += 5.0)
				{
					BuildOrder q = o;
					q.x += d;
					const std::optional<double> qy = r.sim.groundHeight(q.x, q.z);
					if (!qy)
						break;
					q.y = *qy;
					if (r.check(q).empty())
					{
						clear = true;
						std::cout << "doorless " << p.buildingID << " at " << p.x << " " << p.z << ": overlap at the origin, clear at +" << d << " east\n";
					}
				}
				if (clear)
				{
					found = true;
					break;
				}
			}
			test::require(found, "a doorless world building refuses a shack on it and passes one beside it");
			std::cout << "doorless overlap ok\n";
		}

		// ---- overlap with a wild deposit (kenshi-00zbd.46): a foliage mining node is a Building in the original ----
		{
			BuildOrder o = site;
			bool found = false;
			const kworld::ZoneCell hub = kworld::zoneCellOf(ks::kHubX, ks::kHubZ);
			for (int cz = hub.z - 2; cz <= hub.z + 2 && !found; ++cz)
			{
				for (int cx = hub.x - 2; cx <= hub.x + 2 && !found; ++cx)
				{
					for (const ProducerSite& wild : r.sim.wildProducerSites(cx, cz))
					{
						if (wild.boxMaxX <= wild.boxMinX)
							continue;
						const double mx = 0.5 * (wild.boxMinX + wild.boxMaxX), mz = 0.5 * (wild.boxMinZ + wild.boxMaxZ);
						const std::optional<double> y = r.sim.groundHeight(mx, mz);
						if (!y)
							continue;
						o.x = mx;
						o.z = mz;
						o.y = *y;
						if (r.check(o) != "overlap")
							continue;
						for (double d = 5.0; d < 300.0 && !found; d += 5.0)
						{
							BuildOrder q = o;
							q.x += d;
							const std::optional<double> qy = r.sim.groundHeight(q.x, q.z);
							if (!qy)
								break;
							q.y = *qy;
							if (r.check(q).empty())
							{
								found = true;
								std::cout << "wild " << wild.recordSid << " at " << mx << " " << mz << ": overlap at the centre, clear at +" << d << " east\n";
							}
						}
						if (found)
							break;
					}
				}
			}
			test::require(found, "a wild deposit refuses a shack on it and passes one beside it");
			std::cout << "wild overlap ok\n";
		}

		// ---- a character in the way, then the dry run, then the placement ----
		{
			const std::uint64_t who = r.squad.players[0];
			state::Fighter& f = r.fighter(who);
			const double ox = f.x, oy = f.y, oz = f.z;
			f.x = site.x;
			f.y = site.y;
			f.z = site.z;
			test::require(r.check(site) == "characters_in_way", "a character on the site");
			f.x = ox;
			f.y = oy;
			f.z = oz;
			test::require(r.check(site).empty(), "the dry run on the free site is answered with event 9");
			r.tick(3);
			test::require(r.buildingIds().empty() && r.buildingFrames == 0, "build_check creates nothing and sends nothing");
		}

		const std::uint64_t id = r.placeOk(site);
		const state::PlayerBuilding* b = r.building(id);
		test::require(b != nullptr && b->recordSid == shack->stringID, "the entity holds the record");
		test::require(b->hp == 0.0 && !b->built && b->maxHp == 5.0 && b->workers == 0 && !b->paused && b->switchedOn, "a new site: hp 0, not built, maxHp 5");
		const auto cost = buildings::buildingCost(*shack);
		test::require(b->mats == cost && cost.size() >= 1 && buildings::totalMaterials(cost) == 5, "the materials are the record's construction list, none delivered");
		test::require(b->status == buildings::kNeedsMaterials, "at the material cap with nothing delivered");
		test::require(b->town != 0, "the shack creates a player town");
		std::uint64_t townMembers = 0;
		std::string townName;
		r.sim.world().ecs().each([&](const state::Id& i, const state::PlayerTown& t)
		{
			if (i.value == b->town)
			{
				townName = t.name;
				townMembers = t.members.size() == 1 && t.members[0] == id && t.owner == b->ownerFaction ? 1 : 0;
			}
		});
		{
			double radius = 0.0, tx = 0.0, tz = 0.0;
			r.sim.world().ecs().each([&](const state::Id& i, const state::PlayerTown& t) { if (i.value == b->town) { radius = t.radius; tx = t.x; tz = t.z; } });
			test::require(radius == 1000.0 && tx == site.x && tz == site.z, "one building: the town is centred on it with radius 1000");
		}
		test::require(townName == "Your Outpost" && townMembers == 1, "the town is \"Your Outpost\" with the building as its member");
		test::require(r.buildingFrames == 1 && r.buildingIds().size() == 1, "one BUILDING frame on first sight");
		{
			const auto& d = r.dec.buildings.at(id);
			test::require(r.dec.str(d.record) == shack->stringID, "wire: record");
			test::require(d.owner == b->ownerFaction && d.town == b->town, "wire: owner is the faction Id (u64), town the PlayerTown Id");
			test::require(near(d.pos[0], site.x, 0.01) && near(d.pos[1], site.y, 0.01) && near(d.pos[2], site.z, 0.01) && d.rot[0] == 1.0f && d.rot[1] == 0.0f, "wire: placement");
			test::require(d.floor == 0 && d.status == buildings::kNeedsMaterials && d.flags == 8u, "wire: floor, status, flags (switchedOn only)");
			test::require(d.progress == 0.0f && d.rate == 0.0f && d.hp == 0.0f && d.maxHp == 5.0f, "wire: progress, rate, hp, maxHp");
			test::require(d.materials.size() == cost.size() && r.dec.str(d.materials[0].item) == cost[0].itemSid && d.materials[0].have == 0
				&& d.materials[0].need == cost[0].need, "wire: the material rows");
			test::require(d.quality == 1.0f && d.powerValue == 0.0f && d.efficiency == 0.0f && d.workers == 0 && d.version == 1, "wire: neutral power / worker / efficiency fields, quality 1.0, version 1");
		}
		r.buildingFrames = 0;
		r.tick(200);
		test::require(r.buildingFrames == 0, "no resend while nothing changes");
		test::require(r.check(site) == "overlap", "the same site again: overlap");
		BuildOrder again = site;
		again.record = shack->stringID;
		test::require(r.place(again) == "overlap", "build_place on it: overlap");
		std::cout << "place ok\n";

		// ---- a reconnect re-sends it; save, load and continue ----
		{
			std::ostringstream saved;
			r.sim.save(saved);
			std::istringstream in(saved.str());
			Simulation loaded = Simulation::restore(World::load(KENSHI_DATA), in, {}, false, nullptr, r.sim.gameData());
			loaded.enableCombat(data, Rig::settings());
			loaded.enableNavigation(nav);
			test::require(loaded.stateHash() == r.sim.stateHash(), "the hash changed across save and load");
			const auto views = loaded.playerBuildings();
			test::require(views.size() == 1 && views[0].id == id && views[0].record == shack->stringID && views[0].version == 1 && views[0].town == b->town,
				"the building is in the save");
			::simlink::SimLinkDecoder dec2;
			ks::Session s2(loaded, r.context);
			std::vector<std::uint8_t> bytes;
			ks::BinaryWriter w(bytes);
			s2.begin(w);
			Buf hello;
			hello.put<std::uint32_t>(ks::kMagic).put<std::uint16_t>(ks::kProtocol).put<std::uint8_t>(0).put<std::uint64_t>(r.context.dataHash).str("test");
			test::require(s2.onFrame(ks::kHello, hello.bytes.data(), hello.bytes.size(), w), "hello refused");
			s2.sendTick(w, true);
			for (std::size_t at = 0; at < bytes.size();)
			{
				std::uint32_t len = 0;
				std::memcpy(&len, &bytes[at], 4);
				const std::vector<std::uint8_t> view = test::clientFrame(&bytes[at], 4u + len);
				test::require(dec2.feed(view.data(), view.size()), "decoder: " + dec2.error());
				at += 4 + len;
			}
			test::require(dec2.buildings.count(id) == 1 && dec2.buildings.at(id).owner == r.dec.buildings.at(id).owner, "the connect after a load carries the building");
			r.sim.run(100);
			loaded.run(100);
			test::require(loaded.stateHash() == r.sim.stateHash(), "save, load and continue differs from the uninterrupted run");
			std::cout << "save ok\n";
		}
		std::cout << "ksim_buildings_place ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_buildings_place FAILED: " << e.what() << "\n";
		return 1;
	}
}
