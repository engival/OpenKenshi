#include "ksim/dev/test_phases.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/nav/nav_manifest.hpp"
#include "kutil/thread_priority.hpp"

#include <atomic>

#include "knav_bake_srchash.h"

#include "knav/area.hpp"
#include "knav/coarse.hpp"
#include "knav/native.hpp"
#include "knav/navgeom.hpp"
#include "knav/native_tiles.hpp"
#include "knav/seeds.hpp"
#include "knav/navmesh.hpp"
#include "kworld/collision.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/error.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/navhash_source.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unordered_set>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>
#ifdef __GLIBC__
#include <execinfo.h> // SLOWQ50's backtrace (KSIM_PROFILE only)
#include <malloc.h>
#endif
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
#if defined(KSIM_PROFILE) && KSIM_PROFILE
#include "knav/route_measure.hpp"
#endif

namespace ksim {

namespace {

using RegionKey = std::pair<int, int>;

constexpr int kRegionTiles = knav::kRegionZones * knav::kTilesPerZone;

// Detour A* node pool of a local query, one query per region.
constexpr int kLocalNodes = 8192;
// MeshNavigator's own query: a click is routed whole or refused, so the search must not run dry early
// (the original runs 100000 iterations).
constexpr int kClickNodes = 32768; // Detour's pool is at most 65535
// The wide retry window has the larger pool.
constexpr int kWideNodes = 16384;
// A stale zone's rebake (one zone; the Hub is ~0.8 s of gather and bake on this).
constexpr int kNativeBakeThreads = 4;

// UNSURE: how far a start or end may be from the mesh (a town centre is often
// inside a building). Horizontal 64, vertical 128 around the terrain height.
const knav::Point kReach = {64.0f, 128.0f, 64.0f};

std::uint64_t nowNs()
{
	return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}

RegionKey regionOf(double x, double z)
{
	const kworld::ZoneCell cell = kworld::zoneCellOf(x, z);
	return {cell.x / knav::kRegionZones, cell.z / knav::kRegionZones};
}

class UnionFind
{
public:
	std::uint32_t add(std::uint32_t count)
	{
		const std::uint32_t base = static_cast<std::uint32_t>(parent_.size());
		parent_.resize(parent_.size() + count);
		std::iota(parent_.begin() + base, parent_.end(), base);
		return base;
	}

	std::uint32_t find(std::uint32_t a)
	{
		while (parent_[a] != a)
		{
			parent_[a] = parent_[parent_[a]];
			a = parent_[a];
		}
		return a;
	}

	// The smaller root wins: deterministic labels.
	void join(std::uint32_t a, std::uint32_t b)
	{
		a = find(a);
		b = find(b);
		if (a != b)
			parent_[std::max(a, b)] = std::min(a, b);
	}

private:
	std::vector<std::uint32_t> parent_;
};

// What a Detour search failure means for the server log (Route::check).
std::string_view pathCheck(knav::PathResult::Failure failure) noexcept
{
	switch (failure)
	{
	case knav::PathResult::Failure::StartOffMesh: return "start: no walkable poly near the start";
	case knav::PathResult::Failure::EndOffMesh: return "goal: no walkable poly near the goal";
	case knav::PathResult::Failure::NoPath: return "path: goal poly not connected to the start (another island / layer, no stair link)";
	case knav::PathResult::Failure::Closed: return "path: search closed short of the goal (a gap too narrow for the body or a closed door)";
	case knav::PathResult::Failure::OutOfNodes: return "path: out of search nodes";
	case knav::PathResult::Failure::None: break;
	}
	return "path: incomplete";
}

} // namespace

struct KnavNavigator::Impl
{
	explicit Impl(kworld::Heightmap terrainMap)
		: terrain(std::move(terrainMap))
	{
	}

	knav::Point ground(double x, double z) const
	{
		return {static_cast<float>(x), static_cast<float>(terrain.height(x, z)),
			static_cast<float>(z)};
	}

	const knav::NavMesh* meshAt(double x, double z) const
	{
		const auto found = meshes.find(regionOf(x, z));
		return found == meshes.end() ? nullptr : &found->second;
	}

	// One query per region, made on first use (a NavQuery allocates its node
	// pool): the navigator is used from the serial squad step only.
	const knav::NavQuery& queryAt(const RegionKey& key, const knav::NavMesh& mesh) const
	{
		std::unique_ptr<knav::NavQuery>& slot = queries[key];
		if (!slot)
			slot = std::make_unique<knav::NavQuery>(mesh, kLocalNodes);
		return *slot;
	}

	// The mesh for a local walk between two regions: the tiles of the box both ends are in,
	// plus `margin` tiles round it, gathered from the region meshes. Detour links the
	// tiles of one mesh across the region seams, so a path can leave a region and come back.
	// Built per walk (about 2 us a tile): a cache would not hit, squads are spread over the
	// whole world and every walk has its own box. A box with more tiles than one mesh holds (the ends
	// are regions apart: an imported squad far from its goal) gives a Window with no query.
	struct Window
	{
		std::unique_ptr<knav::NavMesh> mesh;
		std::unique_ptr<knav::NavQuery> query;
	};

	static constexpr int kWindowMargin = 4;
	static constexpr int kWideMargin = 12;

	Window windowFor(double fromX, double fromZ, double toX, double toZ,
		const knav::NavConfig& config, int margin, int nodes) const
	{
		auto tile = [&](double v, double origin)
		{
			return static_cast<int>(std::floor((v - origin) / config.tileSize));
		};
		const int ax = tile(fromX, config.originX);
		const int az = tile(fromZ, config.originZ);
		const int bx = tile(toX, config.originX);
		const int bz = tile(toZ, config.originZ);
		const knav::TileRect box{std::max(0, std::min(ax, bx) - margin),
			std::max(0, std::min(az, bz) - margin),
			std::min(config.tilesX - 1, std::max(ax, bx) + margin),
			std::min(config.tilesZ - 1, std::max(az, bz) + margin)};
		if (box.area() > knav::kMaxWindowTiles)
			return {};
		std::vector<knav::BakedTile> gathered;
		for (int z = box.z0; z <= box.z1; ++z)
		{
			for (int x = box.x0; x <= box.x1; ++x)
			{
				const auto region = meshes.find({x / kRegionTiles, z / kRegionTiles});
				const auto found = region == meshes.end() ? std::nullopt : region->second.tileView(x, z);
				if (found)
					gathered.push_back(found->copy());
			}
		}
		knav::NavConfig windowConfig = config;
		windowConfig.window = box;
		Window made;
		made.mesh = std::make_unique<knav::NavMesh>(
			knav::NavMesh::fromTiles(windowConfig, std::move(gathered)));
		made.mesh->setGround(&terrain); // world heights on the ground (knav NavMesh::setGround)
		if (!book.settings().empty())
			made.mesh->applyDoors(book);
		made.query = std::make_unique<knav::NavQuery>(*made.mesh, nodes);
		return made;
	}

	// Connected sets of polygons over the whole loaded world, regions joined across their seams:
	// two points are on the same walkable ground when their polygons share a label. A local goal
	// is picked among the polygons of the squad's own set, so it cannot be unreachable.
	// The swim-capable travel filter of the graph decides what counts as passable.
	//
	// Doors are not part of the sets: a door polygon has no label, and the sets it joins are listed
	// in `doorSets` (door key -> labels of the polygons beside it). Which of them a traveller class
	// may cross is the book's business (classTable), so a gate closing relabels nothing.
	void labelComponents()
	{
		const std::uint16_t flags = graph.travel().allowed
			& ~(knav::areaFlag(knav::Area::DoorOpen) | knav::areaFlag(knav::Area::DoorClosed));
		UnionFind sets;
		std::map<RegionKey, std::uint32_t> base;
		std::map<knav::DoorKey, std::vector<std::uint32_t>> beside; // union-find ids
		for (const auto& [key, mesh] : meshes)
		{
			knav::PolyComponents& labels = components.emplace(key, knav::PolyComponents(mesh, flags)).first->second;
			base[key] = sets.add(labels.count());
			for (const knav::DoorKey door : mesh.doorKeys())
				for (const std::uint32_t label : labels.around(mesh.doorPolys(door)))
					beside[door].push_back(base[key] + label);
		}
		// A strip of the two tile columns (rows) either side of a seam links the regions.
		auto strip = [&](const RegionKey& a, const knav::TileRect& box)
		{
			const knav::NavMesh& first = meshes.at(a);
			std::vector<knav::BakedTile> gathered;
			for (int z = box.z0; z <= box.z1; ++z)
			{
				for (int x = box.x0; x <= box.x1; ++x)
				{
					const RegionKey home{x / kRegionTiles, z / kRegionTiles};
					const auto region = meshes.find(home);
					const auto tile = region == meshes.end() ? std::nullopt : region->second.tileView(x, z);
					if (tile)
						gathered.push_back(tile->copy());
				}
			}
			if (gathered.empty())
				return;
			knav::NavConfig config = first.config();
			config.window = box;
			const knav::NavMesh seam = knav::NavMesh::fromTiles(config, std::move(gathered));
			const knav::PolyComponents joined(seam, flags);
			const std::uint32_t at = sets.add(joined.count());
			for (const knav::DoorKey door : seam.doorKeys())
				for (const std::uint32_t label : joined.around(seam.doorPolys(door)))
					beside[door].push_back(at + label);
			joined.forEach([&](int x, int z, int poly, std::uint32_t label)
			{
				if (label == knav::PolyComponents::kNone)
					return;
				const RegionKey home{x / kRegionTiles, z / kRegionTiles};
				const std::uint32_t own = components.at(home).at(x, z, poly);
				if (own != knav::PolyComponents::kNone)
					sets.join(base.at(home) + own, at + label);
			});
		};
		for (const auto& entry : meshes)
		{
			const RegionKey& key = entry.first;
			const RegionKey east{key.first + 1, key.second};
			const RegionKey south{key.first, key.second + 1};
			const int x0 = key.first * kRegionTiles;
			const int z0 = key.second * kRegionTiles;
			if (meshes.contains(east))
				strip(key, {x0 + kRegionTiles - 1, z0, x0 + kRegionTiles, z0 + kRegionTiles - 1});
			if (meshes.contains(south))
				strip(key, {x0, z0 + kRegionTiles - 1, x0 + kRegionTiles - 1, z0 + kRegionTiles});
		}
		// Roots in ascending order of the first label met: a label table per region.
		for (auto& [key, labels] : components)
		{
			std::vector<std::uint32_t> table(labels.count());
			for (std::uint32_t i = 0; i < labels.count(); ++i)
				table[i] = sets.find(base.at(key) + i);
			labels.relabel(table);
		}
		doorSets.clear();
		for (auto& [door, ids] : beside)
		{
			std::vector<std::uint32_t>& roots = doorSets[door];
			for (const std::uint32_t id : ids)
				roots.push_back(sets.find(id));
			std::sort(roots.begin(), roots.end());
			roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
		}
	}

	// The set label a traveller stands in, given the doors of the book: the sets joined by
	// a door that is not locked share one representative. Only sets beside a door ever differ from their
	// own label, so a table of the few hundred of them is all there is (built on use).
	std::uint32_t classRep(std::uint32_t label) const
	{
		if (label == knav::PolyComponents::kNone)
			return label;
		ClassTable& slot = classes;
		if (!slot.valid)
			buildClass(slot, false);
		const auto found = slot.rep.find(label);
		return found == slot.rep.end() ? label : found->second;
	}

	// Every door open to everyone: what the sets were before gates existed.
	std::uint32_t openRep(std::uint32_t label) const
	{
		if (label == knav::PolyComponents::kNone)
			return label;
		if (!open.valid)
			buildClass(open, true);
		const auto found = open.rep.find(label);
		return found == open.rep.end() ? label : found->second;
	}

	struct ClassTable
	{
		bool valid = false;
		std::unordered_map<std::uint32_t, std::uint32_t> rep;
	};

	void buildClass(ClassTable& slot, bool everyDoorOpen) const
	{
		std::unordered_map<std::uint32_t, std::uint32_t> parent;
		const auto find = [&](std::uint32_t a)
		{
			auto at = parent.try_emplace(a, a).first;
			while (at->second != a)
			{
				a = at->second;
				at = parent.try_emplace(a, a).first;
			}
			return a;
		};
		for (const auto& [door, labels] : doorSets)
		{
			if (!everyDoorOpen && book.get(door).verdict() == knav::DoorVerdict::Blocked)
				continue;
			for (std::size_t i = 1; i < labels.size(); ++i)
			{
				const std::uint32_t a = find(labels[0]);
				const std::uint32_t b = find(labels[i]);
				if (a != b)
					parent[std::max(a, b)] = std::min(a, b);
			}
		}
		slot.rep.clear();
		for (const auto& entry : parent)
			slot.rep[entry.first] = find(entry.first);
		slot.valid = true;
	}

	// The set of the polygon nearest `point` within reach (any area the filter allows).
	std::uint32_t componentAt(double x, double z, const knav::Point& reach) const
	{
		const knav::NavMesh* mesh = meshAt(x, z);
		if (mesh == nullptr)
			return knav::PolyComponents::kNone;
		knav::PolyLoc loc;
		if (!queryAt(regionOf(x, z), *mesh).locate(ground(x, z), reach, loc, graph.travel()))
			return knav::PolyComponents::kNone;
		return components.at(tileRegion(loc.tileX, loc.tileZ)).at(loc.tileX, loc.tileZ, loc.poly);
	}

	static RegionKey tileRegion(int tileX, int tileZ)
	{
		return {tileX / kRegionTiles, tileZ / kRegionTiles};
	}

