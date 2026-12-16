// The world-y column query's bound (kenshi-ffmi.144, positions rule 10): a ground polygon reports W(x, z), but Detour finds candidate
// polygons by their own vertex y range. W inside a polygon can lie outside that range (a bump or dip the polygon spans); the query box
// is kMeshDrift taller to cover it. This measures, over every ground polygon of a mesh, how far W at an interior point lies above the
// polygon's highest vertex or below its lowest (the excess the drift must cover), and how far the polygon's own surface lies from W
// (the plane drift, reported only). Fails when the excess exceeds knav::kGroundDrift.
// Usage: knav_ground_drift CACHE [print]

#include "knav/navmesh.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

struct TileDrift
{
	int x = 0, z = 0;
	double excess = 0.0;	// W outside the polygon's vertex y range
	double above = 0.0;		// max (mesh - W)
	double below = 0.0;		// max (W - mesh)
};

// Point in a convex polygon (x z), either winding.
bool inside(const std::vector<std::array<float, 2>>& p, double x, double z)
{
	int sign = 0;
	for (std::size_t i = 0; i < p.size(); ++i)
	{
		const auto& a = p[i];
		const auto& b = p[(i + 1) % p.size()];
		const double c = (b[0] - a[0]) * (z - a[1]) - (b[1] - a[1]) * (x - a[0]);
		if (c == 0.0)
			continue;
		const int s = c > 0.0 ? 1 : -1;
		if (sign == 0)
			sign = s;
		else if (s != sign)
			return false;
	}
	return true;
}

}

int main(int argc, char** argv)
{
	try
	{
		test::require(argc >= 2, "usage: knav_ground_drift CACHE [print]");
		const bool print = argc > 2;
		const knav::NavMesh mesh = knav::NavMesh::load(argv[1]); // no ground: the polygons' own heights
		const auto terrain = kworld::Heightmap::open(std::string(KENSHI_DATA) + "/newland/land/fullmap.tif");
		const dtNavMesh& nav = mesh.detour();
		dtNavMeshQuery query;
		test::require(dtStatusSucceed(query.init(&nav, 64)), "query init");
		const dtQueryFilter filter;
		constexpr double kStep = 6.0; // units between samples; the heightmap's own spacing is 18
		std::vector<TileDrift> tiles;
		long polys = 0, samples = 0;
		for (int t = 0; t < nav.getMaxTiles(); ++t)
		{
			const dtMeshTile* tile = nav.getTile(t);
			if (tile == nullptr || tile->header == nullptr)
				continue;
			TileDrift d{ tile->header->x, tile->header->y };
			const dtPolyRef base = nav.getPolyRefBase(tile);
			for (int i = 0; i < tile->header->polyCount; ++i)
			{
				const dtPoly& poly = tile->polys[i];
				if (poly.getType() != DT_POLYTYPE_GROUND || !knav::NavMesh::groundFlags(poly.flags))
					continue;
				++polys;
				std::vector<std::array<float, 2>> outline;
				float lo = 1e30f, hi = -1e30f, minX = 1e30f, maxX = -1e30f, minZ = 1e30f, maxZ = -1e30f;
				for (int v = 0; v < poly.vertCount; ++v)
				{
					const float* p = &tile->verts[poly.verts[v] * 3];
					outline.push_back({ p[0], p[2] });
					lo = std::min(lo, p[1]);
					hi = std::max(hi, p[1]);
					minX = std::min(minX, p[0]);
					maxX = std::max(maxX, p[0]);
					minZ = std::min(minZ, p[2]);
					maxZ = std::max(maxZ, p[2]);
				}
				const dtPolyDetail& detail = tile->detailMeshes[i];
				for (unsigned v = 0; v < detail.vertCount; ++v)
				{
					const float* p = &tile->detailVerts[(detail.vertBase + v) * 3];
					lo = std::min(lo, p[1]);
					hi = std::max(hi, p[1]);
				}
				const dtPolyRef ref = base | static_cast<dtPolyRef>(i);
				for (double x = std::floor(minX / kStep) * kStep; x <= maxX; x += kStep)
					for (double z = std::floor(minZ / kStep) * kStep; z <= maxZ; z += kStep)
					{
						if (!inside(outline, x, z))
							continue;
						++samples;
						const double w = terrain.groundHeight(x, z);
						d.excess = std::max({ d.excess, w - hi, lo - w });
						const float at[3] = { static_cast<float>(x), static_cast<float>(w), static_cast<float>(z) };
						float h = 0.0f;
						if (dtStatusSucceed(query.getPolyHeight(ref, at, &h)))
						{
							d.above = std::max(d.above, h - w);
							d.below = std::max(d.below, w - h);
						}
					}
			}
			tiles.push_back(d);
		}
		std::sort(tiles.begin(), tiles.end(), [](const TileDrift& a, const TileDrift& b) { return a.excess > b.excess; });
		double above = 0.0, below = 0.0;
		for (const TileDrift& d : tiles)
		{
			above = std::max(above, d.above);
			below = std::max(below, d.below);
		}
		const double worst = tiles.empty() ? 0.0 : tiles.front().excess;
		std::printf("ground polygons %ld, samples %ld, tiles %zu: excess over the vertex range max %.2f u; plane drift mesh-W %.2f, W-mesh %.2f\n",
			polys, samples, tiles.size(), worst, above, below);
		if (print)
			for (std::size_t i = 0; i < std::min<std::size_t>(tiles.size(), 15); ++i)
				std::printf("  tile %d,%d excess %.2f above %.2f below %.2f\n", tiles[i].x, tiles[i].z, tiles[i].excess, tiles[i].above, tiles[i].below);
		test::require(polys > 0, "no ground polygons in the mesh");
		test::require(worst <= knav::kGroundDrift, "W lies " + std::to_string(worst) + " u outside a ground polygon's vertex range, more than kGroundDrift");
		return 0;
	} catch (const std::exception& e) {
		std::fprintf(stderr, "knav_ground_drift: %s\n", e.what());
		return 1;
	}
}
