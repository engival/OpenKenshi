// Special-case action: the first floor ring (kenshi-ffmi.77; moved out of zone_doors.cpp, kenshi-ffmi.135). Parameters: special.hpp UpperRingSpec; entries: registry.cpp.
#include "special.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <optional>
#include <vector>

namespace knav
{

// The upper floors of a special-case ring building (user 2026-12-07: "Same building, 1 floor up. Same special cutout. It doesn't have a door, but
// it's inside vs outside tags are all off... and it has a walkable bevel that should be removed"). Per table row: the floor is the upper-floor fan
// with the lowest hub; a floor triangle crossed by the circle of radius `probe` round the hub is a doorway sill (no other floor lies on that
// circle: it runs inside the wall). The sills' nearest and farthest points are the wall's two faces; the ring is those plus the row's offsets, open
// across each sill less `jamb` either side.
std::vector<UpperRing> specialUpperRings(const kworld::AreaBuilding& building)
{
	const bool log = specialLog();
	std::vector<UpperRing> rings;
	if (!building.localShapes || building.nav.ruined)
		return rings;
	const SpecialBuilding* special = findSpecial(building.placed.buildingID);
	if (special == nullptr || !special->upper)
		return rings;
	constexpr double kTau = 6.283185307179586;
	for (const UpperRingSpec& entry : { *special->upper })	// one row per building today; the loop keeps the row's early exits as they were
	{
		// The floor's height: of the upper-floor shapes' fans (8 spokes or more) the lowest hub. The centre is the ground floor's hub, the tower's axis:
		// the upper fan's own hub sits 1.4 u off the drawn wall's centre.
		std::array<double, 3> hub{ 0, 1e30, 0 };
		std::size_t spokes = 0, groundSpokes = 0;
		for (const kworld::WorldShape& shape : *building.localShapes)
		{
			if (shape.use != kworld::NavUse::Walkable || shape.stairPart || shape.furniture)
				continue;
			std::map<std::array<float, 3>, std::size_t> count;
			for (const std::uint32_t i : shape.indices)
				++count[{ shape.vertices[3 * i], shape.vertices[3 * i + 1], shape.vertices[3 * i + 2] }];
			// the shape's own hub (the vertex most of its triangles share)
			std::array<float, 3> best{};
			std::size_t most = 0;
			for (const auto& [v, n] : count)
				if (n > most)
				{
					most = n;
					best = v;
				}
			if (shape.upperPart && most >= 8 && best[1] < hub[1])
			{
				spokes = most;
				hub[1] = best[1];
			}
			if (!shape.upperPart && most > groundSpokes)
			{
				groundSpokes = most;
				hub[0] = best[0];
				hub[2] = best[2];
			}
		}
		if (groundSpokes < 8)
			spokes = 0;
		if (spokes == 0)
			continue;
		// the sills: floor triangles the probe circle crosses, as angle spans
		double rNear = 1e30, rFar = 0;
		std::vector<std::array<double, 2>> spans;
		for (const kworld::WorldShape& shape : *building.localShapes)
		{
			if (shape.use != kworld::NavUse::Walkable || !shape.upperPart || shape.stairPart || shape.furniture)
				continue;
			for (std::size_t t = 0; t + 2 < shape.indices.size(); t += 3)
			{
				double r[3], a[3];
				bool level = true;
				for (int k = 0; k < 3; ++k)
				{
					const float* v = &shape.vertices[3 * shape.indices[t + k]];
					level = level && std::abs(v[1] - hub[1]) < 1.0;
					r[k] = std::hypot(v[0] - hub[0], v[2] - hub[2]);
					a[k] = std::atan2(v[2] - hub[2], v[0] - hub[0]);
				}
				if (!level || std::min({ r[0], r[1], r[2] }) >= entry.probe || std::max({ r[0], r[1], r[2] }) <= entry.probe)
					continue;
				// angles relative to the first corner, so a span over the +-pi seam stays whole
				double lo = 0, hi = 0;
				for (int k = 1; k < 3; ++k)
				{
					const double d = std::remainder(a[k] - a[0], kTau);
					lo = std::min(lo, d);
					hi = std::max(hi, d);
				}
				for (int k = 0; k < 3; ++k)
				{
					rNear = std::min(rNear, r[k]);
					rFar = std::max(rFar, r[k]);
				}
				// joined to a span it overlaps
				bool joined = false;
				for (std::array<double, 2>& span : spans)
				{
					const double shift = std::remainder(a[0] - span[0], kTau);
					if (shift + lo < span[1] - span[0] + 1e-3 && shift + hi > -1e-3)
					{
						const double from = std::min(0.0, shift + lo), to = std::max(span[1] - span[0], shift + hi);
						span = { span[0] + from, span[0] + to };
						joined = true;
						break;
					}
				}
				if (!joined)
					spans.push_back({ a[0] + lo, a[0] + hi });
			}
		}
		if (spans.empty())
			continue;
		const double rIn = rNear - entry.inner, rOut = rFar + entry.outer;
		UpperRing ring;
		// the circles' corners: equal steps, and each doorway's two jambs (so an opening ends on corners of both circles)
		std::vector<double> corners;
		for (int k = 0; k < entry.sides; ++k)
			corners.push_back(kTau * k / entry.sides);
		for (const std::array<double, 2>& span : spans)
		{
			// the jamb as an angle at the wall's middle
			const double trim = entry.jamb / (0.5 * (rIn + rOut));
			double a0 = std::fmod(span[0] + trim, kTau), a1 = std::fmod(span[1] - trim, kTau);
			a0 += a0 < 0 ? kTau : 0;
			a1 += a1 < 0 ? kTau : 0;
			if (std::remainder(a1 - a0, kTau) <= 0)
				continue;
			// a regular corner inside the opening or within a degree of a jamb goes
			std::erase_if(corners, [&](double c) { return std::remainder(c - a0, kTau) > -0.0175 && std::remainder(c - a1, kTau) < 0.0175; });
			corners.push_back(a0);
			corners.push_back(a1);
			ring.opening.push_back({ { hub[0] + rIn * std::cos(a0), hub[2] + rIn * std::sin(a0) }, { hub[0] + rIn * std::cos(a1), hub[2] + rIn * std::sin(a1) }, { hub[0] + rOut * std::cos(a1), hub[2] + rOut * std::sin(a1) },
				{ hub[0] + rOut * std::cos(a0), hub[2] + rOut * std::sin(a0) } });
			if (log)
				std::fprintf(stderr, "special: %s %s: doorway %.2f .. %.2f deg\n", entry.what, building.id.c_str(), a0 * 360.0 / kTau, a1 * 360.0 / kTau);
		}
		std::sort(corners.begin(), corners.end());
		for (const double a : corners)
		{
			ring.inner.push_back({ hub[0] + rIn * std::cos(a), hub[2] + rIn * std::sin(a) });
			ring.outer.push_back({ hub[0] + rOut * std::cos(a), hub[2] + rOut * std::sin(a) });
		}
		ring.yLo = hub[1] - 3.0;
		ring.yHi = hub[1] + 3.0;
		if (log)
			std::fprintf(stderr, "special: %s %s: hub %.3f %.3f %.3f (%zu spokes), sills %.3f .. %.3f, ring %.3f .. %.3f, %zu doorways\n", entry.what, building.id.c_str(), hub[0], hub[1], hub[2], spokes, rNear, rFar, rIn,
				rOut, ring.opening.size());
		rings.push_back(std::move(ring));
	}
	return rings;
}

} // namespace knav
