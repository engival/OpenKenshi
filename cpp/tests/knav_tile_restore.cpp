// Detour's restoreTiles (kenshi-k16.7.627): a few hundred real tiles added classically, captured through getTile and put back into a fresh
// dtNavMesh without building links, equal tile for tile, in queries and after the same removeTile / addTile sequence. argv[1] is the Hub cache.

#include "knav/navmesh.hpp"
#include "test_util.hpp"

#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <cstring>
#include <utility>
#include <iostream>
#include <vector>

namespace {

constexpr std::size_t kTiles = 300;

unsigned char* copyOf(const unsigned char* data, int size)
{
	unsigned char* out = static_cast<unsigned char*>(dtAlloc(static_cast<size_t>(size), DT_ALLOC_PERM));
	std::memcpy(out, data, static_cast<size_t>(size));
	return out;
}

bool sameTiles(const dtNavMesh& a, const dtNavMesh& b)
{
	for (int i = 0; i < a.getMaxTiles(); ++i)
	{
		const dtMeshTile* ta = a.getTile(i);
		const dtMeshTile* tb = b.getTile(i);
		if ((ta->header != nullptr) != (tb->header != nullptr))
			return false;
		if (!ta->header)
			continue;
		if (ta->dataSize != tb->dataSize || std::memcmp(ta->data, tb->data, static_cast<size_t>(ta->dataSize)) != 0 || ta->salt != tb->salt
			|| ta->linksFreeList != tb->linksFreeList || ta->flags != tb->flags)
			return false;
		if (a.getTileRef(ta) != b.getTileRef(tb) || b.getTileAt(ta->header->x, ta->header->y, ta->header->layer) != tb)
			return false;
	}
	return true;
}

std::vector<dtTileRestore> capture(const dtNavMesh& mesh)
{
	std::vector<dtTileRestore> out;
	for (int i = 0; i < mesh.getMaxTiles(); ++i)
	{
		const dtMeshTile* t = mesh.getTile(i);
		if (t->header)
			out.push_back({ copyOf(t->data, t->dataSize), t->dataSize, DT_TILE_FREE_DATA, static_cast<unsigned int>(i), t->salt, t->linksFreeList });
	}
	return out;
}

void freeAll(std::vector<dtTileRestore>& v)
{
	for (dtTileRestore& r : v) dtFree(r.data);
	v.clear();
}

dtNavMesh* freshMesh(const dtNavMeshParams& params)
{
	dtNavMesh* m = dtAllocNavMesh();
	test::require(m && dtStatusSucceed(m->init(&params)), "mesh init");
	return m;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		test::require(argc > 1, "usage: knav_tile_restore HUB.knav");
		const knav::NavMesh hub = knav::NavMesh::load(argv[1]);
		test::require(hub.tiles().size() >= kTiles, "enough tiles");
		const dtNavMeshParams params = *hub.detour().getParams();

		dtNavMesh* classic = freshMesh(params);
		std::vector<std::vector<std::uint8_t>> pristine;
		for (std::size_t i = 0; i < kTiles; ++i)
			pristine.push_back(hub.tiles()[i].data);
		for (const auto& bytes : pristine)
			test::require(dtStatusSucceed(classic->addTile(copyOf(bytes.data(), static_cast<int>(bytes.size())), static_cast<int>(bytes.size()), DT_TILE_FREE_DATA, 0, nullptr)), "classic add");

		std::vector<dtTileRestore> shot = capture(*classic);
		test::require(shot.size() == kTiles, "all captured");
		dtNavMesh* restored = freshMesh(params);
		{
			std::vector<dtTileRestore> mine = shot; // the restore takes the blocks over: give it copies
			for (dtTileRestore& r : mine) r.data = copyOf(r.data, r.dataSize);
			test::require(dtStatusSucceed(restored->restoreTiles(mine.data(), static_cast<int>(mine.size()))), "restore");
		}
		test::require(sameTiles(*classic, *restored), "restored tiles equal: bytes, salt, free-link head, slot, position hash");

		// Queries.
		dtNavMeshQuery qc, qr;
		test::require(dtStatusSucceed(qc.init(classic, 2048)) && dtStatusSucceed(qr.init(restored, 2048)), "query init");
		dtQueryFilter filter;
		const float ext[3] = { 40.0f, 3000.0f, 40.0f };
		int pairs = 0, found = 0;
		dtPolyRef prevC = 0, prevR = 0;
		float prevPos[3] = {};
		for (std::size_t i = 0; i < kTiles; ++i)
		{
			const dtMeshHeader* h = reinterpret_cast<const dtMeshHeader*>(pristine[i].data());
			for (float f : { 0.31f, 0.77f })
			{
				const float pos[3] = { h->bmin[0] + (h->bmax[0] - h->bmin[0]) * f, 0.5f * (h->bmin[1] + h->bmax[1]), h->bmin[2] + (h->bmax[2] - h->bmin[2]) * (1.0f - f) };
				dtPolyRef rc = 0, rr = 0;
				float nc[3] = {}, nr[3] = {};
				qc.findNearestPoly(pos, ext, &filter, &rc, nc);
				qr.findNearestPoly(pos, ext, &filter, &rr, nr);
				test::require(rc == rr && !std::memcmp(nc, nr, sizeof nc), "findNearestPoly equal");
				if (!rc)
					continue;
				++found;
				if (prevC)
				{
					dtPolyRef pc[256], pr[256];
					int nc2 = 0, nr2 = 0;
					qc.findPath(prevC, rc, prevPos, nc, &filter, pc, &nc2, 256);
					qr.findPath(prevR, rr, prevPos, nr, &filter, pr, &nr2, 256);
					test::require(nc2 == nr2 && !std::memcmp(pc, pr, sizeof(dtPolyRef) * static_cast<size_t>(nc2)), "findPath equal");
					++pairs;
				}
				prevC = rc;
				prevR = rr;
				std::memcpy(prevPos, nc, sizeof prevPos);
			}
		}
		test::require(found > 100 && pairs > 50, "enough queries answered");

		// The same remove / add sequence (a fresh slot, a relocated one, a freed one).
		for (dtNavMesh* m : { classic, restored })
		{
			for (std::size_t k : { std::size_t(5), std::size_t(120), std::size_t(299), std::size_t(5) })
			{
				const dtMeshHeader* h = reinterpret_cast<const dtMeshHeader*>(pristine[k].data());
				const dtMeshTile* t = m->getTileAt(h->x, h->y, h->layer);
				if (t)
					test::require(dtStatusSucceed(m->removeTile(m->getTileRef(t), nullptr, nullptr)), "remove");
				else
					test::require(dtStatusSucceed(m->addTile(copyOf(pristine[k].data(), static_cast<int>(pristine[k].size())), static_cast<int>(pristine[k].size()), DT_TILE_FREE_DATA, 0, nullptr)), "add");
			}
		}
		test::require(sameTiles(*classic, *restored), "same remove / add sequence leaves equal tiles");

		// Refusals; each leaves the mesh as it was.
		{
			std::vector<dtTileRestore> now = capture(*classic);
			dtNavMesh* occupied = freshMesh(params);
			std::vector<dtTileRestore> one = capture(*classic);
			one.resize(1);
			test::require(dtStatusSucceed(occupied->restoreTiles(one.data(), 1)), "one tile into empty");
			std::vector<dtTileRestore> two = capture(*classic);
			two.resize(2);
			test::require(dtStatusFailed(occupied->restoreTiles(two.data(), 2)), "non-empty mesh refused");
			freeAll(now);
			freeAll(two);
			dtFreeNavMesh(occupied);

			auto expectRefused = [&](const char* why, auto&& tweak, unsigned int flag)
			{
				dtNavMesh* m = freshMesh(params);
				std::vector<dtTileRestore> v = capture(*classic);
				v.resize(4);
				tweak(v);
				const dtStatus st = m->restoreTiles(v.data(), static_cast<int>(v.size()));
				test::require(dtStatusFailed(st) && (st & flag) != 0, std::string(why) + ": refused with the reason");
				for (int i = 0; i < m->getMaxTiles(); ++i)
					test::require(!std::as_const(*m).getTile(i)->header, std::string(why) + ": mesh unchanged");
				test::require(m->getTileAt(reinterpret_cast<dtMeshHeader*>(v[0].data)->x, reinterpret_cast<dtMeshHeader*>(v[0].data)->y, 0) == nullptr, std::string(why) + ": lookup unchanged");
				// The free list must be as init leaves it: every tile added classically lands where it does in a fresh mesh.
				dtNavMesh* fresh = freshMesh(params);
				for (dtNavMesh* target : { m, fresh })
					for (const auto& bytes : pristine)
						test::require(dtStatusSucceed(target->addTile(copyOf(bytes.data(), static_cast<int>(bytes.size())), static_cast<int>(bytes.size()), DT_TILE_FREE_DATA, 0, nullptr)), std::string(why) + ": add after refusal");
				test::require(sameTiles(*m, *fresh), std::string(why) + ": same slots as a fresh mesh");
				dtFreeNavMesh(fresh);
				freeAll(v);
				dtFreeNavMesh(m);
			};
			expectRefused("bad magic", [](auto& v) { reinterpret_cast<dtMeshHeader*>(v[2].data)->magic ^= 1; }, DT_WRONG_MAGIC);
			expectRefused("slot out of range", [&](auto& v) { v[3].index = static_cast<unsigned int>(params.maxTiles); }, DT_INVALID_PARAM);
			expectRefused("slot twice", [](auto& v) { v[3].index = v[1].index; }, DT_INVALID_PARAM);
			expectRefused("location twice", [](auto& v) {
				dtFree(v[3].data);
				v[3].data = copyOf(v[1].data, v[1].dataSize);
				v[3].dataSize = v[1].dataSize;
			}, DT_ALREADY_OCCUPIED);
			expectRefused("link head out of range", [](auto& v) { v[0].linksFreeList = 0x7fffffff; }, DT_INVALID_PARAM);
		}

		std::cout << "knav_tile_restore OK: " << kTiles << " tiles, " << found << " nearest, " << pairs << " paths\n";
		dtFreeNavMesh(classic);
		dtFreeNavMesh(restored);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_tile_restore FAILED: " << e.what() << "\n";
		return 1;
	}
}
