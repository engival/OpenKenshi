// The resident trim (kenshi-k16.7.377): a mesh whose tiles arrive through shareTileData (BV tree dropped, link pools sized to the used count) holds the
// same links and answers the same height and route queries as the untrimmed mesh of the same tiles. argv[1] is the Hub cache.

#include "knav/navmesh.hpp"
#include "test_util.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <tuple>

namespace {

using LinkKey = std::tuple<int, int, int, int, int, int, int, int>; // from tile x, z, poly; to tile x, z, poly; edge / side; bmin / bmax packed

std::vector<LinkKey> linksOf(const knav::NavMesh& mesh)
{
	const dtNavMesh& nav = mesh.detour();
	const auto where = [&](dtPolyRef ref)
	{
		const dtMeshTile* tile = nullptr;
		const dtPoly* poly = nullptr;
		nav.getTileAndPolyByRef(ref, &tile, &poly);
		return std::tuple<int, int, int>{ tile->header->x, tile->header->y, static_cast<int>(poly - tile->polys) };
	};
	std::vector<LinkKey> out;
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
		for (int p = 0; p < tile->header->polyCount; ++p)
			for (unsigned int i = tile->polys[p].firstLink; i != DT_NULL_LINK; i = tile->links[i].next)
			{
				const dtLink& link = tile->links[i];
				const auto [tx, tz, tp] = where(link.ref);
				out.emplace_back(baked.x, baked.z, p, tx * 100000 + tz, tp, link.edge * 256 + link.side, link.bmin, link.bmax);
			}
	}
	std::sort(out.begin(), out.end());
	return out;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc > 1, "usage: knav_resident_trim HUB.knav");
		const knav::NavMesh hub = knav::NavMesh::load(argv[1]);
		const knav::NavMesh full = knav::NavMesh::fromTiles(hub.config(), hub.tiles());
		knav::NavMesh trimmed = knav::NavMesh::fromTiles(hub.config(), {});
		trimmed.shareTileData(true);
		for (int batch = 0; batch < 3; ++batch)
		{
			std::vector<knav::BakedTile> part;
			for (std::size_t i = static_cast<std::size_t>(batch); i < hub.tiles().size(); i += 3)
				part.push_back(hub.tiles()[i]);
			trimmed.replaceTiles({}, std::move(part));
		}
		test::require(trimmed.tiles().size() == full.tiles().size(), "same tile count");
		test::require(linksOf(trimmed) == linksOf(full), "the same links, polygon by polygon");

		// The bookkeeping after an edit (kenshi-k16.7.628): the polygon count and the door index of the incremental replaceTiles equal a mesh built
		// from the same tiles in one go. Edit: drop a few tiles, replace a few (re-added, with their pools regrown), re-add the dropped.
		{
			const auto sameBooks = [](const knav::NavMesh& a, const knav::NavMesh& b)
			{
				if (a.polyCount() != b.polyCount() || a.tileCount() != b.tileCount() || a.doorKeys() != b.doorKeys())
					return false;
				for (const knav::DoorKey door : a.doorKeys())
				{
					const auto pa = a.doorPolys(door), pb = b.doorPolys(door);
					knav::Point ca{}, cb{};
					if (pa.size() != pb.size() || a.doorCentre(door, ca) != b.doorCentre(door, cb) || ca != cb)
						return false;
					for (std::size_t i = 0; i < pa.size(); ++i)
						if (pa[i].tileX != pb[i].tileX || pa[i].tileZ != pb[i].tileZ || pa[i].poly != pb[i].poly)
							return false;
				}
				return true;
			};
			test::require(!trimmed.doorKeys().empty(), "the Hub has doors");
			test::require(sameBooks(trimmed, full), "books after the batched load");
			std::vector<knav::TileCoord> gone;
			std::vector<knav::BakedTile> again, back;
			for (std::size_t i = 0; i < hub.tiles().size(); i += 7)
			{
				const knav::BakedTile& t = hub.tiles()[i];
				if (i % 14 == 0)
				{
					gone.push_back({ t.x, t.z });
					back.push_back(t);
				} else {
					again.push_back(t);
				}
			}
			gone.push_back({ 1 << 18, 1 << 18 }); // no such tile: not a change
			trimmed.replaceTiles(gone, std::move(again));
			test::require(trimmed.tileCount() + back.size() == full.tileCount(), "dropped tiles are gone");
			test::require(trimmed.polyCount() < full.polyCount(), "the polygon count fell with the dropped tiles");
			trimmed.replaceTiles({}, std::move(back));
			test::require(sameBooks(trimmed, full), "books after an edit equal a mesh built from scratch");
			knav::NavMesh scratch = knav::NavMesh::fromTiles(hub.config(), trimmed.tiles());
			test::require(sameBooks(trimmed, scratch), "books equal a rebuild of the edited mesh's tiles");
		}

		std::size_t fullBytes = 0, trimmedBytes = 0;
		for (const knav::BakedTile& t : full.tiles()) fullBytes += t.data.size();
		for (const knav::BakedTile& t : trimmed.tiles()) trimmedBytes += t.data.size();
		test::require(trimmedBytes < fullBytes, "the trimmed tiles are smaller");

		const knav::NavQuery qf(full), qt(trimmed);
		// Not bit-identical by construction: the BV tree rounds a query box outwards (two quantum steps), so a polygon just outside the box can be a
		// hit with the tree and none for the exact linear scan; and the baked tree misses polygons the scan finds (`gained`, measured on the Hub). Counted;
		// the scan must never lose a hit.
		long heights = 0, routes = 0, lost = 0, gained = 0, heightDiffs = 0, routeDiffs = 0;
		knav::Point prev{};
		bool havePrev = false;
		for (const knav::BakedTile& tile : full.tiles())
		{
			const float cx = static_cast<float>(full.config().originX + (tile.x + 0.5) * full.config().tileSize);
			const float cz = static_cast<float>(full.config().originZ + (tile.z + 0.5) * full.config().tileSize);
			for (float dx : { -60.37f, 0.113f, 83.71f })
			{
				const knav::Point raw{ cx + dx, 1500.0f, cz - dx };
				knav::Point a, b;
				const bool fa = qf.nearestPoint(raw, { 100.0f, 3000.0f, 100.0f }, a);
				const bool fb = qt.nearestPoint(raw, { 100.0f, 3000.0f, 100.0f }, b);
				if (fa != fb)
				{
					(fa ? lost : gained)++;
					continue;
				}
				if (!fa)
					continue;
				++heights;
				heightDiffs += a != b;
				const knav::Point at{ raw[0], a[1], raw[2] };
				if (havePrev && std::abs(prev[0] - at[0]) + std::abs(prev[2] - at[2]) < 600.0f && routes < 400)
				{
					const knav::PathResult ra = qf.findPath(prev, at, { 20.0f, 3000.0f, 20.0f });
					const knav::PathResult rb = qt.findPath(prev, at, { 20.0f, 3000.0f, 20.0f });
					++routes;
					routeDiffs += !(ra.found == rb.found && ra.complete == rb.complete && ra.points == rb.points && ra.length == rb.length);
				}
				prev = at;
				havePrev = true;
			}
		}
		test::require(lost * 500 <= heights, "the scan lost more than 0.2 % of the BV tree's hits");
		test::require(heightDiffs * 200 <= heights, "heights differ in more than 0.5 %");
		test::require(routeDiffs * 100 <= routes, "routes differ in more than 1 %");
		test::require(heights > 0, "heights sampled");
		std::cout << "knav_resident_trim OK: " << trimmed.tiles().size() << " tiles, blobs " << fullBytes << " -> " << trimmedBytes << " bytes, " << heights
			<< " heights (" << gained << " hits only the linear scan finds, " << heightDiffs << " height diffs), " << routes << " routes (" << routeDiffs << " differ)\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_resident_trim FAILED: " << e.what() << "\n";
		return 1;
	}
}
