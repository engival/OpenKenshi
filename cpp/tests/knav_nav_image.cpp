// The linked navmesh image (kenshi-k16.7.629, docs/formats/NAVMESH_CACHE.md "Linked navmesh image"): the Hub loaded the resident way (shared bytes, bulk), written as an image,
// restored into a mesh over the mapped file, and compared tile for tile (bytes, salt, version, doors), in labels, set sizes and routes; the same
// edits on both (replaceTiles, a door paint, a forced dry link pool) leave both equal and the file unchanged; every stamp field altered in turn, a
// truncated file and a zeroed tile header are refused; the canary pins what the load does to a tile. argv[1] is the Hub cache.

#include "knav/nav_image.hpp"
#include "kworld/error.hpp"
#include "test_util.hpp"

#include <DetourAlloc.h>
#include <DetourNavMeshBuilder.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {

constexpr std::uint32_t kRecipe = 171;
constexpr std::uint64_t kWorld = 0x5eed1234abcdull;
const knav::NavImage::Expect kExpect{ kRecipe, kWorld };

// What the production load does: shared tile bytes, trimmed, added in batches inside one bulk section.
knav::NavMesh classicLoad(const knav::NavConfig& config, const std::vector<knav::BakedTile>& source)
{
	knav::NavMesh mesh = knav::NavMesh::fromTiles(config, {});
	mesh.shareTileData(true);
	mesh.beginBulk();
	for (int batch = 0; batch < 3; ++batch)
	{
		std::vector<knav::BakedTile> part;
		for (std::size_t i = static_cast<std::size_t>(batch); i < source.size(); i += 3)
			part.push_back(source[i]);
		mesh.replaceTiles({}, std::move(part));
	}
	mesh.endBulk();
	return mesh;
}

std::vector<unsigned char> readAll(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
}

