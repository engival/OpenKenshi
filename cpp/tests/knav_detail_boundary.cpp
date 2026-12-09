// A polygon the query point is not over is answered by its nearest detail boundary edge (dtNavMesh::closestPointOnPoly -> closestPointOnDetailEdges with
// onlyBoundary); a polygon none of whose detail triangles carries a boundary flag left that edge null and crashed the server (kenshi-k16.6.898).
// Every ground polygon of the Hub cache is asked for the point 1 km east of it, in the trimmed resident form too; then the same with the detail of
// one polygon per tile emptied (a baked tile at run time had such a sliver), which the load must repair. argv[1] is the Hub cache.

#include "knav/navmesh.hpp"
#include "test_util.hpp"

#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <iostream>

int main(int argc, char** argv)
{
	try
	{
		test::require(argc > 1, "usage: knav_detail_boundary HUB.knav");
		const knav::NavMesh hub = knav::NavMesh::load(argv[1]);
		knav::NavMesh resident = knav::NavMesh::fromTiles(hub.config(), {});
		resident.shareTileData(true);
		resident.replaceTiles({}, hub.tiles());
		// Polygon 0 of every tile loses its detail triangles (triCount 0, as the detail builder leaves a sliver).
		std::vector<knav::BakedTile> emptied = hub.tiles();
		for (knav::BakedTile& baked : emptied)
		{
			const auto* h = reinterpret_cast<const dtMeshHeader*>(baked.data.data());
			const std::size_t details = dtAlign4(sizeof(dtMeshHeader)) + dtAlign4(sizeof(float) * 3 * static_cast<std::size_t>(h->vertCount))
				+ dtAlign4(sizeof(dtPoly) * static_cast<std::size_t>(h->polyCount)) + dtAlign4(sizeof(dtLink) * static_cast<std::size_t>(h->maxLinkCount));
			reinterpret_cast<dtPolyDetail*>(baked.data.data() + details)[0].triCount = 0;
		}
		const knav::NavMesh broken = knav::NavMesh::fromTiles(hub.config(), emptied);
		knav::NavMesh brokenResident = knav::NavMesh::fromTiles(hub.config(), {});
		brokenResident.shareTileData(true);
		brokenResident.replaceTiles({}, emptied);
		long polys = 0, noBoundary = 0;
		for (const knav::NavMesh* mesh : std::initializer_list<const knav::NavMesh*>{ &hub, &resident, &broken, &brokenResident })
		{
			const dtNavMesh& nav = mesh->detour();
			dtNavMeshQuery query;
			test::require(dtStatusSucceed(query.init(&nav, 16)), "query init");
			for (const knav::BakedTile& baked : mesh->tiles())
			{
				const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
				const dtPolyRef base = nav.getPolyRefBase(tile);
				for (int p = 0; p < tile->header->polyCount; ++p)
				{
					if (tile->polys[p].getType() != DT_POLYTYPE_GROUND)
						continue;
					const dtPolyDetail& detail = tile->detailMeshes[p];
					bool boundary = false;
					for (int t = 0; t < detail.triCount; ++t)
						boundary = boundary || (tile->detailTris[(detail.triBase + t) * 4 + 3] & 0x15) != 0;
					noBoundary += !boundary;
					++polys;
					const float at[3] = { tile->header->bmax[0] + 1000.0f, 0.0f, tile->header->bmin[2] };
					float closest[3];
					bool over = false;
					const dtPolyRef ref = base | static_cast<dtPolyRef>(p);
					test::require(dtStatusSucceed(query.closestPointOnPoly(ref, at, closest, &over)), "closest point");
					const float inside[3] = { tile->verts[tile->polys[p].verts[0] * 3], 0.0f, tile->verts[tile->polys[p].verts[0] * 3 + 2] };
					test::require(dtStatusSucceed(query.closestPointOnPoly(ref, inside, closest, &over)), "closest point at a corner");
				}
			}
		}
		test::require(polys > 0, "polygons asked");
		std::cout << "knav_detail_boundary OK: " << polys << " polygons, " << noBoundary << " without a boundary-flagged detail edge\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_detail_boundary FAILED: " << e.what() << "\n";
		return 1;
	}
}
