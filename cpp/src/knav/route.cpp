#include "knav/route.hpp"

#include "knav/travel.hpp"

#include <cmath>

namespace knav {

// A walker is stranded when its connected set holds under 1/kStrandedRatio of the goal set's polygons (PATHFINDING_STATIC 1.11).
static constexpr std::uint32_t kStrandedRatio = 4;

std::string_view pathFailureCheck(PathResult::Failure failure) noexcept
{
	switch (failure)
	{
	case PathResult::Failure::StartOffMesh: return "start: no walkable poly near the start";
	case PathResult::Failure::EndOffMesh: return "goal: no walkable poly near the goal";
	case PathResult::Failure::NoPath: return "path: goal poly not connected to the start (another island / layer, no stair link)";
	case PathResult::Failure::Closed: return "path: search closed short of the goal (a gap too narrow for the body or a closed door)";
	case PathResult::Failure::OutOfNodes: return "path: out of search nodes";
	case PathResult::Failure::None: break;
	}
	return "path: incomplete";
}

void RouteSets::build(const NavMesh& mesh)
{
	if (sets_ && revision_ == mesh.geometryRevision())
		return;
	// A few swapped tiles (a rebake, a recheck swap, a save load's edits) relabel a window round them; anything else builds whole (kenshi-k16.7.631).
	if (sets_ && sets_->update(sizes_))
	{
		revision_ = mesh.geometryRevision();
		++updates_;
		return;
	}
	if (sets_)
		++fallbacks_;
	// Doors count as ground: a locked gate is the door check's business, not a reason to seat a walker elsewhere.
	sets_.emplace(mesh, static_cast<std::uint16_t>(0xffff));
	revision_ = mesh.geometryRevision();
	sizes_.assign(sets_->count(), 0);
	sets_->forEach([&](int, int, int, std::uint32_t label)
	{
		if (label != PolyComponents::kNone)
			++sizes_[label];
	});
}

std::uint32_t RouteSets::of(const NavMesh& mesh, const PolyLoc& loc)
{
	build(mesh);
	return sets_->at(loc.tileX, loc.tileZ, loc.poly);
}

RoutePlan planRoute(const NavMesh& mesh, const NavQuery& query, RouteSets& sets, const RouteRequest& request)
{
	const Position& from = request.from;
	const double toX = request.to.x;
	const double toZ = request.to.z;
	const auto setOf = [&](const PolyLoc& loc) { return sets.of(mesh, loc); };
	// A planned route keeps locked doors in the search.
	TravelFilter travel;
	travel.radius = static_cast<float>(request.radius);
	if (request.water)
		travel.setWaterCost(*request.water);
	travel.straighten = request.straighten;
	if (request.planned)
		travel.throughLocks = true;
	RoutePlan route;
	const float clickReach = static_cast<float>(reach::kClick);
	const Point start{static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)};
	const Point end{static_cast<float>(toX), static_cast<float>(request.to.y), static_cast<float>(toZ)};
	// The goal is looked up in a box of the click reach and must be within it in 3D (positions rule 3): the goal's own height, never the walker's.
	const Point extents{clickReach, clickReach, clickReach};
	Point snapped;
	// The start's own connected set (none when it is off the mesh).
	PolyLoc startLoc;
	const bool startOn = query.locate(start, {static_cast<float>(reach::kRouteEnd), 40.0f, static_cast<float>(reach::kRouteEnd)}, startLoc);
	const std::uint32_t startSet = startOn ? setOf(startLoc) : PolyComponents::kNone;
	const bool snappedOk = query.nearestPoint(end, extents, snapped);
	if (!snappedOk
		|| std::sqrt((snapped[0] - end[0]) * (snapped[0] - end[0]) + (snapped[1] - end[1]) * (snapped[1] - end[1])
			+ (snapped[2] - end[2]) * (snapped[2] - end[2])) > clickReach)
	{
		route.failure = RoutePlan::Failure::OffMesh;
		route.check = snappedOk ? "goal: nearest poly is farther than the click reach in 3D (wrong layer / height)"
			: "goal: no walkable poly within the click reach";
		return route;
	}
	PathResult path = query.findPath(start, end, extents, travel);
	route.clearanceNodes += static_cast<std::uint64_t>(path.clearanceNodes);
	// PATHFINDING_STATIC 1.11: a walker off the mesh, or in a set with no way to the goal, is seated on the nearest ground of the goal's
	// set, searched in 1000 u then 10000 u (the pocket / island / flipped edge polygon a character can land on has no way back otherwise).
	bool reseated = false;
	if ((!path.found || !path.complete || path.points.empty()) && path.failure != PathResult::Failure::EndOffMesh)
	{
		PolyLoc goalLoc;
		const std::uint32_t goalSet = query.locate(snapped, {2.0f, 40.0f, 2.0f}, goalLoc) ? setOf(goalLoc) : PolyComponents::kNone;
		// Only a walker that is stranded: off the mesh, or in a set under a quarter of the goal's (a pocket, an island, a deck). A goal on
		// an island, a roof, is no reason to move a walker standing on the mainland, and a walker in a big set walled off from the goal's
		// (a chase to an actor behind a wall) is not stranded: it gets NoRoute, so the give-up / retry / leave ladder runs.
		if (goalSet != PolyComponents::kNone
			&& (!startOn || (startSet != goalSet && sets.size(startSet) * kStrandedRatio < sets.size(goalSet))))
		{
			const auto inGoalSet = [&](const PolyLoc& loc) { return setOf(loc) == goalSet; };
			for (const float widen : {1000.0f, 10000.0f})
			{
				Point seat;
				if (!query.nearestPointXZ(start, widen, seat, inGoalSet))
					continue;
				const PathResult again = query.findPath(seat, end, extents, travel);
				route.clearanceNodes += static_cast<std::uint64_t>(again.clearanceNodes);
				if (again.found && again.complete && !again.points.empty())
				{
					path = again;
					reseated = true;
				}
				break;
			}
		}
	}
	if (!path.found || !path.complete || path.points.empty())
	{
		route.pathFailure = path.failure;
		route.failure = path.failure == PathResult::Failure::StartOffMesh
			|| path.failure == PathResult::Failure::EndOffMesh ? RoutePlan::Failure::OffMesh
			: RoutePlan::Failure::NoRoute;
		route.check = pathFailureCheck(path.failure);
		route.plainFailed = path.plainFailed;
		return route;
	}
	const Point& last = path.points.back();
	route.approach = std::hypot(last[0] - toX, last[2] - toZ) > kClickExact;
	// Nowhere to go: the snapped point is the spot the walker stands on.
	if (route.approach && path.points.size() < 2)
	{
		route.approach = false;
		route.failure = RoutePlan::Failure::NoRoute;
		route.check = "goal: only a partial path, ending on the start's own spot (the goal's poly is not connected)";
		return route;
	}
	route.found = true;
	route.reseated = reseated;
	route.points = std::move(path.points);
	return route;
}

} // namespace knav

namespace knav {

std::optional<MeshPoint> toMesh(const NavQuery& query, const WorldPoint& p, double reachDistance)
{
	const float r = static_cast<float>(reachDistance);
	const Point at{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
	Point hit;
	if (!query.nearestPoint(at, {r, r, r}, hit))
		return std::nullopt;
	const double d = std::sqrt(static_cast<double>((hit[0] - at[0]) * (hit[0] - at[0]) + (hit[1] - at[1]) * (hit[1] - at[1])
		+ (hit[2] - at[2]) * (hit[2] - at[2])));
	if (d > reachDistance)
		return std::nullopt;
	return MeshPoint(hit[0], hit[1], hit[2]);
}

std::optional<MeshPoint> outdoorMesh(const NavQuery& query, double x, double z, std::optional<double> terrainY)
{
	if (terrainY)
		return toMesh(query, {x, *terrainY, z}, reach::kClick);
	Point hit;
	if (!query.nearestPointXZ({static_cast<float>(x), 0.0f, static_cast<float>(z)}, static_cast<float>(reach::kClick), hit))
		return std::nullopt;
	return MeshPoint(hit[0], hit[1], hit[2]);
}

} // namespace knav
