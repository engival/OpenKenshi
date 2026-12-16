#pragma once

// The linked navmesh image (docs/formats/NAVMESH_CACHE.md "Linked navmesh image", kenshi-k16.7.629): a base NavMesh as it stands after the load (tile bytes after the
// trim, the fix-ups and Detour's linking, the values Detour keeps beside them, our per-tile side data and the route sets), written once and
// restored by pointer set instead of re-linked. A derived cache file: any mismatch is a refusal with the reason, never a wrong mesh.
//   writeNavImage    base mesh -> file (temp file, fsync, rename)
//   NavImage::open   checks the file against this build; the sections stay mapped (copy-on-write: Detour links into them)
//   NavMesh::fromImage / restoreImage   the mesh over an open image; edits are then today's replaceTiles
//   restoreRouteSets  the route sets from SETS
// The navigator (zone keys, lookup, the start flow) is the next item.

#include "kutil/image_file.hpp"
#include "knav/navmesh.hpp"
#include "knav/route.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace knav {

// Hand-bumped with anything the load does to a tile (the trim and kBorderLinkSlots, fillEmptyDetail, repairDetailEdges, the section list). The
// canary test (knav_nav_image) pins a small image's digest and fails with "bump kNavImageVersion", as the recipe canary does.
inline constexpr std::uint32_t kNavImageVersion = 2; // 2: PRMS carries groundAtW, GMAP the heightmap path (kenshi-ffmi.144)

// One covered zone: the caller's own record (the navigator keeps the zone's cache key and its stale-check decision and counts here).
struct NavImageZone
{
	std::uint32_t zone = 0;
	std::uint32_t state = 0;
	std::uint64_t key = 0;
	std::uint64_t a = 0;
	std::uint64_t b = 0;

	bool operator==(const NavImageZone&) const = default;
};
static_assert(sizeof(NavImageZone) == 32);

// What the image says about itself beyond its tiles. recipe and worldKey are identity (checked on open); the rest is data for the caller.
struct NavImageInfo
{
	std::uint32_t recipe = 0;
	std::uint64_t worldKey = 0;
	std::uint64_t manifestKey = 0; // for the log
	std::vector<NavImageZone> zones;
};

// File records. The TILE record is Detour slot order; all u32, so 32 bytes (the data offset counts 8-byte units: 32 GB of blocks).
struct NavImageTile
{
	std::uint32_t dataOffset8 = 0;
	std::uint32_t dataSize = 0;
	std::uint32_t salt = 0;
	std::uint32_t linksFreeList = 0;
	std::uint32_t fullLinks = 0;
	std::int32_t x = 0;
	std::int32_t z = 0;
	std::uint32_t version = 0; // NavMesh::tileVersion as written
};
static_assert(sizeof(NavImageTile) == 32);

struct NavImageDoorTile
{
	std::uint32_t slot = 0;
	std::uint32_t first = 0; // index into the DoorPoly array
	std::uint32_t count = 0;
	std::uint32_t pad = 0;
};
static_assert(sizeof(NavImageDoorTile) == 16);

// The identity fields of STMP, in file order, each compared by value on open; a mismatch names the field.
inline constexpr std::size_t kNavImageStampFields = 19;
extern const char* const kNavImageStampNames[kNavImageStampFields];
// The values this build expects for `recipe` and `worldKey`.
std::array<std::uint64_t, kNavImageStampFields> navImageStamp(std::uint32_t recipe, std::uint64_t worldKey);

class NavImage
{
public:
	struct Expect
	{
		std::uint32_t recipe = 0;
		std::uint64_t worldKey = 0;
	};

	// Opens `path` and checks the container, every identity field (a mismatch: err names the field, image value and ours), the section sizes
	// against the counts in STMP and the parameter record. ReadOnly maps for inspection only (a mesh cannot be restored from it); CopyOnWrite
	// (the mapping) and Read (the file in memory) both can. The tile bytes are checked when the mesh restores (NavMesh::restoreImage), the whole
	// file by verifyDigest. Null with err set on a refusal.
	static std::shared_ptr<NavImage> open(const std::string& path, const Expect& expect, kutil::ImageFile::Mode mode, std::string& err);

