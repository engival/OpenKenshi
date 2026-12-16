#include "knav/nav_image.hpp"

#include <DetourAlloc.h>
#include <DetourNavMesh.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>

#ifndef KNAV_DETOUR_PIN
#define KNAV_DETOUR_PIN "unknown"
#endif

namespace knav {

namespace {

static_assert(std::endian::native == std::endian::little, "nav images are little-endian");

// The layout stamp (docs/formats/NAVMESH_CACHE.md "Linked navmesh image" "Key and invalidation"): what the tile bytes and the records assume. A Detour that moves any of
// these reads another image's bytes wrong, so each is pinned here as well as stored: a build that changes one fails to compile until the image
// version is bumped and the numbers here follow.
static_assert(DT_NAVMESH_VERSION == 7);
static_assert(sizeof(dtPolyRef) == 8 && DT_SALT_BITS == 16 && DT_TILE_BITS == 28 && DT_POLY_BITS == 20, "DT_POLYREF64 split");
static_assert(sizeof(dtMeshHeader) == 100 && sizeof(dtPoly) == 32 && sizeof(dtLink) == 16 && sizeof(dtPolyDetail) == 12);
static_assert(sizeof(dtBVNode) == 16 && sizeof(dtOffMeshConnection) == 36 && sizeof(dtMeshTile) == 104);
static_assert(sizeof(DoorPoly) == 16 && sizeof(DoorKey) == 8 && offsetof(DoorPoly, poly) == 0 && offsetof(DoorPoly, door) == 8);
static_assert(sizeof(void*) == 8, "nav images are 64-bit");
static_assert(sizeof(NavImageDoorTile) == 16 && sizeof(NavImageTile) == 32);

constexpr std::uint64_t kContainerStamp = 0x474D49564E4B4Cull; // "LKNVIMG": the container's own stamp; every identity field is checked by name below
constexpr std::size_t kBodyFields = 8; // after the identity fields: slots, polys, door polys, door tiles, zones, manifest key, set labels, set count
constexpr std::uint32_t kNone = ~0u;

struct Prms
{
	double originX, originZ;
	float cellSize, cellHeight, agentHeight, agentRadius, agentClimb, agentMaxSlope, tileSize, waterLevel, wadeDepth, swimDepth;
	std::int32_t tilesX, tilesZ, wx0, wz0, wx1, wz1;
	float orig[3];
	float tileWidth, tileHeight;
	std::int32_t maxTiles, maxPolys;
	std::int32_t groundAtW; // NavConfig::groundAtW (1 / 0); the heightmap path is GMAP
};
static_assert(sizeof(Prms) == 112 && std::is_trivially_copyable_v<Prms>);

std::uint64_t fnv(const char* text)
{
	std::uint64_t hash = 14695981039346656037ull;
	for (; *text != 0; ++text)
	{
		hash ^= static_cast<unsigned char>(*text);
		hash *= 1099511628211ull;
	}
	return hash;
}

// The 4-lane multiply-mix of MeshNavigator::fileContentDigest, over whole 8-byte words (every section and block here is a multiple of 8), so a
// section digests the same whether it arrives as one run or as pieces.
class Digest
{
public:
	// Runs of any length: a run that ends inside a word hands its tail to the next (the pieces of DATA are cut at a tile's size, its pad follows).
	void update(const void* data, std::uint64_t bytes)
	{
		const auto* p = static_cast<const unsigned char*>(data);
		while (bytes > 0 && carryLen_ != 0)
		{
			carry_[carryLen_++] = *p++;
			--bytes;
			if (carryLen_ == 8)
			{
				mixWord(carry_);
				carryLen_ = 0;
			}
		}
		for (; bytes >= 8; bytes -= 8, p += 8)
			mixWord(p);
		for (; bytes > 0; --bytes)
			carry_[carryLen_++] = *p++;
	}
	std::uint64_t finish() const
	{
		std::uint64_t hash = words_ * kMul;
		for (const std::uint64_t lane : lane_)
			hash = (hash ^ lane) * kMul ^ (hash >> 31);
		return hash;
	}

private:
	void mixWord(const unsigned char* p)
	{
		std::uint64_t word;
		std::memcpy(&word, p, 8);
		std::uint64_t& lane = lane_[words_++ & 3];
		lane = (lane ^ word) * kMul;
		lane ^= lane >> 29;
	}
	static constexpr std::uint64_t kMul = 0x9E3779B97F4A7C15ull;
	std::uint64_t lane_[4] = { 0x243F6A8885A308D3ull, 0x13198A2E03707344ull, 0xA4093822299F31D0ull, 0x082EFA98EC4E6C89ull };
	std::uint64_t words_ = 0;
	unsigned char carry_[8] = {};
	unsigned carryLen_ = 0;
};

constexpr const char* kSectionIds[] = { "STMP", "PRMS", "GMAP", "ZONE", "TILE", "ORDR", "DATA", "DOOR", "SETS" }; // CSUM covers these, in this order

std::uint64_t pad8(std::uint64_t bytes) { return (bytes + 7) & ~std::uint64_t(7); }

template <class T>
std::uint64_t padded(const std::vector<T>& v) { return pad8(v.size() * sizeof(T)); }

// A zero-padded copy of a u32 array (sections are a multiple of 8 bytes).
std::vector<std::uint32_t> evenWords(std::vector<std::uint32_t> v)
{
	if (v.size() % 2 != 0)
		v.push_back(0);
	return v;
}

} // namespace

const char* const kNavImageStampNames[kNavImageStampFields] = {
	"image version", "Detour tile version (DT_NAVMESH_VERSION)", "DT_POLYREF64", "poly ref salt bits", "poly ref tile bits", "poly ref poly bits",
	"sizeof dtMeshHeader", "sizeof dtPoly", "sizeof dtLink", "sizeof dtPolyDetail", "sizeof dtBVNode", "sizeof dtOffMeshConnection", "sizeof dtMeshTile",
	"sizeof DoorPoly", "pointer size", "byte order", "Detour pin", "recipe", "world key",
};

std::array<std::uint64_t, kNavImageStampFields> navImageStamp(std::uint32_t recipe, std::uint64_t worldKey)
{
#ifdef DT_POLYREF64
	constexpr std::uint64_t kRef64 = 1;
#else
	constexpr std::uint64_t kRef64 = 0;
#endif
	return { kNavImageVersion, DT_NAVMESH_VERSION, kRef64, DT_SALT_BITS, DT_TILE_BITS, DT_POLY_BITS, sizeof(dtMeshHeader), sizeof(dtPoly), sizeof(dtLink),
		sizeof(dtPolyDetail), sizeof(dtBVNode), sizeof(dtOffMeshConnection), sizeof(dtMeshTile), sizeof(DoorPoly), sizeof(void*),
		std::endian::native == std::endian::little ? 1u : 2u, fnv(KNAV_DETOUR_PIN), recipe, worldKey };
}

std::span<const DoorPoly> NavImage::doorsOf(std::uint32_t slot) const noexcept
{
	const auto found = std::lower_bound(doorTiles_, doorTiles_ + doorTileCount_, slot, [](const NavImageDoorTile& t, std::uint32_t s) { return t.slot < s; });
	if (found == doorTiles_ + doorTileCount_ || found->slot != slot)
		return {};
	return { doors_ + found->first, found->count };
}

std::shared_ptr<NavImage> NavImage::open(const std::string& path, const Expect& expect, kutil::ImageFile::Mode mode, std::string& err)
{
	std::shared_ptr<NavImage> image(new NavImage);
	if (!image->file_.open(path, kContainerStamp, mode, err))
		return nullptr;
	const auto fail = [&](const std::string& why) -> std::shared_ptr<NavImage> { err = "nav image " + path + ": " + why; return nullptr; };
	std::uint64_t sizes[10] = {};
	const void* sec[10] = {};
	constexpr const char* kIds[10] = { "STMP", "PRMS", "ZONE", "TILE", "ORDR", "DATA", "DOOR", "SETS", "CSUM", "GMAP" };
	for (int i = 0; i < 10; ++i)
	{
		sec[i] = image->file_.section(kIds[i], &sizes[i]);
		if (sec[i] == nullptr)
			return fail(std::string("section ") + kIds[i] + " is missing");
	}
	if (sizes[0] != (kNavImageStampFields + kBodyFields) * 8)
		return fail("STMP has the wrong size");
	std::uint64_t stamp[kNavImageStampFields + kBodyFields];
	std::memcpy(stamp, sec[0], sizeof stamp);
	const auto expected = navImageStamp(expect.recipe, expect.worldKey);
	for (std::size_t i = 0; i < kNavImageStampFields; ++i)
		if (stamp[i] != expected[i])
			return fail(std::string("stamp field \"") + kNavImageStampNames[i] + "\" differs: image " + std::to_string(stamp[i]) + ", this build " + std::to_string(expected[i]));
	const std::uint64_t* body = stamp + kNavImageStampFields;
	const std::uint64_t slots = body[0], polys = body[1], doorPolys = body[2], doorTiles = body[3], zones = body[4], labels = body[6], sets = body[7];
	if (slots > (1u << 24) || doorPolys > (1u << 28) || doorTiles > slots || zones > (1u << 20) || labels > (1ull << 32) - 8 || sets > labels)
		return fail("STMP counts are out of range");
	if (sizes[1] != sizeof(Prms))
		return fail("PRMS has the wrong size");
	if (sizes[2] < zones * sizeof(NavImageZone))
		return fail("ZONE is shorter than its count");
	if (sizes[3] < slots * sizeof(NavImageTile))
		return fail("TILE is shorter than its count");
	if (sizes[4] < slots * 4)
		return fail("ORDR is shorter than its count");
	if (sizes[6] < doorTiles * sizeof(NavImageDoorTile) + doorPolys * sizeof(DoorPoly))
		return fail("DOOR is shorter than its counts");
	if (sizes[7] < (slots + labels + sets) * 4)
		return fail("SETS is shorter than its counts");
	if (sizes[8] != 16)
		return fail("CSUM has the wrong size");
	if (sizes[9] == 0 || sizes[9] % 8 != 0 || static_cast<const char*>(sec[9])[sizes[9] - 1] != 0)
		return fail("GMAP is not a padded, terminated path");

	Prms prms;
	std::memcpy(&prms, sec[1], sizeof prms);
	NavConfig& c = image->config_;
	c.cellSize = prms.cellSize;
	c.cellHeight = prms.cellHeight;
	c.agentHeight = prms.agentHeight;
	c.agentRadius = prms.agentRadius;
	c.agentClimb = prms.agentClimb;
	c.agentMaxSlope = prms.agentMaxSlope;
	c.tileSize = prms.tileSize;
	c.waterLevel = prms.waterLevel;
	c.wadeDepth = prms.wadeDepth;
	c.swimDepth = prms.swimDepth;
	c.originX = prms.originX;
	c.originZ = prms.originZ;
	c.tilesX = prms.tilesX;
	c.tilesZ = prms.tilesZ;
	c.window = { prms.wx0, prms.wz0, prms.wx1, prms.wz1 };
	c.groundAtW = prms.groundAtW != 0;
	c.groundMap = static_cast<const char*>(sec[9]);
	dtNavMeshParams& p = image->params_;
	std::memcpy(p.orig, prms.orig, sizeof p.orig);
	p.tileWidth = prms.tileWidth;
	p.tileHeight = prms.tileHeight;
	p.maxTiles = prms.maxTiles;
	p.maxPolys = prms.maxPolys;
	if (p.maxTiles <= 0 || p.maxPolys <= 0 || static_cast<std::uint64_t>(p.maxTiles) < slots)
		return fail("PRMS holds no usable Detour parameters");

	NavImageInfo& info = image->info_;
	info.recipe = expect.recipe;
	info.worldKey = expect.worldKey;
	info.manifestKey = body[5];
	info.zones.resize(static_cast<std::size_t>(zones));
	if (zones != 0)
		std::memcpy(info.zones.data(), sec[2], static_cast<std::size_t>(zones) * sizeof(NavImageZone));

	image->slots_ = static_cast<std::uint32_t>(slots);
	image->polys_ = polys;
	image->tiles_ = static_cast<const NavImageTile*>(sec[3]);
	image->order_ = static_cast<const std::uint32_t*>(sec[4]);
	image->blocks_ = static_cast<unsigned char*>(image->file_.mutableSection("DATA"));
	image->blocksSize_ = sizes[5];
	image->doorTiles_ = static_cast<const NavImageDoorTile*>(sec[6]);
	image->doorTileCount_ = static_cast<std::uint32_t>(doorTiles);
	image->doors_ = reinterpret_cast<const DoorPoly*>(static_cast<const unsigned char*>(sec[6]) + doorTiles * sizeof(NavImageDoorTile));
	image->doorCount_ = static_cast<std::uint32_t>(doorPolys);
	image->setOffsets_ = static_cast<const std::uint32_t*>(sec[7]);
	image->setLabels_ = image->setOffsets_ + slots;
	image->setLabelCount_ = static_cast<std::uint32_t>(labels);
	image->setSizes_ = image->setLabels_ + labels;
	image->setCount_ = static_cast<std::uint32_t>(sets);
	image->setTotal_ = 0;
	for (std::uint32_t i = 0; i < slots; ++i)
		if (image->order_[i] >= slots)
			return fail("ORDR names a slot that is not there");
	return image;
}

bool NavImage::verifyDigest(std::string& err) const
{
	Digest digest;
	for (const char* id : kSectionIds)
	{
		std::uint64_t size = 0;
		const void* data = file_.section(id, &size);
		if (data == nullptr || size % 8 != 0)
		{
			err = std::string("nav image: section ") + id + " is missing or not whole words";
			return false;
		}
		digest.update(data, size);
	}
	std::uint64_t csum[2];
	std::uint64_t size = 0;
	std::memcpy(csum, file_.section("CSUM", &size), sizeof csum);
	if (csum[0] != digest.finish())
	{
		err = "nav image: the digest of its sections differs from CSUM (a damaged file)";
		return false;
	}
	return true;
}

bool writeNavImage(const std::string& path, const NavMesh& mesh, RouteSets& sets, const NavImageInfo& info, std::string& err)
{
	const dtNavMesh& nav = mesh.detour();
	const auto fail = [&](const std::string& why) { err = "nav image: " + why; return false; };
	if (!(mesh.appliedDoors() == DoorBook{}))
		return fail("the mesh has door paint applied; the image is written before applyDoors");
	const std::size_t tileCount = mesh.tileCount();

	// Detour's slots dense from 0 (what a base load leaves) and every other slot untouched.
	const int maxTiles = nav.getMaxTiles();
	std::uint32_t slots = 0;
	while (slots < static_cast<std::uint32_t>(maxTiles) && nav.getTile(static_cast<int>(slots))->header != nullptr)
		++slots;
	for (int i = static_cast<int>(slots); i < maxTiles; ++i)
	{
		const dtMeshTile* free = nav.getTile(i);
		if (free->header != nullptr || free->salt != 1)
			return fail("Detour's tile slots are not dense from 0 (tiles were removed): not a base mesh");
	}
	if (slots != tileCount)
		return fail("the mesh's tile count differs from the tiles Detour holds");

	std::vector<NavImageTile> tiles(slots);
	std::vector<std::uint32_t> order;
	order.reserve(slots);
	std::vector<NavImageDoorTile> doorTiles;
	std::vector<DoorPoly> doors;
	std::uint64_t polys = 0;
	std::uint64_t offset = 0;
	static const unsigned char kZeros[8] = {};
	std::vector<kutil::ImageFile::Piece> pieces;
	pieces.reserve(slots * 2);
	for (std::uint32_t slot = 0; slot < slots; ++slot)
	{
		const dtMeshTile* t = nav.getTile(static_cast<int>(slot));
		NavImageTile& rec = tiles[slot];
		if (offset / 8 > 0xffffffffull || t->dataSize <= 0)
			return fail("the tile blocks do not fit the record");
		rec.dataOffset8 = static_cast<std::uint32_t>(offset / 8);
		rec.dataSize = static_cast<std::uint32_t>(t->dataSize);
		rec.salt = t->salt;
		rec.linksFreeList = t->linksFreeList;
		rec.x = t->header->x;
		rec.z = t->header->y;
		pieces.push_back({ t->data, rec.dataSize });
		if (const std::uint64_t pad = pad8(rec.dataSize) - rec.dataSize; pad != 0)
			pieces.push_back({ kZeros, pad });
		offset += pad8(rec.dataSize);
		polys += static_cast<std::uint64_t>(t->header->polyCount);
	}
	std::size_t walked = 0;
	bool consistent = true;
	std::vector<std::pair<std::uint32_t, std::vector<DoorPoly>>> doorsBySlot;
	mesh.forEachTile([&](const TileView& view)
	{
		const dtMeshTile* t = nav.getTileAt(view.x, view.z, 0);
		if (t == nullptr)
		{
			consistent = false;
			return;
		}
		const auto slot = static_cast<std::uint32_t>(t - nav.getTile(0));
		tiles[slot].fullLinks = static_cast<std::uint32_t>(view.fullLinks);
		tiles[slot].version = view.version;
		order.push_back(slot);
		if (!view.doors.empty())
			doorsBySlot.push_back({ slot, std::vector<DoorPoly>(view.doors.begin(), view.doors.end()) });
		++walked;
	});
	if (!consistent || walked != slots)
		return fail("the tile view layer and Detour disagree about which tiles the mesh holds");
	std::sort(doorsBySlot.begin(), doorsBySlot.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	for (const auto& [slot, list] : doorsBySlot)
	{
		doorTiles.push_back({ slot, static_cast<std::uint32_t>(doors.size()), static_cast<std::uint32_t>(list.size()), 0 });
		doors.insert(doors.end(), list.begin(), list.end());
	}
	// Door polygons carry padding bytes: zero them so the file (and its digest) are the same for the same mesh.
	std::vector<unsigned char> doorBytes(doorTiles.size() * sizeof(NavImageDoorTile) + doors.size() * sizeof(DoorPoly), 0);
	std::memcpy(doorBytes.data(), doorTiles.data(), doorTiles.size() * sizeof(NavImageDoorTile));
	for (std::size_t i = 0; i < doors.size(); ++i)
	{
		auto* at = doorBytes.data() + doorTiles.size() * sizeof(NavImageDoorTile) + i * sizeof(DoorPoly);
		std::memcpy(at + offsetof(DoorPoly, poly), &doors[i].poly, sizeof doors[i].poly);
		std::memcpy(at + offsetof(DoorPoly, door), &doors[i].door, sizeof doors[i].door);
	}
	doorBytes.resize(pad8(doorBytes.size()), 0);

	sets.build(mesh);
	const PolyComponents* components = sets.components();
	if (components == nullptr || components->offsets().size() < slots || components->labels().size() != polys)
		return fail("the route sets do not describe this mesh");
	std::vector<std::uint32_t> setWords(components->offsets().begin(), components->offsets().begin() + slots);
	for (std::uint32_t i = 0; i < slots; ++i)
		if (setWords[i] == PolyComponents::kNone)
			return fail("the route sets leave a slot out");
	setWords.insert(setWords.end(), components->labels().begin(), components->labels().end());
	setWords.insert(setWords.end(), sets.sizes().begin(), sets.sizes().end());
	setWords = evenWords(std::move(setWords));

	const dtNavMeshParams& dp = *nav.getParams();
	const NavConfig& config = mesh.config();
	Prms prms{};
	prms.originX = config.originX;
	prms.originZ = config.originZ;
	prms.cellSize = config.cellSize;
	prms.cellHeight = config.cellHeight;
	prms.agentHeight = config.agentHeight;
	prms.agentRadius = config.agentRadius;
	prms.agentClimb = config.agentClimb;
	prms.agentMaxSlope = config.agentMaxSlope;
	prms.tileSize = config.tileSize;
	prms.waterLevel = config.waterLevel;
	prms.wadeDepth = config.wadeDepth;
	prms.swimDepth = config.swimDepth;
	prms.tilesX = config.tilesX;
	prms.tilesZ = config.tilesZ;
	prms.wx0 = config.window.x0;
	prms.wz0 = config.window.z0;
	prms.wx1 = config.window.x1;
	prms.wz1 = config.window.z1;
	std::memcpy(prms.orig, dp.orig, sizeof prms.orig);
	prms.tileWidth = dp.tileWidth;
	prms.tileHeight = dp.tileHeight;
	prms.maxTiles = dp.maxTiles;
	prms.maxPolys = dp.maxPolys;
	prms.groundAtW = config.groundAtW ? 1 : 0;
	std::vector<char> groundMap(config.groundMap.begin(), config.groundMap.end());
	groundMap.resize(pad8(groundMap.size() + 1), 0); // terminated, whole words

	std::array<std::uint64_t, kNavImageStampFields + kBodyFields> stamp{};
	const auto identity = navImageStamp(info.recipe, info.worldKey);
	std::copy(identity.begin(), identity.end(), stamp.begin());
	stamp[kNavImageStampFields + 0] = slots;
	stamp[kNavImageStampFields + 1] = polys;
	stamp[kNavImageStampFields + 2] = doors.size();
	stamp[kNavImageStampFields + 3] = doorTiles.size();
	stamp[kNavImageStampFields + 4] = info.zones.size();
	stamp[kNavImageStampFields + 5] = info.manifestKey;
	stamp[kNavImageStampFields + 6] = components->labels().size();
	stamp[kNavImageStampFields + 7] = sets.sizes().size();

	std::vector<std::uint32_t> orderWords = evenWords(order);
	std::vector<kutil::ImageFile::SectionData> sections;
	sections.push_back({ "STMP", stamp.data(), stamp.size() * 8 });
	sections.push_back({ "PRMS", &prms, sizeof prms });
	sections.push_back({ "GMAP", groundMap.data(), groundMap.size() });
	sections.push_back({ "ZONE", info.zones.data(), info.zones.size() * sizeof(NavImageZone) });
	sections.push_back({ "TILE", tiles.data(), tiles.size() * sizeof(NavImageTile) });
	sections.push_back({ "ORDR", orderWords.data(), padded(orderWords) });
	kutil::ImageFile::SectionData data{ "DATA", nullptr, offset };
	data.pieces = std::move(pieces);
	sections.push_back(std::move(data));
	sections.push_back({ "DOOR", doorBytes.data(), doorBytes.size() });
	sections.push_back({ "SETS", setWords.data(), setWords.size() * 4 });

	Digest digest;
	for (const kutil::ImageFile::SectionData& section : sections)
	{
		if (section.pieces.empty())
			digest.update(section.data, section.size);
		for (const kutil::ImageFile::Piece& piece : section.pieces)
			digest.update(piece.data, piece.size);
	}
	const std::uint64_t csum[2] = { digest.finish(), 0 };
	sections.push_back({ "CSUM", csum, sizeof csum });

	std::uint64_t total = 0;
	for (const kutil::ImageFile::SectionData& section : sections)
		total += pad8(section.size) + kutil::ImageFile::kSectionAlign;
	std::error_code ec;
	const std::filesystem::path dir = std::filesystem::path(path).parent_path();
	const auto space = std::filesystem::space(dir.empty() ? std::filesystem::path(".") : dir, ec);
	if (!ec && space.available < total + (512ull << 20))
		return fail("not enough free space beside " + path + " (" + std::to_string(space.available >> 20) + " MiB; needs the image and 512 MiB)");
	if (!kutil::ImageFile::write(path, kContainerStamp, sections, err))
		return false;
	return true;
}

bool restoreRouteSets(RouteSets& sets, const NavMesh& mesh)
{
	if (!mesh.imageUntouched())
		return false;
	const NavImage& image = *mesh.image();
	std::vector<std::uint32_t> offsets(static_cast<std::size_t>(mesh.detour().getMaxTiles()), PolyComponents::kNone);
	std::copy(image.setOffsets().begin(), image.setOffsets().end(), offsets.begin());
	std::vector<std::uint32_t> labels(image.setLabels().begin(), image.setLabels().end());
	std::vector<std::uint32_t> sizes(image.setSizes().begin(), image.setSizes().end());
	const auto count = static_cast<std::uint32_t>(sizes.size());
	sets.adopt(mesh, PolyComponents(mesh, std::move(offsets), std::move(labels), count), std::move(sizes));
	return true;
}

} // namespace knav
