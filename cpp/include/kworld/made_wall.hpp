#pragma once
// The made walls of the world (docs/MADE_WALL.md): every town wall's placed pieces as one site, and the wall kwall generates from it.

#include "kwall/madewall.hpp"
#include "kworld/coords.hpp"
#include "kworld/zones.hpp"

#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace kdata { class GameData; }

namespace kworld {

// One wall's placed pieces: the input of kwall::generate.
struct WallSite
{
	std::string name; // "wall_<cellx>_<cellz>[_n]": the zone cell of its first walkable block
	std::array<double, 3> origin{}; // the world point its text is local to
	std::array<double, 4> box{}; // plan, world: x0 z0 x1 z1 over its pieces' origins
	std::map<std::string, int> roles; // pieces per role: wall, fence, connector, wedge, tower, ramp, gate, turret
	int houseRows = 0;
	std::vector<ZoneCell> cells; // the zone cells its pieces stand in, sorted
	std::string text; // the site file (kwall_gen --site reads the same)
};

struct WallSiteCensus
{
	std::size_t familyRows = 0, walls = 0, notWalkable = 0;
};

// Every placed town-wall piece (a BUILDING part whose name says wall, connector, wedge, tower, ramp, gate; a turret base) with its drawn mesh,
// collision file, texture and pose, grouped into walls: pieces closer than 600 u in plan are one wall, across zone borders. One site per wall
// that has a walkable wall block, with the houses and doors standing within 400 u of a piece (a wall end runs on into a house, never across a
// door) and the light mount and turret node places of its blocks. File paths in the text are relative to the install (dataDir's parent), spelled
// as on disk. The placements as the zone files give them: town variants and populate templates are not applied.
std::vector<WallSite> wallSites(const kdata::GameData& gameData, const std::vector<PlacedInstance>& placed, std::string_view dataDir, WallSiteCensus* census = nullptr);

// A generated wall in world coordinates.
struct MadeWall
{
	std::string name;
	kwall::Wall wall;
	std::array<double, 3> min{}, max{}; // over the strip, the patches and the boxes
};

// The world's made walls, each generated the first time it is asked for. Thread-safe.
class MadeWalls
{
public:
	MadeWalls(const kdata::GameData& gameData, const std::vector<PlacedInstance>& placed, std::string_view dataDir);

	const std::vector<WallSite>& sites() const { return sites_; }
	// The walls with a piece in the cells min..max inclusive. A wall whose site cannot be generated (a missing file) is reported on stderr once
	// and left out: its placed blocks stay as the game has them.
	std::vector<std::shared_ptr<const MadeWall>> inCells(ZoneCell min, ZoneCell max);

	// Generates the walls at these site indices (not yet tried) on up to `threads` threads; returns how many it generated.
	std::size_t prepare(const std::vector<std::size_t>& wanted, unsigned threads);

	// The wall of sites()[i], generating it if need be; null when it cannot be generated.
	std::shared_ptr<const MadeWall> wall(std::size_t i);

private:
	std::shared_ptr<const MadeWall> build(std::size_t i) const; // generates sites_[i]; null when it cannot be; takes no lock
	std::vector<WallSite> sites_;
	std::string root_;
	std::mutex mutex_;
	std::vector<std::shared_ptr<const MadeWall>> walls_;
	std::vector<bool> tried_;
};

} // namespace kworld
