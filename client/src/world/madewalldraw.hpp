#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "world/buildings.hpp"

namespace kdata { class GameData; }
namespace kworld { class MadeWalls; struct PlacedInstance; }
namespace kwall { struct Wall; }
namespace ogre { struct Mesh; }

// The drawn made town wall (docs/MADE_WALL.md "For the client", kenshi-k16.2.566, kenshi-ffmi.92 rule 1). One kworld::MadeWalls for the world: which
// placed blocks a made wall stands in for (they are not drawn, picked or collided with: BuildingSet::load gives them no parts), and the wall's art, which the
// client generates itself (kwall::generate, wantArt) and caches per wall under plat::userCacheDir()/kclient/madewall/.
//
// The art reaches the building streamer as tiles: each wall is cut at a plan grid (kTile u) into pieces, each piece one BuildingPartDef whose `mesh` is
// "madewall:<site>:<tile>" and one BuildingInstance at the piece's centre (so the streamer's distance and view tests are per piece, not for a 1.7 km wall).
// A worker thread decodes a piece (WorldBuildings::decodeMesh): it asks the store for the wall's art (the cache file, else the generator; one thread per wall
// at a time, a few walls kept in memory) and takes the triangles whose centre falls in the piece. Nothing here runs on the frame thread.
namespace madewall {

constexpr double kTile = 256.0;

struct Tile
{
	std::array<double, 3> centre{};	// world: the instance's position (x, z the grid cell's middle, y the site origin's)
	int gx = 0, gz = 0;
};

struct Stats
{
	std::atomic<uint64_t> generated{ 0 }, cacheHits{ 0 }, cacheBytesRead{ 0 }, cacheBytesWritten{ 0 };
	std::atomic<uint64_t> generateUs{ 0 }, loadUs{ 0 }, decodes{ 0 }, decodeUs{ 0 };
};

class Store
{
public:
	// Generates every wall (no art: the placed blocks each replaces, the strip, boxes and mounts) on `threads` threads: the ones the world load needs to decide which
	// placed blocks to leave out. A wall that fails stays out (stderr once) and its placed blocks stay drawn.
	Store(const kdata::GameData& gd, const std::vector<kworld::PlacedInstance>& placed, const std::string& dataDir, unsigned threads);
	~Store();

	// The placed block is one a made wall stands in for (kworld::AreaGeometry::replacedByMadeWall's test: the record and the position within 0.5 u).
	// Returns the wall's site index, -1 when no made wall stands in for the block.
	int replaced(const kworld::PlacedInstance& placed) const;

	// A turret / turretnode / lightmount at its place on the made wall (Wall::mounts as MadeWalls returns them: world). was: where the game put it (fromGame).
	struct Mount { std::string kind; std::array<double, 3> at{}, was{}; double yaw = 0; bool fromGame = false; };
	const std::vector<Mount>& mounts(size_t site) const { return mounts_[site]; }

	// BuildingSet::load calls this for each placed block a wall replaces, with the parts it would have drawn (`chosen`): the wall's material groups (a texture a
	// block part used, with that part's settings: shader, alpha map, tiling) and the lights its parts carried.
	void noteReplaced(size_t site, const std::vector<BuildingPartDef>& parts, const std::vector<uint32_t>& chosen);
	// A turret mount the game seated at this point (the rule for the sim's machine site: within 1 u in x, z): the turret building draws moved by (at - was).
	const Mount* turretAt(double x, double z) const;	// x, z: where the placed turret's machine node stands (its seat), the sim's MachineSite
	struct Group { std::string texture; BuildingPartDef def; };	// texture: lower-case file name; def: the first replaced block part that used it
	const std::vector<Group>& groups(size_t site) const { return groups_[site]; }	// one more part per tile beyond these: the art no block part used
	size_t turretsMoved(size_t site) const { return turretsMoved_[site]; }

	size_t siteCount() const;
	const std::string& siteName(size_t site) const;
	const std::array<double, 3>& origin(size_t site) const;
	const std::vector<Tile>& tiles(size_t site) const;	// empty: the wall failed, its blocks stay

	static std::string pathOf(size_t site, size_t tile, size_t group);
	static bool parse(const std::string& path, size_t& site, size_t& tile, size_t& group);

	// The piece's mesh: one submesh per texture file (submesh material = the texture's install-relative path, `texture` of the art), vertices relative to the
	// piece's centre. False when the wall has no triangles there. Any thread; blocks while the wall's art is made.
	bool decode(size_t site, size_t tile, size_t group, ogre::Mesh& out);	// group: only the art whose texture is groups(site)[group]'s; past them, the art no group names

	// The wall's triangle count (loads or makes the art), for the report.
	size_t triangles(size_t site);
	Stats stats;
	size_t blocksReplaced = 0, wallsMade = 0, wallsFailed = 0;
	double prepareMs = 0;
	std::string report() const;
	static std::string cacheDir();

private:
	struct Wall;
	std::shared_ptr<const kwall::Wall> art(size_t site);
	std::string cachePath(size_t site) const;
	uint64_t keyOf(size_t site) const;
	bool readCache(const std::string& file, uint64_t key, kwall::Wall& out);
	void writeCache(size_t site, const std::string& file, uint64_t key, const kwall::Wall& w);
	size_t tileOf(size_t site, double wx, double wz) const;
	static std::string texKey(const std::string& file);

	std::unique_ptr<kworld::MadeWalls> walls_;
	std::string root_;
	std::vector<std::vector<Tile>> tiles_;
	std::vector<std::vector<Mount>> mounts_;
	std::vector<std::vector<Group>> groups_;
	std::unordered_map<int64_t, std::vector<size_t>> turretCells_;	// (floor x, floor z) of a fromGame turret mount's `was` -> its place in turretRefs_
	mutable std::vector<size_t> turretsMoved_;	// per site, counted by turretAt (the load is one thread)
	std::vector<std::pair<size_t, size_t>> turretRefs_;	// (site, index in mounts_[site])
	std::vector<std::unordered_map<int64_t, uint32_t>> tileAt_;	// per site: (gx, gz) packed -> tile
	std::unordered_map<uint64_t, std::vector<std::array<double, 3>>> replaced_;	// by hash of (record, round x, round z): the blocks' x, z
	std::vector<std::unique_ptr<std::mutex>> siteLock_;
	std::mutex lruLock_;
	std::list<std::pair<size_t, std::shared_ptr<const kwall::Wall>>> lru_;
};

bool disabled();	// dev-only (KCLIENT_NO_MADE_WALL=1): the game's placed blocks, no made wall, for a before / after
}
