// knav_special_made_nav: the made navmeshes of knav/special/ (kenshi-ffmi.140) hold together as data. Each polygon is convex in plan and wound
// counter-clockwise, flat or one plane; the Storm House's polygons meet edge for edge as drawn (ground floor, doorway, both stairs, roof), and its
// interior volume holds the room and not the roof or the street.
#include "special/special.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <set>
#include <utility>

namespace
{

using V3 = std::array<double, 3>;

void checkPolys(const knav::MadeNav& nav, const std::string& who)
{
	for (std::size_t p = 0; p < nav.polys.size(); ++p)
	{
		const auto& c = nav.polys[p].corners;
		const std::string at = who + " polygon " + std::to_string(p);
		test::require(c.size() >= 3, at + ": fewer than 3 corners");
		double area = 0;
		for (std::size_t i = 0; i < c.size(); ++i)
		{
			const V3& a = c[i];
			const V3& b = c[(i + 1) % c.size()];
			const V3& d = c[(i + 2) % c.size()];
			area += a[0] * b[2] - b[0] * a[2];
			// no right turn in plan (in line is fine: a corner on a neighbour's edge)
			const double turn = (b[0] - a[0]) * (d[2] - b[2]) - (b[2] - a[2]) * (d[0] - b[0]);
			test::require(turn > -1e-9, at + ": not convex at corner " + std::to_string((i + 1) % c.size()));
		}
		test::require(area > 0, at + ": wound clockwise");
		// one plane: every corner on the plane of the first three that are not in line
		V3 n{};
		for (std::size_t i = 1; i + 1 < c.size() && std::hypot(n[0], n[1], n[2]) < 1e-9; ++i)
		{
			const V3 u = { c[i][0] - c[0][0], c[i][1] - c[0][1], c[i][2] - c[0][2] };
			const V3 v = { c[i + 1][0] - c[0][0], c[i + 1][1] - c[0][1], c[i + 1][2] - c[0][2] };
			n = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0] };
		}
		const double len = std::hypot(n[0], n[1], n[2]);
		for (const V3& q : c)
			test::require(std::fabs((n[0] * (q[0] - c[0][0]) + n[1] * (q[1] - c[0][1]) + n[2] * (q[2] - c[0][2])) / len) < 1e-6, at + ": not flat");
	}
}

V3 centroid(const knav::solid::Poly& p)
{
	V3 m{};
	for (const V3& c : p)
		for (int k = 0; k < 3; ++k)
			m[k] += c[k] / p.size();
	return m;
}

// Clip `poly` by `solids` and check the pieces: they add up to the polygon, the outside ones lie outside and the inside ones inside, and every
// corner a cut made lies on a plane of a solid. The outside pieces' area.
double checkClip(const std::vector<knav::solid::Solid>& solids, const knav::solid::Poly& poly, const std::string& at)
{
	std::vector<knav::solid::Poly> in;
	const std::vector<knav::solid::Poly> out = knav::solid::clip(solids, poly, &in);
	double outArea = 0, inArea = 0;
	for (const auto& p : out)
	{
		outArea += knav::solid::area(p);
		test::require(!knav::solid::inside(solids, centroid(p), -1e-7), at + ": an outside piece is inside");
	}
	for (const auto& p : in)
	{
		inArea += knav::solid::area(p);
		test::require(knav::solid::inside(solids, centroid(p), 1e-7), at + ": an inside piece is outside");
	}
	const double whole = knav::solid::area(poly);
	test::require(std::fabs(outArea + inArea - whole) <= 1e-7 * std::max(1.0, whole), at + ": the pieces do not add up to the polygon");
	for (const std::vector<knav::solid::Poly>* side : { &out, static_cast<const std::vector<knav::solid::Poly>*>(&in) })
		for (const auto& p : *side)
			for (const V3& c : p)
			{
				bool known = std::any_of(poly.begin(), poly.end(), [&](const V3& q) { return std::hypot(q[0] - c[0], q[1] - c[1], q[2] - c[2]) < 1e-7; });
				for (const auto& s : solids)
					for (const auto& pl : s.planes)
						known = known || std::fabs(knav::solid::dot(pl.n, c) - pl.d) < 1e-7;
				test::require(known, at + ": a cut corner on no solid's plane");
			}
	return outArea;
}

} // namespace