void writeAll(const std::string& path, const std::vector<unsigned char>& bytes)
{
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// Every tile of `a` is in `b` with the same bytes, salt, free-link head, slot, version and doors, and the books agree.
void sameMesh(const knav::NavMesh& a, const knav::NavMesh& b, const std::string& what)
{
	test::require(a.tileCount() == b.tileCount(), what + ": tile count");
	test::require(a.polyCount() == b.polyCount(), what + ": polygon count");
	test::require(a.doorKeys() == b.doorKeys(), what + ": door keys");
	std::size_t seen = 0;
	a.forEachTile([&](const knav::TileView& ta)
	{
		++seen;
		const auto tb = b.tileView(ta.x, ta.z);
		const std::string at = what + ": tile " + std::to_string(ta.x) + "," + std::to_string(ta.z) + ": ";
		test::require(tb.has_value(), at + "missing");
		if (ta.data.size() != tb->data.size() || std::memcmp(ta.data.data(), tb->data.data(), ta.data.size()) != 0)
		{
			std::size_t first = 0, diffs = 0;
			for (std::size_t i = 0; i < std::min(ta.data.size(), tb->data.size()); ++i)
				if (ta.data[i] != tb->data[i]) { if (diffs++ == 0) first = i; }
			const auto* h = reinterpret_cast<const dtMeshHeader*>(ta.data.data());
			throw test::Failure(at + "bytes: sizes " + std::to_string(ta.data.size()) + " / " + std::to_string(tb->data.size()) + ", first difference at " + std::to_string(first)
				+ " of " + std::to_string(diffs) + "; verts " + std::to_string(h->vertCount) + " polys " + std::to_string(h->polyCount) + " maxLinks " + std::to_string(h->maxLinkCount) + "; fullLinks " + std::to_string(ta.fullLinks) + " / " + std::to_string(tb->fullLinks)
				+ ", header maxLinks of the second " + std::to_string(reinterpret_cast<const dtMeshHeader*>(tb->data.data())->maxLinkCount));
		}
		test::require(ta.version == tb->version && a.tileVersion(ta.x, ta.z) == b.tileVersion(ta.x, ta.z), at + "version");
		test::require(ta.fullLinks == tb->fullLinks, at + "fullLinks");
		test::require(std::equal(ta.doors.begin(), ta.doors.end(), tb->doors.begin(), tb->doors.end()), at + "doors");
		const dtMeshTile* da = a.detour().getTileAt(ta.x, ta.z, 0);
		const dtMeshTile* db = b.detour().getTileAt(ta.x, ta.z, 0);
		test::require(da->salt == db->salt && da->linksFreeList == db->linksFreeList && da->dataSize == db->dataSize, at + "salt / free-link head");
		test::require(da - a.detour().getTile(0) == db - b.detour().getTile(0), at + "slot");
	});
	test::require(seen == a.tileCount(), what + ": forEachTile count");
	std::size_t seenB = 0;
	const knav::TileView* last = nullptr;
	knav::TileView prev;
	b.forEachTile([&](const knav::TileView& t)
	{
		test::require(last == nullptr || knav::TileCoord{ prev.x, prev.z } < knav::TileCoord{ t.x, t.z }, what + ": forEachTile order (z, x)");
		prev = t;
		last = &prev;
		++seenB;
	});
	test::require(seenB == b.tileCount(), what + ": forEachTile count of the second mesh");
	for (const knav::DoorKey door : a.doorKeys())
	{
		const auto pa = a.doorPolys(door), pb = b.doorPolys(door);
		knav::Point ca{}, cb{};
		test::require(pa.size() == pb.size() && a.doorCentre(door, ca) == b.doorCentre(door, cb) && ca == cb, what + ": door polygons");
		for (std::size_t i = 0; i < pa.size(); ++i)
			test::require(pa[i].tileX == pb[i].tileX && pa[i].tileZ == pb[i].tileZ && pa[i].poly == pb[i].poly, what + ": door polygon order");
	}
}

void sameSets(knav::RouteSets& a, knav::RouteSets& b, const knav::NavMesh& ma, const knav::NavMesh& mb, const std::string& what)
{
	a.build(ma);
	b.build(mb);
	test::require(a.components()->labels() == b.components()->labels() && a.components()->offsets().size() == b.components()->offsets().size(), what + ": labels");
	test::require(a.components()->count() == b.components()->count(), what + ": set count " + std::to_string(a.components()->count()) + " / " + std::to_string(b.components()->count()));
	test::require(a.sizes() == b.sizes(), what + ": set sizes " + std::to_string(a.sizes().size()) + " / " + std::to_string(b.sizes().size()));
}

// A fixed route sample between tile centres.
int sameRoutes(const knav::NavMesh& a, const knav::NavMesh& b, const std::string& what)
{
	const knav::NavQuery qa(a), qb(b);
	const knav::Point ext{ 40.0f, 3000.0f, 40.0f };
	std::vector<knav::Point> spots;
	std::size_t n = 0;
	a.forEachTile([&](const knav::TileView& t)
	{
		if (n++ % 9 != 0)
			return;
		const auto* h = reinterpret_cast<const dtMeshHeader*>(t.data.data());
		knav::Point at{ 0.5f * (h->bmin[0] + h->bmax[0]), 0.5f * (h->bmin[1] + h->bmax[1]), 0.5f * (h->bmin[2] + h->bmax[2]) };
		knav::Point on{};
		if (qa.nearestPoint(at, ext, on))
			spots.push_back(on);
	});
	int routes = 0;
	for (std::size_t i = 0; i + 1 < spots.size(); ++i)
	{
		const knav::PathResult ra = qa.findPath(spots[i], spots[i + 1], ext);
		const knav::PathResult rb = qb.findPath(spots[i], spots[i + 1], ext);
		test::require(ra.found == rb.found && ra.complete == rb.complete && ra.points == rb.points && ra.length == rb.length && ra.cost == rb.cost
			&& ra.doors == rb.doors && ra.failure == rb.failure, what + ": route " + std::to_string(i));
		routes += ra.complete ? 1 : 0;
	}
	return routes;
}

std::string openError(const std::string& path)
{
	std::string err;
	test::require(knav::NavImage::open(path, kExpect, kutil::ImageFile::Mode::ReadOnly, err) == nullptr, "a damaged file opened: " + path);
	return err;
}

// Three by two tiles of one quad each, joined by portals: the synthetic mesh whose load result the canary pins.
std::vector<knav::BakedTile> syntheticTiles()
{
	std::vector<knav::BakedTile> tiles;
	for (int z = 0; z < 2; ++z)
		for (int x = 0; x < 3; ++x)
		{
			unsigned short verts[12] = { 0, 0, 0, 0, 0, 128, 128, 0, 128, 128, 0, 0 };
			unsigned short polys[12] = { 0, 1, 2, 3, 0xffff, 0xffff, 0, 0, 0, 0, 0xffff, 0xffff };
			polys[6] = x > 0 ? static_cast<unsigned short>(0x8000 | 4) : 0xffff; // edge 0 runs along the -x side, 1 the +z, 2 the +x, 3 the -z
			polys[7] = z < 1 ? static_cast<unsigned short>(0x8000 | 2) : 0xffff;
			polys[8] = x < 2 ? static_cast<unsigned short>(0x8000 | 0) : 0xffff;
			polys[9] = z > 0 ? static_cast<unsigned short>(0x8000 | 6) : 0xffff;
			polys[10] = polys[11] = 0xffff;
			unsigned char area = static_cast<unsigned char>(knav::Area::Land);
			unsigned short flags = knav::areaFlag(knav::Area::Land);
			dtNavMeshCreateParams params{};
			params.verts = verts;
			params.vertCount = 4;
			params.polys = polys;
			params.polyAreas = &area;
			params.polyFlags = &flags;
			params.polyCount = 1;
			params.nvp = 6;
			params.walkableHeight = 18.0f;
			params.walkableRadius = 4.0f;
			params.walkableClimb = 5.0f;
			params.tileX = x;
			params.tileY = z;
			params.bmin[0] = 256.0f * static_cast<float>(x);
			params.bmin[2] = 256.0f * static_cast<float>(z);
			params.bmax[0] = params.bmin[0] + 256.0f;
			params.bmax[1] = 20.0f;
			params.bmax[2] = params.bmin[2] + 256.0f;
			params.cs = 2.0f;
			params.ch = 1.0f;
			params.buildBvTree = true;
			unsigned char* data = nullptr;
			int size = 0;
			test::require(dtCreateNavMeshData(&params, &data, &size), "dtCreateNavMeshData failed");
			knav::BakedTile tile;
			tile.x = x;
			tile.z = z;
			tile.data.assign(data, data + size);
			dtFree(data);
			tiles.push_back(std::move(tile));
		}
	return tiles;
}

} // namespace

