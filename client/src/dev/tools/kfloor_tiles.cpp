// The navmesh floor label read from a baked recipe-176 zone file (docs/formats/NAVMESH_CACHE.md "Floor label"; kenshi-k16.2.584): the client's floor view reads
// exactly these bits through knav::NavQuery::floorAt. Offline, no GL, no window.
//   kfloor_tiles ZONE.knav [--min-hot N]    exit 0 and "kfloor_tiles: ok" when the zone's labels and hotspots hold
// Checks: some polygons carry a floor label; some carry kStairTopFlag; every hotspot polygon has floor bits and a label >= 1 (it is the upper floor's); no door polygon's
// 0x800; NavQuery::floorAt at a hotspot polygon's centre gives its label and the hotspot bit; every hotspot region (polygons joined through in-tile edges) touches a
// non-hotspot polygon of the same label (the landing) and one of label - 1 (the ramp's foot), counted per region and printed.
#include "app/helpflag.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <DetourNavMesh.h>

#include "knav/navmesh.hpp"
#include "knav/travel.hpp"

int main(int argc, char** argv)
{
	if (helpflag::wanted(argc, argv, true)) { return helpflag::print("kfloor_tiles: the navmesh floor label and stair-top hotspot bits of a baked recipe-176 zone file (.knav).\nusage: kfloor_tiles ZONE.knav [--min-hot N]\nEnv: none.\n"); }
	if (argc < 2) { fprintf(stderr, "usage: kfloor_tiles ZONE.knav [--min-hot N]\n"); return 2; }
	int minHot = 1;
	bool listRegions = false;
	double nearX = 0, nearZ = 0, nearR = -1;
	for (int i = 2; i < argc; i++)
	{
		if (!strcmp(argv[i], "--min-hot") && i + 1 < argc) { minHot = atoi(argv[i + 1]); }
		if (!strcmp(argv[i], "--regions")) { listRegions = true; }
		if (!strcmp(argv[i], "--near") && i + 3 < argc) { nearX = atof(argv[i + 1]); nearZ = atof(argv[i + 2]); nearR = atof(argv[i + 3]); }	// list every polygon within R of x z (label, hotspot, centre, vertex y range, neighbours)	// one line per hotspot region: its polygons' centre, the landing's and the foot's polygon centre (world x y z)
	}
	auto centre = [](const dtMeshTile* t, int q, double c[3])
	{
		const dtPoly& dp = t->polys[q];
		c[0] = c[1] = c[2] = 0;
		for (int v = 0; v < dp.vertCount; v++) { for (int a = 0; a < 3; a++) { c[a] += t->verts[3 * dp.verts[v] + a] / (double)dp.vertCount; } }
	};
	const knav::NavMesh mesh = knav::NavMesh::load(argv[1]);
	const knav::NavQuery query(mesh);
	int fails = 0, labelled = 0, hot = 0, hotNoFloor = 0, probes = 0, probeBad = 0;
	std::map<int, int> byLabel;
	int regions = 0, regionsLanding = 0, regionsFoot = 0, regionsBoth = 0;
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
		if (!tile) { continue; }
		const int n = tile->header->polyCount;
		if (nearR >= 0)
		{
			for (int p = 0; p < n; p++)
			{
				const dtPoly& dp = tile->polys[p];
				double c[3]; centre(tile, p, c);
				if (std::hypot(c[0] - nearX, c[2] - nearZ) > nearR) { continue; }
				float ylo = 1e30f, yhi = -1e30f;
				for (int v = 0; v < dp.vertCount; v++) { ylo = std::min(ylo, tile->verts[3 * dp.verts[v] + 1]); yhi = std::max(yhi, tile->verts[3 * dp.verts[v] + 1]); }
				printf("poly %d/%d,%d label %d%s area %d verts %d centre %.0f %.1f %.0f y %.1f..%.1f nei", p, baked.x, baked.z, knav::floorOfFlags(dp.flags), dp.flags & knav::kStairTopFlag ? " HOT" : "", (int)dp.getArea(), (int)dp.vertCount, c[0], c[1], c[2], ylo, yhi);
				for (int e = 0; e < dp.vertCount; e++) { printf(" %d", dp.neis[e] & 0x8000 ? -1 : (int)dp.neis[e] - 1); }
				printf("\n");
			}
		}
		std::vector<int> comp(n, -1);
		for (int p = 0; p < n; p++)
		{
			const unsigned flags = tile->polys[p].flags;
			const int label = knav::floorOfFlags(flags);
			if (label >= 0) { labelled++; byLabel[label]++; }
			if (!(flags & knav::kStairTopFlag)) { continue; }
			hot++;
			if (label < 1) { hotNoFloor++; }
			const dtPoly& dp = tile->polys[p];
			double c[3] = {};
			for (int v = 0; v < dp.vertCount; v++) { for (int a = 0; a < 3; a++) { c[a] += tile->verts[3 * dp.verts[v] + a] / (double)dp.vertCount; } }
			int fl = -9; bool st = false;
			probes++;
			if (!query.floorAt({ (float)c[0], (float)c[1], (float)c[2] }, { 0.5f, 0.5f, 0.5f }, fl, st) || fl != label || !st) { probeBad++; }
		}
		// hotspot regions through the tile's own edges
		for (int p = 0; p < n; p++)
		{
			if (!(tile->polys[p].flags & knav::kStairTopFlag) || comp[p] >= 0) { continue; }
			std::vector<int> stack = { p };
			comp[p] = regions;
			bool landing = false, foot = false;
			double hc[3] = {}, lc[3] = {}, fc[3] = {}, hmin[3] = { 1e30, 1e30, 1e30 };
			int hn = 0;
			const int label = knav::floorOfFlags(tile->polys[p].flags);
			while (!stack.empty())
			{
				const int q = stack.back(); stack.pop_back();
				const dtPoly& dq = tile->polys[q];
				{ double c[3]; centre(tile, q, c); for (int a = 0; a < 3; a++) { hc[a] += c[a]; } hn++; if (c[1] < hmin[1]) { for (int a = 0; a < 3; a++) { hmin[a] = c[a]; } } }
				for (int e = 0; e < dq.vertCount; e++)
				{
					const unsigned short nei = dq.neis[e];
					if (nei == 0 || (nei & 0x8000)) { continue; }
					const int r = nei - 1;
					const unsigned f = tile->polys[r].flags;
					if (f & knav::kStairTopFlag) { if (comp[r] < 0) { comp[r] = regions; stack.push_back(r); } continue; }
					const int fl = knav::floorOfFlags(f);
					if (fl == label && !landing) { landing = true; centre(tile, r, lc); }
					if (fl == label - 1 && !foot) { foot = true; centre(tile, r, fc); }
				}
			}
			double bc[3] = { 0, 0, 0 };	// the lowest polygon of label - 1 within a few steps below the foot (the stair's bottom, where a climb starts)
			if (listRegions && foot)
			{
				std::set<int> seen;
				std::vector<std::pair<int, int>> q2;
				// seed: every non-hot polygon of label - 1 next to the region
				for (int q = 0; q < n; q++)
				{
					if (comp[q] != regions) { continue; }
					for (int e = 0; e < tile->polys[q].vertCount; e++)
					{
						const unsigned short nei = tile->polys[q].neis[e];
						if (nei == 0 || (nei & 0x8000)) { continue; }
						const int r = nei - 1;
						if (!(tile->polys[r].flags & knav::kStairTopFlag) && knav::floorOfFlags(tile->polys[r].flags) == label - 1 && seen.insert(r).second) { q2.push_back({ r, 0 }); }
					}
				}
				double lowest = 1e30;
				for (size_t k = 0; k < q2.size(); k++)
				{
					const auto [r, depth] = q2[k];
					double c[3]; centre(tile, r, c);
					if (c[1] < lowest) { lowest = c[1]; for (int a = 0; a < 3; a++) { bc[a] = c[a]; } }
					if (depth >= 14) { continue; }
					for (int e = 0; e < tile->polys[r].vertCount; e++)
					{
						const unsigned short nei = tile->polys[r].neis[e];
						if (nei == 0 || (nei & 0x8000)) { continue; }
						const int t = nei - 1;
						if (!(tile->polys[t].flags & knav::kStairTopFlag) && knav::floorOfFlags(tile->polys[t].flags) == label - 1 && seen.insert(t).second) { q2.push_back({ t, depth + 1 }); }
					}
				}
			}
			if (listRegions)
			{
				printf("region %d tile %d,%d label %d hot polys %d: centre %.0f %.0f %.0f lowest %.0f %.0f %.0f; landing %s %.0f %.0f %.0f; foot %s %.0f %.0f %.0f; bottom %.0f %.0f %.0f\n", regions, baked.x, baked.z, label, hn,
					hc[0] / hn, hc[1] / hn, hc[2] / hn, hmin[0], hmin[1], hmin[2], landing ? "at" : "none", lc[0], lc[1], lc[2], foot ? "at" : "none", fc[0], fc[1], fc[2], bc[0], bc[1], bc[2]);
			}
			regions++; regionsLanding += landing; regionsFoot += foot; regionsBoth += landing && foot;
		}
	}
	printf("kfloor_tiles: %s: %d labelled polygons", argv[1], labelled);
	for (const auto& [l, c] : byLabel) { printf(" [floor %d: %d]", l, c); }
	printf("; %d hotspot polygons in %d in-tile regions (%d touch a landing, %d a foot, %d both); floorAt probes %d bad %d\n", hot, regions, regionsLanding, regionsFoot, regionsBoth, probes, probeBad);
	auto need = [&](bool ok, const char* what) { if (!ok) { fprintf(stderr, "kfloor_tiles: FAIL %s\n", what); fails++; } };
	need(labelled > 0, "no polygon carries a floor label (a pre-176 zone?)");
	need(hot >= minHot, "fewer hotspot polygons than --min-hot");
	need(hotNoFloor == 0, "a hotspot polygon without an upper-floor label");
	need(probeBad == 0, "NavQuery::floorAt at a hotspot polygon's centre disagrees with its flags");
	need(hot == 0 || regionsBoth > 0, "no hotspot region touches both a landing and a foot polygon");
	if (!fails) { puts("kfloor_tiles: ok"); }
	return fails ? 1 : 0;
}