	kworld::Heightmap terrain;
	std::map<RegionKey, knav::NavMesh> meshes;
	std::map<RegionKey, knav::PolyComponents> components;
	// The sets beside each door (labelComponents), the book in force, and the per-class view of it.
	std::map<knav::DoorKey, std::vector<std::uint32_t>> doorSets;
	knav::DoorBook book;
	mutable ClassTable classes;
	mutable ClassTable open;
	mutable std::map<RegionKey, std::unique_ptr<knav::NavQuery>> queries;
	knav::CoarseGraph graph;
};

KnavNavigator::KnavNavigator(std::unique_ptr<Impl> impl)
	: impl_(std::move(impl))
{
}

KnavNavigator::~KnavNavigator() = default;

std::unique_ptr<KnavNavigator> KnavNavigator::open(const std::string& dataDir,
	const std::string& bakeDir, int rx0, int rz0, int rx1, int rz1, int threads)
{
	KSIM_PHASE(Nav);
	auto impl = std::make_unique<Impl>(
		kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif"));
	for (int rz = rz0; rz <= rz1; ++rz)
	{
		for (int rx = rx0; rx <= rx1; ++rx)
		{
			// The graph needs a cluster of margin; routes only the region itself.
			const knav::NavMesh padded = knav::NavMesh::loadRegion(bakeDir, rx, rz,
				knav::kClusterTiles);
			const knav::TileRect own{rx * kRegionTiles, rz * kRegionTiles,
				(rx + 1) * kRegionTiles - 1, (rz + 1) * kRegionTiles - 1};
			impl->graph.merge(knav::CoarseGraph::build(padded,
				knav::CoarseGraph::clustersOf(own), threads));
			impl->meshes.emplace(RegionKey{rx, rz}, knav::NavMesh::loadRegion(bakeDir, rx, rz, 0)).first->second.setGround(&impl->terrain);
		}
	}
	impl->labelComponents();
	return std::unique_ptr<KnavNavigator>(new KnavNavigator(std::move(impl)));
}

std::unique_ptr<KnavNavigator> KnavNavigator::openWithGraph(const std::string& dataDir,
	const std::string& bakeDir, int rx0, int rz0, int rx1, int rz1, const std::string& graphPath)
{
	auto impl = std::make_unique<Impl>(
		kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif"));
	impl->graph = knav::CoarseGraph::load(graphPath);
	for (int rz = rz0; rz <= rz1; ++rz)
	{
		for (int rx = rx0; rx <= rx1; ++rx)
			impl->meshes.emplace(RegionKey{rx, rz}, knav::NavMesh::loadRegion(bakeDir, rx, rz, 0)).first->second.setGround(&impl->terrain);
	}
	impl->labelComponents();
	return std::unique_ptr<KnavNavigator>(new KnavNavigator(std::move(impl)));
}

std::optional<state::GroundPoint> Navigator::nearestWalkable(double x, double z, double, double, std::optional<double>) const
{
	if (!covers(x, z))
		return std::nullopt;
	return state::GroundPoint{x, z};
}

std::optional<state::GroundPoint> Navigator::nearestReachable(double x, double z, double reach,
	double, double) const
{
	return nearestWalkable(x, z, reach);
}

std::optional<state::GroundPoint> KnavNavigator::nearestWalkable(double x, double z,
	double reach, double radius, std::optional<double>) const
{
	const RegionKey key = regionOf(x, z);
	const knav::NavMesh* mesh = impl_->meshAt(x, z);
	if (mesh == nullptr)
		return std::nullopt;
	const std::uint64_t began = nowNs();
	const knav::NavQuery& query = impl_->queryAt(key, *mesh);
	const knav::Point from = impl_->ground(x, z);
	const float limit = static_cast<float>(reach);
	const knav::Point extents = {limit, 400.0f, limit};
	knav::PolyLoc found;
	const float clearance = static_cast<float>(radius);
	bool located = false;
	if (clearance > 0.0f)
	{
		// A body that wide: only ground where it fits (no wall within `radius` of the point).
		const auto fits = [&](knav::PolyLoc& loc) { return query.insetForBody(loc, clearance); };
		located = query.locateWhere(from, extents, fits, found, knav::TravelFilter::dryOnly())
			|| query.locateWhere(from, extents, fits, found);
	} else {
		located = query.locate(from, extents, found, knav::TravelFilter::dryOnly())
			|| query.locate(from, extents, found);
	}
	++stats_.snapCalls;
	stats_.snapNs += nowNs() - began;
	if (!located)
		return std::nullopt;
	return state::GroundPoint{found.point[0], found.point[2]};
}

std::optional<state::GroundPoint> KnavNavigator::nearestReachable(double x, double z, double reach,
	double fromX, double fromZ) const
{
	return nearestReachableFor(Traveller{}, x, z, reach, fromX, fromZ);
}

std::optional<state::GroundPoint> KnavNavigator::nearestReachableFor(const Traveller& who, double x,
	double z, double reach, double fromX, double fromZ) const
{
	const knav::NavMesh* mesh = impl_->meshAt(x, z);
	const std::uint32_t set = impl_->classRep(impl_->componentAt(fromX, fromZ, kReach));
	if (mesh == nullptr || set == knav::PolyComponents::kNone)
		return nearestWalkable(x, z, reach);
	const std::uint64_t began = nowNs();
	const knav::NavQuery& query = impl_->queryAt(regionOf(x, z), *mesh);
	const knav::Point from = impl_->ground(x, z);
	const float limit = static_cast<float>(reach);
	const knav::Point extents = {limit, 400.0f, limit};
	const auto sameSet = [&](const knav::PolyLoc& loc)
	{
		const std::uint32_t label = impl_->components.at(Impl::tileRegion(loc.tileX, loc.tileZ))
			.at(loc.tileX, loc.tileZ, loc.poly);
		if (impl_->classRep(label) == set)
			return true;
		// Beyond a gate this class may not pass, though the ground is connected.
		if (!impl_->book.settings().empty() && label != knav::PolyComponents::kNone
			&& impl_->openRep(label) == impl_->openRep(set))
			++stats_.doorSkippedPolys;
		return false;
	};
	// A traveller with a body also needs the spot to fit it (NavQuery::wallDistance, the clearance rule).
	const float clearance = who.footprint;
	const auto usable = [&](const knav::PolyLoc& loc)
	{
		return sameSet(loc) && (clearance <= 0.0f || query.wallDistance(loc, clearance) >= clearance);
	};
	// The nearest polygon almost always is on the squad's ground; the full search is for the rest.
	knav::PolyLoc found;
	bool located = false;
	for (const knav::TravelFilter& filter : {knav::TravelFilter::dryOnly(), knav::TravelFilter{}})
	{
		located = query.locate(from, extents, found, filter) && usable(found);
		if (!located)
		{
			++stats_.snapSearches;
			located = query.locateWhere(from, extents, usable, found, filter);
		}
		if (located)
			break;
	}
	++stats_.snapCalls;
	stats_.snapNs += nowNs() - began;
	if (!located)
		return std::nullopt;
	return state::GroundPoint{found.point[0], found.point[2]};
}

bool KnavNavigator::covers(double x, double z) const
{
	return impl_->meshAt(x, z) != nullptr;
}

std::size_t KnavNavigator::clusterCount() const
{
	return impl_->graph.clusters().size();
}

Route KnavNavigator::localRoute(double fromX, double fromZ, double toX, double toZ) const
{
	return localRouteFor(Traveller{}, fromX, fromZ, toX, toZ);
}

Route KnavNavigator::localRouteFor(const Traveller& who, double fromX, double fromZ, double toX,
	double toZ) const
{
	knav::TravelFilter travel = impl_->graph.travel();
	travel.throughLocks = who.bash;
	travel.radius = who.footprint;
	const RegionKey key = regionOf(fromX, fromZ);
	const knav::NavMesh* mesh = impl_->meshAt(fromX, fromZ);
	Route route;
	if (mesh == nullptr || impl_->meshAt(toX, toZ) == nullptr)
	{
		route.failure = state::AiReason::OutsideWindow;
		route.check = "window: an end is outside the loaded tiles";
		return route;
	}
	const std::uint64_t began = nowNs();
	// Inside one region its own mesh; over a border a window of tiles of both regions.
	const bool sameRegion = key == regionOf(toX, toZ);
	const knav::Point from = impl_->ground(fromX, fromZ);
	const knav::Point to = impl_->ground(toX, toZ);
	Impl::Window window;
	if (!sameRegion)
	{
		window = impl_->windowFor(fromX, fromZ, toX, toZ, mesh->config(), Impl::kWindowMargin, kLocalNodes);
		if (!window.query)
		{
			++stats_.localFailures[static_cast<std::size_t>(knav::PathResult::Failure::NoPath)];
			route.failure = state::AiReason::NoRoute;
			route.check = "window: no tile window joins the two regions";
			return route;
		}
	}
	const knav::NavQuery& query = sameRegion ? impl_->queryAt(key, *mesh) : *window.query;
	knav::PathResult path = query.findPath(from, to, kReach, travel);
	++stats_.localCalls;
	stats_.crossCalls += sameRegion ? 0 : 1;
	// The goal is on the start's connected ground (nearestReachable), so a search that closes
	// without reaching it was clipped: the way round leaves the region, or the window. One
	// retry in a wider window (a pool-exhausted search would only exhaust the larger one).
	if (path.failure == knav::PathResult::Failure::Closed)
	{
		++stats_.wideRetries;
		const Impl::Window wide = impl_->windowFor(fromX, fromZ, toX, toZ, mesh->config(),
			Impl::kWideMargin, kWideNodes);
		if (wide.query)
		{
			path = wide.query->findPath(from, to, kReach, travel);
			stats_.wideFound += path.complete ? 1 : 0;
		}
	}
	stats_.localNs += nowNs() - began;
	stats_.crossNs += sameRegion ? 0 : nowNs() - began;
	// Not handed to the coarse graph when it fails: proving a point unreachable there
	// means exploring the whole connected world (hundreds of ms).
	if (!path.found || !path.complete || path.points.empty())
	{
		++stats_.localFailures[static_cast<std::size_t>(path.failure)];
		stats_.crossFailures[static_cast<std::size_t>(path.failure)] += sameRegion ? 0 : 1;
		route.failure = path.failure == knav::PathResult::Failure::Closed
			|| path.failure == knav::PathResult::Failure::OutOfNodes
			|| path.failure == knav::PathResult::Failure::NoPath
			? state::AiReason::NoRoute : state::AiReason::OffMesh;
		route.check = pathCheck(path.failure);
		route.outOfNodes = path.failure == knav::PathResult::Failure::OutOfNodes;
		return route;
	}
	route.found = true;
	++stats_.localFound;
	stats_.crossFound += sameRegion ? 0 : 1;
	for (const knav::Point& point : path.points)
	{
		const state::GroundPoint next{point[0], point[2]};
		if (route.points.empty() || route.points.back().x != next.x
			|| route.points.back().z != next.z)
			route.points.push_back(next);
	}
	return route;
}

Route KnavNavigator::route(double fromX, double fromZ, double toX, double toZ) const
{
	return routeFor(Traveller{}, fromX, fromZ, toX, toZ);
}

Route KnavNavigator::routeFor(const Traveller& who, double fromX, double fromZ, double toX,
	double toZ) const
{
	const std::uint64_t began = nowNs();
	const Route answer = routeUntimed(who, fromX, fromZ, toX, toZ);
	++stats_.routeCalls;
	stats_.routeFound += answer.found ? 1 : 0;
	stats_.routeNs += nowNs() - began;
	return answer;
}

Route KnavNavigator::routeUntimed(const Traveller& who, double fromX, double fromZ, double toX,
	double toZ) const
{
	Route route;
	const knav::NavMesh* fromMesh = impl_->meshAt(fromX, fromZ);
	const knav::NavMesh* toMesh = impl_->meshAt(toX, toZ);
	if (fromMesh == nullptr || toMesh == nullptr)
	{
		route.failure = state::AiReason::OutsideWindow;
		route.check = "window: an end is outside the loaded meshes";
		return route;
	}
	// The connected sets know a route is impossible before the graph proves it (which explores
	// everything the start can reach): ends in different sets, as this class sees the doors, have
	// no route, and it is a gate that refuses them when the sets are one with every door open.
	const std::uint32_t fromLabel = impl_->componentAt(fromX, fromZ, kReach);
	const std::uint32_t toLabel = impl_->componentAt(toX, toZ, kReach);
	if (!who.bash && fromLabel != knav::PolyComponents::kNone && toLabel != knav::PolyComponents::kNone
		&& impl_->classRep(fromLabel) != impl_->classRep(toLabel))
	{
		const bool gate = impl_->openRep(fromLabel) == impl_->openRep(toLabel);
		route.failure = gate ? state::AiReason::DoorRefused : state::AiReason::NoRoute;
		route.check = gate ? "door set: the ends join only through a door this traveller is refused"
			: "island: the ends are in different connected components (no stair / link between them)";
		stats_.doorRefusedRoutes += gate ? 1 : 0;
		++stats_.routeSetRefusals;
		return route;
	}
	const bool gated = !impl_->book.settings().empty() && !who.bash;
	const knav::CoarsePath path = impl_->graph.findPath(*fromMesh, *toMesh,
		impl_->ground(fromX, fromZ), impl_->ground(toX, toZ), kReach,
		knav::DoorQuery{gated ? &impl_->book : nullptr, who.bash});
	if (!path.found)
	{
		route.failure = path.failure == knav::CoarsePath::Failure::NoRoute
			|| path.failure == knav::CoarsePath::Failure::NotBuilt
			? state::AiReason::NoRoute : state::AiReason::OffMesh;
		route.check = route.failure == state::AiReason::NoRoute ? "coarse graph: no cluster path between the ends"
			: "coarse graph: an end has no walkable poly";
		return route;
	}
	// Legs share their end points; keep each corner once.
	for (const knav::CoarseLeg& leg : path.legs)
	{
		for (const knav::Point& point : leg.points)
		{
			const state::GroundPoint next{point[0], point[2]};
			if (route.points.empty() || route.points.back().x != next.x
				|| route.points.back().z != next.z)
				route.points.push_back(next);
		}
	}
	route.found = !route.points.empty();
	if (!route.found)
	{
		route.failure = state::AiReason::NoRoute;
		route.check = "coarse graph: the path has no points";
	}
	return route;
}

void KnavNavigator::applyDoors(const knav::DoorBook& book) const
{
	const std::uint64_t began = nowNs();
	impl_->book = book;
	for (auto& [key, mesh] : impl_->meshes)
		mesh.applyDoors(book);
	impl_->classes.valid = false;
	++stats_.doorApplies;
	stats_.doorApplyNs += nowNs() - began;
}

const knav::DoorBook& KnavNavigator::doors() const noexcept
{
	return impl_->book;
}

std::uint32_t KnavNavigator::reachSet(const Traveller& /*who*/, double x, double z) const
{
	const std::uint32_t label = impl_->componentAt(x, z, kReach);
	return label == knav::PolyComponents::kNone ? kNoSet : impl_->classRep(label);
}

MeshNavigator::MeshNavigator(knav::NavMesh mesh)
	: mesh_(std::move(mesh))
	, walker_(mesh_)
	, query_(mesh_, kClickNodes)
{
	log_ = [](const std::string& line) { std::cerr << "knav: " << line << '\n'; }; // a navigator no open*() wired still logs (loadSidecar called an empty log_)
}

std::shared_ptr<MeshNavigator> MeshNavigator::bake(const std::string& dataDir, kworld::ZoneCell min,
	kworld::ZoneCell max, int threads)
{
	auto terrainOwned = std::make_unique<kworld::Heightmap>(kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif"));
	const kworld::Heightmap& terrain = *terrainOwned;
	kworld::AreaGatherer gatherer(dataDir, terrain);
	const std::vector<knav::Point> seedsDef = knav::readSeedsDef(knav::native::navtilesDir(dataDir));
	knav::NavConfig config = knav::configForWorldZones(min, max);
	config.groundAtW = true; // our bake's ground stands at W (knav NavConfig::groundAtW)
	config.groundMap = terrainOwned->path();
	std::vector<knav::BakedTile> tiles;
	knav::GroundWindows windows;
	windows.gather = [&](kworld::ZoneCell cell) { return gatherer.gather(cell, cell); };
	windows.seedsDef = seedsDef;
	for (int z = min.z; z <= max.z; ++z)
		for (int x = min.x; x <= max.x; ++x)
		{
			const kworld::ZoneCell zone{x, z};
			const kworld::AreaGeometry area = gatherer.gather(zone, zone);
			const knav::NavConfig zoneConfig = knav::configForWorldZones(zone, zone);
			for (knav::BakedTile& tile : knav::bakeZone(zoneConfig, terrain, area, knav::zoneBakeSeeds(terrain, area, seedsDef, zone, zoneConfig.waterLevel), threads, nullptr, &windows, zone))
				tiles.push_back(std::move(tile));
		}
	auto navigator = std::make_shared<MeshNavigator>(knav::NavMesh::fromTiles(config, tiles));
	navigator->terrain_ = std::move(terrainOwned);
	navigator->mesh_.setGround(navigator->terrain_.get()); // world heights on the ground (knav NavMesh::setGround)
	return navigator;
}

std::shared_ptr<MeshNavigator> MeshNavigator::load(const std::string& path, const std::string& dataDir)
{
	auto navigator = std::make_shared<MeshNavigator>(knav::NavMesh::load(path));
	// The terrain: the data dir's, else the heightmap the mesh names (a bake's mesh, NavConfig::groundMap).
	const knav::NavConfig& config = navigator->mesh_.config();
	const std::string map = !dataDir.empty() ? dataDir + "/newland/land/fullmap.tif" : config.groundAtW ? config.groundMap : std::string{};
	if (!map.empty() && std::filesystem::exists(map))
	{
		navigator->terrain_ = std::make_unique<kworld::Heightmap>(kworld::Heightmap::open(map));
		navigator->mesh_.setGround(navigator->terrain_.get());
	}
	return navigator;
}

namespace
{

// Zone cell -> the tile rectangle it covers on `config`'s grid (a zone is 4,608 units, 18 tiles of 256).
knav::TileRect zoneTiles(const knav::NavConfig& config, kworld::ZoneCell zone)
{
	const int tx = static_cast<int>(std::lround((kworld::zoneMinX(zone.x) - config.originX) / config.tileSize));
	const int tz = static_cast<int>(std::lround((kworld::zoneMinZ(zone.z) - config.originZ) / config.tileSize));
	const int span = static_cast<int>(std::lround(kworld::kZoneSize / config.tileSize));
	return {tx, tz, tx + span - 1, tz + span - 1};
}

bool validZone(kworld::ZoneCell zone)
{
	return zone.x >= 0 && zone.z >= 0 && zone.x < kworld::kZoneCellsPerAxis && zone.z < kworld::kZoneCellsPerAxis;
}

int regionKeyOf(kworld::ZoneCell zone)
{
	return (zone.z / knav::kRegionZones) * (kworld::kZoneCellsPerAxis / knav::kRegionZones) + zone.x / knav::kRegionZones;
}

std::pair<int, int> regionOfKey(int key)
{
	const int regionsPerAxis = kworld::kZoneCellsPerAxis / knav::kRegionZones;
	return { key % regionsPerAxis, key / regionsPerAxis };
}

std::string regionPathOf(const std::string& dir, kworld::ZoneCell zone)
{
	return dir + "/" + knav::regionFileName(zone.x / knav::kRegionZones, zone.z / knav::kRegionZones);
}

double msSince(std::chrono::steady_clock::time_point start)
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// ---- the disk cache (docs/formats/NAVMESH_CACHE.md "Patch cache") ----

// The entry layout's recipe version: bump with any change to the conversion, the bake recipe or its tuning, or an entry's
// layout. The .knav cache version and the Detour version are checked by NavMesh itself.
constexpr int kStandKeyBase = 1 << 24; // pool keys of the deferred stood-zone bakes (bg zone keys are zone indexes)
constexpr std::uint32_t kNativeCacheRecipe = 186; // 186: the interior-mask carver cuts the ground along one convex solid per mask shape (knav/special/convex_solid.hpp clip; rwh406 per-shape union) instead of dropping a whole piece whose centre lies in one hull of all the shapes (kenshi-ffmi.161: a V-shaped Storm House 05 carved its notch, Hub 20,32, ~17k u2). 185: helper/nav-v2 merged onto ksim's 183 (town layouts): the contour ground and its world-y translation (kenshi-ffmi.144) on top of everything below; 184 and helper/nav-v2's own 182/183 are never reused. helper/nav-v2 183: the fine ground terrain splits on the exe's b-c diagonal (knav fineSplit) so a ground polygon's plane matches kworld::Heightmap::groundHeight, the world y every ground polygon now reports through NavMesh::setGround (kenshi-ffmi.144 world-y translation). helper/nav-v2 182: the contour ground (181 is the parked ds/k16.7.657's Storm House MadeNav) (ground::Params::contour, kenshi-ffmi.144): the ground is the heightmap's walkable part as convex polygons on the nav tile squares (knav/contour.hpp; 18 u samples, no height test, slope-line outlines straightened at 4 u), cut by the buildings and tops on the terrain, merged back within one polygon, no ground simplifier, no surrounded-vertex pass; KSIM_NAV_GROUND=grid builds the old ground. ksim 183 (after 184 was reverted): 184 (the Storm House made nav, kenshi-k16.7.657) was reverted for three golden reds (kenshi-6icct), so the bake is 183's again and the shared w183 tree applies; 184 is never reused. 183: town population gives each building its assigned template's layout interior, so the bake furnishes with the new layouts (kenshi-k16.7.668, tested at 181; 182 is helper/nav-v2's). 180: the floor label's parts take the interior cull (another building's part inside a building's interior space is cut away, every facing), replacing 179's own-building filter (kenshi-ffmi.129). 179: the floor label of a generated interior takes its own building's parts only (the Hub's wall 20,33/66 labelled a face of the Watchtower's first flight floor 0 from its centre, kenshi-k16.7.651). 178: the floor label's cut goes through mesh_edit, one session per mesh: every link carried by name (a partner with its own vertices, a step link, is split at its own point), no position pairing and no weld after it; door faces never cut; the doorway corners gathered after the cut (kenshi-k16.7.645, Fable review). 177: the floor label's cut pairs the halves of a crossed edge with its old partner's halves, not by position (near-duplicate corners, 0.01 u apart, parted 14,2's stairs and ~95 zones' interiors in the w176 NAVCHECK, kenshi-k16.7.645); a face left whole takes its partner's crossing. 176: the floor label: every polygon carries the original's floor under it (floor + 1 in flag bits 12..14, 0 outdoors) and flag 0x800 on a stairs part over its 70 % line, the faces cut at that line after the doors (labelFloors, NAVMESH_CACHE.md "Floor label", helper/nav-floors, kenshi-ffmi.126; 175 is the parked k16.7.641's). 174:a placed turret is no path node and no stretch anchor (its centreline point a free path point) and its seat goes to the nearest turret node; a gate end's lead never passes the next point (WALL_GATE_ENDS step 2, kenshi-k16.7.614). 173: a made wall's sculpted sides are laid from the gates (WALL_GATE_ENDS step 1, kenshi-k16.7.612). 172: 172: a made wall's gate end snaps to the gate's attachment point and leaves square with one lead-out node on the gate axis (kenshi-k16.7.607). 171: a plain ground patch under one cell hung on refined ground counts as refined for the prune, so it no longer cuts a pass (kenshi-ffmi.113). 170: the interior cull's volume is the interior mask's drawn mesh (the game's terrain clip), by winding number, where the building has one; else the mask's collision shapes as before (kenshi-k16.7.596). 169: the made wall's inner line no longer runs back at a tight corner: the folded stretch of a side is one point and the corner a fan (kwall unfold_edges), and two pins at one place no longer throw the edge three half widths out (kenshi-ffmi.96). 168: a wall run whose strip is one station (it goes into a house at both ends) no longer reads past its stations: six walls' solids were garbage that varied from run to run (wall_18_25, 22_19, 42_22, 45_33, 45_33_1, 9_55; kenshi-ffmi.104). 167: a made wall's solid runs as far past a gate's end plane as the game's own wall block did (Squin's east gate: 30 u, across the gate's platform; kenshi-ffmi.103). 166: the ground's face merge takes edges of one length in the order of their place, not of the vertex numbers (k16.7.590); 165 before it: a town wall is one generated wall (kwall, from the placed blocks; the gather carries it): its strip is the wall's only top, its boxes the solids, the placed wall / connector / wedge blocks leave the bake; and the upward faces of another building's solids are cut away inside a building's interior-mask hull (docs/MADE_WALL.md; helper/made-wall, kenshi-ffmi.90 / .83 / .88). 163: two walkable tops within 2 u of each other in height are one walkway: a walkable solid cuts another top only where it rises over 2 u in that part of its footprint, and the overlap goes whole to the higher top (helper/wall-tops, kenshi-ffmi.64; the wall top beside the Farming Village gate 48,30). 162: special-case actions for named buildings (the bravo tech tower: made deck, ramp, ring wall and first floor ring), an ExtraCut sheared for a tilted placement, the 1 u door eater, an interior edge on a linked zone edge takes the link (helper/door-slab, kenshi-ffmi.77 / .75 / .73). 161: the slab door is the only door path (KSIM_NAV_DOOR_RECT / KSIM_NAV_DOOR_SLAB removed; helper/door-slab, kenshi-k16.7.578 / kenshi-ffmi.69). 160: cutDoorRect keeps an interior the rectangle only touches linked to the door face, grows its band to the pieces it keys and places a near-corner outline point on its side (helper/door-rect-link, kenshi-ffmi.67). 159: a door is one rectangle face across the zone mesh and the interior (cutDoorRect), in place of the cut strips (helper/door-rect, kenshi-ffmi.56 / ffmi.66). 158: a wall gate gets no mask carver (no Interior job gives the floor back); a lattice ground edge on a top or door edge takes that edge's height at a tile line, led through a ground corner within the layer bound (helper/nav-fixes, kenshi-ffmi.55 / ffmi.63). 157: alt-town variant zones are baked and cached once per variant (zonevar_ files; the base zone files are unchanged; kenshi-k16.7.572). 156: the town populate's templates reach the gather: a building a town's resident entry or default resident gives a `building ruined` template is a ruin (Berserker Village's Broken Watchtowers; kworld::applyTownTemplates; kenshi-k16.7.571). 155: the on-demand zone bake reads the neighbours' own ground windows for the world cull, as the world bake does (kenshi-k16.15.138). 154: latticeMesh pass 2 takes pass 1's tile-line corners into its one-step guard (kenshi-k16.7.541, a working number, the lead renumbers). 153: cutDoorStrip tests the door's y band on the cut strip's own corner heights, not the whole face's range (helper rule kenshi-k16.7.533; kenshi-k16.7.534, a working number, the lead renumbers). 152: a corner latticeMesh makes at a tile line on an edge of a ground non-top face takes the ground's own height at its point (helper rule kenshi-k16.7.530 (a); kenshi-k16.7.532, a working number, the lead renumbers). 151: a ground polygon with every corner over water is a sea-plane polygon for the Swim / Shallow tag whatever its stored height (kenshi-k16.7.526, a working number, the lead renumbers). 150: a ruin's boundary ring clips only if it holds the interior seed (the origin ray's xz); no ring holds it, no clip (helper rule kenshi-ffmi.50 (1); kenshi-k16.7.499, a working number, the lead renumbers). 149: the odd-hit closure of a cutter closes a span only where the cutter also encloses the point sideways (a ray in each of the four axis directions at the ground band height meets it): a wall lid no longer cuts all the ground under it (Trader's Edge Outpost 42,22; kenshi-k16.7.498, a working number, the lead renumbers). 148: the interior seed of a building with a door is the exe's door inside point (shape centre - 15 x (door navmesh axis column x UNIT_Y), dropped by a group-9 ray, side fix-up; the door's construction position with no shape), not 15 u toward the mask centre; a GatewayBuilding-class building (`is wall gate`) gets no Interior job (kenshi-rwh.404, kenshi-k16.7.494, a working number, the lead renumbers). 147: a building with a door object seeds the interior prune from the door's inside stand point (DoorStuff+0x3c8, 15 u in from the door box centre toward the mask's centre), not from the origin ray; the ray is for a building with no door (rwh.370 / rwh.290 point 3; kenshi-k16.7.492, a working number, the lead renumbers). 146: surfgen prune seeds as rwh.370 ports it: the building's first shopkeeper / general location node (none exists in the data), else the ray from 1000 u above the origin down against the building's group-9 shapes (floor-0 parts) only, highest hit, regions within 4 u kept; no hit: the lowest piece, counted and logged per building (kenshi-k16.7.485, a working number, the lead renumbers). 145: surfgen prune seeds from the building's first shopkeeper / general location node as the exe does (rwh.290, rwh.370); with none, from the exe's ray down from the origin where the lowest piece lies in a component that is not the largest (the Admag Bughouse 12,35/721 interior was pruned whole; kenshi-k16.7.485, a working number, the lead renumbers). 144: a face the door strip's clip overlaps by a hair stays uncut only if the clip covers under a quarter of it (a sliver face the clip mostly covers is cut and keyed again: left whole it bridged an interior's doorway edge to the ground past the shut door, zones 40,50 / 15,19 / 2,46; kenshi-k16.7.487, a working number, the lead renumbers). 143: surfgen weld drops holes under 0.1 u2 before its opening (a hair hole at the bottom-most point read the set as reversed and emptied the Blister Hill Stationhouse slab); surfaces the weld still empties are counted and logged per building, no fallback (kenshi-k16.7.484, a working number, the lead renumbers). 142: a ground face the door strip's widened clip overlaps by a hair (mean width under 0.1 u) is left uncut, so no zero-width keyed sliver carries its link and the weld drops it (door strip one polygon, linked both sides (kenshi-k16.7.472, a working number, the lead renumbers). 141: the faces of one door (one per convex piece of the surfaces its volume paints) are cut out of the floors as one strip, the convex hull of their rings, not one cut each: the overlapping 0.3 u widenings left clusters of slivers and fold pairs round a gate after the 5 u volume (kenshi-k16.7.479, a working number, the lead renumbers). 140: the zone side of a building keeps the components its seed flood does not reach (a Defensive Gate III wing top meets the ground only over the town wall tops of other buildings; the world cull decides; kenshi-k16.7.474, a working number, the lead renumbers). 139: a door's painter volume is the hull of its shape moved 5 u down (the exe's rule, kenshi-rwh.401: the 54 gates whose floor lies under the slab key), and cutDoorStrip splits a slot-hole face across the strip instead of skipping it (kenshi-k16.7.467; a working number, the lead renumbers). 137 also: the tree name folds the solid features list into the world key (MeshNavigator::cacheKey), so a list edit or a deployed server with another list never reads tiles baked with the old one; the bake itself is unchanged, so no number of its own (kenshi-k16.24.32, lead at the merge). 137:solid features: a MAP_FEATURES record on the list data/fixups/solid_features.tsv (a mesh, no collision file) cuts the ground with its drawn mesh, an obstacle with no top (kworld::readSolidFeatures; the original walks through these rocks: the pillar at Squin's wall end let a walker round Defensive Wall IV; kenshi-ffmi.38, a working number, the lead renumbers at the merge). 136: the ground keeps its border on an interior floor's doorway edge: the border vertices the cut left on an interior mesh's linked boundary edge are held through the simplifier as a top's seam is (fixed at an outline corner, else only a straight one goes), so the convex border rule no longer takes the wedge of ground between a doorway's edge and the mask carver's line (zone 16,3: the Armoury's door met the ground at a point, no body of radius 1-4 through it; kenshi-k16.7.448; a working number, the lead renumbers at the merge). 135: the interior / zone split of a masked building's floors is by piece, not at the hull: what the cutters leave of one source triangle goes whole to the interior when its centroid lies within 0.1 u of the mask hull, else to the zone (rwh.383 steps 1-2 / rwh.381: the original clips nothing to the hull; the Armoury's door sill reaches the ground, 16,3 use_off 40 -> 0), and the ground within 4 u over an interior floor triangle that reaches past the hull is cut; a doorway corner of the zone's mesh is taken by the nearest link corner of an interior only, in the lattice pass and in the tile build alike; an interior takes its seam corners where the zone's lattice pass put them, and a link edge is led through or split at the end of an edge that runs along it only (kenshi-k16.7.422, the branch tested at 135, the lead renumbers); 134: ground inside a mask building body is carved by the interior-mask carver (rwh.381), and the interim interior-floor cutter (0.3 u) stays beside it: the carver alone left flush floors folded, fold area 12 -> 178 u2 world-wide; the original's 0.01 u ray start was tried and dropped (+5 % slivers and open edges, not in shipped) (kenshi-k16.7.358); 133: the slope-cull prune flags a face refined if it lies wholly in a cell where a steep triangle kept a part, or its centre lies in a kept part (132 alone lost the 36,36 island; kenshi-k16.7.426); 132: a ground face counts as refined (slope cull) by the steep triangle it lies in and the kept part under its centre, not by cell (kenshi-k16.7.411; the branch tested at 132, the lead renumbers); 131: the ground is cut by an interior floor within 0.3 u of the terrain (a floor buried less than that under the terrain left the ground over it, folded: 14,35 0.14 -> 27.8 u2 after 130; kenshi-k16.7.420; the branch tested at 131, the lead renumbers); 130: a building's origin y is node y + max(100, the zone's 36 u height cache bilinear), not the 18 u terrain bilinear (rwh.369: the 44,39 ramp head, walls 0.2-2.5 u too high on slopes; kenshi-k16.7.360; the branch tested at 130, the lead renumbers); 129: an edge link's solid-on-path test skips the shapes that supplied either edge's own surface (a floor slab's top beside a ramp starting 0.14 u under it blocked the entrance link: the Rebirth 4014 interior, 18,35/13, was not baked; kenshi-k16.7.351; the branch tested at 129, the lead renumbers); 128: the ground cuts a steep grid triangle beside walkable ground in four, keeping its walkable parts (helper/slope-cull, kenshi-ffmi.34 / k16.7.404; the branch tested at 128, the lead renumbers); 127: every shared edge is linked both ways or neither, a far edge takes the link of the edge running longest along it (kenshi-k16.7.393; the branch tested at 126); 126: the zone key hashes the heightmap's content, not its size and mtime: a copy on another host keys the same (kenshi-k16.7.388; the branch tested at 124); 125: the helper's ground stages (surrounded vertices removed after the door paint, faces of one class join, a corner within 0.02 u of its neighbours' line is straight, the nudge of a wall point on a tile line, polygons of different faces join inside a tile; kenshi-ffmi.31 / k16.7.389; strictly convex straight merge, reflex tolerance -1e-12; 124 was the branch's working number, its caches are stale); 123: a ruin's destroyed boundary is a cutter of the interior job only, not of the ground (the Hub storm houses' east ramp stopped 8 u short of the ground at the boundary's wall ring, no path to the floor, kenshi-k16.7.373); 122: a ruined gate queues no Interior job (rwh.360, setDestroyed 140557280): no interior mesh, its zone side keeps the whole region with the floor inside the hull (109 kept the interior only because the floor was then in neither mesh); 21 zones change, world vs w121 PASS, Hub 20,32 island / use_off / int_cut unchanged (kenshi-k16.7.349); 121: the tops of map features and walkable foliage go through the ground's vertex removal after the ground pass (inner vertices by the sample rule, the outline by the border rule; building tops, step corners, T-junction corners and link-candidate edges, wound either way, stay; a concave cap never covers a top outside the pass, capOverTop) (review k16.7.334 section 5.1; world vs w120: top slivers 286432 -> 250824, straight 134864 -> 125709, open shared 9360 -> 9167, fold pairs 131 -> 136 (+0.7 u2, traced in kenshi-k16.7.369), reach unchanged; kenshi-k16.7.346); 120: latticeMesh pairs what lay across a ring or spike it collapsed (a top's 0.04 u sliver carried the link to the ground along a stretch of the top's edge; rounded to the 1/64 u lattice it was a spike and took the link with it): 28,39 / 8,20 ramp tops stay linked (cut area 3.2k / 18.9k -> 0), 23,22 int_cut 3 -> 0, use_off 172 -> 143; world vs w119: cut area 0.755 -> 0.728 M u2, int_cut 237 -> 236, riser steps +3.8k = restored links (kenshi-k16.7.367); 119: the re-pairing of a linked seam cut at a tile line joins parts of the same tile only (a pair across a line is a border in Detour: knav_cutover Heft 46,16 had 2 step links across a line at 118); 118 (burned, reverted): latticeMesh pairs the parts of a linked seam cut at a tile line by the matcher's reach (5 u in height, not 0.1 u; a seam cut into a different number of parts pairs the parts that run back along each other within 2 u): whole tops linked at a step lost the link at a tile line and were cut as unreachable (cut area -42k u2 at 30,15 / 52,53 / 18,16; kenshi-k16.7.365); 117: an uncut object top stays whole (no per-slice split before the link pass, review change 2); nativeTiles drops a coincident copy of a polygon and its Shared edge replaces the kept copy's Wall (52,52 open edge); a door strip that breaks a linked source edge gives the neighbour's link to the longest part (world vs w114: sl_top 343566 -> 286086, int_cut 278 -> 261, use_off 6753 -> 6251, use_island 3267 -> 2761; cut_area +57k u2 at 52,53 / 8,20 / 30,15, routes_bad 11 -> 12, traced in kenshi-k16.7.365; kenshi-k16.7.345; 115 and 116 burned by the reverted k16.7.362); 114: Gen::trimThinOverlaps copies an unbeaten winner's polygon instead of moving it (a loser later in the list clipped against the empty moved-from polygon and vanished whole: the 15,47 Grid workshop stair top and the floor of 5 objects back; world use_off 6813 -> 6753, 505 zones change, kenshi-k16.7.357); 113: the ground beside a building's wall is a terrain loop (no keep-every-corner building rule), the concave pass takes the block's height error, the 1.5 u depth bound off (review k16.7.334 change 1), and loopGuard's corridor test spans every loop's border edges (kenshi-k16.7.344); 112: a solid cuts a top at the 0.01 u ray start only if it also rises more than cutBase over it somewhere (one that only grazes the plane cut a band across a stair: 13,12 Post-Ancient Workshop floors back, whole-world cut area 1.036 -> 0.929 M u2, kenshi-k16.7.354); 111: latticeMesh keeps a linked seam's link part by part when both sides are cut into the same number of parts with ends within 0.1 u (xz and height): the Metal Arch Bridge decks' riser seams no longer close at a tile line (routes_bad 13 -> 11, kenshi-k16.7.350); 110: kenshi-k16.7.322 re-landed (the original's 0.01 u ray start shadows a surface over a top; thin and coincident top overlaps go to the higher) with surfgen cutting a piece that strays more than cutBase from its surface plane against its own plane (the Metal Arch Bridge deck's near-coplanar layers no longer both lose the overlap; 52,52 steep face gone; world folds 697 -> 208 pairs, kenshi-k16.7.330); 109: a ruin's interior seeds from one ray down from the building origin and keeps the regions within 4 u of its landing (no largest-room rule when it lands); ruined gates keep their interior (dropping it left the gate floor in no mesh: Hub 20,32 island area 0.51 -> 1.95 M u2) (rwh.360, kenshi-k16.7.315; the branch's working number was 107); 108: every Detour polygon carries a provenance bit, kTopFlag (an object top) / kInteriorFlag (an interior mesh), neither = ground; no query reads them (whole-world check by class, kenshi-k16.7.348); 107: a tree's `navmesh cutter` is the original's axis-aligned box of radius x scale, not a 12-sided disc (kinspect navbake_static C29 / C30; the shipped ground's small holes are these squares; review kenshi-k16.7.334 change 4); 106: kenshi-k16.7.322 (recipe 104) reverted: it cut the Metal Arch Bridge deck off the ground at one rim and left a 45.9 deg face at 52.52 (CI c5a6d043, kenshi-iqhf); it re-lands with the fix as kenshi-k16.7.330. 105 (kept): surfgen triangles() cuts a path that visits one corner twice into one loop per lobe (kenshi-k16.7.327); 103: ground::makeGrid clamps the height grid to the sea plane (y = 100, max(100, terrain) as the original); nativeTiles tags Shallow / Swim on the plane from the terrain depth under the polygon centre (WaterFloor); a step link whose opposite lies in another tile is a border there, counted apart (21,41 open shared 6 -> 0, sea zones 0.84 -> 1.00 of shipped, kenshi-k16.7.313); 102: a ruin's destroyed-boundary trimesh is a cutter (WorldShape::boundary); where its wall bands close a ring the interior is the hull floor inside it, the floor beyond the walls in neither mesh; the ruin's seed is its largest interior room, the interior flood never crosses the seam (rwh.350; Hub interiors within 10 % of shipped 2 -> 17 of 21, kenshi-k16.7.294); 101: Gen::fixSeams drops a seam vertex under no top corner when straight on the border; latticeMesh leads an edge through every corner within the 0.04 u join, self-crossing outlines split from the 2nd round; Gen::finish's seed test takes the plane from the fan normal (a probe inside a rock seeded ground) (fold 0 in 18,35 / 52,52, kenshi-k16.7.310, review k16.7.289 item B part 6); 100: the simplifier's concave cap never covers other ground (capOverGround); latticeMesh: an edge / two corners under the 0.04 u join are one column, same-xz corners follow, a turned ring is closed, a tile-line crossing a step from a tile corner goes onto it; nativeTiles pairs a generated edge with its opposite by name (open shared 0, kenshi-k16.7.307, review k16.7.289 item B part 5); 99: the converter changes nothing on a generated mesh: ground::latticeMesh takes the tile lines, the doorway corners and columns (join 0.04 u), nativeTiles exact path (cut at its own corners, exact ear clip, partners by name), weldMesh drops no face, collapsedFaces / dropFaces deleted, snapLinks takes the nearest corner; walkLeg's level rule follows the surface (kenshi-k16.7.306, review k16.7.289 item B part 4); 98: nativeTiles' snapLinks moves every copy of a corner with the one it snaps (same xz on the grid, within the collapse in y), so an interior face's edge no longer lies over its neighbour's sliver (18,35 fold 28.8 -> 2.86 u2, kenshi-k16.7.305); 97: surfgen's surfaces one partition (weld mitre 20, conformParts: shared corners exact), the zone mesh and each interior snap-rounded to the generator's 1/64 u lattice before weldMesh, nativeTiles' short-edge collapse off for generated meshes (kenshi-k16.7.300, review k16.7.289 item B part 3); 96: a tilted placement bakes in world up: the building frame sheared so world up is its y axis (cut column and slope test world-vertical, as Havok), a lean over ~30 degrees baked in world axes; region-link tolerance 4 lattice steps (kenshi-k16.7.299, ffmi.30); 95: surfgen tidies every region after its last overlap merge (untidied paths ran Clipper2's Delaunay to 27 GB at zone 55,53, kenshi-k16.7.302); 94: simplify after the join: generate() = build, tops, cut, trim, simplify, merge, links, prune, seam vertices fixed, the ground-first pass and the second removal-only pass removed; surfgen reruns its overlap merge after the per-surface weld; stitchRims leaves no zero-length edge; nativeTiles keeps a face's own corners where weldedVertices' joins cross it (kenshi-k16.7.297, user 2026-11-28); 93: ground simplified alone, then the tops' pieces and the shapes cut into it on shared fixed vertices (a removal-only second simplifier pass after the cut, seam vertices fixed); linkTops by the original's predicate (rwh.346); weldMesh's cluster weld removed; nativeTiles' grid 1/64 u for generated meshes (kenshi-k16.7.291, review k16.7.289 item B part 1); 92:tops by one rule: one surfgen call per cluster of walkable shapes (buildings, features, foliage alike), every shape within 18 u above an obstacle, owner-blind; the 4-sample test, uniqueTops and the per-owner top cuts removed; a top buried under more than 18 u of a solid is dropped (ours, GROUND_NAVGEN D7); surfgen's checked triangulation with an ear-clip fallback, nativeTiles' last-resort ear clip and needle rule (kenshi-k16.7.290, review k16.7.289 item A); 91:the world cull: no rim keep; a component with no seed in its zone stays only if it reaches seeded ground over the zone seams (ground::cullUnseeded, replacing pruneJoined), and the finished tiles' top polygons that no link joins to ground, an interior or the rim are cut (NavMesh::pruneFrom) (kenshi-k16.7.293, review k16.7.289 item C); 90:surfgen step 3 merges what two surfaces still overlap in plan within 1 u (mergeHeight): per connected piece the higher keeps it all, a tie within the weld goes to the lower index, replacing the lower-index ownership of a 0.1 u band (the Rebirth watchtower landing slit and sliver, kenshi-k16.7.282 / ffmi.27); 89: the faces nativeTiles would leave no polygon for (thin after the 0.25 u merge and 1/8 u round) are dropped after the weld, their neighbours joined across within 0.5 u / climb 5; a door cut leaves no stale opposite on the replaced face's old edges (open shared edges Heft 162 -> 16, Hub 80 -> 23; kenshi-k16.7.228); 88: nativeTiles rounds the welded vertices to the 1/8 u grid before it builds outlines, ear-clips and clips (folds at Hub 441 -> 147; kenshi-k16.7.266, review k16.7.264 R1); 87: a top keeps the full span rule (the band cut is the ground's only); a seed or window-rim edge inside a foliage / feature solid keeps no ground island (zone 52,52 sunk rocks, kenshi-k16.7.262); 86: the original's 0.1 u input weld on the cutter soup before the top cut (rwh.341, kenshi-k16.7.257 step a); 85: foliage and feature cutters cut the ground only in the rwh293 band, no solid from hit parity or pairs (kenshi-k16.7.261 / ffmi.24.2); 84: every terrain cell splits on the fixed diagonal (i,j)-(i+1,j+1) as the original, not the smaller height step (Squin west wall shelf, kenshi-k16.7.260 / ffmi.24.1); 83: a map feature's tops by the original's rule: every feature triangle under 40 deg is a candidate, the seed prune keeps what links (5 u step / 2 u separation); the deck heuristic removed (kenshi-k16.7.252, oracle rwh.338); 82: a building's own other shapes cut its top as the original: per source triangle, whole, 4 rays (centroid + corners at 0.51) from 0.01 u below to 18 u up, all must hit; face merges capped at 255 edges (kenshi-k16.7.251, oracle rwh.337); 81: a building's own other shape cuts its top only where its bite is at least 1 u wide (thin planks left micro holes in the wall tops, kenshi-k16.7.248); 80: after the weld, a ground face's wall vertex held by that face alone and collinear with its neighbours is dropped (tops keep theirs) (kenshi-k16.7.247); 79: the border rule by material as the original: a building-owned loop keeps every corner but collinear ones, a terrain loop near the window rim takes 10 u2 / 1 u, building tops drop collinear points (kenshi-k16.7.244); 78: the ground's convex border removals use the original's measured 100 u2 / 15 u, smallest cap area first, with its 0.75 loop-shrink and 4/6 u corridor guards (kenshi-k16.7.231); 77: the ground simplifier refuses a convex corner cut more than 1.5 u from its chord (the Rebel Base bar's stoop was cut from 14 u to 8, kenshi-k16.7.239); 76: nativeTiles keeps a zero-area quantization sliver only where an edge has no partner without it (the rest are dropped: folds halve, kenshi-k16.7.236); 75: a building's zone-side floor faces are cut by the solids of every other building, foliage and feature (a tall wall piece of another building left a walkable lane under its body at Shark, kenshi-k16.7.234); 74: every door ring is cut out of the floor faces it crosses before the weld and the strip keyed (a door with no zone-side face cuts its shape's hull), so a locked door covers its whole opening (kenshi-k16.7.218); 73: a door whose volume holds no face centre keys the walkable face nearest its middle (within 3 u, in its height band), so a thin door between big floor faces still blocks (kenshi-k16.7.218); 72: the weld refuses a merge that makes a face cross itself and a T-junction cut that would, and a repaired corner takes the height along the original edges it lies on; no self-crossing face after the weld (kenshi-k16.7.207); 71: nativeTiles repairs a face still not simple by a NonZero union on a 1/64 u grid (corners take the nearest original corner's height), so no face is left out (kenshi-k16.7.207); 70: the ear clip and the outline repair judge "no area" by the weld's thin rule, not a fixed epsilon, so a big face's collinear remainder no longer leaves it out (kenshi-k16.7.207); 69: nativeTiles never fans a non-simple face: spikes dropped, pinches split, a face still not simple left out (kenshi-k16.7.207); 68: one top surface per covered area: a top piece at the same height as an earlier one keeps only what that one leaves (Params::uniqueTops, kenshi-k16.7.207); 67: the ground polygon merge refuses a union that repeats a corner (a ring round a hole), and the straighten fixes, still off (kenshi-k16.7.221); 66: a building fails only with no walkable face on either side, so outdoor-only and door-unpainted buildings keep their floors (kenshi-k16.7.216); 65: a zone's neighbour rims come from the neighbour's own ground window (GroundWindows, kenshi-k16.7.215); 64: cutByCutter keeps whole what a cut takes nothing from, linkTops links the matching stretch of an overlap, prunes follow every touching pair (kenshi-k16.7.212); 63: walkable foliage within the climb of the terrain cuts nothing (TreeFall01; kenshi-ffmi.14); 62: object tops built by surfgen, linkTops clips to the free part, the spike trim after the simplifier, weldMesh rework (kenshi-ffmi.7 / ffmi.10); 61: nativeTiles pairs an edge still open after the exact / opposite-face / look-through rules with the tile polygon edge running the other way along it (most overlap, mean height within the climb) (kenshi-k16.7.189 step j); 60: weldMesh joins the live neighbours of a collapsed thin strip to each other, the seam prune (ground::pruneJoined, the window + 4 neighbours) after stitchRims (kenshi-k16.7.189 steps h-i); 59: the weld pass before nativeTiles (vertex weld, T-junction splits, thin faces dropped), zone-side seam edges linked to the interior streaming link, sorted tiles (kenshi-k16.7.189 steps b-e); 58: Detour with DT_POLYREF64, up to 8192 polygons a tile, no tile left out of the mesh (kenshi-k16.7.189 step a); 57: the navmesh cutover: every zone from knav::bakeZone (ground + surfgen + stitchRims + door paint), no shipped navtiles, Recast gone (kenshi-k16.7.189 partial); 56: building parts by the original's roll (MSVCR100 rand seeded from placement x/z; every building's collision may change; kenshi-k16.6.583); 55: the surfgen rewrite (exact integer regions on Clipper2, the building-frame bake from AreaBuilding::localShapes / localMask placed by Input::pose, the flood from the lowest walkable piece; kenshi-k16.7.182, helper kenshi-ffmi.4); 54: k16.7.145 as merged into ksim (F1-F5 rework: corner heights from tile->verts, zone-window filter, seam and door guards, coincident-polygon merge in nativeTiles); 53 was the branch's working number through several meshes, its caches are stale; 53: the assembly joins its seams (cut Recast faces and generated faces meet as a step), keeps the Recast detail triangles and links a tile's open borders (kenshi-k16.7.145 rework); 52: the surface generator runtime switch: walkable buildings with an interior mask come from knav::surfgen + the tile assembly, Recast bakes without them, tiles they touch are never kept from the shipped navtiles (kenshi-k16.7.145; 50 and 51 are e9s9.18 and k16.6.583 in flight); 50: k16.7.127 stair vertex heights on the polygon surface (kenshi-e9s9.18); 49: one clearance convention, no wall band, exact prop cut-outs, door area with the 8 u mat, steep-polygon report (kenshi-k16.7.129; 47 is k16.7.142, 48 may be k16.7.161); 47: the interior-mask volume is ONE convex hull of every mask point (box corners and convex-mesh vertices), applied to the upper floors' and stairs' shapes of masks with 3+ boxes or a convex-mesh shape, not the boxes' intersection; masks of 1-2 boxes keep the intersection (kenshi-k16.7.142) (k16.7.142, coded as 43, renumbered at the chain merge); 46: renumbered from 44 for the merge (k16.7.128); 44: a kept shipped tile must join its neighbours (bridge rule) and interior link edges are split at the world link's ends (k16.7.128; renumbered at merge); 43: a stale unit's tiles keep the shipped mesh where our rebake agrees with it (agreement sidecars, kenshi-k16.7.128; renumbered at merge); 42: 40 and the forest-only shipped zones together (a zone whose only stale cause is the forest word keeps its shipped tile, no patch entry, kenshi-k16.7.74; 41 is k16.7.87's); 40: the furniture ring keeps a 4-cell (8 u, the human body at r 4) lane in a doorway gap, not 2 cells (kenshi-k16.7.106); 35: the furniture ring never narrows a gap between two blockers below a 2-cell lane (kenshi-k16.7.102); 30: 24 and 25 together (k16.7.71's bake with k16.7.95's clearance; 25 alone was 7.95 without 24's rules, and its caches are not this bake; 27 has stale caches on dev from an earlier branch, 29 is left free); 25: the furniture body clearance 0.75 u, off the cell-centre tie of 1.0 (kenshi-k16.7.95); 26 and 28 are taken by k16.7.74 and k16.7.87 in flight; 24: (1) a closed walkable furniture hull (2 cells or more) keeps its top faces and loses its side sheets, so the centre-based fill is its one rule and a gap between two hulls keeps its width (obstacle hulls and building slabs keep their sheets); (2) a wall-band (Edge) piece whose contour simplifies away is relabelled Land and the regions and contours are built again, so the band does not drop out of the mesh (Heft Noble House, Farm Shop, kenshi-k16.7.71; 22 and 23 are taken by k16.7.74 and k16.7.94 in flight; 21: furniture body ring (footprint + clearance + margin nulled, stairs and use-node paths spared) and the slide height fallback (kenshi-k16.7.89); 20: a detail vertex more than the climb off a level polygon's corners takes the nearest corner height, so a slab edge band over a stair well has no skirt down to the stair (Hub bar stair, kenshi-k16.8.41); 12-19: unused (stale ring-branch caches on dev); 11: the zone key folds the gathered geometry digest and the heightmap file stamp (kenshi-k16.7.67); 10: k16.7.50 made bakes deterministic (Recast read unwritten heap bytes in rcBuildContours); caches baked before it are rebuilt, no mesh rule change; 9: the zone is pruned with its own seeds (zone probes or seeds.def, building origins, door outside points), keeping every set that touches the zone's outer border (kenshi-k16.6.270); 8: a foliage shell wider than 750 u cuts only its own triangle heights, not the whole shell height (kenshi-k16.7.59); 7: a ramp strip of an open walkable building sheet (faces 40-55 degrees joining flat walkable faces at both ends) is walkable, so a wall-walk's 47 degree ramp is (kenshi-k16.7.58); 6: unused (k16.7.59 before its merge); 5: the door mat gives back a stair slope more under the door, the stair joins the doorway (kenshi-k16.6.229); 4: walkable surfaces at their exact collision height, not the voxel top (kenshi-k16.7.36); 3: terrain inside an interior volume is carved, interior terrain 0 (kenshi-k16.7.18); 2: a rock shell cuts per triangle (kenshi-k16.19.4)

std::uint64_t cacheMix(std::uint64_t hash, const void* data, std::size_t size)
{
	const auto* bytes = static_cast<const std::uint8_t*>(data);
	for (std::size_t i = 0; i < size; ++i)
	{
		hash ^= bytes[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

std::uint64_t cacheMix(std::uint64_t hash, std::uint64_t value) { return cacheMix(hash, &value, sizeof(value)); }

} // namespace

// A fast 64-bit digest of a file's bytes (four multiply-mix lanes over 8-byte words; not cryptographic). 0 if unreadable.
std::uint64_t MeshNavigator::fileContentDigest(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	if (!in)
		return 0;
	constexpr std::uint64_t kMul = 0x9E3779B97F4A7C15ull;
	std::uint64_t lane[4] = { 0x243F6A8885A308D3ull, 0x13198A2E03707344ull, 0xA4093822299F31D0ull, 0x082EFA98EC4E6C89ull };
	std::uint64_t total = 0;
	// One 4 MiB read buffer per thread, never zero-filled (the manifest digests ~1,500 files on 8 threads).
	constexpr std::size_t kBufferWords = 1u << 19;
	thread_local const std::unique_ptr<std::uint64_t[]> storage = std::make_unique_for_overwrite<std::uint64_t[]>(kBufferWords);
	std::uint64_t* const buffer = storage.get();
	while (in)
	{
		in.read(reinterpret_cast<char*>(buffer), static_cast<std::streamsize>(kBufferWords * 8));
		const std::size_t got = static_cast<std::size_t>(in.gcount());
		if (got == 0)
			break;
		total += got;
		const std::size_t words = got / 8;
		std::size_t i = 0;
		for (; i + 4 <= words; i += 4)
			for (int l = 0; l < 4; ++l)
			{
				lane[l] = (lane[l] ^ buffer[i + l]) * kMul;
				lane[l] ^= lane[l] >> 29;
			}
		for (; i < words; ++i)
			lane[0] = ((lane[0] ^ buffer[i]) * kMul) ^ (lane[0] >> 29);
		if (got % 8 != 0)
		{
			std::uint64_t tail = 0;
			std::memcpy(&tail, buffer + words, got % 8);
			lane[1] = (lane[1] ^ tail) * kMul;
		}
	}
	std::uint64_t hash = total * kMul;
	for (const std::uint64_t l : lane)
		hash = (hash ^ l) * kMul ^ (hash >> 31);
	return hash;
}

// The heightmap's digest, once per process per path (537 MB for the game's: the first key pays, the rest read the memo).
std::uint64_t MeshNavigator::heightmapDigest(const std::string& path)
{
	static std::mutex mutex;
	static std::map<std::string, std::uint64_t> memo;
	const std::lock_guard<std::mutex> lock(mutex);
	const auto found = memo.find(path);
	if (found != memo.end())
		return found->second;
	return memo[path] = fileContentDigest(path);
}

namespace
{
std::string cacheHex(std::uint64_t value)
{
	char text[17];
	std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
	return text;
}

using CacheClock = std::chrono::steady_clock;
double secondsSince(CacheClock::time_point start) { return std::chrono::duration<double>(CacheClock::now() - start).count(); }

// Recipe trees kept per cache root (user 2026-11-19, kenshi-80j.34): a shared build dir alternates between a few branches' recipes.
constexpr std::size_t kNativeCacheKeep = 3;

// The grid a cache entry must be on: the same origin, tile size, world grid and agent/water parameters.
bool sameGrid(const knav::NavConfig& a, const knav::NavConfig& b)
{
	return a.originX == b.originX && a.originZ == b.originZ && a.tileSize == b.tileSize && a.tilesX == b.tilesX
		&& a.tilesZ == b.tilesZ && a.cellSize == b.cellSize && a.cellHeight == b.cellHeight
		&& a.agentHeight == b.agentHeight && a.agentRadius == b.agentRadius && a.agentClimb == b.agentClimb
		&& a.agentMaxSlope == b.agentMaxSlope && a.waterLevel == b.waterLevel && a.wadeDepth == b.wadeDepth
		&& a.swimDepth == b.swimDepth;
}

} // namespace

std::string nativeCacheRoot(const std::function<const char*(const char*)>& env)
{
	const auto value = [&env](const char* name) -> std::string
	{
		const char* text = env(name);
		return text != nullptr ? text : "";
	};
	if (const std::string dir = value("KENSHI_NAV_CACHE"); !dir.empty())
		return dir;
	for (const char* base : { "XDG_CACHE_HOME", "LOCALAPPDATA", "APPDATA" })
	{
		if (const std::string dir = value(base); !dir.empty())
			return dir + "/kenshi-sim/navmesh";
	}
	if (const std::string home = value("HOME"); !home.empty())
		return home + "/.cache/kenshi-sim/navmesh";
	return {};
}

std::shared_ptr<MeshNavigator> MeshNavigator::openWorld(const std::string& dir, const std::vector<kworld::ZoneCell>& initial,
	const std::string& dataDir)
{
	KSIM_PHASE(Nav);
	std::string first;
	for (const kworld::ZoneCell zone : initial)
	{
		if (validZone(zone))
		{
			first = regionPathOf(dir, zone);
			break;
		}
	}
	if (first.empty())
		throw kworld::Error("openWorld: no valid initial zone");
	// The grid parameters come from a region file's header; the mesh holds the whole grid as its window (maxTiles is then the
	// resident limit), whatever the files' windows.
	knav::NavConfig config;
	knav::NavMesh::readTiles({first}, knav::TileRect{}, config);
	config.window = {0, 0, config.tilesX - 1, config.tilesZ - 1};
	auto navigator = std::make_shared<MeshNavigator>(knav::NavMesh::fromTiles(config, {}));
	navigator->worldDir_ = dir;
	// A building stood on this mesh (a scenario row, a placed house) gathers and bakes its zone from the game data, as openNative's does:
	// the same grid, so its tiles patch into the bake's. Opened on the first stand (standBuildings).
	if (const std::string navtiles = knav::native::navtilesDir(dataDir); !dataDir.empty() && std::filesystem::is_directory(navtiles))
	{
		navigator->nativeDir_ = navtiles;
		navigator->dataDir_ = dataDir;
		navigator->log_ = [lock = std::make_shared<std::mutex>()](const std::string& line)
		{
			const std::lock_guard<std::mutex> guard(*lock);
			std::cerr << "knav: " << line << '\n';
		};
	}
	// The ground's world heights (knav NavMesh::setGround): a ground polygon stands a character at the terrain's height.
	if (const std::string map = dataDir + "/newland/land/fullmap.tif"; !dataDir.empty() && std::filesystem::exists(map))
	{
		navigator->terrain_ = std::make_unique<kworld::Heightmap>(kworld::Heightmap::open(map));
		navigator->mesh_.setGround(navigator->terrain_.get());
	}
	navigator->setCoverage(initial);
	return navigator;
}

std::atomic<kutil::ThreadPriority> bakeThreadPriority{ kutil::ThreadPriority::Lowest };
// bakeZone's own threads start here: a Windows thread does not inherit its creator's priority (Linux does; the call is then a no-op).
void lowerBakeThread()
{
	kutil::setThreadPriority(bakeThreadPriority);
}

// The nav bake pool (docs/formats/NAVMESH_CACHE.md "Bake thread"): threads at the lowest priority running queued jobs, the highest
// priority first, the oldest first within one. A job is keyed (a zone index): a second submit of a queued key only raises its priority.
class BakePool
{
public:
	BakePool(int threads, kutil::ThreadPriority priority) : priority_(priority)
	{
		for (int i = 0; i < std::max(threads, 1); ++i)
			threads_.emplace_back([this] { run(); });
	}
	~BakePool()
	{
		{
			const std::lock_guard<std::mutex> lock(mutex_);
			stop_ = true;
			queue_.clear();
		}
		wake_.notify_all();
		for (std::thread& thread : threads_)
			thread.join();
	}
	void submit(int key, int priority, std::function<void()> job)
	{
		{
			const std::lock_guard<std::mutex> lock(mutex_);
			for (Job& queued : queue_)
			{
				if (queued.key == key)
				{
					queued.priority = std::max(queued.priority, priority);
					queued.fn = std::move(job); // the newer job carries the newer generation: a queued stand job that kept its old closure would land stale and be dropped, leaving the zone pending
					return;
				}
			}
			queue_.push_back({key, priority, seq_++, std::move(job)});
		}
		wake_.notify_one();
	}
	// Sets the priority of every queued job below `below` that `ranks` names (a re-sort never touches a running job or a higher tier).
	void reprioritize(const std::map<int, int>& ranks, int below)
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		for (Job& queued : queue_)
		{
			const auto found = ranks.find(queued.key);
			if (found != ranks.end() && queued.priority < below)
				queued.priority = found->second;
		}
	}
	std::size_t backlog() const
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		return queue_.size() + running_;
	}
	void waitIdle()
	{
		std::unique_lock<std::mutex> lock(mutex_);
		idle_.wait(lock, [this] { return queue_.empty() && running_ == 0; });
	}

private:
	const kutil::ThreadPriority priority_;
	struct Job
	{
		int key;
		int priority;
		std::uint64_t seq;
		std::function<void()> fn;
	};
	void run()
	{
		kutil::setThreadPriority(priority_); // the sim's tick is never behind a bake; a thread started from here (bakeZone's) inherits it on Linux
		for (;;)
		{
			Job job;
			{
				std::unique_lock<std::mutex> lock(mutex_);
				wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
				if (stop_)
					return;
				auto best = queue_.begin();
				for (auto it = queue_.begin(); it != queue_.end(); ++it)
				{
					if (it->priority > best->priority || (it->priority == best->priority && it->seq < best->seq))
						best = it;
				}
				job = std::move(*best);
				queue_.erase(best);
				++running_;
			}
			job.fn();
			{
				const std::lock_guard<std::mutex> lock(mutex_);
				--running_;
			}
			idle_.notify_all();
		}
	}

	mutable std::mutex mutex_;
	std::condition_variable wake_, idle_;
	std::vector<Job> queue_;
	std::size_t running_ = 0;
	std::uint64_t seq_ = 0;
	bool stop_ = false;
	std::vector<std::thread> threads_; // last: started after the rest is built
};

std::shared_ptr<MeshNavigator> MeshNavigator::openNative(const std::string& dataDir, const std::vector<kworld::ZoneCell>& initial,
	std::function<void(const std::string&)> log, const kdata::GameData* gameData, NativeCacheOptions cache)
{
	KSIM_PHASE(Nav);
	const std::string navtiles = knav::native::navtilesDir(dataDir);
	if (!std::filesystem::is_directory(navtiles))
		throw kworld::Error("openNative: no shipped navtiles in " + navtiles);
	// The whole grid, absolute tile coordinates, as the world bake's: the same tile borders as openWorld, so a zone of native
	// tiles and a zone of the bake sit in one mesh.
	knav::NavConfig config = knav::configForWorldZones({0, 0}, {0, 0});
	config.window = {0, 0, config.tilesX - 1, config.tilesZ - 1};
	auto navigator = std::make_shared<MeshNavigator>(knav::NavMesh::fromTiles(config, {}));
	navigator->nativeSource_ = true;
	navigator->nativeDir_ = navtiles;
	navigator->dataDir_ = dataDir;
	navigator->sharedGameData_ = gameData;
	navigator->log_ = std::move(log);
	if (!navigator->log_) // the fallbacks are never silent
		navigator->log_ = [](const std::string& line) { std::cerr << "knav: " << line << '\n'; };
	// The pool's jobs log from their threads: one lock for every line, the tick's included.
	navigator->log_ = [inner = std::move(navigator->log_), lock = std::make_shared<std::mutex>()](const std::string& line)
	{
		const std::lock_guard<std::mutex> guard(*lock);
		inner(line);
	};
	navigator->openNativeCache(cache);
	// The terrain opens now (the tick's outdoorMesh reads it); the gatherer, the hash source and the seeds open on first use (gatherer()): a start
	// that maps the navmesh image reads none of them before it listens (kenshi-k16.7.622).
	navigator->terrain_ = std::make_unique<kworld::Heightmap>(kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif"));
	navigator->mesh_.setGround(navigator->terrain_.get()); // world heights on the ground (knav NavMesh::setGround)
	navigator->openManifest();
	if (cache.bakeMode != NavBakeMode::Background && cache.bakeThreads > 0)
		navigator->innerBakeThreads_ = cache.bakeThreads;
	if (cache.bakeMode == NavBakeMode::Background)
	{
		navigator->background_ = true;
		bakeThreadPriority = cache.bakePriority;
		knav::setWorkerThreadInit(lowerBakeThread);
		// One budget of bake threads (cache.bakeThreads, auto = half the usable CPUs) shared by the pool and bakeZone's own threads.
		const int budget = cache.bakeThreads > 0 ? cache.bakeThreads : std::max(1, static_cast<int>(kutil::usableCpus()) / 2);
		navigator->bakeThreads_ = std::max(1, budget / 2);
		navigator->innerBakeThreads_ = std::max(1, budget / navigator->bakeThreads_);
		navigator->log_("nav bake: " + std::to_string(navigator->bakeThreads_) + " zone jobs x " + std::to_string(navigator->innerBakeThreads_)
				+ " threads (budget " + std::to_string(budget) + (cache.bakeThreads > 0 ? ", set" : ", auto") + ")");
	}
	// An image to restore needs an empty mesh, so the initial zones wait for makeResident then; with no image there the open loads them as always (the
	// classic load's order, and so its tiles' link slack, stays what it was).
	std::error_code imageProbe;
	const bool imageThere = cache.deferInitial && navigator->manifestState_ == ManifestState::Trusted
		&& (std::filesystem::exists(navigator->imagePath(false), imageProbe) || (!navigator->sharedTree_.empty() && std::filesystem::exists(navigator->imagePath(true), imageProbe)));
	if (!imageThere)
		navigator->setCoverage(initial); // the open waits for its zones whatever the mode (on the pool, in Background)
	navigator->logNativeCache();
	return navigator;
}

MeshNavigator::~MeshNavigator()
{
	recheckStop_ = true; // the recheck reads the gatherer and the hash source: it stops before they go
	if (recheckThread_.joinable())
		recheckThread_.join();
}

kworld::AreaGatherer* MeshNavigator::gatherer() const
{
	if (!gathererReady_.load(std::memory_order_acquire))
	{
		if (nativeDir_.empty() || dataDir_.empty())
			return nullptr; // a mesh with no game data behind it (a loaded cache)
		openNativeData();
	}
	return gatherer_.get();
}

void MeshNavigator::openNativeData() const
{
	const std::lock_guard<std::mutex> lock(gathererMutex_);
	if (gathererReady_.load(std::memory_order_relaxed))
		return;
	if (!terrain_)
	{
		terrain_ = std::make_unique<kworld::Heightmap>(kworld::Heightmap::open(dataDir_ + "/newland/land/fullmap.tif"));
		mesh_.setGround(terrain_.get());
	}
	if (sharedGameData_ != nullptr)
		gatherer_ = std::make_unique<kworld::AreaGatherer>(dataDir_, *terrain_, *sharedGameData_);
	else
		gatherer_ = std::make_unique<kworld::AreaGatherer>(dataDir_, *terrain_);
	hashSource_ = std::make_unique<kworld::NavHashSource>(dataDir_, gatherer_->sources());
	seedsDef_ = knav::readSeedsDef(nativeDir_); // read once here: the bake jobs only read it
	gathererReady_.store(true, std::memory_order_release);
}

const MeshNavigator::NativeTileReport* MeshNavigator::nativeReport(kworld::ZoneCell zone) const
{
	const std::lock_guard<std::mutex> lock(statsMutex_);
	const auto found = staleReports_.find(kworld::zoneIndexOf(zone));
	return found == staleReports_.end() ? nullptr : &found->second;
}

// A zone's bake is a pure function of the data; the stale check, the cache fill and a rebake ask for it more than once, and the surface
// generator makes it slow (tens of seconds on a Hub zone), so the last few are kept.
std::vector<knav::BakedTile> MeshNavigator::bakeNativeZone(kworld::ZoneCell zone) const
{
	constexpr std::size_t kKeptBakes = 6;
	std::uint64_t epoch = 0;
	{
		const std::lock_guard<std::mutex> lock(bakeMemoMutex_);
		for (const auto& [kept, tiles] : bakeMemo_)
			if (kept.x == zone.x && kept.z == zone.z)
				return tiles;
		epoch = bakeMemoEpoch_;
	}
	std::vector<knav::BakedTile> tiles = bakeNativeZoneFresh(zone);
	const std::lock_guard<std::mutex> lock(bakeMemoMutex_);
	if (epoch != bakeMemoEpoch_)
		return tiles; // a placement joined while this bake ran: it may predate it, so it is not kept (a second Confirm's bake would read it)
	if (bakeMemo_.size() >= kKeptBakes)
		bakeMemo_.erase(bakeMemo_.begin());
	bakeMemo_.emplace_back(zone, tiles);
	return tiles;
}

std::vector<knav::BakedTile> MeshNavigator::bakeNativeZoneFresh(kworld::ZoneCell zone, const kworld::TownVariant* variant) const
{
#if KSIM_PROFILE
	const knav::measure::LoadScope loadScope(knav::measure::kLoadBake);
#endif
	const auto start = std::chrono::steady_clock::now();
	kworld::AreaGeometry area;
	std::vector<knav::Point> seedsDef;
	{
		const std::lock_guard<std::mutex> lock(dataMutex_); // seeds.def is read once
		if (seedsDef_.empty())
			seedsDef_ = knav::readSeedsDef(nativeDir_);
		seedsDef = seedsDef_;
	}
	area = gatherer()->gather(zone, zone, variant); // the gatherer takes parallel gathers
	const knav::NavConfig config = knav::configForWorldZones(zone, zone);
	// The bake's seeds for this one zone: a pure function of the zone (zone probes or seeds.def, building origins).
	const std::vector<std::array<double, 2>> seeds = knav::zoneBakeSeeds(*terrain_, area, seedsDef, zone, config.waterLevel);
	knav::ZoneGenReport report;
	std::vector<knav::BakedTile> tiles;
	if (cacheOptions_.shareGroundWindows && variant == nullptr)
	{
		const std::lock_guard<std::mutex> lock(windowsMutex_); // the shared windows are one cache: this offline path bakes one zone at a time
		if (!groundWindows_.gather)
		{
			groundWindows_.gather = [this](kworld::ZoneCell cell) { return gatherer()->gather(cell, cell); };
			groundWindows_.seedsDef = seedsDef_;
		}
		if (groundWindows_.entries.size() > 8 * knav::kRegionZones + 8)
			groundWindows_.entries.clear(); // a region is done: its last rows are not needed again
		tiles = knav::bakeZone(config, *terrain_, area, seeds, innerBakeThreads_, &report, &groundWindows_, zone);
	} else {
		// A zone's file is a function of its key (kenshi-k16.15.138): the world cull reads the neighbours' own windows here as in the world bake,
		// not stand-ins of this zone's data with the diagonals left undecided. The windows are this call's own and die with it.
		knav::GroundWindows windows;
		windows.gather = [this, variant](kworld::ZoneCell cell) { return gatherer()->gather(cell, cell, variant); };
		windows.seedsDef = seedsDef;
		tiles = knav::bakeZone(config, *terrain_, area, seeds, innerBakeThreads_, &report, &windows, zone);
	}
	{
		const std::lock_guard<std::mutex> statsLock(statsMutex_);
		staleStats_.buildingsGenerated += report.buildings;
		staleStats_.buildingsFailed += report.buildingsFailed;
		staleStats_.tilesAssembled += report.tiles;
	}
	if (log_)
	{
		std::string failed;
		for (const std::string& id : report.failedIds)
			failed += " " + id;
		log_("nav zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + ": " + std::to_string(report.buildings) + " buildings generated, "
			+ std::to_string(report.buildingsFailed) + " failed" + failed + "; ground " + std::to_string(report.groundFaces) + " faces ("
			+ std::to_string(report.topFaces) + " tops, " + std::to_string(report.stitched) + " rim vertices stitched), doors " + std::to_string(report.doorFacesPainted)
			+ " painted of " + std::to_string(report.doorFaces) + ", " + std::to_string(report.tiles) + " tiles, max " + std::to_string(report.maxPolys) + " polygons, "
			+ std::to_string(report.overfullTiles) + " over the cap, open shared " + std::to_string(report.openShared) + " (+ " + std::to_string(report.stepsAcrossLine) + " step links across a tile line) (surfaces " + std::to_string(static_cast<long>(report.msSurf)) + " ms, ground "
			+ std::to_string(static_cast<long>(report.msGround)) + " ms, tiles " + std::to_string(static_cast<long>(report.msTiles)) + " ms)");
	}
	{ const std::lock_guard<std::mutex> statsLock(statsMutex_); staleStats_.bakeMs += msSince(start); }
	return tiles;
}

bool MeshNavigator::standBuilding(const kworld::PlacedInstance& placed, std::size_t* tiles) const
{
	return standBuildings({placed}, tiles) == 1;
}

std::size_t MeshNavigator::standBuildings(const std::vector<kworld::PlacedInstance>& allPlaced, std::size_t* tiles) const
{
	if (gatherer() == nullptr)
		return 0; // a mesh with no game data behind it (a loaded cache) cannot stand a building
	// The ones planGame stood before the load are in the gatherer and the mesh already: each is taken once (a later load of another save stands them again).
	std::vector<kworld::PlacedInstance> remaining;
	std::size_t alreadyStood = 0;
	if (!planned_.empty())
	{
		for (const kworld::PlacedInstance& one : allPlaced)
		{
			const auto at = std::find_if(planned_.begin(), planned_.end(), [&](const kworld::PlacedInstance& plan)
				{ return plan.instanceID == one.instanceID && plan.buildingID == one.buildingID && plan.x == one.x && plan.y == one.y && plan.z == one.z; });
			if (at != planned_.end())
			{
				planned_.erase(at);
				++alreadyStood;
			} else
				remaining.push_back(one);
		}
	}
	const std::vector<kworld::PlacedInstance>& placed = alreadyStood != 0 ? remaining : allPlaced;
	const auto standStart = std::chrono::steady_clock::now();
	double keyMs = 0.0, bakeMs = 0.0;
	std::map<int, std::vector<const kworld::PlacedInstance*>> byZone;
	for (const kworld::PlacedInstance& one : placed)
	{
		gatherer()->addPlacement(one);
		++placementsAdded_;
		{
			// the placement changes its zone's bake and the eight around it (a gather sees the buildings one cell outside): memoized results are stale (k16.7.145)
			const std::lock_guard<std::mutex> lock(bakeMemoMutex_);
			std::erase_if(bakeMemo_, [&](const auto& kept) { return std::abs(kept.first.x - one.positionCell.x) <= 1 && std::abs(kept.first.z - one.positionCell.z) <= 1; });
			++bakeMemoEpoch_;
		}
		{
			const std::lock_guard<std::mutex> lock(windowsMutex_);
			groundWindows_.invalidate(one.positionCell); // the shared ground windows that hold it (kenshi-k16.7.293)
		}
		byZone[kworld::zoneIndexOf(one.positionCell)].push_back(&one);
	}
	const knav::NavConfig& config = mesh_.config();
	const auto tile = [&](double value, double origin) { return static_cast<int>(std::floor((value - origin) / config.tileSize)); };
	std::size_t stoodCount = 0, replaced = 0;
	for (const auto& [index, members] : byZone)
	{
		const kworld::ZoneCell zone = kworld::zoneCellOfIndex(index);
		const knav::TileRect own = zoneTiles(config, zone);
		StoodBuilding stood;
		stood.zone = zone;
		kworld::AreaGeometry area;
		area = gatherer()->gather(zone, zone);
		for (const kworld::PlacedInstance* one : members)
		{
			const std::string id = kworld::placementId(*one);
			double minX = 1e30, maxX = -1e30, minZ = 1e30, maxZ = -1e30;
			for (const kworld::AreaBuilding& building : area.buildings)
			{
				if (building.id != id)
					continue;
				for (const kworld::WorldShape& shape : *building.shapes)
				{
					minX = std::min<double>(minX, shape.min[0]);
					maxX = std::max<double>(maxX, shape.max[0]);
					minZ = std::min<double>(minZ, shape.min[2]);
					maxZ = std::max<double>(maxZ, shape.max[2]);
				}
			}
			if (minX > maxX)
				continue;
			++stoodCount;
			stood.rects.push_back({std::max(tile(minX, config.originX) - 1, own.x0), std::max(tile(minZ, config.originZ) - 1, own.z0),
				std::min(tile(maxX, config.originX) + 1, own.x1), std::min(tile(maxZ, config.originZ) + 1, own.z1)});
		}
		if (stood.rects.empty())
			continue;
		const auto keyStart = std::chrono::steady_clock::now();
		if (!standAsync_) // an async stand takes no key (the BUILD tick pays no gather): saveSidecar takes it
			stood.key = zoneCacheKey(zone, {});
		keyMs += msSince(keyStart);
		const std::uint64_t gen = ++standGen_[index];
		const auto saved = stood.key == 0 ? sidecar_.end() : std::find_if(sidecar_.begin(), sidecar_.end(), [&](const SidecarEntry& entry)
			{ return entry.zone.x == zone.x && entry.zone.z == zone.z && entry.recipe == kNativeCacheRecipe && entry.key == stood.key; });
		int ring = 1 << 20; // cells to the nearest focus zone
		for (const kworld::ZoneCell& focus : standFocus_)
			ring = std::min(ring, std::max(std::abs(focus.x - zone.x), std::abs(focus.z - zone.z)));
		if (saved != sidecar_.end())
		{
			++sidecarHits_;
			std::vector<knav::BakedTile> candidates = saved->tiles;
			stood_.push_back(std::move(stood));
			fillStood(zone, &stood_.back(), candidates);
		} else if (standAsync_ || (!standFocus_.empty() && ring > 1)) {
			stood.pending = true; // the shipped tiles serve until the pool's bake is polled in
			stood_.push_back(std::move(stood));
			++standPending_;
			++standDeferred_;
			{
				const std::lock_guard<std::mutex> lock(bgMutex_);
				if (pool_ == nullptr)
					pool_ = std::make_unique<BakePool>(bakeThreads_, cacheOptions_.bakePriority);
				pool_->submit(kStandKeyBase + index, 100000 - ring, [this, zone, gen]
					{
						std::vector<knav::BakedTile> baked = bakeNativeZone(zone);
						const std::lock_guard<std::mutex> done(standMutex_);
						standDone_.push_back({zone, gen, std::move(baked)});
					});
			}
		} else {
			const auto bakeStart = std::chrono::steady_clock::now();
			std::vector<knav::BakedTile> candidates = bakeNativeZone(zone);
			bakeMs += msSince(bakeStart);
			++standRebakes_;
			stood_.push_back(std::move(stood));
			fillStood(zone, &stood_.back(), candidates);
		}
		if (!stood_.back().pending)
			replaced += stood_.back().tiles.size();
	}
	if (log_ && !byZone.empty())
		log_("nav stand: " + std::to_string(byZone.size()) + " zones in " + std::to_string(static_cast<long>(msSince(standStart))) + " ms (keys " + std::to_string(static_cast<long>(keyMs)) + " ms, inline bakes " + std::to_string(static_cast<long>(bakeMs)) + " ms), " + std::to_string(standDeferred_) + " deferred to the pool, " + std::to_string(sidecarHits_) + " from the sidecar");
	if (tiles != nullptr)
		*tiles = replaced;
	return stoodCount + alreadyStood;
}

// Gives the tiles of a zone's full bake to the zone's stood entries that wait for it (and to `fresh`): the ones under each entry's rects.
void MeshNavigator::fillStood(kworld::ZoneCell zone, const StoodBuilding* fresh, std::vector<knav::BakedTile>& candidates) const
{
	bool any = false;
	for (StoodBuilding& entry : stood_)
	{
		if (entry.zone.x != zone.x || entry.zone.z != zone.z || (&entry != fresh && !entry.pending))
			continue;
		if (entry.pending)
			--standPending_;
		entry.pending = false;
		entry.tiles.clear();
		for (const knav::BakedTile& baked : candidates)
			if (std::any_of(entry.rects.begin(), entry.rects.end(), [&](const knav::TileRect& rect) { return rect.contains(baked.x, baked.z); }))
				entry.tiles.push_back(baked);
		any = true;
	}
	if (any && zones_.count(kworld::zoneIndexOf(zone)) != 0)
		applyStood({zone});
}

std::size_t MeshNavigator::pollStood() const
{
	if (standPending_ == 0)
		return 0;
	std::vector<StandDone> done;
	{
		const std::lock_guard<std::mutex> lock(standMutex_);
		done.swap(standDone_);
	}
	std::size_t patched = 0;
	for (StandDone& one : done)
	{
		const auto latest = standGen_.find(kworld::zoneIndexOf(one.zone));
		if (latest == standGen_.end() || latest->second != one.gen)
			continue; // a later standBuildings changed the zone: its own job follows
		++standRebakes_;
		fillStood(one.zone, nullptr, one.tiles);
		++patched;
	}
	if (patched != 0 && standPending_ == 0 && log_)
		log_("nav stand: the " + std::to_string(standDeferred_) + " deferred zones are baked and patched in");
	return patched;
}

// ---- the per-save sidecar: magic "KNVZ", u32 version 1, u32 count; per entry i32 zoneX, i32 zoneZ, u32 recipe, u64 key, u64 size, then
// `size` bytes of a .knav file (the stood rects' tiles of that zone). No checksum: the .knav reader rejects a damaged tile file. ----
namespace
{
constexpr std::uint32_t kSidecarVersion = 1;
template <class T> void putRaw(std::ostream& out, T value) { out.write(reinterpret_cast<const char*>(&value), sizeof(value)); }
template <class T> bool getRaw(std::istream& in, T& value) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&value), sizeof(value))); }
}

void MeshNavigator::loadSidecar(const std::string& path) const
{
	sidecar_.clear();
	std::error_code error;
	if (!std::filesystem::is_regular_file(path, error))
	{
		log_("nav sidecar: none at " + path + "; stood zones are baked");
		return;
	}
	std::ifstream in(path, std::ios::binary);
	char magic[4] = {};
	std::uint32_t version = 0, count = 0;
	if (!in.read(magic, 4) || std::memcmp(magic, "KNVZ", 4) != 0 || !getRaw(in, version) || version != kSidecarVersion || !getRaw(in, count))
	{
		log_("nav sidecar: " + path + " is not a version " + std::to_string(kSidecarVersion) + " sidecar; ignored, stood zones are baked");
		return;
	}
	const std::string temp = path + ".read." + std::to_string(static_cast<long long>(::getpid()));
	try
	{
		for (std::uint32_t i = 0; i < count; ++i)
		{
			SidecarEntry entry;
			std::int32_t zx = 0, zz = 0;
			std::uint64_t size = 0;
			if (!getRaw(in, zx) || !getRaw(in, zz) || !getRaw(in, entry.recipe) || !getRaw(in, entry.key) || !getRaw(in, size) || size > (1ull << 31))
				throw kworld::Error("truncated entry header");
			entry.zone = {zx, zz};
			std::string bytes(static_cast<std::size_t>(size), '\0');
			if (!in.read(bytes.data(), static_cast<std::streamsize>(size)))
				throw kworld::Error("truncated entry");
			if (entry.recipe != kNativeCacheRecipe)
			{
				log_("nav sidecar: zone " + std::to_string(zx) + "," + std::to_string(zz) + " is recipe " + std::to_string(entry.recipe) + ", this build " + std::to_string(kNativeCacheRecipe) + "; stale, rebaked");
				continue;
			}
			{ std::ofstream out(temp, std::ios::binary); out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); }
			const knav::NavConfig expected = knav::configForWorldZones(entry.zone, entry.zone);
			knav::NavConfig config;
			entry.tiles = knav::NavMesh::readTiles({temp}, zoneTiles(expected, entry.zone), config);
			if (!sameGrid(config, expected))
				throw kworld::Error("an entry is on another grid");
			sidecar_.push_back(std::move(entry));
		}
	} catch (const std::exception& e) {
		log_("nav sidecar: " + path + " unusable (" + e.what() + "); ignored, stood zones are baked");
		sidecar_.clear();
	}
	std::filesystem::remove(temp, error);
}

bool MeshNavigator::saveSidecar(const std::string& path) const
{
	std::error_code error;
	std::vector<const StoodBuilding*> zones;
	for (StoodBuilding& stood : stood_)
	{
		if (stood.key == 0 && !stood.pending && !stood.tiles.empty())
			stood.key = zoneCacheKey(stood.zone, {}); // an async stand skipped it (the save pays, the BUILD tick did not)
		if (stood.key != 0 && !stood.tiles.empty())
			zones.push_back(&stood);
	}
	if (zones.empty())
	{
		std::filesystem::remove(path, error); // no player building stands: no sidecar
		return true;
	}
	const std::string temp = path + ".tmp." + std::to_string(static_cast<long long>(::getpid()));
	const std::string tileTemp = temp + ".tiles";
	try
	{
		{
			std::ofstream out(temp, std::ios::binary);
			out.write("KNVZ", 4);
			putRaw<std::uint32_t>(out, kSidecarVersion);
			putRaw<std::uint32_t>(out, static_cast<std::uint32_t>(zones.size()));
			for (const StoodBuilding* stood : zones)
			{
				knav::NavConfig zoneConfig = knav::configForWorldZones(stood->zone, stood->zone);
				zoneConfig.groundAtW = true; // our bake's ground stands at W (knav NavConfig::groundAtW)
				knav::NavMesh::fromTiles(zoneConfig, stood->tiles).save(tileTemp);
				std::ifstream tileFile(tileTemp, std::ios::binary);
				const std::string bytes((std::istreambuf_iterator<char>(tileFile)), std::istreambuf_iterator<char>());
				putRaw<std::int32_t>(out, stood->zone.x);
				putRaw<std::int32_t>(out, stood->zone.z);
				putRaw<std::uint32_t>(out, kNativeCacheRecipe);
				putRaw<std::uint64_t>(out, stood->key);
				putRaw<std::uint64_t>(out, bytes.size());
				out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
			}
			if (!out)
				throw kworld::Error("write failed");
		}
		std::filesystem::rename(temp, path, error);
		if (error)
			throw kworld::Error(error.message());
	} catch (const std::exception& e) {
		std::filesystem::remove(temp, error);
		std::filesystem::remove(tileTemp, error);
		log_("nav sidecar: cannot write " + path + " (" + e.what() + ")");
		return false;
	}
	std::filesystem::remove(tileTemp, error);
	return true;
}

// The stood buildings of `zones` over the resident tiles (a patch: their rects' tiles go, the baked ones come).
void MeshNavigator::applyStood(const std::vector<kworld::ZoneCell>& zones) const
{
	for (const StoodBuilding& stood : stood_)
	{
		if (std::find_if(zones.begin(), zones.end(), [&](kworld::ZoneCell zone) { return zone.x == stood.zone.x && zone.z == stood.zone.z; }) == zones.end())
			continue;
		if (stood.pending)
			continue;
		std::set<std::pair<int, int>> spots;
		for (const knav::TileRect& rect : stood.rects)
			for (int z = rect.z0; z <= rect.z1; ++z)
				for (int x = rect.x0; x <= rect.x1; ++x)
					if (mesh_.tileView(x, z))
						spots.insert({x, z});
		std::vector<knav::TileCoord> removed;
		for (const auto& [x, z] : spots)
			removed.push_back({x, z});
		if (!removed.empty() || !stood.tiles.empty())
			++tileEpoch_;
		if (inLoad_)
			loadReplaced_ += removed.size();
		swapTiles(removed, stood.tiles);
	}
}

// ---- the game plan (kenshi-k16.7.599.3) ----

void MeshNavigator::planGame(const GamePlan& plan)
{
	if (!streaming() || resident_)
		return;
	// With a navmesh image in play the plan is edits on the base (docs/formats/NAVMESH_CACHE.md "Linked navmesh image" "Edits after the load"): makeResident runs it once
	// the base is in (the image's, or a classic load that writes one). Otherwise it runs now, before the load, as it always did.
	if (nativeSource_ && cacheOptions_.image != NavImageMode::Off && !cacheTree_.empty() && cacheOptions_.useManifest)
	{
		deferredPlan_ = plan;
		return;
	}
	planGameNow(plan, false);
}

void MeshNavigator::planGameNow(const GamePlan& plan, bool afterBase)
{
	if (gatherer() == nullptr)
		return;
	const auto cached = [&](const std::string& path)
	{
		std::error_code error;
		return std::filesystem::is_regular_file(path, error) || (!sharedTree_.empty() && std::filesystem::is_regular_file(sharedTree_ + path.substr(cacheTree_.size()), error));
	};
	// The zones one cell around each placement: their keys move when it joins the gatherer.
	std::set<int> around;
	for (const kworld::PlacedInstance& one : plan.placed)
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
			{
				const kworld::ZoneCell zone{one.positionCell.x + dx, one.positionCell.z + dz};
				if (validZone(zone))
					around.insert(kworld::zoneIndexOf(zone));
			}
	// A version in force is loaded from its cache entries only when the data knows it, every zone of it is cached (a miss bakes: that stays with the
	// tick's swap, after the server listens) and no placement is near it (the key then would differ from the swap's, taken with the placements in).
	std::map<std::string, std::string> usableVersions;
	for (const auto& [root, sid] : plan.townVersions)
		for (const kworld::TownVariant& variant : gatherer()->townVariants())
			if (variant.root == root && variant.sid == sid)
			{
				bool usable = !cacheTree_.empty();
				for (const kworld::ZoneCell zone : variant.zones)
					usable = usable && around.count(kworld::zoneIndexOf(zone)) == 0 && cached(cacheEntryPath("zonevar", zone.x, zone.z, zoneCacheKey(zone, {}, &variant)));
				if (usable)
					usableVersions[root] = sid;
				break;
			}
	// On the base the versions swap in last, after the buildings: the order of today's load (base, stand, swap), so the tiles' slots and link tables agree.
	const auto swapVersions = [&]
	{
		if (afterBase)
			for (const auto& [root, sid] : usableVersions)
				swapTownVariant(root, sid); // the zones of the version replace the base ones in the mesh
	};
	if (!afterBase)
	{
		const std::lock_guard<std::mutex> lock(townVersionMutex_);
		for (const auto& [root, sid] : usableVersions)
			townVersions_[root] = sid;
	}
	if (!plan.sidecar.empty())
		loadSidecar(plan.sidecar);
	if (plan.placed.empty())
	{
		swapVersions();
		return;
	}
	std::map<int, std::uint64_t> keys; // the base keys as they are before the placements join the gatherer: a zone key moves with them
	for (const int index : around)
	{
		const kworld::ZoneCell zone = kworld::zoneCellOfIndex(index);
		if (variantAt(zone) != nullptr)
			continue;
		const std::uint64_t key = baseZoneKey(zone);
		keys[index] = key;
		const std::string path = cacheEntryPath("zone", zone.x, zone.z, key);
		if (cached(path))
			continue;
		log_("nav plan: " + std::to_string(plan.placed.size()) + " saved buildings stand after the load (zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + " is not cached)");
		swapVersions();
		return;
	}
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		pinnedKeys_ = std::move(keys);
	}
	standBuildings(plan.placed);
	planned_ = plan.placed;
	swapVersions();
	log_("nav plan: " + std::to_string(plan.placed.size()) + " saved buildings stood before the load, " + std::to_string(sidecarHits_) + " zones from the sidecar");
}