	// CSUM against every other section: the whole file read. False with err set on a mismatch.
	bool verifyDigest(std::string& err) const;

	const NavImageInfo& info() const noexcept { return info_; }
	const NavConfig& config() const noexcept { return config_; }
	const dtNavMeshParams& params() const noexcept { return params_; }
	std::uint32_t slotCount() const noexcept { return slots_; }
	std::uint64_t polyTotal() const noexcept { return polys_; }
	std::uint64_t doorTotal() const noexcept { return doorCount_; }
	std::span<const NavImageTile> tiles() const noexcept { return { tiles_, slots_ }; }
	// The slots sorted by (z, x).
	std::span<const std::uint32_t> order() const noexcept { return { order_, slots_ }; }
	// The tile blocks (Detour keeps pointers into them, and writes: links of a neighbour that changes, door paint).
	unsigned char* blocks() const noexcept { return blocks_; }
	std::uint64_t blocksSize() const noexcept { return blocksSize_; }
	unsigned char* block(std::uint32_t slot) const noexcept { return blocks_ + static_cast<std::uint64_t>(tiles_[slot].dataOffset8) * 8; }
	std::span<const NavImageDoorTile> doorTiles() const noexcept { return { doorTiles_, doorTileCount_ }; }
	std::span<const DoorPoly> doorPolys() const noexcept { return { doors_, doorCount_ }; }
	std::span<const DoorPoly> doorsOf(std::uint32_t slot) const noexcept;
	// SETS: per-slot offsets into the labels, the labels, the set sizes.
	std::span<const std::uint32_t> setOffsets() const noexcept { return { setOffsets_, slots_ }; }
	std::span<const std::uint32_t> setLabels() const noexcept { return { setLabels_, setLabelCount_ }; }
	std::span<const std::uint32_t> setSizes() const noexcept { return { setSizes_, setCount_ }; }

private:
	friend class NavMesh;
	kutil::ImageFile file_;
	NavImageInfo info_;
	NavConfig config_;
	dtNavMeshParams params_{};
	std::uint32_t slots_ = 0;
	std::uint64_t polys_ = 0;
	const NavImageTile* tiles_ = nullptr;
	const std::uint32_t* order_ = nullptr;
	unsigned char* blocks_ = nullptr;
	std::uint64_t blocksSize_ = 0;
	const NavImageDoorTile* doorTiles_ = nullptr;
	std::uint32_t doorTileCount_ = 0;
	const DoorPoly* doors_ = nullptr;
	std::uint32_t doorCount_ = 0;
	const std::uint32_t* setOffsets_ = nullptr;
	const std::uint32_t* setLabels_ = nullptr;
	std::uint32_t setLabelCount_ = 0;
	const std::uint32_t* setSizes_ = nullptr;
	std::uint32_t setCount_ = 0;
	std::uint32_t setTotal_ = 0;
};

// Writes the image of `mesh` to `path` (through a temp file next to it). The mesh must be a base mesh: Detour's slots dense from 0 (what a base
// load leaves; a mesh that had tiles removed is refused), and no door paint beyond the default (call it before applyDoors). `sets` builds if
// need be. False with err set on a refusal or a write failure; the path is then untouched. Needs the image's size plus 512 MiB free.
bool writeNavImage(const std::string& path, const NavMesh& mesh, RouteSets& sets, const NavImageInfo& info, std::string& err);

// Gives `sets` the labels of the image's SETS, for a mesh restored from it and not changed since (NavMesh::imageUntouched). False when the
// mesh holds no image or has changed.
bool restoreRouteSets(RouteSets& sets, const NavMesh& mesh);

} // namespace knav