int main()
{
	try
	{
		const knav::MadeNav* storm = knav::specialMadeNav("3384-TwoStorey.mod");
		test::require(storm != nullptr, "the Storm House has no made navmesh");
		test::require(knav::specialMadeNav("1111-gamedata.base") == nullptr, "the outpost has a made navmesh");
		checkPolys(*storm, "storm house");
		test::require(storm->polys.size() == 10, "storm house: " + std::to_string(storm->polys.size()) + " polygons, not 10");

		// polygons as listed: 0 floor in front of the stair, 1 strip west of its foot, 2 strip under its high end, 3 doorway, 4 inside stair up to
		// its 70 % line, 5 the rest of it (the hotspot), 6 outdoor stair, 7 roof east, 8 roof front, 9 roof west
		std::set<std::pair<std::size_t, std::size_t>> links;
		for (const knav::MadeNavLink& l : knav::madeNavLinks(*storm))
			links.insert({ l.a, l.b });
		const std::set<std::pair<std::size_t, std::size_t>> want = { { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 4 }, { 4, 5 }, { 3, 6 }, { 5, 7 }, { 7, 8 }, { 8, 9 } };
		for (const auto& [a, b] : want)
			test::require(links.count({ a, b }) == 1, "storm house: polygons " + std::to_string(a) + " and " + std::to_string(b) + " do not share an edge");
		test::require(links.size() == want.size(), "storm house: " + std::to_string(links.size()) + " shared edges, not " + std::to_string(want.size()));
		// one piece: every polygon reached from the floor
		std::set<std::size_t> reached = { 0 };
		for (bool grew = true; grew;)
		{
			grew = false;
			for (const auto& [a, b] : links)
				if (reached.count(a) != reached.count(b))
				{
					reached.insert(a);
					reached.insert(b);
					grew = true;
				}
		}
		test::require(reached.size() == storm->polys.size(), "storm house: not one piece");

		// the volume: the room (middle, a corner, head height by a wall, under the hatch) in; the roof, the street, under the floor, through a wall out
		const std::pair<V3, bool> points[] = {
			{ { 0, 30, 0 }, true }, { { -65, 5, -64 }, true }, { { 55, 60, 55 }, true }, { { 25, 65, -50 }, true },
			{ { 0, 72, 0 }, false }, { { -32, 5, 100 }, false }, { { 0, 3, 0 }, false }, { { 69, 60, 0 }, false }, { { 0, 30, -68 }, false },
		};
		for (const auto& [p, in] : points)
			test::require(knav::madeNavInterior(*storm, p) == in, "storm house: point " + std::to_string(p[0]) + "," + std::to_string(p[1]) + "," +
				std::to_string(p[2]) + (in ? " not inside" : " inside"));
		// every ground floor corner (not the doorway's outer edge) inside, every roof corner outside
		for (std::size_t p : { 0, 1, 2 })
			for (const V3& c : storm->polys[p].corners)
				test::require(knav::madeNavInterior(*storm, { c[0], c[1] + 1, c[2] }), "storm house: floor corner outside the volume");
		for (std::size_t p : { 7, 8, 9 })
			for (const V3& c : storm->polys[p].corners)
				test::require(!knav::madeNavInterior(*storm, { c[0], c[1] + 1, c[2] }), "storm house: roof corner inside the volume");

		// the tags: indoors agrees with the volume at each polygon's middle; floor -1 only outdoors; a hotspot is a ramp, never a door
		for (std::size_t p = 0; p < storm->polys.size(); ++p)
		{
			const knav::MadeNavPoly& poly = storm->polys[p];
			const std::string at = "storm house polygon " + std::to_string(p);
			V3 mid{};
			for (const V3& c : poly.corners)
				for (int k = 0; k < 3; ++k)
					mid[k] += c[k] / poly.corners.size();
			test::require(knav::madeNavInterior(*storm, { mid[0], mid[1] + 1, mid[2] }) == poly.interior, at + ": indoors tag disagrees with the volume");
			test::require(poly.floor >= -1 && poly.floor <= 4, at + ": floor out of range");
			test::require(poly.floor != -1 || !poly.interior, at + ": indoors with no floor");
			test::require(!poly.stairTop || poly.kind == knav::MadeNavPoly::Kind::Ramp, at + ": a hotspot that is not a ramp");
		}
		const int want_floor[] = { 0, 0, 0, 0, 0, 1, -1, 1, 1, 1 };
		for (std::size_t p = 0; p < storm->polys.size(); ++p)
			test::require(storm->polys[p].floor == want_floor[p] && storm->polys[p].stairTop == (p == 5), "storm house polygon " + std::to_string(p) + ": wrong tags");
		// the hotspot starts at the stairs part's 70 % line (part box y -3.867 .. 70.087)
		double low = 1e9;
		for (const V3& c : storm->polys[5].corners)
			low = std::min(low, c[1]);
		test::require(std::fabs(low - (-3.867 + 0.7 * (70.087 + 3.867))) < 1e-6, "storm house: the hotspot does not start at the 70 % line");

		// --- the base and the clips (kenshi-ffmi.141) ---
		const std::vector<knav::solid::Solid> base = knav::madeNavBaseSolids(*storm);
		const std::vector<knav::solid::Solid> room = knav::madeNavInteriorSolids(*storm);
		test::require(base.size() == storm->base.size() && base.size() == 11, "storm house: " + std::to_string(base.size()) + " base solids, not 11");
		// each solid holds its own corners (above its floor): its rings flat, its sides flat, convex (to 0.01 u: the data is written to 3 places)
		for (std::size_t i = 0; i < base.size(); ++i)
			for (const auto* ring : { &storm->base[i].a, &storm->base[i].b })
				for (const V3& c : *ring)
					if (c[1] >= storm->base[i].floor)
						test::require(knav::solid::inside(base[i], c, 0.01), "storm house base solid " + std::to_string(i) + ": a corner outside it (not flat or not convex)");
		// under the ground floor and the doorway is all base; the floor itself is its top
		for (std::size_t p : { 0, 1, 2, 3 })
			for (const V3& c : storm->polys[p].corners)
			{
				test::require(knav::solid::inside(base, { c[0], c[1] - 0.5, c[2] }), "storm house: no base under a floor corner");
				test::require(!knav::solid::inside(base, { c[0], c[1] + 0.5, c[2] }), "storm house: base over a floor corner");
			}
		// the gap beside the outdoor stair (the plinth's front block ended at x -44.0, the stair began at -41.3) is base now
		test::require(knav::solid::inside(base, { -42.5, -10, 80 }), "storm house: the gap beside the outdoor stair is open");
		// the outdoor stair: base just under its ramp, none just over it; its foot is the base's end
		const auto& ramp = storm->polys[6].corners;
		for (const double t : { 0.1, 0.5, 0.9 })
		{
			const V3 on = { ramp[0][0] + 1, ramp[1][1] + t * (ramp[2][1] - ramp[1][1]), ramp[1][2] + t * (ramp[2][2] - ramp[1][2]) };
			test::require(knav::solid::inside(base, { on[0], on[1] - 0.3, on[2] }), "storm house: no base under the outdoor stair");
			test::require(!knav::solid::inside(base, { on[0], on[1] + 0.3, on[2] }), "storm house: base over the outdoor stair");
		}
		test::require(!knav::solid::inside(base, { ramp[2][0] - 1, ramp[2][1] - 0.5, ramp[2][2] + 0.5 }), "storm house: base past the stair's foot");
		// pillar feet are cut flat at the bottom
		test::require(!knav::solid::inside(base, { -89.2, -61, 27 }), "storm house: a pillar foot under the base's bottom");
		test::require(knav::solid::inside(base, { -89.2, -50, 27 }), "storm house: no pillar west of the plinth");

		// ground: a flat sheet through the plinth, and a slope across the whole house, cut by the base
		checkClip(base, { { -200, -30, -200 }, { 200, -30, -200 }, { 200, -30, 200 }, { -200, -30, 200 } }, "flat ground");
		for (double x = -200; x < 200; x += 20)
			for (double z = -200; z < 200; z += 20)
			{
				const auto g = [](double gx, double gz) { return V3{ gx, -40 + 0.3 * gx + 0.1 * gz, gz }; };
				checkClip(base, { g(x, z), g(x + 20, z), g(x + 20, z + 20) }, "sloped ground");
				checkClip(base, { g(x, z), g(x + 20, z + 20), g(x, z + 20) }, "sloped ground");
			}
		// an outside wall pushed in through the east wall: its walkable top (y 40, x 40 .. 110, z -5 .. 5) keeps what lies beyond the leaning wall,
		// whose inside face is at x 64.7 at that height; its side and art faces clip the same way
		const double topOut = checkClip(room, { { 40, 40, -5 }, { 110, 40, -5 }, { 110, 40, 5 }, { 40, 40, 5 } }, "wall top");
		const double wallX = 69.70 - (40 - 4.115) / (66.085 - 4.115) * (69.70 - 61.05);
		test::require(std::fabs(topOut - (110 - wallX) * 10) < 0.5, "storm house: the wall's top keeps " + std::to_string(topOut) + " u2 outside, not " +
			std::to_string((110 - wallX) * 10));
		checkClip(room, { { 40, 4.5, 5 }, { 110, 4.5, 5 }, { 110, 40, 5 }, { 40, 40, 5 } }, "wall side");
		checkClip(room, { { 110, 4.5, -5 }, { 110, 4.5, 5 }, { 110, 40, 5 }, { 110, 40, -5 } }, "wall end");	// all outside
		test::require(checkClip(room, { { 110, 4.5, -5 }, { 110, 4.5, 5 }, { 110, 40, 5 }, { 110, 40, -5 } }, "wall end") > 355 * 0.999, "storm house: the wall's far end was cut");
	} catch (const std::exception& e) {
		std::cerr << "knav_special_made_nav: " << e.what() << "\n";
		return 1;
	}
	std::cout << "knav_special_made_nav: ok\n";
	return 0;
}
