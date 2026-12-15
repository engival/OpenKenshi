// Special-case action: the ring wall (kenshi-ffmi.77; moved out of zone_doors.cpp, kenshi-ffmi.135). Parameters: special.hpp RingWallSpec; entries: registry.cpp.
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

std::optional<RingWall> specialRingWall(const kworld::AreaBuilding& building)
{
	const bool log = specialLog();
	if (!building.localShapes)
		return std::nullopt;
	const SpecialBuilding* special = findSpecial(building.placed.buildingID);
	const RingWallSpec* entry = special != nullptr && special->ring ? &*special->ring : nullptr;
	bool hasDoor = false;
	for (const kworld::WorldShape& shape : *building.localShapes)
		hasDoor = hasDoor || shape.use == kworld::NavUse::Door;
	if (log && hasDoor)
		std::fprintf(stderr, "special: building %s is record %s%s\n", building.id.c_str(), building.placed.buildingID.c_str(), entry != nullptr ? " (ring wall)" : "");
	if (entry == nullptr || building.nav.ruined)
		return std::nullopt;
	// the centre: the hub of the floor's fan, the vertex most triangles of a ground-floor walkable shape share
	std::array<double, 2> centre{};
	std::size_t spokes = 0;
	for (const kworld::WorldShape& shape : *building.localShapes)
	{
		if (shape.use != kworld::NavUse::Walkable || shape.upperPart || shape.stairPart || shape.furniture)
			continue;
		std::map<std::array<float, 3>, std::size_t> count;
		for (const std::uint32_t i : shape.indices)
			++count[{ shape.vertices[3 * i], shape.vertices[3 * i + 1], shape.vertices[3 * i + 2] }];
		for (const auto& [v, n] : count)
			if (n > spokes)
			{
				spokes = n;
				centre = { v[0], v[2] };
			}
	}
	// the door: the door part's shapes, their centre, lowest point and width across the radius
	double dx = 0, dz = 0, low = 1e30;
	std::size_t points = 0;
	for (const kworld::WorldShape& shape : *building.localShapes)
		if (shape.use == kworld::NavUse::Door)
			for (std::size_t i = 0; i + 2 < shape.vertices.size(); i += 3)
			{
				dx += shape.vertices[i];
				dz += shape.vertices[i + 2];
				low = std::min<double>(low, shape.vertices[i + 1]);
				++points;
			}
	if (spokes < 8 || points == 0)
		return std::nullopt;
	dx = dx / static_cast<double>(points) - centre[0];
	dz = dz / static_cast<double>(points) - centre[1];
	const double radius = std::hypot(dx, dz), angle = std::atan2(dz, dx);
	double across[2] = { 1e30, -1e30 };
	for (const kworld::WorldShape& shape : *building.localShapes)
		if (shape.use == kworld::NavUse::Door)
			for (std::size_t i = 0; i + 2 < shape.vertices.size(); i += 3)
			{
				const double t = -(shape.vertices[i] - centre[0]) * std::sin(angle) + (shape.vertices[i + 2] - centre[1]) * std::cos(angle);
				across[0] = std::min(across[0], t);
				across[1] = std::max(across[1], t);
			}
	const double halfWidth = 0.5 * (across[1] - across[0]), mid = 0.5 * (across[0] + across[1]);
	const double rIn = radius - entry->inner, rOut = radius + entry->outer;
	if (log)
		std::fprintf(stderr, "special: %s %s: centre %.3f %.3f (%zu spokes), door radius %.3f angle %.2f deg width %.3f (off centre %.3f) low %.3f, ring %.3f .. %.3f\n", special->what, building.id.c_str(), centre[0], centre[1], spokes, radius,
			angle * 180.0 / 3.14159265358979, 2.0 * halfWidth, mid, low, rIn, rOut);
	if (rIn <= halfWidth + 1.0 || halfWidth < 1.0)
		return std::nullopt;
	RingWall wall;
	// a circle of radius r as a polygon whose first edge is the door's chord, the rest in equal steps
	const auto circle = [&](double r, std::vector<std::array<double, 2>>& out)
	{
		const double a0 = angle + std::asin((mid - halfWidth) / r), a1 = angle + std::asin((mid + halfWidth) / r);
		const int steps = std::max(3, static_cast<int>(std::ceil((6.283185307179586 - (a1 - a0)) / (6.283185307179586 / entry->sides))));
		out.push_back({ centre[0] + r * std::cos(a0), centre[1] + r * std::sin(a0) });
		for (int k = 0; k < steps; ++k)
		{
			const double a = a1 + (6.283185307179586 - (a1 - a0)) * k / steps;
			out.push_back({ centre[0] + r * std::cos(a), centre[1] + r * std::sin(a) });
		}
	};
	circle(rIn, wall.inner);
	circle(rOut, wall.outer);
	wall.door = { wall.inner[0], wall.inner[1], wall.outer[1], wall.outer[0] };
	wall.at = { centre[0] + dx, centre[1] + dz };
	wall.yLo = low - 6.0;
	wall.yHi = low + 6.0;
	return wall;
}

} // namespace knav