// ---- alt-town variants (kenshi-k16.7.572) ----

const std::vector<kworld::TownVariant>& MeshNavigator::townVariants() const
{
	if (gatherer() == nullptr)
	{
		static const std::vector<kworld::TownVariant> none;
		return none;
	}
	return gatherer()->townVariants();
}

const kworld::TownVariant* MeshNavigator::variantAt(kworld::ZoneCell zone) const
{
	if (!gathererReady_.load(std::memory_order_acquire))
		return nullptr; // no town version without the gatherer (townVersions_ is set from its variants)
	const std::lock_guard<std::mutex> lock(townVersionMutex_);
	if (townVersions_.empty())
		return nullptr;
	for (const kworld::TownVariant& variant : gatherer()->townVariants())
	{
		const auto now = townVersions_.find(variant.root);
		if (now != townVersions_.end() && now->second == variant.sid
			&& std::find(variant.zones.begin(), variant.zones.end(), zone) != variant.zones.end())
			return &variant;
	}
	return nullptr;
}

// A variant zone's tiles (variant null: the base zone's): from the cache entry of that version, or baked and written. `written` is set when baked.
std::vector<knav::BakedTile> MeshNavigator::variantZoneTiles(kworld::ZoneCell zone, const kworld::TownVariant* variant, bool* written) const
{
	const knav::NavConfig config = knav::configForWorldZones(zone, zone);
	const std::string path = cacheTree_.empty() ? std::string{} : cacheEntryPath(variant != nullptr ? "zonevar" : "zone", zone.x, zone.z, variant != nullptr ? zoneCacheKey(zone, {}, variant) : baseZoneKey(zone));
	if (!path.empty())
		if (std::optional<std::vector<knav::BakedTile>> cached = readCacheEntry(path, config, zoneTiles(config, zone)))
			return std::move(*cached);
	std::vector<knav::BakedTile> tiles = variant != nullptr ? bakeNativeZoneFresh(zone, variant) : bakeNativeZone(zone);
	if (!path.empty())
		writeCacheEntry(path, config, tiles);
	if (written != nullptr)
		*written = true;
	return tiles;
}

