// Fixtures found on the loaded mesh by query, not typed coordinates (test-stall review 5.3.2, kenshi-k16.15.174): a test that needs "an open
// spot", "a floor with another floor 60 u under it" or "a corner with a bend over 0.8 rad" asks the mesh for one and skips (test::fixture)
// when there is none. A typed coordinate goes stale at every mesh recipe (the walk_kinematics corners were re-pinned four times).
// Needs the test to link RecastNavigation::Detour (the polygons are read from the Detour mesh).
#pragma once

#include "ksim/nav/navigator.hpp"

#include "knav/navmesh.hpp"
#include "knav/walk.hpp"

#include "test_class.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace meshfix
{

struct Poly
{
	double x = 0.0; // vertex centroid
	double y = 0.0;
	double z = 0.0;
	double area = 0.0; // horizontal, u2
};

// Every walkable polygon of the mesh, the largest first (ties by position, so the order is the same on every run).
inline std::vector<Poly> polysByArea(const knav::NavMesh& mesh)
{
	std::vector<Poly> out;
	const dtNavMesh& dt = mesh.detour();
	for (int t = 0; t < dt.getMaxTiles(); ++t)
	{
		const dtMeshTile* tile = dt.getTile(t);
		if (tile == nullptr || tile->header == nullptr)
			continue;
		for (int i = 0; i < tile->header->polyCount; ++i)
		{
			const dtPoly& p = tile->polys[i];
			if (p.getType() != DT_POLYTYPE_GROUND || p.vertCount < 3)
				continue;
			Poly q;
			double twice = 0.0;
			for (int v = 0; v < p.vertCount; ++v)
			{
				const float* a = &tile->verts[3 * p.verts[v]];
				const float* b = &tile->verts[3 * p.verts[(v + 1) % p.vertCount]];
				q.x += a[0];
				q.y += a[1];
				q.z += a[2];
				twice += double(a[0]) * b[2] - double(b[0]) * a[2];
			}
			q.x /= p.vertCount;
			q.y /= p.vertCount;
			q.z /= p.vertCount;
			q.area = std::fabs(twice) * 0.5;
			out.push_back(q);
		}
	}
	std::sort(out.begin(), out.end(), [](const Poly& a, const Poly& b)
	{
		if (a.area != b.area)
			return a.area > b.area;
		return a.x != b.x ? a.x < b.x : a.z < b.z;
	});
	return out;
}

// The largest polygons' centres that are on the mesh (a snap within 2 u), at most `most`, none within `apart` u of an earlier one.
inline std::vector<knav::Position> openSpots(const ksim::MeshNavigator& nav, std::size_t most, double apart)
{
	std::vector<knav::Position> out;
	for (const Poly& p : polysByArea(nav.mesh()))
	{
		if (out.size() >= most)
			break;
		const auto spot = nav.walker().snap({ p.x, p.y, p.z }, 2.0);
		if (!spot)
			continue;
		bool spread = true;
		for (const knav::Position& other : out)
			spread = spread && std::hypot(other.x - spot->x, other.z - spot->z) >= apart;
		if (spread)
			out.push_back(*spot);
	}
	return out;
}

// A walkable surface with another surface `gapMin`..`gapMax` u under it at the same xz: an upper floor over a lower floor (a house's, a deck's).
struct Upper
{
	knav::Position at;
	double lowerY = 0.0;
};

inline std::vector<Upper> upperFloors(const ksim::MeshNavigator& nav, std::size_t most, double apart, double gapMin = 60.0, double gapMax = 130.0)
{
	std::vector<Upper> out;
	for (const Poly& p : polysByArea(nav.mesh()))
	{
		if (out.size() >= most)
			break;
		const auto up = nav.walker().snap({ p.x, p.y, p.z }, 2.0);
		if (!up)
			continue;
		const double probe = up->y - 0.5 * (gapMin + gapMax);
		const auto low = nav.walker().surfaceY(up->x, probe, up->z, 0.5 * (gapMax - gapMin));
		if (!low || *low > up->y - gapMin || *low < up->y - gapMax)
			continue;
		bool spread = true;
		for (const Upper& other : out)
			spread = spread && std::hypot(other.at.x - up->x, other.at.z - up->z) >= apart;
		if (spread)
			out.push_back({ *up, *low });
	}
	return out;
}

} // namespace meshfix
