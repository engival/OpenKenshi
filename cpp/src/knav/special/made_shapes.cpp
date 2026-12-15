// Special-case action: made shapes (the ramp sheet, the decks) and the ground's cutters from them (kenshi-ffmi.77; moved out of zone_doors.cpp, kenshi-ffmi.135). Parameters: special.hpp MadeShapesSpec; entries: registry.cpp.
#include "special.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <vector>

namespace knav
{

// Shape replacements for a special-case building (user 2026-12-07: "implement my original idea for "make your own mesh" on the outer ring... except
// for the bottom tier. The bottom is a simple walkable deck, that goes into a complex ramp with a bump on it. We can eliminate the bump, and simplify
// the ramp to a single polygon. (even if it doesn't match that little elbow the the original collision mesh has)"). Returns the building's local
// shapes with those replaced, or nothing when no row applies. The surface generator alone reads them: the ground bake keeps the placed shapes.
//  - the ramp (the ground floor's one solid walkable shape): its lowest top edge, carried straight up its own direction to the floor plate's outer
//    edge, at the plate's height there; the plate's corners between the two ends are corners of it. One open sheet, no bump, no solid.
//  - the first floor's deck: the floor-level triangles wholly beyond the probe circle go (deck and bevel); a flat ring of `sides` takes their place,
//    from their nearest point out to their farthest less `deckInset`.
std::vector<kworld::WorldShape> specialShapes(const kworld::AreaBuilding& building, std::size_t* madeRamp)
{
	if (madeRamp != nullptr)
		*madeRamp = static_cast<std::size_t>(-1);
	const bool log = specialLog();
	if (!building.localShapes || building.nav.ruined)
		return {};
	const SpecialBuilding* special = findSpecial(building.placed.buildingID);
	if (special == nullptr || !special->shapes)
		return {};
	const MadeShapesSpec* entry = &*special->shapes;
	constexpr double kTau = 6.283185307179586;
	using V3 = std::array<double, 3>;
	const auto corner = [](const kworld::WorldShape& shape, std::size_t index) { return V3{ shape.vertices[3 * index], shape.vertices[3 * index + 1], shape.vertices[3 * index + 2] }; };
	// twice a triangle's area in plan, signed: which way round an up-facing triangle goes is read off the building's own shapes
	const auto turn = [](const V3& a, const V3& b, const V3& c) { return (b[2] - a[2]) * (c[0] - a[0]) - (b[0] - a[0]) * (c[2] - a[2]); };
	const auto fanHub = [&](const kworld::WorldShape& shape, V3& hub)
	{
		std::map<std::array<float, 3>, std::size_t> count;
		for (const std::uint32_t i : shape.indices)
			++count[{ shape.vertices[3 * i], shape.vertices[3 * i + 1], shape.vertices[3 * i + 2] }];
		std::size_t most = 0;
		for (const auto& [v, n] : count)
			if (n > most)
			{
				most = n;
				hub = { v[0], v[1], v[2] };
			}
		return most;
	};
	const auto finish = [](kworld::WorldShape& shape, const std::vector<V3>& points)
	{
		shape.vertices.clear();
		shape.indices.clear();
		shape.min = { 1e30f, 1e30f, 1e30f };
		shape.max = { -1e30f, -1e30f, -1e30f };
		for (const V3& p : points)
		{
			shape.indices.push_back(static_cast<std::uint32_t>(shape.indices.size()));
			for (int k = 0; k < 3; ++k)
			{
				shape.vertices.push_back(static_cast<float>(p[k]));
				shape.min[k] = std::min(shape.min[k], static_cast<float>(p[k]));
				shape.max[k] = std::max(shape.max[k], static_cast<float>(p[k]));
			}
		}
	};
	std::vector<kworld::WorldShape> shapes = *building.localShapes;
	// the ground floor's plate (the fan with most spokes) and the first floor (the lowest upper fan)
	const kworld::WorldShape* plate = nullptr;
	std::size_t plateSpokes = 0, plateAt = shapes.size(), upperAt = shapes.size(), rampAt = shapes.size(), ramps = 0;
	V3 axis{}, upperHub{ 0, 1e30, 0 };
	for (std::size_t s = 0; s < shapes.size(); ++s)
	{
		const kworld::WorldShape& shape = shapes[s];
		if (shape.use != kworld::NavUse::Walkable || shape.stairPart || shape.furniture)
			continue;
		if (shape.solid && !shape.upperPart)
		{
			rampAt = s;
			++ramps;
			continue;
		}
		V3 hub{};
		const std::size_t spokes = fanHub(shape, hub);
		if (!shape.upperPart && spokes > plateSpokes)
		{
			plateSpokes = spokes;
			plate = &(*building.localShapes)[s];
			plateAt = s;
			axis = hub;
		}
		if (shape.upperPart && spokes >= 8 && hub[1] < upperHub[1])
		{
			upperHub = hub;
			upperAt = s;
		}
	}
	if (plate == nullptr || plateSpokes < 8)
		return {};
	bool changed = false;
	// the plate's outline: edges of one triangle only, among its triangles at the floor's height (the shape goes on down as a skirt)
	std::map<std::pair<std::array<float, 3>, std::array<float, 3>>, int> edges;
	for (std::size_t t = 0; t + 2 < plate->indices.size(); t += 3)
	{
		bool level = true;
		for (int k = 0; k < 3; ++k)
			level = level && std::abs(plate->vertices[3 * plate->indices[t + k] + 1] - axis[1]) < 1.0;
		if (!level)
			continue;
		for (int k = 0; k < 3; ++k)
		{
			const std::uint32_t i = plate->indices[t + k], j = plate->indices[t + (k + 1) % 3];
			std::array<float, 3> a{ plate->vertices[3 * i], plate->vertices[3 * i + 1], plate->vertices[3 * i + 2] }, b{ plate->vertices[3 * j], plate->vertices[3 * j + 1], plate->vertices[3 * j + 2] };
			if (b < a)
				std::swap(a, b);
			++edges[{ a, b }];
		}
	}
	// The deck's own outline (user 2026-12-08, on making the ground floor's apron too: "Yeah"): the plate's outline moved in past the railings, the closed
	// boxes that stand on its edges, so no railing's box cuts the deck and leaves a stub beside the ramp. The plate's level triangles become a fan to
	// that outline; the ramp below joins it.
	if (entry->railInset > 0)
	{
		const auto toOutline = [&](double x, double z)
		{
			double nearest = 1e30;
			for (const auto& [edge, uses] : edges)
			{
				if (uses != 1)
					continue;
				const double ux = double(edge.second[0]) - edge.first[0], uz = double(edge.second[2]) - edge.first[2], len = ux * ux + uz * uz;
				const double f = len > 0 ? std::clamp(((x - edge.first[0]) * ux + (z - edge.first[2]) * uz) / len, 0.0, 1.0) : 0.0;
				nearest = std::min(nearest, std::hypot(edge.first[0] + f * ux - x, edge.first[2] + f * uz - z));
			}
			return nearest;
		};
		double thick = 0;
		std::size_t rails = 0;
		for (std::size_t s = 0; s < shapes.size(); ++s)
		{
			const kworld::WorldShape& shape = shapes[s];
			if (s == plateAt || s == rampAt || shape.upperPart || shape.stairPart || shape.furniture || !shape.closed || shape.use != kworld::NavUse::Walkable || shape.min[1] > axis[1] || shape.max[1] < axis[1])
				continue;
			double far = 0;
			for (std::size_t v = 0; v + 2 < shape.vertices.size(); v += 3)
				far = std::max(far, toOutline(shape.vertices[v], shape.vertices[v + 2]));
			if (far < 10.0)
			{
				thick = std::max(thick, far);
				++rails;
			}
		}
		// the outline's corners in order round the axis, those on a straight run left out
		std::vector<V3> ring;
		for (const auto& [edge, uses] : edges)
			if (uses == 1)
				for (const std::array<float, 3>& q : { edge.first, edge.second })
					if (std::none_of(ring.begin(), ring.end(), [&](const V3& r) { return std::hypot(r[0] - q[0], r[2] - q[2]) < 0.05; }))
						ring.push_back({ q[0], q[1], q[2] });
		std::sort(ring.begin(), ring.end(), [&](const V3& a, const V3& b) { return std::atan2(a[2] - axis[2], a[0] - axis[0]) < std::atan2(b[2] - axis[2], b[0] - axis[0]); });
		for (std::size_t i = 0; ring.size() > 3 && i < ring.size();)
		{
			const V3& a = ring[(i + ring.size() - 1) % ring.size()], & b = ring[i], & c = ring[(i + 1) % ring.size()];
			const double ux = b[0] - a[0], uz = b[2] - a[2], vx = c[0] - b[0], vz = c[2] - b[2];
			if (std::abs(ux * vz - uz * vx) < 0.02 * std::hypot(ux, uz) * std::hypot(vx, vz))
				ring.erase(ring.begin() + i);
			else
				++i;
		}
		double plateUp = 0;
		std::vector<V3> kept;
		for (std::size_t t = 0; t + 2 < plate->indices.size(); t += 3)
		{
			const V3 a = corner(*plate, plate->indices[t]), b = corner(*plate, plate->indices[t + 1]), c = corner(*plate, plate->indices[t + 2]);
			// The rest of the shape, the skirt that hangs from the plate's rim, is left out with it: its top edge is the data's rim, which now lies outside the
			// deck and over the ramp, and the cut stage slit the ramp along it (0.1 to 0.3 u, Heft 780.6 -241.2 to 830.0 -259.4). The ground's cutters
			// keep the placed shape.
			if (std::abs(a[1] - axis[1]) < 1.0 && std::abs(b[1] - axis[1]) < 1.0 && std::abs(c[1] - axis[1]) < 1.0 && plateUp == 0 && std::abs(turn(a, b, c)) > 1.0)
				plateUp = turn(a, b, c) > 0 ? 1.0 : -1.0;
		}
		if (rails > 0 && ring.size() >= 8 && plateUp != 0)
		{
			const double move = thick + entry->railInset;
			const std::size_t n = ring.size();
			// each side's line moved in by `move`; a corner is where two neighbours cross
			std::vector<V3> made(n);
			const auto side = [&](std::size_t i, double& px, double& pz, double& ux, double& uz)
			{
				const V3& a = ring[i], & b = ring[(i + 1) % n];
				const double len = std::hypot(b[0] - a[0], b[2] - a[2]);
				ux = (b[0] - a[0]) / len;
				uz = (b[2] - a[2]) / len;
				double nx = -uz, nz = ux;
				if (nx * (axis[0] - a[0]) + nz * (axis[2] - a[2]) < 0)
				{
					nx = -nx;
					nz = -nz;
				}
				px = a[0] + move * nx;
				pz = a[2] + move * nz;
			};
			for (std::size_t i = 0; i < n; ++i)
			{
				double px, pz, ux, uz, qx, qz, vx, vz;
				side((i + n - 1) % n, px, pz, ux, uz);
				side(i, qx, qz, vx, vz);
				const double f = ((qx - px) * vz - (qz - pz) * vx) / (ux * vz - uz * vx);
				made[i] = { px + f * ux, axis[1], pz + f * uz };
			}
			edges.clear();
			double rNear = 1e30, rFar = 0;
			for (std::size_t i = 0; i < n; ++i)
			{
				V3 a = axis, b = made[i], c = made[(i + 1) % n];
				std::array<float, 3> fa{ float(b[0]), float(b[1]), float(b[2]) }, fb{ float(c[0]), float(c[1]), float(c[2]) };
				if (fb < fa)
					std::swap(fa, fb);
				edges[{ fa, fb }] = 1;
				if (turn(a, b, c) * plateUp < 0)
					std::swap(b, c);
				kept.insert(kept.end(), { a, b, c });
				rNear = std::min(rNear, std::hypot(made[i][0] - axis[0], made[i][2] - axis[2]));
				rFar = std::max(rFar, std::hypot(made[i][0] - axis[0], made[i][2] - axis[2]));
			}
			finish(shapes[plateAt], kept);
			changed = true;
			if (log)
				std::fprintf(stderr, "special: %s %s: ground floor deck replaced, %zu sides moved in %.3f (%zu railings, %.3f thick), corners %.3f .. %.3f u from the axis at %.3f\n", special->what, building.id.c_str(), n, move, rails, thick, rNear, rFar, axis[1]);
		}
		else if (log)
			std::fprintf(stderr, "special: %s %s: ground floor deck NOT replaced (%zu railings, %zu outline corners)\n", special->what, building.id.c_str(), rails, ring.size());
	}
	// the ramp
	if (entry->ramp && ramps == 1)
	{
		const kworld::WorldShape ramp = shapes[rampAt];
		// up-facing: the way round of the triangle that holds the shape's highest point
		double up = 0, best = -1e30;
		for (std::size_t t = 0; t + 2 < ramp.indices.size(); t += 3)
		{
			const V3 a = corner(ramp, ramp.indices[t]), b = corner(ramp, ramp.indices[t + 1]), c = corner(ramp, ramp.indices[t + 2]);
			const double w = turn(a, b, c), top = std::max({ a[1], b[1], c[1] });
			if (std::abs(w) > 1.0 && top > best + 1e-3)
			{
				best = top;
				up = w > 0 ? 1.0 : -1.0;
			}
		}
		// the top's lowest edge
		std::vector<V3> tops;
		for (std::size_t t = 0; t + 2 < ramp.indices.size(); t += 3)
		{
			const V3 a = corner(ramp, ramp.indices[t]), b = corner(ramp, ramp.indices[t + 1]), c = corner(ramp, ramp.indices[t + 2]);
			const double nx = (b[1] - a[1]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[1] - a[1]), nz = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]), w = turn(a, b, c);
			if (w * up > 0 && std::abs(w) > 0.7 * std::sqrt(nx * nx + nz * nz + w * w))
				tops.insert(tops.end(), { a, b, c });
		}
		double low = 1e30;
		for (const V3& p : tops)
			low = std::min(low, p[1]);
		std::vector<V3> foot;
		for (const V3& p : tops)
			if (p[1] < low + 0.5 && std::none_of(foot.begin(), foot.end(), [&](const V3& q) { return std::hypot(p[0] - q[0], p[2] - q[2]) < 0.05; }))
				foot.push_back(p);
		bool done = false;
		if (foot.size() == 2 && up != 0)
		{
			const V3 b0 = foot[0], b1 = foot[1];
			const double width = std::hypot(b1[0] - b0[0], b1[2] - b0[2]), ex = (b1[0] - b0[0]) / width, ez = (b1[2] - b0[2]) / width;
			// up the ramp: square to the foot, towards the axis
			double dx = -ez, dz = ex;
			if (dx * (axis[0] - b0[0]) + dz * (axis[2] - b0[2]) < 0)
			{
				dx = -dx;
				dz = -dz;
			}
			// where each side meets the plate's outline
			const auto meet = [&](const V3& from, V3& at)
			{
				double nearest = 1e30;
				for (const auto& [edge, uses] : edges)
				{
					if (uses != 1)
						continue;
					const double px = edge.first[0] - from[0], pz = edge.first[2] - from[2], sx = double(edge.second[0]) - edge.first[0], sz = double(edge.second[2]) - edge.first[2];
					const double den = dx * sz - dz * sx;
					if (std::abs(den) < 1e-9)
						continue;
					const double t = (px * sz - pz * sx) / den, u = (px * dz - pz * dx) / den;
					if (t > 0 && u >= 0 && u <= 1 && t < nearest)
					{
						nearest = t;
						at = { from[0] + t * dx, edge.first[1] + u * (double(edge.second[1]) - edge.first[1]), from[2] + t * dz };
					}
				}
				return nearest;
			};
			// The knee: the top's highest corners short of the plate's edge and under its height, the upper end of the ramp's lower slab. That slab stays
			// as the data has it; the second polygon starts at the knee.
			V3 s0 = b0, s1 = b1;
			{
				V3 e0{}, e1{};
				const double reach = std::min(meet(b0, e0), meet(b1, e1)), under = std::min(e0[1], e1[1]) - 1.0;
				const auto before = [&](const V3& p) { return p[1] > low + 0.5 && p[1] < under && (p[0] - b0[0]) * dx + (p[2] - b0[2]) * dz < reach - 1.0; };
				double high = -1e30;
				for (const V3& p : tops)
					if (before(p))
						high = std::max(high, p[1]);
				std::vector<V3> knee;
				for (const V3& p : tops)
					if (before(p) && p[1] > high - 0.5 && std::none_of(knee.begin(), knee.end(), [&](const V3& q) { return std::hypot(p[0] - q[0], p[2] - q[2]) < 0.05; }))
						knee.push_back(p);
				if (reach < 1e29 && knee.size() == 2)
				{
					const bool swap = (knee[0][0] - b0[0]) * ex + (knee[0][2] - b0[2]) * ez > (knee[1][0] - b0[0]) * ex + (knee[1][2] - b0[2]) * ez;
					s0 = knee[swap ? 1 : 0];
					s1 = knee[swap ? 0 : 1];
				}
			}
			V3 t0{}, t1{};
			const double run0 = meet(s0, t0), run1 = meet(s1, t1);
			if (run0 < 1e29 && run1 < 1e29)
			{
				// the outline's corners between the two ends, by their place across the ramp
				std::vector<std::pair<double, V3>> between;
				for (const auto& [edge, uses] : edges)
					if (uses == 1)
						for (const std::array<float, 3>& p : { edge.first, edge.second })
						{
							const double across = (p[0] - b0[0]) * ex + (p[2] - b0[2]) * ez, along = (p[0] - s0[0]) * dx + (p[2] - s0[2]) * dz;
							if (across > 0.5 && across < width - 0.5 && along > 0 && along < std::max(run0, run1) + 10.0 &&
								std::none_of(between.begin(), between.end(), [&](const auto& q) { return std::abs(q.first - across) < 0.05; }))
								between.push_back({ across, V3{ p[0], p[1], p[2] } });
						}
				std::sort(between.begin(), between.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
				// Two flat polygons (user 2026-12-07): the lower slab as the data has it, then one from the knee up the ramp's own direction to the plate's
				// height, ending on a line parallel to the knee where the plate's outline is first met. What is left between that line and the outline is
				// level with the plate: part of the deck.
				const double span = (s1[0] - s0[0]) * ex + (s1[2] - s0[2]) * ez, height = std::min(t0[1], t1[1]);
				std::vector<std::pair<double, V3>> rim{ { 0.0, t0 }, { 1.0, t1 } };
				for (const auto& [across, p] : between)
					rim.push_back({ ((p[0] - s0[0]) * ex + (p[2] - s0[2]) * ez) / span, p });
				std::sort(rim.begin(), rim.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
				const auto kneeAt = [&](double f, double run) { return V3{ s0[0] + f * (s1[0] - s0[0]) + run * dx, height, s0[2] + f * (s1[2] - s0[2]) + run * dz }; };
				double run = 1e30;
				for (const auto& [f, p] : rim)
					run = std::min(run, (p[0] - kneeAt(f, 0)[0]) * dx + (p[2] - kneeAt(f, 0)[2]) * dz);
				std::vector<V3> points;
				const auto add = [&](V3 a, V3 b, V3 c)
				{
					if (std::abs(turn(a, b, c)) < 1e-3)
						return;
					if (turn(a, b, c) * up < 0)
						std::swap(b, c);
					points.insert(points.end(), { a, b, c });
				};
				if (s0 != b0)
				{
					add(b0, b1, s1);
					add(b0, s1, s0);
				}
				add(s0, s1, kneeAt(1, run));
				add(s0, kneeAt(1, run), kneeAt(0, run));
				for (std::size_t k = 0; k + 1 < rim.size(); ++k)
				{
					V3 p = rim[k].second, q = rim[k + 1].second;
					p[1] = q[1] = height;
					add(kneeAt(rim[k].first, run), kneeAt(rim[k + 1].first, run), q);
					add(kneeAt(rim[k].first, run), q, p);
				}
				kworld::WorldShape& sheet = shapes[rampAt];
				sheet.solid = false;
				sheet.closed = false;
				finish(sheet, points);
				changed = done = true;
				if (madeRamp != nullptr)
					*madeRamp = rampAt;
				if (log)
					std::fprintf(stderr, "special: %s %s: ramp foot %.2f %.2f %.2f .. %.2f %.2f %.2f (%.2f wide), runs %.2f and %.2f to the plate at %.2f and %.2f, %zu plate corners between, knee at %.2f, rise %.2f over %.2f\n", special->what,
						building.id.c_str(), b0[0], b0[1], b0[2], b1[0], b1[1], b1[2], width, run0, run1, t0[1], t1[1], between.size(), s0[1], height - s0[1], run);
			}
		}
		if (!done && log)
			std::fprintf(stderr, "special: %s %s: ramp NOT replaced (%zu foot points, up %.0f, %zu top corners, %zu plate edges)\n", special->what, building.id.c_str(), foot.size(), up, tops.size(), edges.size());
	}
	// the first floor's deck
	if (upperAt < shapes.size())
	{
		const kworld::WorldShape floor = shapes[upperAt];
		std::vector<V3> kept;
		double rNear = 1e30, rFar = 0, y = upperHub[1], up = 0;
		for (std::size_t t = 0; t + 2 < floor.indices.size(); t += 3)
		{
			const V3 tri[3] = { corner(floor, floor.indices[t]), corner(floor, floor.indices[t + 1]), corner(floor, floor.indices[t + 2]) };
			bool level = true, beyond = true;
			for (const V3& p : tri)
			{
				level = level && std::abs(p[1] - upperHub[1]) < 2.5;
				beyond = beyond && std::hypot(p[0] - axis[0], p[2] - axis[2]) > entry->probe;
			}
			if (!level || !beyond)
			{
				kept.insert(kept.end(), { tri[0], tri[1], tri[2] });
				continue;
			}
			for (const V3& p : tri)
			{
				const double r = std::hypot(p[0] - axis[0], p[2] - axis[2]);
				rNear = std::min(rNear, r);
				if (r > rFar)
				{
					rFar = r;
					y = p[1];
				}
			}
			if (std::abs(turn(tri[0], tri[1], tri[2])) > 1.0 && up == 0)
				up = turn(tri[0], tri[1], tri[2]) > 0 ? 1.0 : -1.0;
		}
		const double rOut = rFar - entry->deckInset;
		if (up != 0 && rOut > rNear + 1.0)
		{
			for (int k = 0; k < entry->sides; ++k)
			{
				const double a0 = kTau * k / entry->sides, a1 = kTau * (k + 1) / entry->sides;
				const V3 q[4] = { { axis[0] + rNear * std::cos(a0), y, axis[2] + rNear * std::sin(a0) }, { axis[0] + rOut * std::cos(a0), y, axis[2] + rOut * std::sin(a0) },
					{ axis[0] + rOut * std::cos(a1), y, axis[2] + rOut * std::sin(a1) }, { axis[0] + rNear * std::cos(a1), y, axis[2] + rNear * std::sin(a1) } };
				for (const auto& tri : { std::array<int, 3>{ 0, 1, 2 }, std::array<int, 3>{ 0, 2, 3 } })
				{
					V3 a = q[tri[0]], b = q[tri[1]], c = q[tri[2]];
					if (turn(a, b, c) * up < 0)
						std::swap(b, c);
					kept.insert(kept.end(), { a, b, c });
				}
			}
			finish(shapes[upperAt], kept);
			changed = true;
			if (log)
				std::fprintf(stderr, "special: %s %s: first floor deck replaced, %.3f .. %.3f u at %.3f (the data's reached %.3f)\n", special->what, building.id.c_str(), rNear, rOut, y, rFar);
		}
	}
	if (!changed)
		shapes.clear();
	return shapes;
}

// The same building's shapes for the ground's cutters, in the world: the placed ones, the ramp replaced by the made one as a solid (its two polygons
// and the level filler as the top, walls down to the placed ramp's underside), so the terrain is cut along the ramp the surface generator was given
// and not along the data's (user 2026-12-07: "Ground cutting should ALSO hit the "custom building rule", and not use the ramp portion of the cutter
// to slice the terrain. It should use our custom inserted ramp."). Empty: no replacement.
std::vector<kworld::WorldShape> specialGroundShapes(const kworld::AreaBuilding& building)
{
	std::size_t rampAt = 0;
	const std::vector<kworld::WorldShape> local = specialShapes(building, &rampAt);
	if (local.empty() || rampAt >= local.size() || !building.shapes || building.shapes->size() != local.size())
		return {};
	using V3 = std::array<double, 3>;
	const kworld::WorldShape& sheet = local[rampAt];
	const double under = (*building.localShapes)[rampAt].min[1];
	std::vector<V3> points;
	std::map<std::pair<std::array<float, 3>, std::array<float, 3>>, std::pair<int, std::array<V3, 2>>> edges;
	for (std::size_t t = 0; t + 2 < sheet.indices.size(); t += 3)
	{
		V3 tri[3];
		for (int k = 0; k < 3; ++k)
			tri[k] = { sheet.vertices[3 * sheet.indices[t + k]], sheet.vertices[3 * sheet.indices[t + k] + 1], sheet.vertices[3 * sheet.indices[t + k] + 2] };
		points.insert(points.end(), { tri[0], tri[1], tri[2] });
		points.insert(points.end(), { V3{ tri[0][0], under, tri[0][2] }, V3{ tri[2][0], under, tri[2][2] }, V3{ tri[1][0], under, tri[1][2] } });
		for (int k = 0; k < 3; ++k)
		{
			const V3& a = tri[k], & b = tri[(k + 1) % 3];
			std::array<float, 3> fa{ float(a[0]), float(a[1]), float(a[2]) }, fb{ float(b[0]), float(b[1]), float(b[2]) };
			if (fb < fa)
				std::swap(fa, fb);
			auto& edge = edges[{ fa, fb }];
			++edge.first;
			edge.second = { a, b };
		}
	}
	for (const auto& [key, edge] : edges)
		if (edge.first == 1)
		{
			const V3& a = edge.second[0], & b = edge.second[1];
			const V3 a0{ a[0], under, a[2] }, b0{ b[0], under, b[2] };
			points.insert(points.end(), { a, a0, b0, a, b0, b });
		}
	// into the world: origin + rotation * local
	const kworld::PlacedInstance& at = building.placed;
	const double w = at.qw, x = at.qx, y = at.qy, z = at.qz;
	std::vector<kworld::WorldShape> shapes = *building.shapes;
	kworld::WorldShape& solid = shapes[rampAt];
	solid.solid = true;
	solid.closed = false;
	solid.vertices.clear();
	solid.indices.clear();
	solid.min = { 1e30f, 1e30f, 1e30f };
	solid.max = { -1e30f, -1e30f, -1e30f };
	for (const V3& p : points)
	{
		const V3 q{ at.x + (1 - 2 * (y * y + z * z)) * p[0] + 2 * (x * y - w * z) * p[1] + 2 * (x * z + w * y) * p[2],
			at.y + 2 * (x * y + w * z) * p[0] + (1 - 2 * (x * x + z * z)) * p[1] + 2 * (y * z - w * x) * p[2],
			at.z + 2 * (x * z - w * y) * p[0] + 2 * (y * z + w * x) * p[1] + (1 - 2 * (x * x + y * y)) * p[2] };
		solid.indices.push_back(static_cast<std::uint32_t>(solid.indices.size()));
		for (int k = 0; k < 3; ++k)
		{
			solid.vertices.push_back(static_cast<float>(q[k]));
			solid.min[k] = std::min(solid.min[k], static_cast<float>(q[k]));
			solid.max[k] = std::max(solid.max[k], static_cast<float>(q[k]));
		}
	}
	return shapes;
}

} // namespace knav