MeshNavigator::VariantBakeStats MeshNavigator::bakeTownVariants(std::size_t part, std::size_t parts) const
{
	VariantBakeStats stats;
	if (cacheTree_.empty())
		return stats;
	std::size_t number = 0;
	for (const kworld::TownVariant& variant : townVariants())
	{
		if (variant.zones.empty() || number++ % parts != part)
			continue;
		++stats.variants;
		for (const kworld::ZoneCell zone : variant.zones)
		{
			bool written = false;
			const std::vector<knav::BakedTile> tiles = variantZoneTiles(zone, &variant, &written);
			++stats.zones;
			stats.written += written ? 1 : 0;
			std::error_code error;
			const auto size = std::filesystem::file_size(cacheEntryPath("zonevar", zone.x, zone.z, zoneCacheKey(zone, {}, &variant)), error);
			stats.bytes += error ? 0 : size;
			if (log_)
				log_("nav variant " + variant.sid + " (" + variant.root + ") zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + ": " + std::to_string(tiles.size())
					+ " tiles, " + (written ? "baked" : "cached"));
		}
	}
	return stats;
}

bool MeshNavigator::swapTownVariant(const std::string& rootSid, const std::string& sid) const
{
	const std::vector<kworld::TownVariant>& all = townVariants();
	const kworld::TownVariant* chosen = nullptr;
	std::set<int> zones;
	bool any = false;
	for (const kworld::TownVariant& variant : all)
	{
		if (variant.root != rootSid)
			continue;
		any = true;
		chosen = variant.sid == sid ? &variant : chosen;
		for (const kworld::ZoneCell zone : variant.zones)
			zones.insert(kworld::zoneIndexOf(zone));
	}
	if (!any)
		return false;
	if (chosen != nullptr && townVersion(rootSid) == sid)
		return true; // already in force (planGame, or an earlier swap): its zones loaded that version, nothing to replace
	{
		const std::lock_guard<std::mutex> lock(townVersionMutex_);
		if (chosen != nullptr)
			townVersions_[rootSid] = sid;
		else
			townVersions_.erase(rootSid);
	}
	const knav::NavConfig& config = mesh_.config();
	for (const int index : zones)
	{
		const kworld::ZoneCell zone = kworld::zoneCellOfIndex(index);
		if (zones_.count(index) == 0)
			continue; // not resident: it loads the version the town is in (applyStaleCheck)
		const kworld::TownVariant* version = variantAt(zone); // another town's variant may hold the zone too: the one in force
		const std::vector<knav::BakedTile> tiles = variantZoneTiles(zone, version);
		const knav::TileRect own = zoneTiles(config, zone);
		std::vector<knav::TileCoord> removed;
		for (int z = own.z0; z <= own.z1; ++z)
			for (int x = own.x0; x <= own.x1; ++x)
				if (mesh_.tileView(x, z))
					removed.push_back({x, z});
		++tileEpoch_;
		swapTiles(removed, tiles);
	}
	return true;
}

