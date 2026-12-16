#pragma once

// The made test town (docs/RUNBOOK.md "Made test town"; kenshi-k16.15.170): a tiny world built in memory for the tests whose behaviour is not about a
// place. Its terrain is a height function in code (a flat field, a slope, a 2 u step) in a 1024 x 1024 u window (4 x 4 Detour tiles) at the world's
// corner; its buildings are placed from real BUILDING records named by string id; its navmesh is baked from scratch by knav::bakeZone, the same path
// the world uses (no cache, no shipped tile, no file of the game install for terrain or layout). The game data (races, items, BUILDING records,
// collision meshes, interior layouts) is read from the data dir, so the buildings and the AI that use them are the real ones. A recipe bump moves
// nothing here: the town is baked at the code's own recipe every run.
//
// Rule: behaviour that is not about a place stands on this town; a nav claim about a real place stays on the real place.

#include "ksim/combat/combat_data.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/nav/navigator.hpp"

#include "kdata/gamedata.hpp"
#include "knav/navmesh.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/zones.hpp"

#include <array>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ksim::dev
{

// A made building: a BUILDING record placed at (u, v) of the town (u east, v south; metres from the window's corner), turned `yawDegrees` about +y.
struct MadePiece
{
	std::string name; // the key of its fixture points ("house", "stairs", "counter", "cage")
	std::string buildingSid; // the BUILDING record's string id
	std::string layout; // the placement's interior layout name ("" = none); the layout's furniture is baked with it
	double u = 0.0, v = 0.0;
	double yawDegrees = 0.0;
};

// The town's plan: where its pieces stand. The default is the one the demo test and the first tests use (made_town.cpp).
struct MadeTownPlan
{
	std::vector<MadePiece> pieces;
	static MadeTownPlan standard();
};

struct MadePoint
{
	double x = 0.0, y = 0.0, z = 0.0;
};

// The town: terrain, placements and the baked navmesh. Cheap to copy tiles out of (navigator()).
class MadeTown
{
public:
	// Builds the town from `gameData` (read from `dataDir` for the collision meshes and layouts) and bakes its navmesh. Throws on a record that is not in
	// the data, a building the generator refused (a made town with a hole in it proves nothing) or a bake that left no walkable ground.
	static MadeTown build(const std::string& dataDir, const kdata::GameData& gameData, const MadeTownPlan& plan = MadeTownPlan::standard());

	// Wall time of the whole build (terrain, gather, bake), and of knav::bakeZone alone, in ms.
	double buildMs() const noexcept { return buildMs_; }
	double bakeMs() const noexcept { return bakeMs_; }

	const kworld::Heightmap& terrain() const noexcept { return *terrain_; }
	const std::vector<kworld::PlacedInstance>& placements() const noexcept { return placements_; }
	const knav::NavConfig& config() const noexcept { return config_; }
	const std::vector<knav::BakedTile>& tiles() const noexcept { return tiles_; }
	const knav::ZoneGenReport& report() const noexcept { return report_; }
	// The placement of a piece by its name.
	const kworld::PlacedInstance& placement(const std::string& piece) const;
	// A new navigator over a copy of the baked tiles (a sim takes its own).
	std::shared_ptr<MeshNavigator> navigator() const;

	// The window's corner and size in world coordinates.
	static constexpr double kSize = 1024.0;
	static constexpr double kBaseHeight = 300.0; // u: the field's height
	static double originX();
	static double originZ();
	// The terrain's height function (world x, z): the same the heightmap is sampled from.
	static double groundHeight(double x, double z);

private:
	std::unique_ptr<kworld::Heightmap> terrain_;
	std::vector<kworld::PlacedInstance> placements_;
	std::vector<std::string> pieceNames_; // parallel to placements_
	knav::NavConfig config_;
	std::vector<knav::BakedTile> tiles_;
	knav::ZoneGenReport report_;
	double buildMs_ = 0.0, bakeMs_ = 0.0;
};

// A made town as a sim: the templates of the data dir, combat and navigation on, the town's buildings stood in the world (doors, building sites,
// cages, furniture), and the named fixture points. The scenario / ServerWorld starts here.
struct MadeWorld
{
	std::shared_ptr<const kdata::GameData> gameData;
	std::shared_ptr<const CombatData> combatData;
	std::unique_ptr<MadeTown> town;
	std::unique_ptr<Simulation> sim;
	std::shared_ptr<MeshNavigator> navigation;
	// Fixture points by name, each looked up from what was built: "field_w", "field_e" (the open stretch's ends), "door_outside", "door_inside",
	// "bed", "counter_front", "roof", "cage", "stairs_foot". A point is on the mesh (a walkable point nearest the spot the piece names).
	std::map<std::string, MadePoint> points;
	double buildMs = 0.0; // MadeTown::build
	double bakeMs = 0.0;

	// Throws std::out_of_range naming the point.
	const MadePoint& point(const std::string& name) const;
	// The simulation's own navigator (`navigation`, as the sim holds it).
	static MadeWorld open(const std::string& dataDir, const MadeTownPlan& plan = MadeTownPlan::standard());
};

} // namespace ksim::dev
