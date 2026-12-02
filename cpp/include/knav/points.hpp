#pragma once

// Positions: the navmesh is the world (docs/ARCHITECTURE.md "Positions: the navmesh is the world"; kenshi-k16.7.400).
// MeshPoint: a point known to be on the mesh, made only by the walker and the snap (toMesh / outdoorMesh here). WorldPoint: any 3D
// point not promised to be on it (an object's origin, a click, a site from the data). One conversion between them, one table of reaches.

#include "knav/navmesh.hpp"

#include <cmath>
#include <optional>

namespace knav {

class Walker;

// The reaches, in one table: how far from the mesh a point may be and still be taken to its nearest mesh point.
namespace reach {
// A clicked destination. MEASURED (docs/reference/MOVE_CLICK_LIVE.md): the original finds 347 u (diagonal) and 330 u (vertical), refuses 354 / 340.
inline constexpr double kClick = 340.0;
// A building or character put down by promotion, import or a new game.
inline constexpr double kPlacement = 100.0;
// A walker's own start (a route end) off the mesh by no more than this is snapped on.
inline constexpr double kRouteEnd = 40.0;
} // namespace reach

struct WorldPoint
{
	double x = 0.0;
	double y = 0.0;
	double z = 0.0;
};

// On the mesh. Constructed only by the walker (its step and snap) and by toMesh / outdoorMesh; everything else holds one.
class MeshPoint
{
public:
	double x() const noexcept { return x_; }
	double y() const noexcept { return y_; }
	double z() const noexcept { return z_; }
	operator WorldPoint() const noexcept { return {x_, y_, z_}; }

private:
	friend class Walker;
	friend std::optional<MeshPoint> toMesh(const NavQuery&, const WorldPoint&, double);
	friend std::optional<MeshPoint> outdoorMesh(const NavQuery&, double, double, std::optional<double>);
	MeshPoint(double x, double y, double z) noexcept : x_(x), y_(y), z_(z) {}
	double x_;
	double y_;
	double z_;
};

// The one conversion: the mesh point nearest `p` in 3D within `reachDistance` (the 3D distance, not a box); empty = unreachable, never guessed.
std::optional<MeshPoint> toMesh(const NavQuery& query, const WorldPoint& p, double reachDistance);

// The one outdoor rule, for an honest 2D source (a map click, a token, an outdoor point): the terrain height seeds the point, then toMesh within
// reach::kClick. `terrainY` empty (a mesh with no heightmap: a hand-built test mesh) seeds with the ground nearest in xz at any height.
std::optional<MeshPoint> outdoorMesh(const NavQuery& query, double x, double z, std::optional<double> terrainY);

} // namespace knav