std::uint64_t MeshNavigator::residentZoneDigest(kworld::ZoneCell zone) const
{
	const knav::TileRect own = zoneTiles(mesh_.config(), zone);
	std::uint64_t hash = 14695981039346656037ull;
	bool any = false;
	for (int z = own.z0; z <= own.z1; ++z)
		for (int x = own.x0; x <= own.x1; ++x)
		{
			const auto tile = mesh_.tileView(x, z);
			if (!tile)
				continue;
			any = true;
			hash = cacheMix(hash, static_cast<std::uint64_t>(x));
			hash = cacheMix(hash, static_cast<std::uint64_t>(z));
			hash = cacheMix(hash, tile->data.data(), tile->data.size());
			for (const knav::DoorPoly& door : tile->doors)
				hash = cacheMix(hash, static_cast<std::uint64_t>(door.poly));
		}
	return any ? hash : 0;
}

std::string MeshNavigator::townVersion(const std::string& rootSid) const
{
	const std::lock_guard<std::mutex> lock(townVersionMutex_);
	const auto found = townVersions_.find(rootSid);
	return found == townVersions_.end() ? std::string() : found->second;
}

std::uint64_t MeshNavigator::bakedZoneDigest(kworld::ZoneCell zone) const
{
	std::uint64_t hash = 14695981039346656037ull;
	for (const knav::BakedTile& tile : bakeNativeZone(zone))
	{
		hash = cacheMix(hash, static_cast<std::uint64_t>(tile.x));
		hash = cacheMix(hash, static_cast<std::uint64_t>(tile.z));
		hash = cacheMix(hash, tile.data.data(), tile.data.size());
		for (const knav::DoorPoly& door : tile.doors)
		{
			hash = cacheMix(hash, static_cast<std::uint64_t>(door.poly));
			hash = cacheMix(hash, static_cast<std::uint64_t>(door.door));
		}
	}
	return hash;
}

std::uint32_t MeshNavigator::nativeCacheRecipe() { return kNativeCacheRecipe; }

std::uint64_t MeshNavigator::cacheKey(const NativeCacheOptions& cache)
{
	if (cache.worldKey == 0)
		return 0;
	// The solid features list (kworld::readSolidFeatures: sorted ids) shapes the bake, so it is part of the tree's key; an
	// empty or absent list folds a fixed marker. A bad list file reads as empty here (the collision library reports it).
	std::vector<std::string> ids;
	try { ids = kworld::readSolidFeatures(kworld::defaultSolidFeaturesPath()); }
	catch (const kworld::Error&) {}
	std::sort(ids.begin(), ids.end());
	std::uint64_t list = 14695981039346656037ull;
	for (const std::string& id : ids)
	{
		for (const char c : id)
			list = (list ^ static_cast<unsigned char>(c)) * 1099511628211ull;
		list = (list ^ '\n') * 1099511628211ull;
	}
	if (ids.empty())
		list = 0x736f6c6964e0e0e0ull; // "solid", no list
	return (cache.worldKey ^ list) * 1099511628211ull;
}

// The Detour tiles of the region (rx, rz) from the shipped navtiles: the conversion `knav_native OUT --region RX RZ` runs on
// disk, in memory (docs/formats/NAVMESH_CACHE.md "Runtime mesh"; the shipped tiles, the faces cut into 256 u tile polygons).
// A zone of margin each way brings an interior stored next door into the mesh, as the tool does. The tiles are the shipped
// meshes as converted; the original's stale-tile check (applyStaleCheck) replaces the ones a zone decision rejects.
std::vector<knav::BakedTile> MeshNavigator::convertNativeRegion(int rx, int rz) const
{
	const kworld::ZoneCell min{rx * knav::kRegionZones, rz * knav::kRegionZones};
	const std::lock_guard<std::mutex> lock(statsMutex_);
	for (int z = min.z; z < min.z + knav::kRegionZones; ++z)
		for (int x = min.x; x < min.x + knav::kRegionZones; ++x)
			staleReports_.erase(kworld::zoneIndexOf({ x, z })); // the region starts empty: its zones are generated (applyStaleCheck)
	return {}; // the shipped navtiles are no longer loaded or converted (kenshi-k16.7.189)
}

// ---- the disk cache (docs/formats/NAVMESH_CACHE.md "Patch cache") ----

void MeshNavigator::openNativeCache(const NativeCacheOptions& cache)
{
	cacheOptions_ = cache;
	cacheTree_.clear();
	sharedTree_.clear();
	if (!cache.enabled || cache.worldKey == 0)
		return; // off: no directory is touched
	const std::string root = cache.dir.empty() ? nativeCacheRoot([](const char* name) { return std::getenv(name); }) : cache.dir;
	if (root.empty())
		return;
	const std::string srcHash = (cache.bakeSrcHash.empty() ? std::string(KNAV_BAKE_SRC_HASH) : cache.bakeSrcHash).substr(0, 12);
	const std::string tree = root + "/w" + std::to_string(kNativeCacheRecipe) + (cache.lookupName ? "" : "_" + srcHash) + "_" + cacheHex(cacheKey(cache));
	std::error_code error;
	std::filesystem::create_directories(tree, error);
	if (error)
	{
		log_("nav cache: cannot create " + tree + " (" + error.message() + "); off");
		return;
	}
	cacheTree_ = tree;
	std::string shared = cache.sharedDir;
	if (shared.empty())
		if (const char* env = std::getenv("KENSHI_NAV_CACHE_SHARED"))
			shared = env;
	if (!shared.empty())
	{
		// The shared tree is found by recipe + world data alone (no source/compiler hash): another machine's or an edited
		// build's bake is the same mesh while the recipe stands (kenshi-k16.7.214).
		const std::string name = "/w" + std::to_string(kNativeCacheRecipe) + "_" + cacheHex(cacheKey(cache));
		std::error_code exists;
		if (std::filesystem::is_directory(shared + name, exists))
			sharedTree_ = shared + name;
	}
	pruneCacheRoot(root, tree.substr(root.size() + 1), cache.keepTrees != 0 ? cache.keepTrees : kNativeCacheKeep, log_);
}

std::vector<std::string> MeshNavigator::pruneCacheRoot(const std::string& root, const std::string& inUse, std::size_t keep,
	const std::function<void(const std::string&)>& log)
{
	namespace fs = std::filesystem;
	std::vector<std::string> removed;
	std::error_code error;
	fs::last_write_time(fs::path(root) / inUse, fs::file_time_type::clock::now(), error);
	std::vector<std::pair<fs::file_time_type, std::string>> trees;
	for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
	{
		const std::string name = it->path().filename().string();
		const std::size_t underscore = name.find('_');
		if (name.size() < 4 || name[0] != 'w' || underscore == std::string::npos || underscore < 2 || underscore + 1 >= name.size())
			continue;
		const bool digits = name.find_first_not_of("0123456789", 1) == underscore;
		const bool hex = name.find_first_not_of("0123456789abcdefABCDEF_", underscore + 1) == std::string::npos; // w<recipe>_<srcHash>_<world>: since k16.7.161 the tree has two hex parts
		std::error_code kind;
		if (!digits || !hex || !it->is_directory(kind) || it->is_symlink(kind))
			continue;
		const fs::file_time_type stamp = fs::last_write_time(it->path(), kind);
		if (!kind)
			trees.emplace_back(stamp, name);
	}
	std::sort(trees.begin(), trees.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
	// The 2 GB navmesh image is only worth its disk in the tree in use: the kept older trees lose theirs (the entries stay).
	for (std::size_t i = 0; i < trees.size() && i < keep; ++i)
	{
		std::error_code gone;
		if (trees[i].second != inUse && fs::remove(fs::path(root) / trees[i].second / "resident.knimg", gone) && log)
			log("nav cache: pruned the navmesh image of " + root + "/" + trees[i].second);
	}
	for (std::size_t i = keep; i < trees.size(); ++i)
	{
		if (trees[i].second == inUse)
			continue;
		std::error_code gone;
		fs::remove_all(fs::path(root) / trees[i].second, gone);
		if (log)
			log("nav cache: pruned " + root + "/" + trees[i].second + (gone ? " (" + gone.message() + ")" : std::string()));
		if (!gone)
			removed.push_back(trees[i].second);
	}
	return removed;
}

void MeshNavigator::logNativeCache() const
{
	if (cacheTree_.empty())
	{
		log_(!cacheOptions_.enabled ? std::string("nav cache: off")
			: cacheOptions_.worldKey == 0 ? std::string("nav cache: off (no load order key)")
			: std::string("nav cache: off (no usable directory)"));
		return;
	}
	std::string line = "nav cache " + cacheTree_ + (cacheStats_.sharedHits != 0 ? " (" + std::to_string(cacheStats_.sharedHits)
		+ " entries read from shared " + sharedTree_ + ")" : std::string()) + ": regions " + std::to_string(cacheStats_.regionHits) + " hit / "
		+ std::to_string(cacheStats_.regionMisses) + " miss, zones " + std::to_string(cacheStats_.zoneHits) + " hit / "
		+ std::to_string(cacheStats_.zoneMisses) + " miss, wrote " + std::to_string(cacheStats_.filesWritten) + " files ("
		+ std::to_string(cacheStats_.bytesWritten) + " B); key hash " + std::to_string(cacheStats_.keySeconds) + " s ("
		+ std::to_string(cacheStats_.keyFiles) + " tile files, " + std::to_string(cacheStats_.keyBytes) + " B), entry read "
		+ std::to_string(cacheStats_.readSeconds) + " s (" + std::to_string(cacheStats_.readFiles) + " files, "
		+ std::to_string(cacheStats_.readBytes) + " B), convert/bake + write " + std::to_string(cacheStats_.convertSeconds) + " s";
	if (cacheStats_.loadFailures != 0)
		line += ", " + std::to_string(cacheStats_.loadFailures) + " unusable rebuilt";
	log_(line);
}

std::string MeshNavigator::cacheEntryPath(const char* kind, int x, int z, std::uint64_t key) const
{
	return cacheTree_ + "/" + kind + "_" + std::to_string(x) + "_" + std::to_string(z) + "_" + cacheHex(key) + ".knav";
}

// The key of a converted region: the bytes of the shipped tile files the conversion reads, its 16 zones plus the one-zone ring
// (a missing file mixes a marker). The conversion is a pure function of them and the code's version.
std::uint64_t MeshNavigator::regionCacheKey(int rx, int rz) const
{
	std::uint64_t hash = 14695981039346656037ull;
	hash = cacheMix(hash, static_cast<std::uint64_t>(kNativeCacheRecipe));
	const kworld::ZoneCell min{rx * knav::kRegionZones, rz * knav::kRegionZones};
	const kworld::ZoneCell max{min.x + knav::kRegionZones - 1, min.z + knav::kRegionZones - 1};
	std::array<char, 1 << 16> block;
	const CacheClock::time_point start = CacheClock::now();
	for (int j = std::max(min.z - 1, 0); j <= std::min(max.z + 1, kworld::kZoneCellsPerAxis - 1); ++j)
	{
		for (int i = std::max(min.x - 1, 0); i <= std::min(max.x + 1, kworld::kZoneCellsPerAxis - 1); ++i)
		{
			hash = cacheMix(hash, static_cast<std::uint64_t>(i));
			hash = cacheMix(hash, static_cast<std::uint64_t>(j));
			std::ifstream in(nativeDir_ + "/tile" + std::to_string(i) + "." + std::to_string(j) + ".hkt", std::ios::binary);
			if (!in)
			{
				const std::uint8_t missing = 0xff;
				hash = cacheMix(hash, &missing, 1);
				continue;
			}
			while (in)
			{
				in.read(block.data(), static_cast<std::streamsize>(block.size()));
				const std::streamsize got = in.gcount();
				if (got <= 0)
					break;
				hash = cacheMix(hash, block.data(), static_cast<std::size_t>(got));
				{ const std::lock_guard<std::mutex> statsLock(statsMutex_); cacheStats_.keyBytes += static_cast<std::size_t>(got); }
			}
			{ const std::lock_guard<std::mutex> statsLock(statsMutex_); ++cacheStats_.keyFiles; }
		}
	}
	{ const std::lock_guard<std::mutex> statsLock(statsMutex_); cacheStats_.keySeconds += secondsSince(start); }
	return hash;
}

// The key of a zone's bake: its recomputed zone hash and its interiors' (ours, not the shipped tile's stored ones: the bake is
// a function of the current world). The interiors are sorted by uid, so the tile's file order cannot split one bake into two
// entries; the zone hash folds neither the children nor the furniture, which is why the interiors are in it.
std::uint64_t MeshNavigator::zoneCacheKey(kworld::ZoneCell zone, const std::vector<std::uint64_t>& interiorUids, const kworld::TownVariant* variant) const
{
	if (gatherer() == nullptr)
		return 0;
#if KSIM_DEV
	const auto keyStart = std::chrono::steady_clock::now();
#endif
	std::uint64_t hash = 14695981039346656037ull;
	hash = cacheMix(hash, static_cast<std::uint64_t>(kNativeCacheRecipe));
	std::vector<std::uint64_t> uids = interiorUids;
	std::sort(uids.begin(), uids.end());
	{
		const std::lock_guard<std::mutex> data(dataMutex_); // the hash source is one unshared cache; the gather below runs outside it
		const kworld::NavHashSource::ZoneHashes hashes = hashSource_->zone(zone);
		hash = cacheMix(hash, static_cast<std::uint64_t>(hashes.hash.value_or(0)));
		hash = cacheMix(hash, static_cast<std::uint64_t>(hashes.hash.has_value() ? 1u : 0u));
		for (const std::uint64_t uid : uids)
		{
			const kworld::NavHashSource::InteriorHashes interior = hashSource_->interior(zone, uid);
			hash = cacheMix(hash, uid);
			hash = cacheMix(hash, static_cast<std::uint64_t>(interior.hash.value_or(0)));
			hash = cacheMix(hash, static_cast<std::uint64_t>(interior.basis));
		}
	}
	// What the bake reads beyond the placements' integer positions: the gathered geometry (collision meshes, rotation, scale,
	// furniture, foliage; the 3 x 3 zones the bake gathers) and the heightmap file's content (not its stamp: a copy on another host keys the same).
#if KSIM_DEV
	const auto gatherStart = std::chrono::steady_clock::now();
#endif
	const kworld::AreaGeometry gatheredArea = gatherer()->gather(zone, zone, variant);
	hash = cacheMix(hash, kworld::areaDigest(gatheredArea));
	if (variant != nullptr)
	{
		// the variant is part of the key (the base key is left as it was): its town and its record
		hash = cacheMix(hash, variant->root.data(), variant->root.size());
		hash = cacheMix(hash, variant->sid.data(), variant->sid.size());
	}
#if KSIM_DEV
	const auto gatherEnd = std::chrono::steady_clock::now();
#endif
	hash = cacheMix(hash, heightmapDigest(terrain_->path()));
#if KSIM_DEV
	{
		const std::lock_guard<std::mutex> statsLock(statsMutex_);
		cacheStats_.zoneKeySeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - keyStart).count();
		cacheStats_.zoneGatherSeconds += std::chrono::duration<double>(gatherEnd - gatherStart).count();
		++cacheStats_.zoneKeys;
	}
#endif
	return hash;
}

// A cache entry's tiles, or nullopt on a miss. An entry that fails to load (truncated, another version, another grid) is
// deleted and logged: never a crash, and never a silent fallback that hides a bad file.
std::optional<std::vector<knav::BakedTile>> MeshNavigator::readCacheEntry(const std::string& path, const knav::NavConfig& expected,
	const knav::TileRect& keep) const
{
	if (cacheTree_.empty())
		return std::nullopt;
	std::error_code error;
	bool shared = false;
	std::string readPath = path;
	if (!std::filesystem::is_regular_file(path, error))
	{
		if (sharedTree_.empty())
			return std::nullopt;
		readPath = sharedTree_ + path.substr(cacheTree_.size());
		if (!std::filesystem::is_regular_file(readPath, error))
			return std::nullopt;
		shared = true;
	}
	const CacheClock::time_point start = CacheClock::now();
	try
	{
		knav::NavConfig config;
		std::vector<knav::BakedTile> tiles = knav::NavMesh::readTiles({ readPath }, keep, config);
		if (!sameGrid(config, expected))
			throw kworld::Error("the entry is on another grid");
		for (const knav::BakedTile& tile : tiles)
			if (!keep.contains(tile.x, tile.z))
				throw kworld::Error("a tile lies outside its window");
		{
			const std::lock_guard<std::mutex> statsLock(statsMutex_);
			++cacheStats_.readFiles;
			if (shared)
				++cacheStats_.sharedHits;
			cacheStats_.readBytes += static_cast<std::size_t>(std::filesystem::file_size(readPath, error));
			cacheStats_.readSeconds += secondsSince(start);
		}
		if (!shared) // the prune's recency: an entry read within the last ten minutes is not touched again
		{
			std::error_code stamp;
			const auto now = std::filesystem::file_time_type::clock::now();
			if (now - std::filesystem::last_write_time(path, stamp) > std::chrono::minutes(10))
				std::filesystem::last_write_time(path, now, stamp);
		}
		return tiles;
	} catch (const std::exception& e) {
		{
			const std::lock_guard<std::mutex> statsLock(statsMutex_);
			++cacheStats_.loadFailures;
			cacheStats_.readSeconds += secondsSince(start);
		}
		log_("nav cache: unusable entry " + readPath + " (" + e.what() + "); " + (shared ? "ignoring (shared, read-only) and rebuilding" : "deleting and rebuilding"));
		if (!shared)
			std::filesystem::remove(path, error);
		return std::nullopt;
	}
}

// Writes tiles as one entry: a temp file, then a rename, so a reader never sees a partial one. A failed write only costs the
// next open a rebuild.
bool MeshNavigator::writeCacheEntry(const std::string& path, const knav::NavConfig& config,
	const std::vector<knav::BakedTile>& tiles) const
{
	if (cacheTree_.empty())
		return false;
	const std::string temp = path + ".tmp." + std::to_string(static_cast<long long>(::getpid()));
	try
	{
		knav::NavConfig written = config;
		written.groundAtW = true; // our bake's ground stands at W (knav NavConfig::groundAtW)
		written.groundMap = terrain_ != nullptr ? terrain_->path() : std::string{};
		knav::NavMesh::fromTiles(written, tiles).save(temp);
		std::error_code error;
		const std::uintmax_t bytes = std::filesystem::file_size(temp, error);
		std::filesystem::rename(temp, path, error);
		if (error)
		{
			std::filesystem::remove(temp, error);
			log_("nav cache: cannot write " + path + " (" + error.message() + ")");
			return false;
		}
		{ const std::lock_guard<std::mutex> statsLock(statsMutex_); ++cacheStats_.filesWritten; }
		{ const std::lock_guard<std::mutex> statsLock(statsMutex_); cacheStats_.bytesWritten += static_cast<std::size_t>(bytes); }
		return true;
	} catch (const std::exception& e) {
		std::error_code error;
		std::filesystem::remove(temp, error);
		log_("nav cache: cannot write " + path + " (" + e.what() + ")");
		return false;
	}
}

// A zone's tiles from our own generators (knav::bakeZone: knav::ground + knav::surfgen; kenshi-k16.7.189): from the disk cache
// (docs/formats/NAVMESH_CACHE.md "Patch cache") or baked and written, replacing whatever the region holds for the zone. The shipped
// navtiles are not read. The decision is recorded (NativeTileReport) once per zone (a second call is a no-op).
bool MeshNavigator::applyStaleCheck(std::vector<knav::BakedTile>& tiles, kworld::ZoneCell zone, std::mutex* tilesLock) const
{
	const int key = kworld::zoneIndexOf(zone);
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		if (staleReports_.count(key) != 0)
			return false;
	}
#if KSIM_PROFILE
	const knav::measure::LoadScope loadScope(knav::measure::kLoadStale);
#endif
	const auto start = std::chrono::steady_clock::now();
	const knav::NavConfig config = knav::configForWorldZones(zone, zone);
	const knav::TileRect own = zoneTiles(config, zone);
	const kworld::TownVariant* version = variantAt(zone); // the zone of a town already in an alt version loads that version
	const std::string path = cacheTree_.empty() ? std::string{} : cacheEntryPath(version != nullptr ? "zonevar" : "zone", zone.x, zone.z, version != nullptr ? zoneCacheKey(zone, {}, version) : baseZoneKey(zone));
	std::vector<knav::BakedTile> bake;
	bool loaded = false;
	if (!path.empty())
	{
		if (std::optional<std::vector<knav::BakedTile>> cached = readCacheEntry(path, config, own))
		{
			{ const std::lock_guard<std::mutex> statsLock(statsMutex_); ++cacheStats_.zoneHits; }
			bake = std::move(*cached);
			loaded = true;
		} else {
			const std::lock_guard<std::mutex> statsLock(statsMutex_);
			++cacheStats_.zoneMisses;
		}
	}
	if (!loaded)
	{
		const CacheClock::time_point bakeStart = CacheClock::now();
		bake = version != nullptr ? bakeNativeZoneFresh(zone, version) : bakeNativeZone(zone);
		if (!path.empty())
			writeCacheEntry(path, config, bake);
		const std::lock_guard<std::mutex> statsLock(statsMutex_);
		cacheStats_.convertSeconds += secondsSince(bakeStart);
	}
	// The zone's tiles leave the region and our bake's take their place, in one step under the region's lock (a reader of a
	// neighbouring zone never sees the gap); the bake itself was made before it, outside the lock.
	std::unique_lock<std::mutex> tilesGuard;
	if (tilesLock != nullptr)
		tilesGuard = std::unique_lock<std::mutex>(*tilesLock);
	std::erase_if(tiles, [&](const knav::BakedTile& tile) { return own.contains(tile.x, tile.z); });
	NativeTileReport report;
	report.zone = zone;
	report.decision.choice = NativeChoice::Rebaked;
	report.decision.reason = "generated";
	report.fromCache = loaded;
	for (knav::BakedTile& tile : bake)
	{
		report.rebaked.push_back({ tile.x, tile.z });
		tiles.push_back(std::move(tile));
	}
	tilesGuard = {};
	const std::lock_guard<std::mutex> statsLock(statsMutex_);
	++staleStats_.zonesScanned;
	++(loaded ? staleStats_.zonesCached : staleStats_.zonesRebaked);
	staleStats_.tilesRebaked += report.rebaked.size();
	staleStats_.checkMs += msSince(start);
	staleReports_[key] = std::move(report);
	return true;
}

// ---- the whole-tree manifest (kenshi-k16.7.599.1; docs/formats/NAVMESH_CACHE.md "Manifest") ----

std::string MeshNavigator::manifestPath(bool shared) const
{
	return (shared ? sharedTree_ : cacheTree_) + "/manifest.knm";
}

void MeshNavigator::openManifest()
{
	manifestState_ = ManifestState::None;
	zoneKeys_.assign(static_cast<std::size_t>(kworld::kZoneCellsPerAxis) * kworld::kZoneCellsPerAxis, 0);
	if (cacheTree_.empty() || !cacheOptions_.useManifest)
		return;
	std::optional<NavManifest> found = readNavManifest(manifestPath(false));
	if (!found && !sharedTree_.empty())
		found = readNavManifest(manifestPath(true));
	if (!found)
	{
		manifestState_ = ManifestState::Missing;
		log_("nav cache manifest: none in " + cacheTree_ + "; every zone's key is checked at load");
		return;
	}
	const CacheClock::time_point start = CacheClock::now();
	const std::uint64_t key = navManifestKey(dataDir_, kNativeCacheRecipe, cacheKey(cacheOptions_), found->models);
	manifestSeconds_ = secondsSince(start);
	char text[160];
	if (key != found->key || found->zones.size() != zoneKeys_.size())
	{
		manifestState_ = ManifestState::Mismatch;
		std::snprintf(text, sizeof text, "nav cache manifest: key %016llx, the tree's is %016llx (%.1f s): the data changed; every zone's key is checked at load",
			static_cast<unsigned long long>(key), static_cast<unsigned long long>(found->key), manifestSeconds_);
		log_(text);
		return;
	}
	manifestState_ = ManifestState::Trusted;
	manifestKey_ = key;
	zoneKeys_ = std::move(found->zones);
	manifestModels_ = std::move(found->models);
	std::snprintf(text, sizeof text, "nav cache manifest: key %016llx matches (%.1f s, %zu model files): zone keys trusted, rechecked in the background",
		static_cast<unsigned long long>(key), manifestSeconds_, manifestModels_.size());
	log_(text);
}

std::uint64_t MeshNavigator::baseZoneKey(kworld::ZoneCell zone) const
{
	const std::size_t index = static_cast<std::size_t>(kworld::zoneIndexOf(zone));
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		const auto pinned = pinnedKeys_.find(static_cast<int>(index));
		if (pinned != pinnedKeys_.end())
			return pinned->second; // planGame's: taken before the placements joined the gatherer
	}
	if (manifestState_ == ManifestState::Trusted)
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		if (index < zoneKeys_.size() && zoneKeys_[index] != 0)
			return zoneKeys_[index];
	}
	const std::uint64_t key = zoneCacheKey(zone, {});
	const std::lock_guard<std::mutex> lock(statsMutex_);
	if (index < zoneKeys_.size() && key != 0)
		zoneKeys_[index] = key;
	return key;
}

bool MeshNavigator::writeManifest(const std::vector<kworld::ZoneCell>& zones, int threads) const
{
	if (cacheTree_.empty() || gatherer() == nullptr)
		return false;
	std::vector<kworld::ZoneCell> todo;
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		for (const kworld::ZoneCell zone : zones)
			if (zoneKeys_[static_cast<std::size_t>(kworld::zoneIndexOf(zone))] == 0)
				todo.push_back(zone);
	}
	std::atomic<std::size_t> next{ 0 };
	const auto work = [&]
	{
		for (std::size_t i; (i = next++) < todo.size();)
			baseZoneKey(todo[i]);
	};
	std::vector<std::thread> pool;
	for (int t = 1; t < threads; ++t)
		pool.emplace_back(work);
	work();
	for (std::thread& thread : pool)
		thread.join();
	NavManifest manifest;
	manifest.zones.assign(zoneKeys_.size(), 0);
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		for (const kworld::ZoneCell zone : zones)
		{
			const std::size_t index = static_cast<std::size_t>(kworld::zoneIndexOf(zone));
			const std::uint64_t key = zoneKeys_[index];
			std::error_code error;
			const std::string path = cacheEntryPath("zone", zone.x, zone.z, key);
			if (key == 0 || !(std::filesystem::is_regular_file(path, error)
				|| (!sharedTree_.empty() && std::filesystem::is_regular_file(sharedTree_ + path.substr(cacheTree_.size()), error))))
			{
				log_("nav cache manifest: not written: zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + " has no entry for its key");
				return false;
			}
			manifest.zones[index] = key;
		}
	}
	std::set<std::string> models(manifestModels_.begin(), manifestModels_.end());
	const std::filesystem::path root(dataDir_);
	for (const std::string& file : gatherer()->usedModelFiles())
	{
		const std::string relative = std::filesystem::path(file).lexically_relative(root).generic_string();
		if (!relative.empty() && relative.rfind("..", 0) != 0)
			models.insert(relative);
	}
	manifest.models.assign(models.begin(), models.end());
	manifest.key = navManifestKey(dataDir_, kNativeCacheRecipe, cacheKey(cacheOptions_), manifest.models);
	if (!writeNavManifest(manifestPath(false), manifest))
	{
		log_("nav cache manifest: cannot write " + manifestPath(false));
		return false;
	}
	log_("nav cache manifest: written for " + std::to_string(zones.size()) + " zones, " + std::to_string(manifest.models.size()) + " model files");
	return true;
}