int main(int argc, char** argv)
{
	const std::string path = "knav_nav_image.knimg";
	const std::string bad = "knav_nav_image_bad.knimg";
	try
	{
		test::require(argc > 1, "usage: knav_nav_image HUB.knav");
		const knav::NavMesh hub = knav::NavMesh::load(argv[1]);
		const std::vector<knav::BakedTile>& source = hub.tiles();
		test::require(source.size() > 40, "enough tiles");

		knav::NavMesh classic = classicLoad(hub.config(), source);
		test::require(!classic.doorKeys().empty(), "the Hub has doors");
		test::require(classic.tileVersion(source[0].x, source[0].z) == 2, "a bulk-loaded tile is at version 2");
		test::require(classic.image() == nullptr, "a classic mesh has no image");

		knav::NavImageInfo info;
		info.recipe = kRecipe;
		info.worldKey = kWorld;
		info.manifestKey = 77;
		info.zones = { { 3, 1, 0xabcdef, 5, 6 }, { 9, 2, 0x123456, 7, 8 } };
		knav::RouteSets classicSets;
		std::string err;
		test::require(knav::writeNavImage(path, classic, classicSets, info, err), "write: " + err);
		const std::vector<unsigned char> fileBefore = readAll(path);
		std::cout << "image " << fileBefore.size() << " bytes for " << classic.tileCount() << " tiles\n";

		// Restore: tile for tile, labels, routes.
		const std::shared_ptr<knav::NavImage> image = knav::NavImage::open(path, kExpect, kutil::ImageFile::Mode::CopyOnWrite, err);
		test::require(image != nullptr, "open: " + err);
		test::require(image->verifyDigest(err), "digest: " + err);
		test::require(image->info().zones == info.zones && image->info().manifestKey == 77, "zones and manifest key come back");
		test::require(image->config().groundAtW == hub.config().groundAtW && image->config().groundMap == hub.config().groundMap,
			"the ground bit and its heightmap path come back (kenshi-ffmi.144)");
		knav::NavMesh restored = knav::NavMesh::fromImage(image);
		test::require(restored.image() == image.get() && restored.imageUntouched(), "the restored mesh holds the image");
		restored.shareTileData(true); // as the navigator sets it: edits trim and share like the load did
		sameMesh(classic, restored, "restored");
		knav::RouteSets restoredSets;
		test::require(knav::restoreRouteSets(restoredSets, restored), "route sets restore");
		sameSets(classicSets, restoredSets, classic, restored, "restored sets");
		const int routes = sameRoutes(classic, restored, "restored");
		test::require(routes > 5, "enough complete routes sampled");
		bool threw = false;
		try { (void)restored.tiles(); } catch (const kworld::Error&) { threw = true; }
		test::require(threw, "tiles() throws on a mesh with an image");
		threw = false;
		try { restored.restoreImage(image); } catch (const kworld::Error&) { threw = true; }
		test::require(threw, "a second restore is refused");
		std::string roErr;
		const auto readOnly = knav::NavImage::open(path, kExpect, kutil::ImageFile::Mode::ReadOnly, roErr);
		test::require(readOnly != nullptr, "read-only open: " + roErr);
		threw = false;
		try { (void)knav::NavMesh::fromImage(readOnly); } catch (const kworld::Error& e) { threw = has(e.what(), "read-only"); }
		test::require(threw, "a read-only image cannot back a mesh");
		const auto inMemory = knav::NavImage::open(path, kExpect, kutil::ImageFile::Mode::Read, roErr);
		test::require(inMemory != nullptr, "read-mode open: " + roErr);
		sameMesh(classic, knav::NavMesh::fromImage(inMemory), "restored from memory");

		// The same edits on both. 1: replaceTiles (every 14th tile dropped, every other 7th replaced by its own bytes, the dropped ones back).
		const auto gone = [&]
		{
			std::vector<knav::TileCoord> out;
			for (std::size_t i = 0; i < source.size(); i += 14)
				out.push_back({ source[i].x, source[i].z });
			return out;
		};
		const auto step = [&](int which, knav::NavMesh& mesh)
		{
			std::vector<knav::BakedTile> tiles;
			for (std::size_t i = 0; i < source.size(); i += 7)
				if ((which == 1) == (i % 14 == 0))
					tiles.push_back(source[i]);
			if (which == 0)
				mesh.replaceTiles(gone(), {});
			else
				mesh.replaceTiles({}, std::move(tiles));
		};
		step(0, classic);
		step(0, restored);
		sameMesh(classic, restored, "after dropping tiles");
		test::require(!restored.imageUntouched(), "an edit moves the geometry revision");
		step(2, classic);
		step(2, restored);
		sameMesh(classic, restored, "after replacing tiles");
		step(1, classic);
		step(1, restored);
		sameMesh(classic, restored, "after the dropped tiles came back");
		test::require(classic.tileVersion(source[0].x, source[0].z) == 4 && restored.tileVersion(source[0].x, source[0].z) == 4, "an edited tile's version steps from the load's 2");
		test::require(restored.tileVersion(source[1].x, source[1].z) == 2, "an untouched tile keeps the image's version");

		// 2: a door paint.
		knav::DoorBook book;
		book.setState(classic.doorKeys().front(), knav::DoorState::Locked);
		classic.applyDoors(book);
		restored.applyDoors(book);
		sameMesh(classic, restored, "after a door paint");
		test::require(classic.changeCount() != 0 && restored.changeCount() != 0, "the paint was logged");
		sameRoutes(classic, restored, "after a door paint");
		knav::RouteSets a, b;
		sameSets(a, b, classic, restored, "after the edits");

		// 3: a forced dry pool. A trimmed tile of the image gets its link free list emptied on both meshes, then its neighbour is replaced: the
		// regrow finds the dry pool, promotes the image tile (the restored mesh) and puts back the full pool.
		{
			const knav::BakedTile* dry = nullptr;
			const knav::BakedTile* beside = nullptr;
			for (const knav::BakedTile& t : source)
				if (const auto view = restored.tileView(t.x, t.z); view && view->fullLinks != 0)
					if (const knav::BakedTile* n = hub.tile(t.x + 1, t.z))
						if (restored.tileView(n->x, n->z))
						{
							dry = &t;
							beside = n;
							break;
						}
			test::require(dry != nullptr, "a trimmed tile with a neighbour");
			const std::size_t liveBefore = restored.tileCount();
			for (knav::NavMesh* mesh : { &classic, &restored })
				const_cast<dtMeshTile*>(mesh->detour().getTileAt(dry->x, dry->z, 0))->linksFreeList = DT_NULL_LINK;
			const int fullBefore = restored.tileView(dry->x, dry->z)->fullLinks;
			classic.replaceTiles({}, { *beside });
			restored.replaceTiles({}, { *beside });
			test::require(restored.tileView(dry->x, dry->z)->fullLinks == 0 && classic.tileView(dry->x, dry->z)->fullLinks == 0, "the dry pool was regrown");
			test::require(restored.tile(dry->x, dry->z) != nullptr, "the regrown image tile is an owned tile now");
			test::require(restored.tileCount() == liveBefore && fullBefore != 0, "the promote does not change the tile count");
			sameMesh(classic, restored, "after the dry pool");
			sameRoutes(classic, restored, "after the dry pool");
			knav::RouteSets c, d;
			sameSets(c, d, classic, restored, "after the dry pool");
		}
		test::require(readAll(path) == fileBefore, "the file is unchanged after the edits");

		// Refusals. Each identity field altered in turn names itself.
		{
			const auto stamp = knav::navImageStamp(kRecipe, kWorld);
			const auto at = std::search(fileBefore.begin(), fileBefore.end(), reinterpret_cast<const unsigned char*>(stamp.data()),
				reinterpret_cast<const unsigned char*>(stamp.data()) + sizeof stamp);
			test::require(at != fileBefore.end(), "STMP found in the file");
			for (std::size_t i = 0; i < knav::kNavImageStampFields; ++i)
			{
				std::vector<unsigned char> damaged = fileBefore;
				damaged[static_cast<std::size_t>(at - fileBefore.begin()) + i * 8] ^= 1;
				writeAll(bad, damaged);
				const std::string why = openError(bad);
				test::require(has(why, knav::kNavImageStampNames[i]), std::string("field \"") + knav::kNavImageStampNames[i] + "\" refused by name: " + why);
			}
			std::string other;
			test::require(knav::NavImage::open(path, { kRecipe + 1, kWorld }, kutil::ImageFile::Mode::Read, other) == nullptr && has(other, "recipe"), "another recipe: " + other);
			test::require(knav::NavImage::open(path, { kRecipe, kWorld + 1 }, kutil::ImageFile::Mode::Read, other) == nullptr && has(other, "world key"), "another world: " + other);
		}
		{
			std::vector<unsigned char> cut(fileBefore.begin(), fileBefore.begin() + static_cast<std::ptrdiff_t>(fileBefore.size() / 2));
			writeAll(bad, cut);
			const std::string why = openError(bad);
			test::require(has(why, "truncated") || has(why, "short") || has(why, "past"), "a truncated file: " + why);
			// The block of tile 5, found by its own header bytes; zeroed, the file opens and the restore refuses it.
			const unsigned char* block = image->block(5);
			const auto where = std::search(fileBefore.begin(), fileBefore.end(), block, block + sizeof(dtMeshHeader));
			test::require(where != fileBefore.end(), "tile block found in the file");
			std::vector<unsigned char> zeroed = fileBefore;
			std::fill(zeroed.begin() + (where - fileBefore.begin()), zeroed.begin() + (where - fileBefore.begin()) + static_cast<std::ptrdiff_t>(sizeof(dtMeshHeader)), 0);
			writeAll(bad, zeroed);
			std::string e2;
			const auto damaged = knav::NavImage::open(bad, kExpect, kutil::ImageFile::Mode::CopyOnWrite, e2);
			test::require(damaged != nullptr, "a zeroed tile header still opens: " + e2);
			std::string digestErr;
			test::require(!damaged->verifyDigest(digestErr), "the digest catches the zeroed header");
			threw = false;
			try { (void)knav::NavMesh::fromImage(damaged); } catch (const kworld::Error& e) { threw = has(e.what(), "magic"); }
			test::require(threw, "the restore refuses a zeroed tile header");
		}

		// The canary: what the load does to a tile (the trim, the detail fix-ups, Detour's links). A change here moves the image's bytes: bump kNavImageVersion.
		{
			knav::NavConfig config;
			config.tilesX = 3;
			config.tilesZ = 2;
			config.window = { 0, 0, 2, 1 };
			knav::NavMesh synthetic = classicLoad(config, syntheticTiles());
			knav::RouteSets sets;
			std::remove(path.c_str());
			test::require(knav::writeNavImage(path, synthetic, sets, {}, err), "write synthetic: " + err);
			const auto small = knav::NavImage::open(path, { 0, 0 }, kutil::ImageFile::Mode::Read, err);
			test::require(small != nullptr, "open synthetic: " + err);
			std::uint64_t digest = 1469598103934665603ull;
			const auto mix = [&](const unsigned char* p, std::size_t n) { for (std::size_t i = 0; i < n; ++i) { digest ^= p[i]; digest *= 1099511628211ull; } };
			for (std::uint32_t slot = 0; slot < small->slotCount(); ++slot)
			{
				const knav::NavImageTile& rec = small->tiles()[slot];
				mix(small->block(slot), rec.dataSize);
				mix(reinterpret_cast<const unsigned char*>(&rec), sizeof rec - sizeof(rec.dataOffset8) - sizeof(rec.version));
			}
			constexpr std::uint32_t kPinnedVersion = 2;
			constexpr std::uint64_t kPinnedDigest = 0x12afaceaa5594310ull;
			std::cout << "canary: image version " << knav::kNavImageVersion << ", tile digest " << std::hex << digest << std::dec << "\n";
			test::require(knav::kNavImageVersion == kPinnedVersion, "kNavImageVersion moved: update the canary's pinned version and digest in knav_nav_image.cpp");
			test::require(digest == kPinnedDigest, "the tiles the load produces changed: bump kNavImageVersion (knav/nav_image.hpp), then pin the new digest here");
		}
		std::remove(path.c_str());
		std::remove(bad.c_str());
		std::cout << "knav_nav_image ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::remove(path.c_str());
		std::remove(bad.c_str());
		std::cerr << "knav_nav_image: " << e.what() << "\n";
		return 1;
	}
}