void MeshNavigator::startRecheck(const std::vector<kworld::ZoneCell>& zones)
{
	if (recheckThread_.joinable())
		return;
	const bool recheck = manifestState_ == ManifestState::Trusted;
	if (!recheck && !imageVerifyPending_)
		return;
	recheckThread_ = std::thread([this, zones, recheck]
	{
		if (imageVerifyPending_)
		{
			lowerBakeThread();
			imageVerifyPending_ = false;
			verifyImageInBackground();
		}
		if (recheck)
			recheckRun(zones);
	});
}

void MeshNavigator::waitRecheck()
{
	if (recheckThread_.joinable())
		recheckThread_.join();
}

MeshNavigator::RecheckStats MeshNavigator::recheckStats() const
{
	const std::lock_guard<std::mutex> lock(recheckMutex_);
	return recheckStats_;
}

// The trusted manifest's keys against the data as it is: the original per-zone check, off the load. A zone whose key moved is rebaked and
// written; the tick swaps it in (applyRecheckSwaps).
void MeshNavigator::recheckRun(std::vector<kworld::ZoneCell> zones)
{
	lowerBakeThread();
	const CacheClock::time_point start = CacheClock::now();
	RecheckStats stats;
	std::size_t sinceDrop = 0;
	try
	{
		for (const kworld::ZoneCell zone : zones)
		{
			if (recheckStop_)
				break;
			const std::size_t index = static_cast<std::size_t>(kworld::zoneIndexOf(zone));
			const std::uint64_t now = zoneCacheKey(zone, {});
			std::uint64_t before = 0;
			{
				const std::lock_guard<std::mutex> lock(statsMutex_);
				before = zoneKeys_[index];
			}
			++stats.checked;
			if (before != now && before != 0)
			{
				char text[200];
				if (placementsAdded_ != 0)
				{
					++stats.skipped; // a stood building moves the key too: the stand's own overlay handles that zone
					std::snprintf(text, sizeof text, "nav cache recheck: zone %d,%d key differs with stood buildings in the world: left as loaded", zone.x, zone.z);
					log_(text);
				} else {
					std::snprintf(text, sizeof text, "nav cache recheck: zone %d,%d key moved (manifest %016llx, now %016llx): rebaking and swapping in",
						zone.x, zone.z, static_cast<unsigned long long>(before), static_cast<unsigned long long>(now));
					log_(text);
					std::vector<knav::BakedTile> tiles = bakeNativeZoneFresh(zone);
					writeCacheEntry(cacheEntryPath("zone", zone.x, zone.z, now), knav::configForWorldZones(zone, zone), tiles);
					{
						const std::lock_guard<std::mutex> lock(statsMutex_);
						zoneKeys_[index] = now;
					}
					{
						const std::lock_guard<std::mutex> lock(recheckMutex_);
						recheckSwaps_.emplace_back(zone, std::move(tiles));
					}
					recheckReady_ = true;
					++stats.stale;
				}
			}
			if (++sinceDrop >= 64) // the hash source and the gatherer keep what they read: a world pass would hold gigabytes
			{
				sinceDrop = 0;
				{
					const std::lock_guard<std::mutex> data(dataMutex_);
					if (hashSource_)
						hashSource_->dropCaches();
				}
				gatherer()->dropCaches();
			}
			const std::lock_guard<std::mutex> lock(recheckMutex_);
			recheckStats_ = stats;
		}
	} catch (const std::exception& e) {
		log_(std::string("nav cache recheck: failed: ") + e.what());
	}
	stats.seconds = secondsSince(start);
	if (stats.stale != 0 && stats.skipped == 0 && !recheckStop_)
		writeManifest(zones); // the data moved: the next start trusts the new keys
	char text[200];
	std::snprintf(text, sizeof text, "nav cache recheck: %zu zones checked in %.1f s, %zu stale rebaked, %zu left as loaded", stats.checked, stats.seconds, stats.stale, stats.skipped);
	log_(text);
	stats.done = true;
	const std::lock_guard<std::mutex> lock(recheckMutex_);
	recheckStats_ = stats;
}

void MeshNavigator::applyRecheckSwaps() const
{
	if (!recheckReady_.load(std::memory_order_relaxed))
		return;
	std::vector<std::pair<kworld::ZoneCell, std::vector<knav::BakedTile>>> swaps;
	{
		const std::lock_guard<std::mutex> lock(recheckMutex_);
		swaps.swap(recheckSwaps_);
		recheckReady_ = false;
	}
	for (auto& [zone, tiles] : swaps)
	{
		const knav::TileRect own = zoneTiles(mesh_.config(), zone);
		std::vector<knav::TileCoord> removed;
		for (int z = own.z0; z <= own.z1; ++z)
			for (int x = own.x0; x <= own.x1; ++x)
				if (mesh_.tileView(x, z))
					removed.push_back({x, z});
		++tileEpoch_;
		swapTiles(removed, std::move(tiles));
	}
}

// ---- the bake pool (Background) ----

struct MeshNavigator::BgRegion
{
	std::mutex mutex; // tiles (a job's stale check and the tick's copy)
	bool converted = false;
	std::vector<knav::BakedTile> tiles;
	int active = 0; // jobs queued or running for its zones (under bgMutex_)
	bool worldOnly = true; // only the world pass has asked for its zones (under bgMutex_): it goes when its jobs are done
};

namespace
{
int regionKeyOfZone(kworld::ZoneCell zone)
{
	return zone.z / knav::kRegionZones * (kworld::kZoneCellsPerAxis / knav::kRegionZones) + zone.x / knav::kRegionZones;
}
// Pool priorities: a coverage's wanted zone, a prefetch, then the world pass (kPrioWorld - rank).
constexpr int kPrioUrgent = 1 << 30;
constexpr int kPrioPrefetch = 1 << 29;
constexpr int kPrioWorld = 1 << 28;
constexpr std::size_t kWorldOrderKept = 8192;
constexpr int kPrunePoolKey = -1;
} // namespace

// Queues the zone's job (once: a zone that is queued, running or ready only has its priority raised). `priority`: kPrioUrgent a coverage
// wants it, kPrioPrefetch a prefetch, kPrioWorld - rank the world pass (`world`: it does not count as a request for the zone).
void MeshNavigator::bgSubmit(kworld::ZoneCell zone, int priority, bool world) const
{
	const int index = kworld::zoneIndexOf(zone);
	const std::lock_guard<std::mutex> lock(bgMutex_);
	if (pool_ == nullptr)
		pool_ = std::make_unique<BakePool>(bakeThreads_, cacheOptions_.bakePriority);
	const auto found = bgZones_.find(index);
	if (found != bgZones_.end() && !world)
	{
		found->second.touched = std::chrono::steady_clock::now();
		found->second.world = false;
		bgRegions_[regionKeyOfZone(zone)]->worldOnly = false;
	}
	if (found != bgZones_.end() && found->second.state != BgZone::State::Queued)
		return; // running, ready or failed
	if (found == bgZones_.end())
	{
		BgZone& entry = bgZones_[index];
		entry.priority = priority;
		entry.world = world;
		if (!world)
			entry.wanted = entry.touched = std::chrono::steady_clock::now();
		std::shared_ptr<BgRegion>& region = bgRegions_[regionKeyOfZone(zone)];
		if (region == nullptr)
			region = std::make_shared<BgRegion>();
		if (!world)
			region->worldOnly = false;
		++region->active;
	}
	pool_->submit(index, priority, [this, zone] { bgJob(zone); });
}

// A pool job: the zone's region is converted (once per region), the stale check runs on it and the zone is ready. Nothing here
// touches the mesh, the door book or the sim.
void MeshNavigator::bgJob(kworld::ZoneCell zone) const
{
	if (cacheOptions_.jobHook)
		cacheOptions_.jobHook(zone);
	const int index = kworld::zoneIndexOf(zone);
	std::shared_ptr<BgRegion> region;
	bool worldJob = false;
	bool worldOnly = false;
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		const auto found = bgZones_.find(index);
		if (found == bgZones_.end() || found->second.state != BgZone::State::Queued)
			return; // a duplicate of a job that already ran
		worldOnly = found->second.world;
	}
	// The key check runs with no bgMutex_ held: zoneCacheKey takes dataMutex_ and may gather (the tick thread takes bgMutex_ every tick).
	const bool cached = worldOnly && zoneCached(zone);
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		const auto found = bgZones_.find(index);
		if (found == bgZones_.end() || found->second.state != BgZone::State::Queued)
			return;
		region = bgRegions_[regionKeyOfZone(zone)];
		if (cached && found->second.world) // still nobody but the world pass (a coverage that asked meanwhile gets the normal job)
		{
			// Warm: its entry is on disk (a key check, no region conversion, no read). The bookkeeping goes; a coverage that wants the
			// zone later queues its own job.
			worldDone_.insert(index);
			++worldSkipped_;
			bgZones_.erase(found);
			if (--region->active == 0 && region->worldOnly)
				bgRetireRegion(regionKeyOfZone(zone));
			bgDone_.notify_all();
			return;
		}
		worldJob = found->second.world;
		found->second.state = BgZone::State::Running;
	}
	BgZone::State result = BgZone::State::Ready;
	try
	{
		{
			const std::lock_guard<std::mutex> lock(region->mutex);
			if (!region->converted)
			{
				region->tiles = convertNativeRegion(zone.x / knav::kRegionZones, zone.z / knav::kRegionZones);
				region->converted = true;
				worldConverted_ += worldJob ? 1 : 0;
			}
		}
		applyStaleCheck(region->tiles, zone, &region->mutex);
	} catch (const std::exception& e) {
		log_("native zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + ": the bake failed: " + e.what());
		result = BgZone::State::Failed;
	}
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		bgZones_[index].state = result;
		--region->active;
		if (worldQueued_.count(index) != 0)
		{
			if (worldOrder_.size() >= kWorldOrderKept)
				worldOrder_.erase(worldOrder_.begin());
			worldOrder_.push_back(index);
			worldFailed_ += result == BgZone::State::Failed ? 1 : 0;
		}
		if (region->active == 0 && region->worldOnly)
			bgRetireRegion(regionKeyOfZone(zone)); // nobody asked for it but the world pass: the cache holds it now
	}
	bgDone_.notify_all();
}

bool MeshNavigator::zoneReady(kworld::ZoneCell zone) const
{
	const std::lock_guard<std::mutex> lock(bgMutex_);
	const auto found = bgZones_.find(kworld::zoneIndexOf(zone));
	return found != bgZones_.end() && found->second.state == BgZone::State::Ready;
}

// The coverage wants a zone that is not ready: logs the wait once. False when its bake failed (it never will be ready).
bool MeshNavigator::bgNoteWait(kworld::ZoneCell zone) const
{
	const std::lock_guard<std::mutex> lock(bgMutex_);
	BgZone& entry = bgZones_[kworld::zoneIndexOf(zone)];
	if (entry.state == BgZone::State::Failed)
		return false;
	entry.waitedFor = true;
	if (!entry.logged && log_)
	{
		entry.logged = true;
		log_("native zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + " wanted, not ready: queued first (bake backlog "
			+ std::to_string(pool_ != nullptr ? pool_->backlog() : 0) + ")");
	}
	return true;
}

void MeshNavigator::bgWait(kworld::ZoneCell zone) const
{
	std::unique_lock<std::mutex> lock(bgMutex_);
	const int index = kworld::zoneIndexOf(zone);
	bgDone_.wait(lock, [&] { const BgZone::State state = bgZones_[index].state; return state == BgZone::State::Ready || state == BgZone::State::Failed; });
	if (bgZones_[index].state == BgZone::State::Failed)
		throw kworld::Error("native zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + ": the bake failed");
}

// The region's tiles as they stand now (the stale checks of its ready zones applied), copied under its lock.
std::vector<knav::BakedTile> MeshNavigator::bgRegionTiles(int regionKey) const
{
	std::shared_ptr<BgRegion> region;
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		region = bgRegions_.at(regionKey);
	}
	const std::lock_guard<std::mutex> lock(region->mutex);
	return region->tiles;
}

// After a coverage change: the waits that ended are logged, and the regions nobody needs go (with their ready zones, which come
// back as a cache hit): those with a resident zone or a job stay, and the two most recently used besides.
void MeshNavigator::bgJoined(const std::vector<kworld::ZoneCell>& joined) const
{
	const auto now = std::chrono::steady_clock::now();
	std::vector<std::string> lines;
	std::set<int> keep;
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		for (const kworld::ZoneCell zone : joined)
		{
			BgZone& entry = bgZones_[kworld::zoneIndexOf(zone)];
			if (!entry.waitedFor)
				continue;
			entry.waitedFor = false;
			lines.push_back("native zone " + std::to_string(zone.x) + "," + std::to_string(zone.z) + " joined after "
				+ std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - entry.wanted).count()) + " ms in the bake queue");
		}
		for (const int index : zones_)
			keep.insert(regionKeyOfZone(kworld::zoneCellOfIndex(index)));
		for (const auto& [key, region] : bgRegions_) // a job in flight keeps its region
			if (region->active > 0)
				keep.insert(key);
		for (const auto& [index, entry] : bgZones_) // so does a zone asked for lately (a prefetch that is ready, waiting for its turn)
			if (now - entry.touched < std::chrono::seconds(60))
				keep.insert(regionKeyOfZone(kworld::zoneCellOfIndex(index)));
		int extra = 0;
		for (const int key : bgRecent_)
			if (keep.count(key) == 0 && extra++ < 2)
				keep.insert(key);
		for (auto it = bgRegions_.begin(); it != bgRegions_.end();)
			it = keep.count(it->first) != 0 ? std::next(it) : bgRegions_.erase(it);
		for (auto it = bgZones_.begin(); it != bgZones_.end();)
		{
			if (bgRegions_.count(regionKeyOfZone(kworld::zoneCellOfIndex(it->first))) != 0)
			{
				++it;
				continue;
			}
			if (worldQueued_.count(it->first) != 0)
				worldDone_.insert(it->first);
			it = bgZones_.erase(it);
		}
		bgRecent_.erase(std::remove_if(bgRecent_.begin(), bgRecent_.end(),
			[&](int key) { return bgRegions_.count(key) == 0; }), bgRecent_.end());
	}
	for (const std::string& line : lines)
		log_(line);
}

// A region whose jobs are all done and that only the world pass asked for: its converted tiles and its zones' bookkeeping go (bgMutex_
// held). A coverage that wants one of its zones later queues a cache-hit job again.
void MeshNavigator::bgRetireRegion(int regionKey) const
{
	for (auto it = bgZones_.begin(); it != bgZones_.end();)
	{
		if (regionKeyOfZone(kworld::zoneCellOfIndex(it->first)) != regionKey)
		{
			++it;
			continue;
		}
		if (worldQueued_.count(it->first) != 0)
			worldDone_.insert(it->first);
		it = bgZones_.erase(it);
	}
	bgRegions_.erase(regionKey);
}

// The zone's cache entry exists in the private or the shared tree (the file name carries the key: a key check, no read).
bool MeshNavigator::zoneCached(kworld::ZoneCell zone) const
{
	if (cacheTree_.empty())
		return false;
	const std::string path = cacheEntryPath("zone", zone.x, zone.z, baseZoneKey(zone));
	std::error_code error;
	return std::filesystem::is_regular_file(path, error)
		|| (!sharedTree_.empty() && std::filesystem::is_regular_file(sharedTree_ + path.substr(cacheTree_.size()), error));
}

bool MeshNavigator::queueWorld(const std::vector<kworld::ZoneCell>& ordered) const
{
	if (!nativeSource_ || !background_ || resident_)
		return false;
	const auto now = std::chrono::steady_clock::now();
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		if (worldSorted_ != std::chrono::steady_clock::time_point{} && now - worldSorted_ < std::chrono::seconds(1))
			return false;
		worldSorted_ = now;
	}
	std::map<int, int> ranks;
	int rank = 0;
	for (const kworld::ZoneCell zone : ordered)
	{
		const int index = kworld::zoneIndexOf(zone);
		if (!validZone(zone))
			continue;
		{
			const std::lock_guard<std::mutex> lock(bgMutex_);
			worldQueued_.insert(index);
			if (worldDone_.count(index) != 0)
				continue;
		}
		ranks[index] = kPrioWorld - rank++;
		bgSubmit(zone, ranks[index], true);
	}
	const std::lock_guard<std::mutex> lock(bgMutex_);
	if (pool_ != nullptr)
		pool_->reprioritize(ranks, kPrioPrefetch);
	return true;
}

std::vector<int> MeshNavigator::worldFinished() const
{
	const std::lock_guard<std::mutex> lock(bgMutex_);
	return worldOrder_;
}

MeshNavigator::WorldProgress MeshNavigator::worldProgress() const
{
	const std::lock_guard<std::mutex> lock(bgMutex_);
	std::size_t done = 0;
	for (const int index : worldQueued_)
	{
		const auto found = bgZones_.find(index); // a zone in a region kept resident stays here Ready: it is done too
		done += worldDone_.count(index) != 0 || (found != bgZones_.end() && found->second.state == BgZone::State::Ready);
	}
	return { worldQueued_.size(), done, worldFailed_, worldConverted_, worldSkipped_ };
}

std::vector<kworld::ZoneCell> MeshNavigator::worldInterestOrder(const std::vector<kworld::ZoneCell>& area, const std::vector<kworld::ZoneCell>& goals,
	const std::vector<std::pair<double, double>>& centres)
{
	std::vector<kworld::ZoneCell> order;
	std::set<int> seen;
	const auto add = [&](kworld::ZoneCell zone)
	{
		if (zone.x >= 0 && zone.z >= 0 && zone.x < kworld::kZoneCellsPerAxis && zone.z < kworld::kZoneCellsPerAxis && seen.insert(kworld::zoneIndexOf(zone)).second)
			order.push_back(zone);
	};
	for (const kworld::ZoneCell zone : area)
		add(zone);
	for (const kworld::ZoneCell zone : goals)
		add(zone);
	const std::vector<kworld::ZoneCell> inner = order;
	std::vector<std::pair<double, kworld::ZoneCell>> ring; // the next ring: the neighbours of what is queued so far, nearest the centres first
	std::set<int> ringSeen;
	for (const kworld::ZoneCell zone : inner)
		for (int dz = -1; dz <= 1; ++dz)
			for (int dx = -1; dx <= 1; ++dx)
				if (const kworld::ZoneCell next{zone.x + dx, zone.z + dz}; next.x >= 0 && next.z >= 0 && next.x < kworld::kZoneCellsPerAxis
					&& next.z < kworld::kZoneCellsPerAxis && seen.count(kworld::zoneIndexOf(next)) == 0 && ringSeen.insert(kworld::zoneIndexOf(next)).second)
					ring.emplace_back(0.0, next);
	std::vector<std::pair<double, kworld::ZoneCell>> rest;
	const auto distance = [&](kworld::ZoneCell zone)
	{
		const double zx = kworld::kWorldMin + (zone.x + 0.5) * kworld::kZoneSize;
		const double zz = kworld::kWorldMin + (zone.z + 0.5) * kworld::kZoneSize;
		double nearest = centres.empty() ? static_cast<double>(kworld::zoneIndexOf(zone)) : 1e30;
		for (const auto& [x, z] : centres)
			nearest = std::min(nearest, std::hypot(x - zx, z - zz));
		return nearest;
	};
	for (auto& entry : ring)
		entry.first = distance(entry.second);
	std::stable_sort(ring.begin(), ring.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	for (const auto& entry : ring)
		add(entry.second);
	for (int z = 0; z < kworld::kZoneCellsPerAxis; ++z)
		for (int x = 0; x < kworld::kZoneCellsPerAxis; ++x)
			if (seen.count(kworld::zoneIndexOf({x, z})) == 0)
				rest.emplace_back(distance({x, z}), kworld::ZoneCell{x, z});
	std::stable_sort(rest.begin(), rest.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	for (const auto& entry : rest)
		add(entry.second);
	return order;
}

// The tree's entries are zone_<x>_<z>_<key>.knav; the oldest by mtime go first until the tree fits.
std::uint64_t MeshNavigator::pruneEntries(const std::string& tree, std::uint64_t maxBytes, const std::set<int>& residentZones,
	const std::function<void(const std::string&)>& log, std::uint64_t* treeBytes)
{
	namespace fs = std::filesystem;
	struct Entry { fs::file_time_type stamp; std::uint64_t size; fs::path path; bool keep; };
	std::vector<Entry> entries;
	std::uint64_t total = 0;
	std::error_code error;
	for (fs::directory_iterator it(tree, error), end; !error && it != end; it.increment(error))
	{
		const std::string name = it->path().filename().string();
		if (!it->is_regular_file(error) || name.rfind("zone_", 0) != 0 || name.size() < 6 || name.compare(name.size() - 5, 5, ".knav") != 0)
			continue;
		int x = 0, z = 0;
		const bool keep = std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2 && residentZones.count(kworld::zoneIndexOf({x, z})) != 0;
		const std::uint64_t size = it->file_size(error);
		total += size;
		entries.push_back({ it->last_write_time(error), size, it->path(), keep });
	}
	std::uint64_t freed = 0;
	if (maxBytes != 0 && total > maxBytes)
	{
		std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.stamp != b.stamp ? a.stamp < b.stamp : a.path < b.path; });
		for (const Entry& entry : entries)
		{
			if (total - freed <= maxBytes)
				break;
			if (entry.keep)
				continue;
			std::error_code gone;
			fs::remove(entry.path, gone);
			if (!gone)
				freed += entry.size;
		}
		if (log)
			log("nav cache: pruned " + std::to_string(freed) + " B of " + std::to_string(total) + " B (cap " + std::to_string(maxBytes) + " B)");
	}
	if (treeBytes != nullptr)
		*treeBytes = total - freed;
	return freed;
}

void MeshNavigator::schedulePrune(const std::vector<kworld::ZoneCell>& resident) const
{
	if (!background_ || cacheTree_.empty() || cacheOptions_.maxBytes == 0)
		return;
	std::set<int> keep;
	for (const kworld::ZoneCell zone : resident)
		keep.insert(kworld::zoneIndexOf(zone));
	const std::lock_guard<std::mutex> lock(bgMutex_);
	if (pool_ == nullptr)
		pool_ = std::make_unique<BakePool>(bakeThreads_, cacheOptions_.bakePriority);
	pool_->submit(kPrunePoolKey, 0, [this, keep] { pruneEntries(cacheTree_, cacheOptions_.maxBytes, keep, log_); });
}

void MeshNavigator::requestZones(const std::vector<kworld::ZoneCell>& zones, bool urgent) const
{
	if (!nativeSource_ || !background_)
		return;
	for (const kworld::ZoneCell zone : zones)
		if (validZone(zone))
			bgSubmit(zone, urgent ? kPrioUrgent : kPrioPrefetch);
}

std::size_t MeshNavigator::bakeBacklog() const
{
	const std::lock_guard<std::mutex> lock(bgMutex_);
	return pool_ != nullptr ? pool_->backlog() : 0;
}

void MeshNavigator::waitBakeIdle() const
{
	BakePool* pool = nullptr;
	{
		const std::lock_guard<std::mutex> lock(bgMutex_);
		pool = pool_.get();
	}
	if (pool != nullptr)
		pool->waitIdle();
}

bool MeshNavigator::canCover(kworld::ZoneCell zone) const
{
	if (!streaming() || !validZone(zone))
		return false;
	if (resident_)
		return zones_.count(kworld::zoneIndexOf(zone)) != 0; // nothing loads any more
	if (nativeSource_)
		return true; // every region converts; one with no shipped tiles simply adds none
	const auto known = fileOk_.find(kworld::zoneIndexOf(zone));
	if (known != fileOk_.end())
		return known->second;
	return fileOk_[kworld::zoneIndexOf(zone)] = std::filesystem::exists(regionPathOf(worldDir_, zone));
}

std::vector<std::pair<int, int>> MeshNavigator::nativeCachedRegions() const
{
	std::vector<std::pair<int, int>> regions;
	for (const auto& [key, tiles] : nativeRegions_)
		regions.push_back(regionOfKey(key));
	return regions;
}

std::vector<kworld::ZoneCell> MeshNavigator::coveredZones() const
{
	std::vector<kworld::ZoneCell> zones;
	for (const int index : zones_)
		zones.push_back(kworld::zoneCellOfIndex(index));
	return zones;
}

MeshNavigator::CoverageChange MeshNavigator::setCoverage(const std::vector<kworld::ZoneCell>& wanted, bool offTick) const
{
	if (resident_)
		return {}; // the whole mesh is resident: nothing streams in or out
	return applyCoverage(wanted, kMaxZones, offTick);
}

std::vector<kworld::ZoneCell> MeshNavigator::worldZones()
{
	std::vector<kworld::ZoneCell> zones;
	zones.reserve(static_cast<std::size_t>(kworld::kZoneCellsPerAxis) * kworld::kZoneCellsPerAxis);
	for (int z = 0; z < kworld::kZoneCellsPerAxis; ++z)
	{
		for (int x = 0; x < kworld::kZoneCellsPerAxis; ++x)
			zones.push_back({x, z});
	}
	return zones;
}

bool MeshNavigator::worldCachePresent(const NativeCacheOptions& cache, std::size_t* missing, const std::vector<kworld::ZoneCell>* zones,
	std::vector<std::string>* treesOut, std::vector<kworld::ZoneCell>* missingOut)
{
	namespace fs = std::filesystem;
	const std::vector<kworld::ZoneCell> world = zones != nullptr ? *zones : worldZones();
	if (missing != nullptr)
		*missing = world.size();
	if (!cache.enabled || cache.worldKey == 0)
		return false;
	const std::string root = cache.dir.empty() ? nativeCacheRoot([](const char* name) { return std::getenv(name); }) : cache.dir;
	std::string shared = cache.sharedDir;
	if (shared.empty())
		if (const char* env = std::getenv("KENSHI_NAV_CACHE_SHARED"))
			shared = env;
	const std::string srcHash = (cache.bakeSrcHash.empty() ? std::string(KNAV_BAKE_SRC_HASH) : cache.bakeSrcHash).substr(0, 12);
	const std::string recipe = "/w" + std::to_string(kNativeCacheRecipe);
	std::vector<std::string> trees;
	if (!root.empty())
		trees.push_back(root + recipe + (cache.lookupName ? "" : "_" + srcHash) + "_" + cacheHex(cacheKey(cache)));
	if (!shared.empty())
		trees.push_back(shared + recipe + "_" + cacheHex(cacheKey(cache)));
	if (treesOut != nullptr)
		*treesOut = trees;
	std::unordered_set<int> have;
	for (const std::string& tree : trees)
	{
		std::error_code error;
		for (fs::directory_iterator it(tree, error), end; !error && it != end; it.increment(error))
		{
			// zone_<x>_<z>_<key>.knav
			const std::string name = it->path().filename().string();
			int x = 0, z = 0;
			if (name.rfind("zone_", 0) == 0 && std::sscanf(name.c_str() + 5, "%d_%d_", &x, &z) == 2)
				have.insert(kworld::zoneIndexOf({ x, z }));
		}
	}
	std::size_t absent = 0;
	for (const kworld::ZoneCell zone : world)
	{
		if (have.count(kworld::zoneIndexOf(zone)) != 0)
			continue;
		++absent;
		if (missingOut != nullptr)
			missingOut->push_back(zone);
	}
	if (missing != nullptr)
		*missing = absent;
	return absent == 0;
}

namespace
{
// kenshi-k16.7.331: one line of process memory (MB): RSS, malloc in use, malloc free-but-held, mmapped.
std::string memLine()
{
#ifdef __GLIBC__
	long rssKb = 0;
	if (std::ifstream status("/proc/self/status"); status)
	{
		std::string line;
		while (std::getline(status, line))
			if (line.rfind("VmRSS:", 0) == 0)
				rssKb = std::atol(line.c_str() + 6);
	}
	const struct mallinfo2 info = mallinfo2();
	char out[160];
	std::snprintf(out, sizeof out, "rss %ld, malloc in use %zu, free %zu, mmap %zu", rssKb / 1024, info.uordblks >> 20, info.fordblks >> 20, info.hblkhd >> 20);
	return out;
#else
	return "n/a";
#endif
}
}

bool MeshNavigator::imageWanted(std::size_t zoneCount) const
{
	return nativeSource_ && cacheOptions_.image != NavImageMode::Off && !cacheTree_.empty() && cacheOptions_.useManifest
		&& (zoneCount == worldZones().size() || cacheOptions_.imageAnyZones) && stood_.empty() && planned_.empty() && townVersions_.empty();
}

std::string MeshNavigator::imagePath(bool shared) const
{
	return (shared ? sharedTree_ : cacheTree_) + "/resident.knimg";
}

// The image of the tree (the private one, then the shared one) that holds exactly `target` and whose zone keys are the trusted manifest's, up to
// 64 zones (those go in `differ`: they load as edits). The reason of the last refusal goes in imageStart_.reason.
std::shared_ptr<knav::NavImage> MeshNavigator::openImageFor(const std::set<int>& target, std::vector<int>& differ)
{
	const bool trusted = manifestState_ == ManifestState::Trusted;
	if (!trusted && !cacheOptions_.imageAnyZones)
	{
		imageStart_.reason = "no trusted manifest: the zone keys are not known";
		return nullptr;
	}
	constexpr std::size_t kMaxEdits = 64;
	std::vector<bool> shared = { false };
	if (!sharedTree_.empty())
		shared.push_back(true);
	for (const bool useShared : shared)
	{
		const std::string path = imagePath(useShared);
		std::error_code error;
		if (!std::filesystem::is_regular_file(path, error))
			continue;
		std::string err;
		const auto mode = cacheOptions_.image == NavImageMode::Read ? kutil::ImageFile::Mode::Read : kutil::ImageFile::Mode::CopyOnWrite;
		std::shared_ptr<knav::NavImage> image = knav::NavImage::open(path, { kNativeCacheRecipe, cacheOptions_.worldKey }, mode, err);
		if (!image)
		{
			imageStart_.reason = path + ": " + err;
			log_("nav image: " + imageStart_.reason + "; not used");
			continue;
		}
		std::set<int> covered;
		for (const knav::NavImageZone& zone : image->info().zones)
			covered.insert(static_cast<int>(zone.zone));
		if (covered != target)
		{
			imageStart_.reason = path + ": covers " + std::to_string(covered.size()) + " zones, not the " + std::to_string(target.size()) + " wanted";
			log_("nav image: " + imageStart_.reason + "; not used");
			continue;
		}
		std::vector<int> moved;
		for (const knav::NavImageZone& zone : image->info().zones)
		{
			const int index = static_cast<int>(zone.zone);
			std::uint64_t want = 0;
			{
				const std::lock_guard<std::mutex> lock(statsMutex_);
				want = static_cast<std::size_t>(index) < zoneKeys_.size() ? zoneKeys_[static_cast<std::size_t>(index)] : 0;
			}
			if (!trusted || want == 0)
				want = baseZoneKey(kworld::zoneCellOfIndex(index));
			if (want != zone.key)
				moved.push_back(index);
		}
		if (moved.size() > kMaxEdits)
		{
			imageStart_.reason = path + ": " + std::to_string(moved.size()) + " zone keys differ (more than " + std::to_string(kMaxEdits) + ")";
			log_("nav image: " + imageStart_.reason + "; not used");
			continue;
		}
		differ = std::move(moved);
		imageStart_.path = path;
		return image;
	}
	if (imageStart_.reason.empty())
		imageStart_.reason = "none in " + cacheTree_ + (sharedTree_.empty() ? "" : " or " + sharedTree_);
	return nullptr;
}

// The stale check's totals and per-zone decisions as the image's ZONE records hold them (every zone is "generated": state bit 0 = read from the
// cache, a = tiles our bake supplied); `skip`ped zones are decided again when their edit loads them. The rebaked tile lists stay empty.
void MeshNavigator::restoreStaleFrom(const knav::NavImage& image, const std::set<int>& skip)
{
	const std::lock_guard<std::mutex> lock(statsMutex_);
	for (const knav::NavImageZone& record : image.info().zones)
	{
		const int index = static_cast<int>(record.zone);
		if (skip.count(index) != 0 || (record.state & 2u) != 0)
			continue;
		NativeTileReport report;
		report.zone = kworld::zoneCellOfIndex(index);
		report.decision.choice = NativeChoice::Rebaked;
		report.decision.reason = "generated";
		report.fromCache = (record.state & 1u) != 0;
		++staleStats_.zonesScanned;
		++(report.fromCache ? staleStats_.zonesCached : staleStats_.zonesRebaked);
		staleStats_.tilesRebaked += static_cast<std::size_t>(record.a);
		staleReports_[index] = std::move(report);
	}
}

// Writes the image of the base mesh just loaded into the private tree (the mesh is still plain: no plan edits, no door paint).
bool MeshNavigator::writeImage(const std::set<int>& target)
{
	knav::NavImageInfo info;
	info.recipe = kNativeCacheRecipe;
	info.worldKey = cacheOptions_.worldKey;
	info.manifestKey = manifestKey_;
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		for (const int index : target)
		{
			const auto report = staleReports_.find(index);
			const std::uint64_t key = static_cast<std::size_t>(index) < zoneKeys_.size() ? zoneKeys_[static_cast<std::size_t>(index)] : 0;
			if (report == staleReports_.end())
			{
				info.zones.push_back({ static_cast<std::uint32_t>(index), 2, key, 0, 0 }); // no decision (a zone with no tiles): state bit 1
				continue;
			}
			info.zones.push_back({ static_cast<std::uint32_t>(index), report->second.fromCache ? 1u : 0u, key, report->second.rebaked.size(), 0 });
		}
	}
	const auto begun = std::chrono::steady_clock::now();
	const std::string path = imagePath(false);
	std::string err;
	routeSets_.build(mesh_);
	if (!knav::writeNavImage(path, mesh_, routeSets_, info, err))
	{
		log_("nav image: not written: " + err);
		return false;
	}
	imageStart_.written = true;
	imageStart_.path = path;
	imageStart_.writeMs = msSince(begun);
	std::error_code error;
	char line[400];
	std::snprintf(line, sizeof line, "nav image: written %s (%llu MB) in %.1f s", path.c_str(), static_cast<unsigned long long>(std::filesystem::file_size(path, error) >> 20), imageStart_.writeMs / 1000.0);
	log_(line);
	return true;
}

// The whole file against its CSUM, on a file of its own (the mapped copy-on-write pages differ from the file once an edit has run). A mismatch
// is loud and deletes the file (the private one; a shared one is only reported): the next start loads classically and writes a new one.
void MeshNavigator::verifyImageInBackground()
{
	std::string err;
	const CacheClock::time_point start = CacheClock::now();
	const std::shared_ptr<knav::NavImage> image = knav::NavImage::open(imageUsedPath_, { kNativeCacheRecipe, cacheOptions_.worldKey }, kutil::ImageFile::Mode::ReadOnly, err);
	if (image && image->verifyDigest(err))
	{
		char line[200];
		std::snprintf(line, sizeof line, "nav image: digest ok (%.1f s)", secondsSince(start));
		log_(line);
		return;
	}
	imageDigestOk_ = false;
	log_("nav image: DAMAGED " + imageUsedPath_ + ": " + err + (imageUsedPath_.rfind(cacheTree_, 0) == 0 ? "; deleted, the next start loads classically" : "; shared, left alone"));
	if (imageUsedPath_.rfind(cacheTree_, 0) == 0)
	{
		std::error_code error;
		std::filesystem::remove(imageUsedPath_, error);
	}
}

bool MeshNavigator::bakeImage(const std::string& dataDir, NativeCacheOptions cache, const std::vector<kworld::ZoneCell>& zones, const std::function<void(const std::string&)>& log, ImageStart* out)
{
	cache.useManifest = true; // the image's zone keys are the manifest's
	cache.image = NavImageMode::Map;
	cache.deferInitial = false;
	const auto nav = openNative(dataDir, {}, log, nullptr, cache);
	nav->makeResident(zones);
	const ImageStart& start = nav->imageStart();
	if (out)
		*out = start;
	if (!start.used && !start.written)
	{
		if (log)
			log("nav image: none in the tree" + (start.reason.empty() ? std::string() : ": " + start.reason));
		return false;
	}
	return true;
}

MeshNavigator::CoverageChange MeshNavigator::makeResident(const std::vector<kworld::ZoneCell>& zones, const std::function<void(std::size_t, std::size_t)>& progress)
{
	CoverageChange total;
	if (!streaming())
		return total;
	const auto start = std::chrono::steady_clock::now();
	inLoad_ = true;
	loadReplaced_ = 0;
	loadAvoided_ = 0;
	imageStart_ = {};
	// One region of 4 x 4 zones a step, in region order: the native conversion works a region whole.
	std::map<RegionKey, std::vector<kworld::ZoneCell>> byRegion;
	std::set<int> target;
	for (const kworld::ZoneCell zone : zones)
	{
		if (validZone(zone))
		{
			byRegion[{zone.x / knav::kRegionZones, zone.z / knav::kRegionZones}].push_back(zone);
			target.insert(kworld::zoneIndexOf(zone));
		}
	}
	// Drops the load's per-region caches (the converted tiles are in the mesh; a second copy would only hold memory).
	const auto dropRegionCaches = [&]
	{
		nativeRegions_.clear();
		nativeRecent_.clear();
		// Background: bgJoined keeps a region that has a resident zone, which here is every region, so the world's converted tiles would sit
		// here a second time (kenshi-k16.7.331). Nothing asks for them again: the mesh has them. A job still in flight keeps its region.
		const std::lock_guard<std::mutex> lock(bgMutex_);
		for (auto it = bgRegions_.begin(); it != bgRegions_.end();)
		{
			const int key = it->first;
			++it;
			if (bgRegions_.at(key)->active == 0)
				bgRetireRegion(key);
		}
		bgRecent_.clear();
	};
	mesh_.shareTileData(true); // one copy of the tile bytes, not two (kenshi-k16.7.331)
	const bool wanted = imageWanted(target.size());
	bool fromImage = false;
	if (wanted)
	{
		imageStart_.tried = true;
		const auto begun = std::chrono::steady_clock::now();
		std::vector<int> differ;
		std::shared_ptr<knav::NavImage> image;
		try
		{
			image = openImageFor(target, differ);
			if (image)
				mesh_.restoreImage(image); // checks every tile before it changes the mesh
		} catch (const std::exception& e) {
			// The mesh is as it was: the classic load follows, and writes the image again.
			imageStart_.reason = std::string("restore refused: ") + e.what();
			log_("nav image: " + imageStart_.reason + "; classic load");
			image.reset();
		}
		if (image)
		{
			fromImage = true;
			zones_ = target;
			const std::set<int> moved(differ.begin(), differ.end());
			restoreStaleFrom(*image, moved);
			if (!knav::restoreRouteSets(routeSets_, mesh_))
				log_("nav image: the stored route sets are not usable; they are rebuilt");
			imageStart_.used = true;
			imageStart_.restoreMs = msSince(begun);
			imageStart_.editZones = differ.size();
			imageUsedPath_ = imageStart_.path;
			imageVerifyPending_ = true;
			char line[500];
			std::snprintf(line, sizeof line, "nav image: %s: %zu tiles, %zu polys restored in %.0f ms (%s); %zu of %zu zone keys differ, loaded as edits",
				imageStart_.path.c_str(), mesh_.tileCount(), mesh_.polyCount(), imageStart_.restoreMs, cacheOptions_.image == NavImageMode::Read ? "read" : "mapped", differ.size(), target.size());
			log_(line);
			char coverage[400];
			std::snprintf(coverage, sizeof coverage, "native coverage: zones %zu shipped, %zu rebaked (stale hash), %zu shipped tile stale: our cached bake used, %zu rebaked (unverifiable); from the nav image",
				staleStats_.zonesShipped, staleStats_.zonesRebaked, staleStats_.zonesCached, staleStats_.zonesNotComputable);
			log_(coverage);
			if (!differ.empty())
			{
				// A zone whose key moved: out of the mesh, then in again through the load path the classic start uses (the cache entry of its key).
				const auto editStart = std::chrono::steady_clock::now();
				std::vector<kworld::ZoneCell> keep, all;
				for (const int index : target)
				{
					all.push_back(kworld::zoneCellOfIndex(index));
					if (moved.count(index) == 0)
						keep.push_back(all.back());
				}
				applyCoverage(keep, keep.size(), false);
				applyCoverage(all, all.size(), false);
				dropRegionCaches();
				imageStart_.editMs = msSince(editStart);
			}
		}
		if (!fromImage && imageStart_.reason.empty())
			imageStart_.reason = "not used";
	}
	if (deferredPlan_ && !wanted)
	{
		planGameNow(*deferredPlan_, false); // no image in play: the plan stands first, as before
		deferredPlan_.reset();
	}
	std::vector<kworld::ZoneCell> held = coveredZones();
	if (!fromImage)
	{
		mesh_.beginBulk(); // the mesh's whole-mesh passes run once, after the last region (kenshi-k16.7.602)
		int stepNo = 0;
		if (log_)
			log_("resident mem start: " + memLine());
		for (const auto& [region, regionZones] : byRegion)
		{
			held.insert(held.end(), regionZones.begin(), regionZones.end());
			const CoverageChange step = applyCoverage(held, held.size(), false);
			total.added += step.added;
			total.removed += step.removed;
			total.tilesAdded += step.tilesAdded;
			total.tilesRemoved += step.tilesRemoved;
			total.readMs += step.readMs;
			total.applyMs += step.applyMs;
			// The region's converted tiles are in the mesh now; the cache of them would hold every tile twice.
			dropRegionCaches();
			if (progress)
				progress(held.size(), zones.size());
			if (log_ && ++stepNo % 32 == 0)
				log_("resident mem after region " + std::to_string(stepNo) + ": " + memLine());
		}
		mesh_.endBulk();
	} else if (progress) {
		progress(zones.size(), zones.size());
	}
	bakeMemo_.clear();
	{
		// The load's per-zone caches are not needed once every zone is in: a later gather or hash reads what it needs again.
		const std::lock_guard<std::mutex> data(dataMutex_);
		if (gathererReady_.load(std::memory_order_acquire))
			hashSource_->dropCaches();
	}
	if (gathererReady_.load(std::memory_order_acquire))
		gatherer_->dropCaches();
#ifdef __GLIBC__
	malloc_trim(0); // the load's frees sit in the allocator's arenas; hand them back
#endif
	if (log_)
		log_("resident mem after tiles: " + memLine());
	if (manifestState_ != ManifestState::Trusted && !cacheTree_.empty() && zones.size() == worldZones().size())
		writeManifest(zones); // every key is known from the load: the next start checks one key
	if (wanted && !fromImage)
		writeImage(target); // the plain base: before the plan's edits and any door paint
	if (deferredPlan_)
	{
		// The plan after the base (docs/formats/NAVMESH_CACHE.md "Linked navmesh image" "Edits after the load"): its buildings stand and its town versions swap in as edits.
		const auto planStart = std::chrono::steady_clock::now();
		mesh_.beginBulk();
		planGameNow(*deferredPlan_, true);
		mesh_.endBulk();
		deferredPlan_.reset();
		imageStart_.editMs += msSince(planStart);
	}
	inLoad_ = false;
	{
		const std::lock_guard<std::mutex> lock(statsMutex_);
		pinnedKeys_.clear(); // later keys are taken with the placements in, as before
	}
	resident_ = true;
	residentLoad_.zones = zones_.size();
	residentLoad_.tiles = mesh_.tileCount();
	residentLoad_.polys = mesh_.polyCount();
	residentLoad_.loadMs = msSince(start);
	const auto setsStart = std::chrono::steady_clock::now();
	routeSets_.build(mesh_);
	residentLoad_.setsMs = msSince(setsStart);
	if (log_)
	{
		log_("resident mem after sets: " + memLine());
		const knav::NavMesh::MemoryStats m = mesh_.memoryStats();
		char mem[512];
		std::snprintf(mem, sizeof mem, "resident mem parts (MB): tiles %zu; NavMesh baked copy %zu; Detour tile data %zu; Detour tile table %zu; tileLogs %zu; doors %zu (%zu polys)",
			m.tiles, m.bakedBytes >> 20, m.detourBytes >> 20, m.detourTileTable >> 20, m.tileLogs >> 20, m.doorBytes >> 20, m.doorPolys);
		log_(mem);
		const NativeCacheStats& cs = cacheStats_;
#if KSIM_DEV
		std::snprintf(mem, sizeof mem, "resident phases: zone keys %zu in %.1f s (gather %.1f s); ", cs.zoneKeys, cs.zoneKeySeconds, cs.zoneGatherSeconds);
		log_(mem);
#endif
		std::snprintf(mem, sizeof mem, "resident phases: key %.1f s (%zu files), cache read %.1f s (%zu files, %zu shared, %zu MB), convert %.1f s; stale check %.1f s, bake %.1f s",
			cs.keySeconds, cs.keyFiles, cs.readSeconds, cs.readFiles, cs.sharedHits, cs.readBytes >> 20, cs.convertSeconds, staleStats_.checkMs / 1000.0, staleStats_.bakeMs / 1000.0);
		log_(mem);
	}
	if (log_)
	{
		char line[256];
		std::snprintf(line, sizeof line, "resident navmesh: %zu zones, %zu tiles, %zu polys; load %.0f ms, connected sets %.0f ms", residentLoad_.zones,
			residentLoad_.tiles, residentLoad_.polys, residentLoad_.loadMs, residentLoad_.setsMs);
		log_(line);
		log_("resident load: " + std::to_string(loadReplaced_) + " tiles loaded then replaced, " + std::to_string(loadAvoided_) + " base tiles under stood buildings not loaded, "
			+ std::to_string(planned_.size()) + " planned buildings; town versions in force: " + std::to_string(townVersions_.size()));
	}
	return total;
}

MeshNavigator::CoverageChange MeshNavigator::applyCoverage(const std::vector<kworld::ZoneCell>& wanted, std::size_t cap, bool offTick) const
{
	CoverageChange change;
	if (!streaming())
		return change;
	const NativeStaleStats staleBefore = staleStats_;
	std::set<int> target;
	for (const kworld::ZoneCell zone : wanted)
	{
		if (!canCover(zone))
			continue;
		if (target.size() >= cap)
			++change.overflow;
		else
			target.insert(kworld::zoneIndexOf(zone));
	}
	if (nativeSource_ && background_)
	{
		// Every zone goes through the pool; the tick (offTick) takes only the ones that are ready, the others are queued ahead of
		// the prefetch and wait out of the mesh. A load, a teleport or the open waits for its zones, as the inline path does.
		std::vector<kworld::ZoneCell> missing;
		for (const kworld::ZoneCell zone : wanted)
		{
			const int index = kworld::zoneIndexOf(zone);
			if (target.count(index) != 0 && zones_.count(index) == 0 && !zoneReady(zone))
				missing.push_back(zone);
		}
		for (const kworld::ZoneCell zone : missing)
			bgSubmit(zone, 2);
		for (const kworld::ZoneCell zone : missing)
		{
			if (offTick)
			{
				if (bgNoteWait(zone))
				{
					target.erase(kworld::zoneIndexOf(zone));
					++change.waiting;
				} else
					target.erase(kworld::zoneIndexOf(zone)); // failed: logged once, never retried
			} else
				bgWait(zone);
		}
	}
	const knav::NavConfig& config = mesh_.config();
	std::vector<knav::TileCoord> removedTiles;
	for (const int index : zones_)
	{
		if (target.count(index) == 0)
		{
			++change.removed;
			const knav::TileRect rect = zoneTiles(config, kworld::zoneCellOfIndex(index));
			for (int z = rect.z0; z <= rect.z1; ++z)
			{
				for (int x = rect.x0; x <= rect.x1; ++x)
				{
					if (mesh_.tileView(x, z))
						removedTiles.push_back({x, z});
				}
			}
		}
	}
	// New zones, obtained one region at a time: the zones of a region share one pass over its file, or one conversion.
	std::vector<kworld::ZoneCell> newZones;
	for (const int index : target)
	{
		if (zones_.count(index) == 0)
		{
			++change.added;
			newZones.push_back(kworld::zoneCellOfIndex(index));
		}
	}
	if (!change.changed())
		return change;
	const auto readStart = std::chrono::steady_clock::now();
	std::vector<knav::BakedTile> addedTiles;
	// The tiles of a zone (from a region file, or converted from the shipped navtiles): the rest of the region is dropped.
	const auto keepZoneTiles = [&](const std::vector<knav::BakedTile>& tiles, const std::vector<kworld::ZoneCell>& zones)
	{
		for (const knav::BakedTile& tile : tiles)
		{
			for (const kworld::ZoneCell zone : zones)
			{
				if (zoneTiles(config, zone).contains(tile.x, tile.z))
				{
					addedTiles.push_back(tile);
					break;
				}
			}
		}
	};
	if (nativeSource_ && background_)
	{
		std::map<RegionKey, std::vector<kworld::ZoneCell>> byRegion;
		for (const kworld::ZoneCell zone : newZones)
			byRegion[{zone.x / knav::kRegionZones, zone.z / knav::kRegionZones}].push_back(zone);
		for (const auto& [region, regionZones] : byRegion)
		{
			const int key = region.second * (kworld::kZoneCellsPerAxis / knav::kRegionZones) + region.first;
			keepZoneTiles(bgRegionTiles(key), regionZones);
			bgRecent_.erase(std::remove(bgRecent_.begin(), bgRecent_.end(), key), bgRecent_.end());
			bgRecent_.insert(bgRecent_.begin(), key);
		}
	} else if (nativeSource_) {
		// One conversion per region whatever zones of it are wanted: a region of 4 x 4 zones converts whole.
		std::map<RegionKey, std::vector<kworld::ZoneCell>> byRegion;
		for (const kworld::ZoneCell zone : newZones)
			byRegion[{zone.x / knav::kRegionZones, zone.z / knav::kRegionZones}].push_back(zone);
		for (const auto& [region, regionZones] : byRegion)
		{
			// Converted on the first zone of the region wanted; a zone that comes back finds its region's tiles here.
			const int key = region.second * (kworld::kZoneCellsPerAxis / knav::kRegionZones) + region.first;
			auto cached = nativeRegions_.find(key);
			if (cached == nativeRegions_.end())
			{
				cached = nativeRegions_.emplace(key, convertNativeRegion(region.first, region.second)).first;
			}
			// The original's stale-tile check, on the zones actually wanted: a zone nobody loads is not checked (its
			// shipped tiles stay in the region's cache until it is), a zone that comes back finds its decision here.
			for (const kworld::ZoneCell zone : regionZones)
				applyStaleCheck(cached->second, zone);
			keepZoneTiles(cached->second, regionZones);
			nativeRecent_.erase(std::remove(nativeRecent_.begin(), nativeRecent_.end(), key), nativeRecent_.end());
			nativeRecent_.insert(nativeRecent_.begin(), key); // in use order, most recent first
		}
	} else {
		std::map<std::string, std::vector<kworld::ZoneCell>> byFile;
		for (const kworld::ZoneCell zone : newZones)
			byFile[regionPathOf(worldDir_, zone)].push_back(zone);
		for (const auto& [path, zones] : byFile)
		{
			knav::TileRect box = zoneTiles(config, zones.front());
			for (const kworld::ZoneCell zone : zones)
			{
				const knav::TileRect rect = zoneTiles(config, zone);
				box = {std::min(box.x0, rect.x0), std::min(box.z0, rect.z0), std::max(box.x1, rect.x1), std::max(box.z1, rect.z1)};
			}
			knav::NavConfig ignored;
			keepZoneTiles(knav::NavMesh::readTiles({path}, box, ignored), zones);
		}
	}
	change.readMs = msSince(readStart);
	change.tilesAdded = addedTiles.size();
	change.tilesRemoved = removedTiles.size();
	const auto applyStart = std::chrono::steady_clock::now();
	if (!removedTiles.empty() || !addedTiles.empty())
		swapPending_ = true;
	if (!stood_.empty() && !addedTiles.empty())
	{
		// A stood building's tiles replace the base ones under its rects (applyStood, below): those are not loaded to begin with (kenshi-k16.7.599.3).
		std::erase_if(addedTiles, [&](const knav::BakedTile& tile)
		{
			for (const StoodBuilding& stood : stood_)
			{
				if (stood.pending || std::find(newZones.begin(), newZones.end(), stood.zone) == newZones.end())
					continue;
				for (const knav::TileRect& rect : stood.rects)
					if (rect.contains(tile.x, tile.z))
					{
						++loadAvoided_;
						return true;
					}
			}
			return false;
		});
	}
	swapTiles(removedTiles, std::move(addedTiles));
	zones_ = std::move(target);
	if (!stood_.empty())
	{
		std::vector<kworld::ZoneCell> back;
		for (const kworld::ZoneCell zone : newZones)
			back.push_back(zone);
		applyStood(back);
	}
	change.applyMs = msSince(applyStart);
	if (nativeSource_ && background_)
		bgJoined(newZones);
	if (nativeSource_ && !background_)
	{
		// The cache: the regions with a resident zone stay (a zone coming back is instant), plus the two most recently used
		// others (a step back across a border does not convert again); the rest are dropped, so a long walk over many regions
		// keeps a bounded amount of memory.
		std::set<int> keep;
		for (const int index : zones_)
			keep.insert(regionKeyOf(kworld::zoneCellOfIndex(index)));
		int extra = 0; // the small LRU beside the resident regions
		for (const int key : nativeRecent_)
			if (keep.count(key) == 0 && extra++ < 2)
				keep.insert(key);
		for (auto it = nativeRegions_.begin(); it != nativeRegions_.end();)
			it = keep.count(it->first) != 0 ? std::next(it) : nativeRegions_.erase(it);
		nativeRecent_.erase(std::remove_if(nativeRecent_.begin(), nativeRecent_.end(),
			[&](int key) { return nativeRegions_.count(key) == 0; }), nativeRecent_.end());
	}
	if (nativeSource_ && change.changed() && log_)
	{
		// The stale-tile check's decisions for this coverage change: nothing falls back silently.
		char line[512];
		std::snprintf(line, sizeof line,
			"native coverage: zones %zu shipped, %zu rebaked (stale hash), %zu shipped tile stale: our cached bake used, %zu rebaked (unverifiable); interiors %zu shipped, "
			"%zu rebaked (stale hash), %zu rebaked (unverifiable); stale tiles %zu kept shipped (rebake agrees), %zu rebaked; check %.0f ms, bake %.0f ms",
			staleStats_.zonesShipped - staleBefore.zonesShipped, staleStats_.zonesRebaked - staleBefore.zonesRebaked, staleStats_.zonesCached - staleBefore.zonesCached,
			staleStats_.zonesNotComputable - staleBefore.zonesNotComputable,
			staleStats_.interiorsShipped - staleBefore.interiorsShipped, staleStats_.interiorsRebaked - staleBefore.interiorsRebaked,
			staleStats_.interiorsNotComputable - staleBefore.interiorsNotComputable,
			staleStats_.tilesAgreed - staleBefore.tilesAgreed, staleStats_.tilesRebaked - staleBefore.tilesRebaked,
			staleStats_.checkMs - staleBefore.checkMs, staleStats_.bakeMs - staleBefore.bakeMs);
		log_(line);
	}
	totals_.waiting += change.waiting;
	totals_.added += change.added;
	totals_.removed += change.removed;
	totals_.tilesAdded += change.tilesAdded;
	totals_.tilesRemoved += change.tilesRemoved;
	totals_.readMs += change.readMs;
	totals_.applyMs += change.applyMs;
	return change;
}

bool MeshNavigator::zoneLoaded(kworld::ZoneCell zone) const
{
	if (!validZone(zone))
		return false;
	if (streaming())
		return zones_.count(kworld::zoneIndexOf(zone)) != 0;
	const knav::TileRect rect = zoneTiles(mesh_.config(), zone);
	for (int z = rect.z0; z <= rect.z1; ++z)
	{
		for (int x = rect.x0; x <= rect.x1; ++x)
		{
			if (mesh_.tileView(x, z))
				return true;
		}
	}
	return false;
}

bool MeshNavigator::farGoal(double fromX, double fromZ, double toX, double toZ) const
{
	const kworld::ZoneCell goal = kworld::zoneCellOf(toX, toZ);
	// A goal outside the world's 64 x 64 zones has no zone to walk to: the plain route answers it (the exe clamps the map click into the image).
	return validZone(goal) && !(goal == kworld::zoneCellOf(fromX, fromZ)) && !zoneLoaded(goal);
}

bool MeshNavigator::otherZone(double fromX, double fromZ, double toX, double toZ) const
{
	const kworld::ZoneCell goal = kworld::zoneCellOf(toX, toZ);
	return validZone(goal) && !(goal == kworld::zoneCellOf(fromX, fromZ));
}

Route MeshNavigator::routeFarFrom(const knav::Position& from, double toX, double toZ, std::optional<double> toY, bool planned, Body body,
	bool straighten) const
{
	if (!farGoal(from.x, from.z, toX, toZ))
	{
		Route plain = routeFrom(from, toX, toZ, toY, planned, body, straighten);
		// A loaded goal zone too far for one search (the whole mesh is resident, 26 ku runs the node pool dry): walk it by legs like a far goal
		// (kenshi-k16.6.615; UNSURE: the exe's pather has no such pool, its far legs are the zone loads).
		if (plain.found || !plain.outOfNodes || !otherZone(from.x, from.z, toX, toZ))
			return plain;
	}
	const kworld::ZoneCell cell = kworld::zoneCellOf(from.x, from.z);
	const double dx = toX - from.x;
	const double dz = toZ - from.z;
	const double toGoal = std::hypot(dx, dz);
	Route last;
	for (int widen = 0; widen < 4; ++widen)
	{
		const double margin = kZoneMargin + 300.0 * widen;
		// The nearest positive crossing of the line with the grown box of the walker's zone; the axis it crossed.
		const double minX = kworld::zoneMinX(cell.x) - margin;
		const double maxX = kworld::zoneMinX(cell.x) + kworld::kZoneSize + margin;
		const double minZ = kworld::zoneMinZ(cell.z) - margin;
		const double maxZ = kworld::zoneMinZ(cell.z) + kworld::kZoneSize + margin;
		const double tx = dx > 0.0 ? (maxX - from.x) / dx : dx < 0.0 ? (minX - from.x) / dx : 1.0e30;
		const double tz = dz > 0.0 ? (maxZ - from.z) / dz : dz < 0.0 ? (minZ - from.z) / dz : 1.0e30;
		const bool crossedX = tx < tz;
		const double t = std::max(0.0, std::min(tx, tz));
		const double ex = from.x + dx * t;
		const double ez = from.z + dz * t;
		// The retry offsets on the crossed axis: 100 n (1 + 0.2 n), inward first, then outward (the exe's alternating sign, D8).
		const double outward = crossedX ? (dx > 0.0 ? 1.0 : -1.0) : (dz > 0.0 ? 1.0 : -1.0);
		for (int n = 0; n <= 6; ++n)
		{
			const double offset = n == 0 ? 0.0 : (n % 2 == 1 ? -1.0 : 1.0) * outward * 100.0 * ((n + 1) / 2) * (1.0 + 0.2 * ((n + 1) / 2));
			const double px = crossedX ? ex + offset : ex;
			const double pz = crossedX ? ez : ez + offset;
			Route leg = routeFrom(from, px, pz, std::nullopt, planned, body, straighten);
			last = leg;
			if (!leg.found || leg.points.empty())
				continue;
			const state::GroundPoint& end = leg.points.back();
			// Progress: the end is nearer the goal than the start by more than a few units (a snap back over the border is none).
			if (std::hypot(toX - end.x, toZ - end.z) < toGoal - 10.0)
			{
				leg.clamped = true;
				return leg;
			}
		}
		// The crossing is walled off along the line (a cliff or a lake at the zone edge: the coarse graph joins the ends only further along the edge): slide
		// the exit point along the zone edge, toward the goal's side first (ours, UNSURE: the exe's ladder is on the crossed axis only; kenshi-k16.6.615).
		const double side = (crossedX ? dz : dx) >= 0.0 ? 1.0 : -1.0;
		for (int n = 1; n <= 8; ++n)
		{
			const double slide = (n % 2 == 1 ? side : -side) * 500.0 * ((n + 1) / 2);
			const double px = crossedX ? ex : ex + slide;
			const double pz = crossedX ? ez + slide : ez;
			Route leg = routeFrom(from, px, pz, std::nullopt, planned, body, straighten);
			last = leg;
			if (!leg.found || leg.points.empty())
				continue;
			const state::GroundPoint& end = leg.points.back();
			if (std::hypot(toX - end.x, toZ - end.z) < toGoal - 10.0)
			{
				leg.clamped = true;
				return leg;
			}
		}
	}
	last.found = false;
	return last;
}

bool MeshNavigator::covers(double x, double z) const
{
	const knav::NavConfig& config = mesh_.config();
	const int tx = static_cast<int>(std::floor((x - config.originX) / config.tileSize));
	const int tz = static_cast<int>(std::floor((z - config.originZ) / config.tileSize));
	return mesh_.tileView(tx, tz).has_value();
}

Route MeshNavigator::route(double fromX, double fromZ, double toX, double toZ) const
{
	// A 2D token start: the outdoor rule (terrain seed, then the snap), not the level nearest y = 0.
	const auto at = outdoorMesh(fromX, fromZ);
	if (!at)
	{
		Route none;
		none.failure = state::AiReason::OffMesh;
		return none;
	}
	return routeFrom({at->x(), at->y(), at->z()}, toX, toZ);
}

std::vector<state::RoutePortal> MeshNavigator::corridorFor(const std::vector<state::RoutePoint>& points, Body body) const
{
	std::vector<knav::Point> flat;
	flat.reserve(points.size());
	for (const state::RoutePoint& p : points)
		flat.push_back({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)});
	knav::TravelFilter travel;
	travel.radius = static_cast<float>(body.radius);
	travel.throughLocks = true; // the route's door decisions are made; a locked door is a step of the walk, not a break in the corridor
	if (body.water)
		travel.setWaterCost(*body.water);
	const float limit = static_cast<float>(body.radius) + 5.0f;
	std::vector<state::RoutePortal> out;
	for (const knav::CorridorPortal& c : query_.corridor(flat, limit, travel))
	{
		state::RoutePortal p;
		p.lx = c.left[0];
		p.lz = c.left[2];
		p.rx = c.right[0];
		p.rz = c.right[2];
		p.clearLeft = c.clearLeft;
		p.clearRight = c.clearRight;
		p.point = static_cast<std::uint32_t>(c.point);
		p.ref = c.ref;
		out.push_back(p);
	}
	return out;
}

std::vector<std::uint64_t> MeshNavigator::openDoorsOn(const std::vector<state::RoutePortal>& portals) const
{
	std::vector<std::uint64_t> out;
	for (const state::RoutePortal& p : portals)
	{
		const knav::DoorKey door = mesh_.doorOfRef(p.ref);
		if (door != 0 && mesh_.appliedDoors().get(door).state != knav::DoorState::Locked && std::find(out.begin(), out.end(), door) == out.end())
			out.push_back(door);
	}
	return out;
}

void syncPortalNext(state::Fighter& f) noexcept
{
	if (f.portalNext > f.portals.size() || (f.portalNext > 0 && f.portals[f.portalNext - 1].point >= f.routeNext))
		f.portalNext = 0;
	while (f.portalNext < f.portals.size() && f.portals[f.portalNext].point < f.routeNext)
		++f.portalNext;
}

void rebuildCorridor(state::Fighter& f, const Navigator* nav, Body body)
{
	f.portals.clear();
	if (f.route.size() >= 2 && nav != nullptr)
		f.portals = nav->corridorFor(f.route, body);
	f.routeDoors = nav != nullptr ? nav->openDoorsOn(f.portals) : std::vector<std::uint64_t>{};
	if (f.portals.empty())
	{
		for (std::size_t i = 1; i < f.route.size(); ++i)
		{
			state::RoutePortal p;
			p.lx = p.rx = f.route[i].x;
			p.lz = p.rz = f.route[i].z;
			p.point = static_cast<std::uint32_t>(i);
			f.portals.push_back(p);
		}
	}
	f.portalNext = 0;
	syncPortalNext(f);
}

void setRoute(state::Fighter& f, std::vector<state::RoutePoint> points, const Navigator* nav, Body body, std::uint32_t next)
{
	f.route = std::move(points);
	f.routeNext = next;
	f.navEpoch = nav != nullptr ? nav->tileEpoch() : 0;
	rebuildCorridor(f, nav, body);
}

void installRoute(state::Fighter& f, std::vector<state::RoutePoint> points, const Navigator* nav, Body body, const RouteInstall& o)
{
	setRoute(f, std::move(points), nav, body, o.next);
	if (o.walkReset)
	{
		f.offPath = 0.0;
		f.restartWalkWindow();
	}
	if (o.bumpVersion)
		++f.routeVersion;
	if (o.clearWhy)
		f.clearWhy = *o.clearWhy;
	if (o.seq)
		f.routeSeq = *o.seq;
	f.routeChase = o.chase;
	f.routeApproach = o.approach;
	if (o.moreLegs)
		f.routeMoreLegs = *o.moreLegs;
	if (o.source)
		f.routeSource = *o.source;
	if (o.resetTries)
		f.routeTries = 0;
	// A plan route re-issued over the wedge it just left keeps the walk's stuck state (Fighter::walkMemory).
	if (o.source && *o.source == state::Fighter::PlanSource::Plan && !o.walkReset)
		f.recallWalk();
	else
		f.walkMemory = {};
}

Route MeshNavigator::farRouteFor(const Traveller& who, double fromX, double fromZ, double toX, double toZ) const
{
	const auto at = outdoorMesh(fromX, fromZ);
	if (!at)
	{
		Route none;
		none.failure = state::AiReason::OffMesh;
		return none;
	}
	// The traveller's clearance: a leg end the body cannot be routed to is no end (a pocket of ground only a radius-0 search reaches).
	return routeFarFrom({at->x(), at->y(), at->z()}, toX, toZ, std::nullopt, who.footprint > 0.0f, Body(who.footprint));
}

std::optional<knav::MeshPoint> MeshNavigator::outdoorMesh(double x, double z) const
{
	return knav::outdoorMesh(query_, x, z, terrain_ != nullptr ? std::optional<double>(terrain_->groundHeight(x, z)) : std::nullopt);
}

std::optional<state::GroundPoint> MeshNavigator::nearestWalkable(double x, double z, double reach, double radius, std::optional<double> y) const
{
	knav::Point out;
	// A body's height keeps the query on its own level; with none the old y 0 stands (the sea-level start of the extent).
	const knav::Point from{static_cast<float>(x), y ? static_cast<float>(*y) : 0.0f, static_cast<float>(z)};
	if (radius > 0.0)
	{
		// A body `radius` wide: the nearest ground where it fits (no wall within `radius` of the point).
		const float limit = static_cast<float>(radius);
		knav::PolyLoc found;
		const auto fits = [&](knav::PolyLoc& loc) { return query_.insetForBody(loc, limit); };
		const float high = y ? 40.0f : 1.0e5f;
		if (!query_.locateWhere(from, {static_cast<float>(reach), high, static_cast<float>(reach)}, fits, found))
			return std::nullopt;
		return state::GroundPoint{found.point[0], found.point[2]};
	}
	// No height given: the ground nearest in xz, whatever its y (NavQuery::nearestPointXZ).
	if (!query_.nearestPointXZ(from, static_cast<float>(reach), out))
		return std::nullopt;
	return state::GroundPoint{out[0], out[2]};
}

double MeshNavigator::roomAhead(double x, double y, double z, double dirX, double dirZ, double radius, double limit) const
{
	constexpr double kStep = 2.0;
	constexpr double kTolerance = 0.5; // a vertex pushed to the route's radius reads a hair under it
	const float need = static_cast<float>(radius - kTolerance);
	double room = 0.0;
	for (double along = 0.0; along <= limit; along += kStep)
	{
		const knav::Point at{static_cast<float>(x + dirX * along), static_cast<float>(y), static_cast<float>(z + dirZ * along)};
		knav::PolyLoc loc;
		if (!query_.locate(at, {1.0f, 20.0f, 1.0f}, loc) || query_.wallDistance(loc, need) < need)
			break;
		room = along;
	}
	return room;
}

Route MeshNavigator::routeFrom(const knav::Position& from, double toX, double toZ, std::optional<double> toY, bool planned,
	Body body, bool straighten) const
{
#if KSIM_PROFILE
	// The tick profiler's path_queries / path_us (every character route lands here; kenshi-k16.6.234).
	const std::uint64_t began = nowNs();
	const std::uint64_t nodes0 = stats_.routeClearanceNodes;
	const auto failures0 = stats_.routeFailures;
	knav::measure::call = {};
	Route route = routeFromUntimed(from, toX, toZ, toY, planned, body, straighten);
	++stats_.routeCalls;
	stats_.routeFound += route.found ? 1 : 0;
	const std::uint64_t took = nowNs() - began;
	stats_.routeNs += took;
	knav::measure::noteRoute(took);
	knav::measure::logRoute(took, route.found, planned, body.radius, from.x, from.z, toX, toZ, route.approach, route.plainFailed);
	if (took > 5'000'000 && std::getenv("KSIM_SLOWQ"))
	{
		// SLOWQ (kenshi-k16.6.319): one line per route query over 5 ms; failure is the knav::PathResult::Failure index (0 = found).
		int failure = 0;
		for (std::size_t i = 0; i < failures0.size(); ++i)
			if (stats_.routeFailures[i] != failures0[i])
				failure = static_cast<int>(i);
		std::fprintf(stderr, "SLOWQ ms=%.1f from=%.0f,%.0f to=%.0f,%.0f r=%.2f planned=%d fail=%d nodes=%llu found=%d approach=%d plainFailed=%d\n",
			static_cast<double>(took) * 1e-6, from.x, from.z, toX, toZ, body.radius, planned ? 1 : 0, failure,
			static_cast<unsigned long long>(stats_.routeClearanceNodes - nodes0), route.found ? 1 : 0, route.approach ? 1 : 0, route.plainFailed ? 1 : 0);
		if (took > 50'000'000)
		{
			// SLOWQ50 (kenshi-k16.6.872): the query's start / goal components and the caller's return addresses (addr2line on the binary).
			knav::PolyLoc a, b;
			const long sa = query_.locate({static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)}, {static_cast<float>(kEndReach), 40.0f, static_cast<float>(kEndReach)}, a)
				? static_cast<long>(const_cast<knav::RouteSets&>(routeSets_).of(mesh_, a)) : -1;
			const double gy = toY ? *toY : 0.0;
			const long sb = query_.locate({static_cast<float>(toX), static_cast<float>(gy), static_cast<float>(toZ)}, {2.0f, 400.0f, 2.0f}, b)
				? static_cast<long>(const_cast<knav::RouteSets&>(routeSets_).of(mesh_, b)) : -1;
			const knav::measure::Call& c = knav::measure::call;
			std::fprintf(stderr, "SLOWQ50 tick=%llu sub=%u tag=%u who=%llu fy=%.1f toY=%d startSet=%ld goalSet=%ld sizes=%u/%u searches=%u findPaths=%u probe=%llu clear=%llu again=%llu runs=%u bt=",
				static_cast<unsigned long long>(knav::measure::tick.load()), knav::measure::lastSub.load(), static_cast<unsigned>(knav::measure::tag), static_cast<unsigned long long>(knav::measure::who),
				from.y, toY ? 1 : 0, sa, sb, sa >= 0 ? routeSets_.size(static_cast<std::uint32_t>(sa)) : 0u, sb >= 0 ? routeSets_.size(static_cast<std::uint32_t>(sb)) : 0u,
				c.searches, c.findPaths, static_cast<unsigned long long>(c.probeNodes), static_cast<unsigned long long>(c.clearNodes), static_cast<unsigned long long>(c.againNodes), c.clearRuns);
#ifdef __GLIBC__
			void* frames[16];
			const int n = backtrace(frames, 16);
			for (int i = 0; i < n; ++i)
				std::fprintf(stderr, "%p ", frames[i]);
#endif
			std::fputc('\n', stderr);
		}
	}
	return route;
#else
	return routeFromUntimed(from, toX, toZ, toY, planned, body, straighten);
#endif
}

Route MeshNavigator::routeFromUntimed(const knav::Position& from, double toX, double toZ, std::optional<double> toY, bool planned,
	Body body, bool straighten) const
{
	// The planner is knav::planRoute (knav/route.hpp), shared with the client's path preview; this maps its plan onto a Route and the counters.
	// A goal with no height is a 2D source: the one outdoor rule gives its height (terrain seed, then the snap); none = off the mesh.
	// The walker's own level is never a goal's height (positions rule 5).
	const std::optional<knav::MeshPoint> outdoor = toY ? std::nullopt : outdoorMesh(toX, toZ);
	if (!toY && !outdoor)
	{
		Route none;
		none.failure = state::AiReason::OffMesh;
		none.check = "goal: no walkable poly within the click reach";
		return none;
	}
	const double goalY = toY ? *toY : outdoor->y();
	knav::RouteRequest request;
	request.from = from;
	request.to = {toX, goalY, toZ};
	request.planned = planned;
	request.radius = body.radius;
	request.water = body.water;
	request.straighten = straighten;
	// Negative cache: a (start poly, goal poly, body, mode) that found no route is not searched again until the mesh changes
	// (NAV patch, door paint, tile rebuild: all bump the revision) or kNoRouteLife calls pass. Call counts, not a clock: deterministic.
	if (negRevision_ != mesh_.revision() || ++negAge_ > kNoRouteLife)
	{
		negative_.clear();
		negRevision_ = mesh_.revision();
		negAge_ = 0;
	}
	// Two kinds of key. Topological (start poly, goal poly): only for a failure whose radius-0 probe failed too (plan.plainFailed), which no
	// start or body in those polys can beat. Any other failure (clearance only, radius 0, ...) is keyed on the exact start and goal
	// quantised to 1 u, so a neighbouring start in the same poly is searched on its own.
	const std::uint8_t mode = static_cast<std::uint8_t>((planned ? 1 : 0) | (straighten ? 2 : 0) | (toY ? 8 : 0));
	const auto q = [](double v) { return static_cast<int>(std::lround(v)); };
	const NoRouteKey exactKey{q(from.x), q(from.z), q(from.y), q(toX), q(toZ), q(goalY),
		static_cast<float>(body.radius), body.water.value_or(-1.0f), static_cast<std::uint8_t>(mode | 16)};
	NoRouteKey polyKey{};
	bool polyKeyed = false;
	knav::PolyLoc startLoc;
	knav::PolyLoc goalLoc;
	if (query_.locate({static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)},
			{static_cast<float>(kEndReach), 40.0f, static_cast<float>(kEndReach)}, startLoc)
		&& query_.locate({static_cast<float>(toX), static_cast<float>(goalY), static_cast<float>(toZ)}, {2.0f, 4.0f, 2.0f}, goalLoc))
	{
		// The topological answer does not depend on the body: radius and water are left out of its key.
		polyKey = {startLoc.tileX, startLoc.tileZ, startLoc.poly, goalLoc.tileX, goalLoc.tileZ, goalLoc.poly, 0.0f, -1.0f, mode};
		polyKeyed = true;
	}
	for (const NoRouteKey* k : {&exactKey, static_cast<const NoRouteKey*>(&polyKey)})
	{
		if (k == &polyKey && !polyKeyed)
			break;
		const auto hit = negative_.find(*k);
		if (hit != negative_.end())
		{
			++stats_.routeNegativeHits;
			++stats_.routeFailures[hit->second.pathFailure];
			return hit->second.route;
		}
	}
	const knav::RoutePlan plan = knav::planRoute(mesh_, query_, routeSets_, request);
	stats_.routeClearanceNodes += plan.clearanceNodes;
	Route route;
	route.check = plan.check;
	if (!plan.found)
	{
		if (plan.failure == knav::RoutePlan::Failure::OffMesh)
			route.failure = state::AiReason::OffMesh;
		else if (plan.failure == knav::RoutePlan::Failure::NoRoute)
			route.failure = state::AiReason::NoRoute;
		if (plan.pathFailure != knav::PathResult::Failure::None)
			++stats_.routeFailures[static_cast<std::size_t>(plan.pathFailure)];
		route.plainFailed = plan.plainFailed;
		route.outOfNodes = plan.pathFailure == knav::PathResult::Failure::OutOfNodes;
		route.approach = plan.approach;
		// A pool-dry search that a locked door would have let through is a goal shut behind the lock, not a far one: no_route, never legs
		// (kenshi-crvsp; a goal sealed off exhausts the pool exactly like a distant one).
		if (route.outOfNodes && !planned)
		{
			knav::RouteRequest through = request;
			through.planned = true;
			route.outOfNodes = !knav::planRoute(mesh_, query_, routeSets_, through).found;
		}
		if (plan.failure == knav::RoutePlan::Failure::NoRoute && plan.pathFailure != knav::PathResult::Failure::OutOfNodes)
		{
			if (negative_.size() >= kNoRouteMax)
				negative_.clear();
			if (plan.plainFailed && polyKeyed)
				negative_[polyKey] = {route, static_cast<std::size_t>(plan.pathFailure)};
			else
				negative_[exactKey] = {route, static_cast<std::size_t>(plan.pathFailure)};
		}
		return route;
	}
	route.found = true;
	route.approach = plan.approach;
	route.reseated = plan.reseated;
	for (const knav::Point& p : plan.points)
	{
		route.points.push_back({p[0], p[2]});
		route.heights.push_back(p[1]);
	}
	return route;
}

bool MeshNavigator::lineClear(double ax, double ay, double az, double tx, double ty, double tz) const
{
	const double dx = tx - ax;
	const double dz = tz - az;
	const double length = std::hypot(dx, dz);
	const int steps = std::max(1, static_cast<int>(std::ceil(length)));
	const knav::Point half{1.5f, 12.0f, 1.5f};
	double gap = 0.0;
	bool blocked = false;
	for (int i = 1; i < steps; ++i)
	{
		const double t = static_cast<double>(i) / steps;
		const knav::Point p{static_cast<float>(ax + dx * t), static_cast<float>(ay + (ty - ay) * t), static_cast<float>(az + dz * t)};
		if (query_.onMesh(p, half))
			continue;
		blocked = true;
		gap += length / steps;
		if (gap > kThinObstacle)
			return false;
	}
	if (!blocked)
		return true;
	// Something thin is in the way: a free-standing obstacle if the walk round it is short.
	const knav::Point from{static_cast<float>(ax), static_cast<float>(ay), static_cast<float>(az)};
	const knav::Point to{static_cast<float>(tx), static_cast<float>(ty), static_cast<float>(tz)};
	const knav::PathResult path = query_.findPath(from, to, {6.0f, 20.0f, 6.0f});
	return path.found && path.complete && path.length <= kDetourRatio * length + kDetourSlack;
}

bool MeshNavigator::straightWalk(double ax, double ay, double az, double tx, double ty, double tz) const
{
	const knav::Point from{static_cast<float>(ax), static_cast<float>(ay), static_cast<float>(az)};
	const knav::Point to{static_cast<float>(tx), static_cast<float>(ty), static_cast<float>(tz)};
	return query_.walkLeg(from, to, 0.0f);
}

Route MeshNavigator::routeToStand(const knav::Position& from, double tx, double ty, double tz, double reach, bool planned,
	Body body) const
{
	constexpr int kAngles = 16;
	constexpr double kRings[] = {0.5, 0.75, 0.9};
	constexpr double kPi = 3.14159265358979323846;
	// The candidates that stand on the mesh within reach with a clear line to the target, in ring-then-angle order.
	struct Candidate
	{
		knav::Point at;
		double straight; // from `from`: no route is shorter, so it bounds the candidate from below
		int order;
	};
	std::vector<Candidate> candidates;
	for (const double ring : kRings)
	{
		for (int a = 0; a < kAngles; ++a)
		{
			const double angle = 2.0 * kPi * a / kAngles;
			const double cx = tx + std::sin(angle) * reach * ring;
			const double cz = tz + std::cos(angle) * reach * ring;
			knav::Point snapped;
			if (!query_.nearestPoint({static_cast<float>(cx), static_cast<float>(ty), static_cast<float>(cz)}, {3.0f, 12.0f, 3.0f}, snapped))
				continue;
			if (std::hypot(snapped[0] - tx, snapped[2] - tz) > reach * 0.95 || std::fabs(snapped[1] - ty) > 30.0)
				continue;
			if (!lineClear(snapped[0], snapped[1], snapped[2], tx, ty, tz))
				continue;
			candidates.push_back({snapped, std::hypot(snapped[0] - from.x, snapped[2] - from.z), static_cast<int>(candidates.size())});
		}
	}
	// Nearest first, and the search stops once the straight line to the next is longer than the best route found (a route is never
	// shorter than the line): the same winner as routing every candidate (the first of equal lengths in the old order), with the
	// far side of the ring never searched (kenshi-k16.7.64).
	std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& l, const Candidate& r) { return l.straight < r.straight; });
	Route best;
	double bestLength = 0.0;
	int bestOrder = 0;
	for (const Candidate& c : candidates)
	{
		if (best.found && c.straight > bestLength)
			break;
		Route route = routeFrom(from, c.at[0], c.at[2], c.at[1], planned, body);
		if (!route.found || route.approach)
			continue;
		double length = 0.0;
		double px = from.x;
		double pz = from.z;
		for (const state::GroundPoint& point : route.points)
		{
			length += std::hypot(point.x - px, point.z - pz);
			px = point.x;
			pz = point.z;
		}
		if (!best.found || length < bestLength || (length == bestLength && c.order < bestOrder))
		{
			best = std::move(route);
			bestLength = length;
			bestOrder = c.order;
		}
	}
	return best;
}

} // namespace ksim

namespace ksim
{

std::string MeshNavigator::refusalDetail(const knav::Position& from, double toX, double toZ, std::optional<double> toY, double radius) const
{
	knav::PolyLoc a, b;
	const bool haveA = query_.locate({static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)}, {static_cast<float>(kEndReach), 40.0f, static_cast<float>(kEndReach)}, a);
	const bool haveB = query_.locate({static_cast<float>(toX), static_cast<float>(toY ? *toY : 0.0), static_cast<float>(toZ)}, {2.0f, 400.0f, 2.0f}, b);
	const auto setOf = [&](bool have, const knav::PolyLoc& loc) { return have ? static_cast<long>(const_cast<knav::RouteSets&>(routeSets_).of(mesh_, loc)) : -1L; };
	const bool compRefuse = haveA && haveB && query_.componentsRefuse(knav::Point{static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)}, b.point, static_cast<float>(radius));
	const double age = lastSwapAt_.time_since_epoch().count() == 0 ? -1.0 : std::chrono::duration<double>(std::chrono::steady_clock::now() - lastSwapAt_).count();
	char text[360];
	std::snprintf(text, sizeof(text), "startPoly=%s startSet=%ld goalPoly=%s goalSet=%ld compRefuse=%d tileEpoch=%llu doorPaints=%llu swapAge=%.1f swapAdded=%zu swapRemoved=%zu",
		haveA ? (std::to_string(a.tileX) + "/" + std::to_string(a.tileZ) + "/" + std::to_string(a.poly)).c_str() : "-", setOf(haveA, a),
		haveB ? (std::to_string(b.tileX) + "/" + std::to_string(b.tileZ) + "/" + std::to_string(b.poly)).c_str() : "-", setOf(haveB, b), compRefuse ? 1 : 0,
		static_cast<unsigned long long>(tileEpoch_), static_cast<unsigned long long>(doorPaints_), age, lastSwapAdded_, lastSwapRemoved_);
	return text;
}

} // namespace ksim
