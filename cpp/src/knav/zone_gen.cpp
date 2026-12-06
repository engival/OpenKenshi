#include "knav/zone_gen.hpp"

#include "knav/ground.hpp"
#include "knav/native_tiles.hpp"
#include "knav/surfgen.hpp"
#include "kworld/coords.hpp"

#include <DetourNavMesh.h>
#include <clipper2/clipper.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <set>

namespace knav
{

namespace
{
// How far over an interior floor kept past the mask hull the ground is cut (rwh.383 step 4: the ground under it is the carver's, whatever its height; the
// Armoury's door sill lies up to 1.2 u under the ground it meets). Inside the hull the carver has taken the ground already.
constexpr double kInteriorCutReach = 4.0;

std::atomic<void (*)()> workerInit{ nullptr };
void runWorkerThreadInit()
{
	if (void (*init)() = workerInit.load())
		init();
}
} // namespace

void setWorkerThreadInit(void (*init)())
{
	workerInit = init;
}

namespace {

// The door's inside stand point (DoorStuff+0x3c8; rwh.404 Q2, exe 14029cc90): pivot = the door shape's centre, n = (the `door navmesh axis` column of its
// orientation) x UNIT_Y, inside = pivot - 15 n, dropped by a ray down from the pivot's height against the building's group-9 shapes (no hit: the pivot's
// height, no sea clamp), then the wrong-side fix-up along axis x (the door's up). A door with no collision shape: the door's construction position, the
// placement's (rwh.404 "Also seen"). `kind` reports which: 0 shape + ray hit, 1 shape, no ray hit, 2 construction position.
std::array<double, 3> doorInsidePoint(const kworld::AreaBuilding& building, int& kind)
{
	const kworld::WorldShape* door = nullptr;
	for (const kworld::WorldShape& shape : *building.shapes)
		if (shape.use == kworld::NavUse::Door && shape.door == building.nav.firstDoor)
		{
			door = &shape;
			break;
		}
	if (door == nullptr)
	{
		kind = 2;
		return { building.placed.x, building.placed.y, building.placed.z };
	}
	const std::array<double, 3> pivot = { 0.5 * (door->min[0] + door->max[0]), 0.5 * (door->min[1] + door->max[1]), 0.5 * (door->min[2] + door->max[2]) };
	double axis3[3];
	for (int i = 0; i < 3; ++i)
		axis3[i] = door->axes[3 * building.nav.doorNavAxis + i];
	const double nx = -axis3[2], nz = axis3[0]; // axis x UNIT_Y (y is 0)
	std::array<double, 3> inside = { pivot[0] - 15.0 * nx, pivot[1], pivot[2] - 15.0 * nz };
	kind = 1;
	double hitY = -1e30;
	for (const kworld::WorldShape& solid : *building.shapes)
	{
		if (!solid.group9)
			continue;
		for (std::size_t t = 0; t + 2 < solid.indices.size(); t += 3)
		{
			const float* a = &solid.vertices[3 * solid.indices[t]];
			const float* b = &solid.vertices[3 * solid.indices[t + 1]];
			const float* c = &solid.vertices[3 * solid.indices[t + 2]];
			const double area = (double(b[0]) - a[0]) * (double(c[2]) - a[2]) - (double(b[2]) - a[2]) * (double(c[0]) - a[0]);
			if (std::abs(area) < 1e-9)
				continue;
			const double wa = ((b[0] - inside[0]) * (c[2] - inside[2]) - (b[2] - inside[2]) * (c[0] - inside[0])) / area;
			const double wb = ((c[0] - inside[0]) * (a[2] - inside[2]) - (c[2] - inside[2]) * (a[0] - inside[0])) / area;
			const double wc = 1.0 - wa - wb;
			if (wa < 0.0 || wb < 0.0 || wc < 0.0)
				continue;
			const double y = wa * a[1] + wb * b[1] + wc * c[1];
			if (y <= pivot[1] && y > hitY)
				hitY = y;
		}
	}
	if (hitY > -1e29)
	{
		inside[1] = hitY;
		kind = 0;
	}
	// d = axis x (the door node's up: the placement's y column)
	const double w = building.placed.qw, x = building.placed.qx, y = building.placed.qy, z = building.placed.qz;
	const double up[3] = { 2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x) };
	const double d[3] = { axis3[1] * up[2] - axis3[2] * up[1], axis3[2] * up[0] - axis3[0] * up[2], axis3[0] * up[1] - axis3[1] * up[0] };
	const double side = (inside[0] - pivot[0]) * d[0] + (inside[1] - pivot[1]) * d[1] + (inside[2] - pivot[2]) * d[2];
	if (side > -5.0)
		for (int i = 0; i < 3; ++i)
			inside[i] -= d[i] * (side + 10.0);
	return inside;
}

} // namespace

std::vector<GeneratedBuilding> generateBuildings(const kworld::AreaGeometry& area, ZoneGenReport* report, int threads, const NavConfig* config)
{
	// Each building is generated on its own (a pure function of its shapes); the results keep the area's order whatever the thread count.
	std::vector<const kworld::AreaBuilding*> todo;
	for (const kworld::AreaBuilding& building : area.buildings)
	{
		if (!building.mask || !building.shapes || building.shapes->empty())
			continue;
		if (config != nullptr && !config->window.empty())
		{
			// a building whose box (plus the assembly's 16 u margin) misses the zone's tile window touches none of its tiles: its own zone generates it
			double lo[2] = { 1e30, 1e30 }, hi[2] = { -1e30, -1e30 };
			for (const kworld::WorldShape& shape : *building.shapes)
			{
				lo[0] = std::min<double>(lo[0], shape.min[0]);
				hi[0] = std::max<double>(hi[0], shape.max[0]);
				lo[1] = std::min<double>(lo[1], shape.min[2]);
				hi[1] = std::max<double>(hi[1], shape.max[2]);
			}
			const double wx0 = config->originX + config->window.x0 * config->tileSize - 16.0, wx1 = config->originX + (config->window.x1 + 1) * config->tileSize + 16.0;
			const double wz0 = config->originZ + config->window.z0 * config->tileSize - 16.0, wz1 = config->originZ + (config->window.z1 + 1) * config->tileSize + 16.0;
			if (hi[0] < wx0 || lo[0] > wx1 || hi[1] < wz0 || lo[1] > wz1)
				continue;
		}
		todo.push_back(&building);
	}
	const bool logBuildings = std::getenv("KSIM_NAV_GEN_LOG") != nullptr; // one stderr line per building as it starts: finds the slow one
	std::vector<GeneratedBuilding> made(todo.size());
	std::vector<char> ok(todo.size(), 0);
	std::vector<std::string> why(todo.size());
	const auto work = [&](std::size_t i)
	{
		const kworld::AreaBuilding& building = *todo[i];
		try
		{
			if (logBuildings)
				std::fprintf(stderr, "knav: surface generator building %s: %zu shapes\n", building.id.c_str(), building.shapes->size());
			surfgen::Input in;
			// in the building's own frame (surfgen.hpp Input::pose); a caller that set no local copies: world axes
			const bool local = building.localShapes && building.localMask;
			if (local)
				in.pose = surfgen::Input::poseOf(building.placed);
			for (const kworld::WorldShape& shape : local ? *building.localShapes : *building.shapes)
				in.shapes.push_back(&shape);
			for (const kworld::WorldShape& shape : local ? *building.localMask : *building.mask)
				in.mask.push_back(&shape);
			GeneratedBuilding& one = made[i];
			one.building = &building;
			// A GatewayBuilding-class building (the factory's class for `is wall gate`; vf+0x3d8) gets no Interior job, intact or ruined: the zone gather,
			// the zone build and setDestroyed all skip it (rwh.402, rwh.360, rwh.404 Q3). No interior side, no prune: the floor inside the hull goes to the zone side.
			const bool noInterior = building.nav.wallGate;
			in.noInterior = noInterior;
			one.gatewaySkipped = noInterior;
			if (!noInterior)
			{
				// A building with a door object (vf+0x3e0: the `doors` list's first entry; a ruin has none) seeds from the door's inside point (rwh.404 Q2), else the exe
				// takes the first shopkeeper / general location node (rwh.290, rwh.370; a ruin's nodes are destroyed), else the origin ray / lowest piece.
				if (building.nav.hasDoor && !building.nav.ruined)
				{
					in.seed = doorInsidePoint(building, one.doorSeedKind);
					in.seedIsNode = true;
					one.doorSeeded = true;
				} else if (!building.nav.ruined) {
					for (const kworld::WorldShape& shape : *building.shapes)
						if (shape.seedNode)
						{
							in.seed = { (*shape.seedNode)[0], (*shape.seedNode)[1], (*shape.seedNode)[2] };
							in.seedIsNode = true;
							one.nodeSeeded = true;
							break;
						}
				}
			}
			if (!noInterior)
			{
				surfgen::Settings intCfg;
				std::size_t emptied = 0;
				intCfg.weldEmptied = &emptied;
				one.interior = surfgen::generate(in, intCfg);
				if (emptied > 0)
					std::fprintf(stderr, "knav: weld-empty building %s: %zu surface(s) emptied (interior side)\n", building.id.c_str(), emptied);
			}
			in.side = surfgen::Side::Zone;
			surfgen::Settings zoneCfg;
			zoneCfg.keepZoneIslands = true;
			std::size_t keptFaces = 0;
			double keptArea = 0.0;
			zoneCfg.keptIslandFaces = &keptFaces;
			zoneCfg.keptIslandArea = &keptArea;
			std::size_t zoneEmptied = 0;
			zoneCfg.weldEmptied = &zoneEmptied;
			zoneCfg.rayLanded = &one.rayLanded;
			one.zoneSide = surfgen::generate(in, zoneCfg);
			if (zoneEmptied > 0)
				std::fprintf(stderr, "knav: weld-empty building %s: %zu surface(s) emptied (zone side)\n", building.id.c_str(), zoneEmptied);
			if (logBuildings && keptFaces > 0)
				std::fprintf(stderr, "knav: building %s: zone side keeps %zu face(s), %.0f u2, the seed's flood does not reach\n", building.id.c_str(), keptFaces, keptArea);
			// Only a building with no walkable face on either side fails. An outdoor-only one (the floor all outside the mask hull: ramparts, platforms)
			// keeps its zone side; a door the generator painted no face for (its volume misses the floor) still leaves the building's floor: the Recast
			// pass that kept such a gate is gone, and dropping the building left it out of bounds (kenshi-k16.7.216).
			if (one.interior.faces.empty() && one.zoneSide.faces.empty())
				throw std::runtime_error("no walkable faces on either side (" + std::to_string(building.shapes->size()) + " shapes, mask " + std::to_string(building.mask->size()) + ")");
			one.interior.info = building.id;
			one.min[0] = one.min[1] = 1e30;
			one.max[0] = one.max[1] = -1e30;
			for (const kworld::WorldShape& shape : *building.shapes)
			{
				one.min[0] = std::min<double>(one.min[0], shape.min[0]);
				one.max[0] = std::max<double>(one.max[0], shape.max[0]);
				one.min[1] = std::min<double>(one.min[1], shape.min[2]);
				one.max[1] = std::max<double>(one.max[1], shape.max[2]);
			}
			ok[i] = 1;
		} catch (const std::exception& e) {
			why[i] = e.what();
		}
	};
	std::atomic<std::size_t> next{ 0 };
	const auto drain = [&]
	{
		for (std::size_t i = next++; i < todo.size(); i = next++)
			work(i);
	};
	std::vector<std::thread> pool;
	for (std::size_t t = 1; t < std::min<std::size_t>(static_cast<std::size_t>(std::max(threads, 1)), todo.size()); ++t)
		pool.emplace_back([&drain] { runWorkerThreadInit(); drain(); });
	drain();
	for (std::thread& thread : pool)
		thread.join();
	std::vector<GeneratedBuilding> out;
	for (std::size_t i = 0; i < todo.size(); ++i)
	{
		if (ok[i])
			out.push_back(std::move(made[i]));
		else if (report != nullptr)
		{
			++report->buildingsFailed;
			report->failedIds.push_back(todo[i]->id);
			report->failedWhy.push_back(why[i]);
		}
	}
	std::size_t nodeSeeded = 0, doorSeeded = 0, rayed = 0, ruins = 0, gateways = 0, kinds[3] = {};
	for (const GeneratedBuilding& one : out)
	{
		gateways += one.gatewaySkipped;
		if (one.gatewaySkipped)
			continue;
		nodeSeeded += one.nodeSeeded;
		doorSeeded += one.doorSeeded;
		kinds[one.doorSeeded ? one.doorSeedKind : 0] += one.doorSeeded;
		rayed += one.rayLanded && !one.nodeSeeded && !one.doorSeeded && !one.building->nav.ruined;
		ruins += one.building->nav.ruined;
		if (!one.nodeSeeded && !one.doorSeeded && !one.rayLanded && !one.building->nav.ruined)
			std::fprintf(stderr, "knav: interior seed: no ray hit, lowest-piece fallback: %s\n", one.building->id.c_str());
	}
	const std::size_t fallbacks = out.size() - gateways - nodeSeeded - doorSeeded - rayed - ruins;
	if (report != nullptr)
	{
		report->buildings = out.size();
		report->nodeSeeded = nodeSeeded;
		report->raySeeded = rayed;
		report->fallbackSeeded = fallbacks;
		report->doorSeeded = doorSeeded;
		report->gatewaySkipped = gateways;
	}
	std::fprintf(stderr, "knav: interior seeds: %zu from a location node, %zu from the door's inside point (%zu ray hit, %zu no hit, %zu construction position), %zu from the origin ray, %zu lowest-piece fallback, %zu ruin, %zu gateway skipped\n",
		nodeSeeded, doorSeeded, kinds[0], kinds[1], kinds[2], rayed, fallbacks, ruins, gateways);
	return out;
}

namespace
{

double msSince(std::chrono::steady_clock::time_point start)
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// The xz area of the top faces in a component, over opposite edges only, that holds no ground face and no `linked` edge (rim or interior seam).
double unlinkedTops(const native::Mesh& m)
{
	std::vector<std::size_t> parent(m.faces.size());
	for (std::size_t f = 0; f < parent.size(); ++f)
		parent[f] = f;
	const auto find = [&](std::size_t v) { while (parent[v] != v) v = parent[v] = parent[parent[v]]; return v; };
	std::vector<std::uint8_t> open(m.faces.size(), 0), rootOpen(m.faces.size(), 0);
	std::vector<double> area(m.faces.size(), 0.0);
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		open[f] = !m.faces[f].top;
		for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges; ++k)
		{
			const native::Edge& e = m.edges[k];
			open[f] |= e.linked;
			if (e.oppositeFace >= 0)
				parent[find(f)] = find(static_cast<std::size_t>(e.oppositeFace));
			area[f] += (m.vertices[e.a][0] * m.vertices[e.b][2] - m.vertices[e.b][0] * m.vertices[e.a][2]) / 2;
		}
	}
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		rootOpen[find(f)] |= open[f];
	double sum = 0;
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		sum += rootOpen[find(f)] ? 0.0 : std::fabs(area[f]);
	return sum;
}

// A zone-side door face (data 4 / 5): its ring, height band and winding sign.
struct DoorRing
{
	std::int32_t data = 4;
	std::uint64_t key = 0;
	std::vector<std::array<double, 3>> ring;
	double lo = 1e30, hi = -1e30, sign = 1.0, mx = 0, mz = 0;
	bool merged = false; // the ring is the hull of several faces' rings (cutUnkeyedDoors)
};

// The convex hull in plan of a point set (counter-clockwise: Andrew's monotone chain), heights kept from the points.
std::vector<std::array<double, 3>> hullXZ(std::vector<std::array<double, 3>> pts)
{
	std::sort(pts.begin(), pts.end(), [](const auto& a, const auto& b) { return a[0] != b[0] ? a[0] < b[0] : a[2] < b[2]; });
	const auto cross = [](const auto& o, const auto& a, const auto& b) { return (a[0] - o[0]) * (b[2] - o[2]) - (a[2] - o[2]) * (b[0] - o[0]); };
	std::vector<std::array<double, 3>> hull(2 * pts.size());
	std::size_t k = 0;
	for (std::size_t i = 0; i < pts.size(); ++i)
	{
		while (k >= 2 && cross(hull[k - 2], hull[k - 1], pts[i]) <= 0)
			--k;
		hull[k++] = pts[i];
	}
	for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i)
	{
		while (k >= t && cross(hull[k - 2], hull[k - 1], pts[i - 1]) <= 0)
			--k;
		hull[k++] = pts[i - 1];
	}
	hull.resize(k > 1 ? k - 1 : k);
	return hull;
}

DoorRing doorRing(const native::Mesh& side, const native::Face& door)
{
	DoorRing out;
	out.data = door.data;
	out.key = door.door;
	for (std::uint32_t k = 0; k < door.numEdges; ++k)
		out.ring.push_back(side.vertices[side.edges[door.startEdge + k].a]);
	double area2 = 0;
	for (std::size_t k = 0; k < out.ring.size(); ++k)
	{
		const auto& a = out.ring[k];
		const auto& b = out.ring[(k + 1) % out.ring.size()];
		area2 += a[0] * b[2] - b[0] * a[2];
		out.lo = std::min(out.lo, a[1]);
		out.hi = std::max(out.hi, a[1]);
		out.mx += a[0] / out.ring.size();
		out.mz += a[2] / out.ring.size();
	}
	out.sign = area2 < 0 ? -1.0 : 1.0;
	return out;
}

std::array<double, 3> faceCentre(const native::Mesh& mesh, const native::Face& face)
{
	std::array<double, 3> c{};
	for (std::uint32_t k = 0; k < face.numEdges; ++k)
		for (int i = 0; i < 3; ++i)
			c[i] += mesh.vertices[mesh.edges[face.startEdge + k].a][i] / face.numEdges;
	return c;
}

bool centreInside(const DoorRing& d, double cx, double cz)
{
	for (std::size_t k = 0; k < d.ring.size(); ++k)
	{
		const auto& a = d.ring[k];
		const auto& b = d.ring[(k + 1) % d.ring.size()];
		if (d.sign * ((b[0] - a[0]) * (cz - a[2]) - (b[2] - a[2]) * (cx - a[0])) < -1e-3)
			return false;
	}
	return true;
}

// The walkable face nearest the door's middle within 3 u, in its height band (nullptr: none).
native::Face* nearestFace(native::Mesh& world, const DoorRing& d)
{
	native::Face* best = nullptr;
	double bestD = 3.0 * 3.0;
	for (native::Face& face : world.faces)
	{
		if (face.data == 4 || face.data == 5)
			continue;
		const auto c = faceCentre(world, face);
		const double dist = (c[0] - d.mx) * (c[0] - d.mx) + (c[2] - d.mz) * (c[2] - d.mz);
		if (c[1] < d.lo - 2.0 || c[1] > d.hi + 2.0 || dist >= bestD)
			continue;
		bestD = dist;
		best = &face;
	}
	return best;
}

// Cuts the door's own strip out of every floor face its ring crosses (in the door's height band) and keys the strip; the rest of the face stays as
// hole-free pieces. A cut that would leave a slot hole splits the face across the strip first; one that still leaves a hole is left alone. Runs BEFORE weldMesh, so the weld shares the new vertices, splits the
// T-junctions and links the pieces; pieces keep the source face's winding, and an edge lying on one of its edges keeps that edge's flags and linked
// bit. Heights come from the face's plane. Returns strips keyed (kenshi-k16.7.218).
std::size_t cutDoorStrip(native::Mesh& world, const DoorRing& d)
{
	using namespace Clipper2Lib;
	constexpr double S = 1024.0;
	const auto toPath = [&](const std::vector<std::array<double, 3>>& pts)
	{
		Path64 path;
		for (const auto& v : pts)
			path.push_back(Point64(std::llround(v[0] * S), std::llround(v[2] * S)));
		if (Clipper2Lib::Area(path) < 0)
			std::reverse(path.begin(), path.end());
		return path;
	};
	// a door ring can be a sliver (0.2 u wide, ~0.005 u2): widen it by 0.3 u so the cut has an area
	const Paths64 clip = InflatePaths({ toPath(d.ring) }, 0.3 * S, JoinType::Miter, EndType::Polygon);
	const Rect64 clipBox = GetBounds(clip);
	std::size_t keyed = 0;
	const std::size_t count = world.faces.size();
	// the points the cut makes, by lattice point: (height, vertex). One vertex for every piece that has the point, of this face or the next
	std::map<std::pair<long long, long long>, std::vector<std::pair<double, std::uint32_t>>> cutPoints;
	for (std::size_t f = 0; f < count; ++f)
	{
		const native::Face face = world.faces[f];
		if (face.data == 4 || face.data == 5 || face.numEdges < 3)
			continue;
		std::vector<std::array<double, 3>> pts;
		double ylo = 1e30, yhi = -1e30, twice = 0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			pts.push_back(world.vertices[world.edges[face.startEdge + k].a]);
			ylo = std::min(ylo, pts.back()[1]);
			yhi = std::max(yhi, pts.back()[1]);
		}
		if (yhi < d.lo - 2.0 || ylo > d.hi + 2.0)
			continue;
		const Paths64 subject{ toPath(pts) };
		const Rect64 faceBox = GetBounds(subject);
		if (faceBox.right < clipBox.left || faceBox.left > clipBox.right || faceBox.bottom < clipBox.top || faceBox.top > clipBox.bottom)
			continue; // xz boxes apart: no overlap, skip the clipper call
		for (std::size_t k = 0; k < pts.size(); ++k)
			twice += pts[k][0] * pts[(k + 1) % pts.size()][2] - pts[(k + 1) % pts.size()][0] * pts[k][2];
		const Paths64 strip = Intersect(subject, clip, FillRule::NonZero);
		if (strip.empty())
			continue;
		// A face whose edge lies within a hair of the widened strip's edge (a ground face 0.28 u beside the door's painted top, the clip's 0.3 u
		// widening ending 0.02 u inside it) would leave a zero-width keyed sliver that holds the face's link to the door; the weld drops the sliver as
		// thin and the floor loses its link to the strip (Small Shack doors 55,31/9 and 52,31/231, kenshi-k16.7.472). Such a face stays as it is.
		bool thick = false;
		double overlap = 0, longest = 0;
		for (const Path64& piece : strip)
		{
			overlap += std::fabs(Clipper2Lib::Area(piece));
			double perimeter = 0;
			for (std::size_t k = 0; k < piece.size(); ++k)
				perimeter += std::hypot(static_cast<double>(piece[(k + 1) % piece.size()].x - piece[k].x), static_cast<double>(piece[(k + 1) % piece.size()].y - piece[k].y));
			longest = std::max(longest, perimeter);
			thick = thick || (perimeter > 0 && 2.0 * std::fabs(Clipper2Lib::Area(piece)) / perimeter > 0.1 * S);
		}
		// A hair-wide overlap stays uncut only on a face that is mostly outside the clip; a sliver face the clip covers a quarter of or more is cut
		// and keyed: left whole it bridged the interior's doorway edge to the ground past the shut door (zones 40,50 / 15,19 / 2,46 at recipe 142,
		// kenshi-k16.7.487).
		// A hair that only pokes a corner into the clip (perimeter under 2 u) is cut as well: the keyed sliver is what parts its neighbours.
		if (!thick && (overlap > 0.25 * std::fabs(twice) / 2 * S * S || longest < 2.0 * S))
			thick = true;
		if (!thick)
			continue;
		Paths64 rest = Difference(subject, clip, FillRule::NonZero);
		const auto hasHole = [](const Paths64& pieces)
		{
			for (const Path64& piece : pieces)
				if (Clipper2Lib::Area(piece) < 0)
					return true;
			return false;
		};
		if (hasHole(rest))
		{
			// The strip lies inside the face (a long gate slab between two post holes): the rest has a slot for a hole. Split the face in two across the
			// strip's middle, so each half's slot is a notch open to the cut line, and cut each half alone; the strip stays one piece (kenshi-k16.7.467).
			const bool alongX = clipBox.right - clipBox.left >= clipBox.bottom - clipBox.top;
			const std::int64_t mid = alongX ? (clipBox.left + clipBox.right) / 2 : (clipBox.top + clipBox.bottom) / 2;
			const std::int64_t far = 1LL << 40;
			Paths64 halves;
			for (const bool upper : { false, true })
			{
				const std::int64_t lo = upper ? mid : -far, hi = upper ? far : mid;
				halves.push_back(alongX ? Path64{ Point64(lo, -far), Point64(hi, -far), Point64(hi, far), Point64(lo, far) }
					: Path64{ Point64(-far, lo), Point64(far, lo), Point64(far, hi), Point64(-far, hi) });
			}
			rest.clear();
			for (const Path64& half : halves)
				for (const Path64& piece : Difference(Intersect(subject, { half }, FillRule::NonZero), clip, FillRule::NonZero))
					rest.push_back(piece);
			if (hasHole(rest))
				continue;
		}
		// the face's plane: y = y0 + gx * (x - x0) + gz * (z - z0) from the corner triple with the largest area
		const auto& p0 = pts[0];
		double gx = 0, gz = 0, best = 0;
		for (std::size_t i = 1; i + 1 < pts.size(); ++i)
		{
			const double ax = pts[i][0] - p0[0], az = pts[i][2] - p0[2], bx = pts[i + 1][0] - p0[0], bz = pts[i + 1][2] - p0[2];
			const double det = ax * bz - az * bx;
			if (std::fabs(det) > best)
			{
				best = std::fabs(det);
				gx = ((pts[i][1] - p0[1]) * bz - (pts[i + 1][1] - p0[1]) * az) / det;
				gz = ((pts[i + 1][1] - p0[1]) * ax - (pts[i][1] - p0[1]) * bx) / det;
			}
		}
		// The door's band is tested on the strip itself, at the heights the cut gives its corners (a source corner's own, else the plane's), not on the
		// whole face: a sloped ground face whose far corner reaches the band keyed a strip at the plane's height far below it (Crab Town 62,43/20,
		// kenshi-k16.7.534).
		{
			double sylo = 1e30, syhi = -1e30;
			for (const Path64& piece : strip)
				for (const Point64& q : piece)
				{
					const double x = q.x / S, z = q.y / S;
					double y = p0[1] + gx * (x - p0[0]) + gz * (z - p0[2]);
					for (const auto& c : pts)
						if (std::hypot(x - c[0], z - c[2]) < 2.0 / S)
							y = c[1];
					sylo = std::min(sylo, y);
					syhi = std::max(syhi, y);
				}
			if (syhi < d.lo - 2.0 || sylo > d.hi + 2.0)
				continue;
		}
		const std::vector<native::Edge> source(world.edges.begin() + face.startEdge, world.edges.begin() + face.startEdge + face.numEdges);
		const std::vector<std::array<double, 3>> sourceCorners = pts;
		// the source edge a piece edge lies on (both ends within 2 / S of the segment), if any
		const auto onSource = [&](const std::array<double, 3>& p, const std::array<double, 3>& q) -> int
		{
			const auto near = [&](const std::array<double, 3>& r, const std::array<double, 3>& a, const std::array<double, 3>& b)
			{
				const double ex = b[0] - a[0], ez = b[2] - a[2], len2 = ex * ex + ez * ez;
				const double t = len2 > 0 ? std::clamp(((r[0] - a[0]) * ex + (r[2] - a[2]) * ez) / len2, 0.0, 1.0) : 0.0;
				return std::hypot(r[0] - (a[0] + t * ex), r[2] - (a[2] + t * ez)) < 3.0 / S;
			};
			for (std::size_t k = 0; k < sourceCorners.size(); ++k)
			{
				const auto& a = sourceCorners[k];
				const auto& b = sourceCorners[(k + 1) % sourceCorners.size()];
				if (near(p, a, b) && near(q, a, b))
					return static_cast<int>(k);
			}
			return -1;
		};
		std::vector<char> relinked(source.size(), 0);
		const std::size_t firstNew = world.edges.size();
		bool first = true;
		const auto emit = [&](Path64 path, std::int32_t data, std::uint64_t key)
		{
			if (twice < 0)
				std::reverse(path.begin(), path.end()); // the face's own winding (clipper's is positive)
			// A corner of the source face keeps its own vertex (the lattice is the cut's, not the mesh's: a corner written back from it sat up to
			// 1 / 2S off its neighbours' and waited for a weld, kenshi-k16.7.291); a point the cut made is one vertex wherever it comes up again.
			std::vector<std::uint32_t> ids;
			for (const Point64& q : path)
			{
				const double x = q.x / S, z = q.y / S;
				std::uint32_t id = UINT32_MAX;
				for (std::size_t k = 0; k < sourceCorners.size() && id == UINT32_MAX; ++k)
					if (std::hypot(x - sourceCorners[k][0], z - sourceCorners[k][2]) < 2.0 / S)
						id = source[k].a;
				if (id == UINT32_MAX)
				{
					const double y = p0[1] + gx * (x - p0[0]) + gz * (z - p0[2]);
					// the same crossing can come out one lattice step apart from the two booleans (the strip and the rest): one point
					for (long long dx = -1; dx <= 1 && id == UINT32_MAX; ++dx)
						for (long long dz = -1; dz <= 1 && id == UINT32_MAX; ++dz)
						{
							const auto known = cutPoints.find({ q.x + dx, q.y + dz });
							if (known == cutPoints.end())
								continue;
							for (const auto& [height, vertex] : known->second)
								if (std::fabs(height - y) < 1e-3)
									id = vertex;
						}
					if (id == UINT32_MAX)
					{
						id = static_cast<std::uint32_t>(world.vertices.size());
						world.vertices.push_back({ x, y, z });
						cutPoints[{ q.x, q.y }].push_back({ y, id });
					}
				}
				if (ids.empty() || (ids.back() != id && ids.front() != id))
					ids.push_back(id);
			}
			if (ids.size() < 3)
				return;
			native::Face made = face;
			made.startEdge = static_cast<std::uint32_t>(world.edges.size());
			made.numEdges = static_cast<std::uint16_t>(ids.size());
			made.data = data;
			made.door = key;
			std::vector<std::array<double, 3>> corners;
			for (const std::uint32_t id : ids)
				corners.push_back(world.vertices[id]);
			for (std::size_t k = 0; k < ids.size(); ++k)
			{
				native::Edge edge;
				edge.a = ids[k];
				edge.b = ids[(k + 1) % ids.size()];
				if (const int sk = onSource(corners[k], corners[(k + 1) % ids.size()]); sk >= 0)
				{
					const auto at = static_cast<std::size_t>(sk);
					edge.flags = source[at].flags;
					edge.linked = source[at].linked;
					// the whole source edge survives: it takes over the neighbour's link
					const auto& c0 = sourceCorners[at];
					const auto& c1 = sourceCorners[(at + 1) % sourceCorners.size()];
					if (source[at].oppositeEdge >= 0 && relinked[at] == 0 && std::hypot(corners[k][0] - c0[0], corners[k][2] - c0[2]) < 2.0 / S
						&& std::hypot(corners[(k + 1) % ids.size()][0] - c1[0], corners[(k + 1) % ids.size()][2] - c1[2]) < 2.0 / S)
					{
						relinked[at] = 1;
						edge.oppositeEdge = source[at].oppositeEdge;
						edge.oppositeFace = source[at].oppositeFace;
						native::Edge& neighbour = world.edges[static_cast<std::size_t>(source[at].oppositeEdge)];
						neighbour.oppositeEdge = static_cast<std::int32_t>(world.edges.size());
						neighbour.oppositeFace = first ? static_cast<std::int32_t>(f) : static_cast<std::int32_t>(world.faces.size());
					}
				}
				world.edges.push_back(edge);
			}
			if (first) { world.faces[f] = made; first = false; }
			else world.faces.push_back(made);
		};
		for (const Path64& path : strip)
			emit(path, d.data, d.key);
		for (const Path64& path : rest)
			emit(path, face.data, face.door);
		if (first)
			continue;	// no piece came out with an area: the face stays as it was
		// a neighbour whose edge met only part of a source edge now has an open edge there (the weld splits and links it)
		for (std::size_t k = 0; k < source.size(); ++k)
			if (source[k].oppositeEdge >= 0 && relinked[k] == 0)
			{
				// A source edge the cut broke into several (a door strip across a long top edge: the whole top has no terrain line cutting it first) is
				// no longer one edge for the neighbour's, which the lattice cannot pair with its parts. The longest part of it takes the link, so the
				// seam stays walkable (10,41 stair 520a4b reach, kenshi-k16.7.345).
				std::size_t longest = world.edges.size();
				double reach = 0;
				for (std::size_t e = firstNew; e < world.edges.size(); ++e)
				{
					const native::Edge& piece = world.edges[e];
					if (piece.oppositeEdge >= 0 || piece.linked || onSource(world.vertices[piece.a], world.vertices[piece.b]) != static_cast<int>(k))
						continue;
					const double len = std::hypot(world.vertices[piece.a][0] - world.vertices[piece.b][0], world.vertices[piece.a][2] - world.vertices[piece.b][2]);
					if (len > reach)
					{
						reach = len;
						longest = e;
					}
				}
				if (longest < world.edges.size())
				{
					native::Edge& neighbour = world.edges[static_cast<std::size_t>(source[k].oppositeEdge)];
					world.edges[longest].oppositeEdge = source[k].oppositeEdge;
					world.edges[longest].oppositeFace = source[k].oppositeFace;
					neighbour.oppositeEdge = static_cast<std::int32_t>(longest);
					for (std::size_t g = f; g < world.faces.size(); ++g)
						if (g == f || g >= count)
							if (longest >= world.faces[g].startEdge && longest < world.faces[g].startEdge + world.faces[g].numEdges)
								neighbour.oppositeFace = static_cast<std::int32_t>(g);
					continue;
				}
				native::Edge& neighbour = world.edges[static_cast<std::size_t>(source[k].oppositeEdge)];
				neighbour.oppositeEdge = -1;
				neighbour.oppositeFace = -1;
			}
		// the face's old edges belong to no face now; a neighbour that was linked to one points at its new edge, so the old edge must not point back (an
		// opposite that is not mutual, kenshi-k16.7.228)
		for (std::uint32_t k = face.startEdge; k < face.startEdge + face.numEdges; ++k)
		{
			world.edges[k].oppositeEdge = -1;
			world.edges[k].oppositeFace = -1;
		}
		++keyed;
	}
	return keyed;
}

// The convex hull (xz) of a door shape's vertices, with its height band, as a DoorRing keyed by the shape's door key (data 4: open).
bool shapeDoorRing(const kworld::WorldShape& shape, DoorRing& out)
{
	std::vector<std::array<double, 2>> points;
	for (std::size_t v = 0; v + 2 < shape.vertices.size(); v += 3)
		points.push_back({ shape.vertices[v], shape.vertices[v + 2] });
	std::sort(points.begin(), points.end());
	points.erase(std::unique(points.begin(), points.end()), points.end());
	if (points.size() < 3)
		return false;
	const auto turn = [](const auto& o, const auto& a, const auto& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); };
	std::vector<std::array<double, 2>> hull(2 * points.size());
	std::size_t k = 0;
	for (std::size_t p = 0; p < points.size(); ++p)
	{
		while (k >= 2 && turn(hull[k - 2], hull[k - 1], points[p]) <= 0.0)
			--k;
		hull[k++] = points[p];
	}
	for (std::size_t p = points.size() - 1, lower = k + 1; p-- > 0;)
	{
		while (k >= lower && turn(hull[k - 2], hull[k - 1], points[p]) <= 0.0)
			--k;
		hull[k++] = points[p];
	}
	hull.resize(k > 1 ? k - 1 : k);
	if (hull.size() < 3)
		return false;
	out = DoorRing{};
	out.data = 4;
	out.key = shape.door;
	out.lo = shape.min[1];
	for (const auto& h : hull)
		out.ring.push_back({ h[0], shape.min[1], h[1] });
	out.sign = 1.0;
	return true;
}

// Before the weld: every door's ring is cut out of the floor faces it crosses and keyed, so a locked door covers its whole opening (a face keyed by
// centre alone leaves the rest of the opening walkable). A door the generator painted no face for (its volume misses the building's own floor: a
// wall gate over open ground) has no zone-side face; its shape's hull is cut (from `area`: a cached `generated` can outlive its building pointers). Returns the keys cut, and in `fromShapes` how many were shape-only.
std::set<std::uint64_t> cutUnkeyedDoors(native::Mesh& world, const std::vector<GeneratedBuilding>& generated, const kworld::AreaGeometry& area,
	std::size_t& fromShapes)
{
	std::set<std::uint64_t> cut, faced;
	for (const GeneratedBuilding& one : generated)
	{
		for (const native::Mesh* side : { &one.zoneSide, &one.interior })
			for (const native::Face& door : side->faces)
				if (door.data == 4 || door.data == 5)
					faced.insert(door.door);
		// A door's painted part is one face per convex piece of the surface (and per surface); its volume is convex, so the faces of one door within 2 u
		// of each other in height are cut as one strip, the convex hull of their rings: the 0.3 u widenings of neighbouring rings never leave a cluster
		// of slivers where they overlap (kenshi-k16.7.479).
		std::vector<DoorRing> strips;
		for (const native::Face& door : one.zoneSide.faces)
		{
			if (door.data != 4 && door.data != 5)
				continue;
			DoorRing d = doorRing(one.zoneSide, door);
			DoorRing* into = nullptr;
			for (DoorRing& other : strips)
				if (other.key == d.key && other.data == d.data && d.lo <= other.hi + 2.0 && other.lo <= d.hi + 2.0)
					into = &other;
			if (into == nullptr)
				strips.push_back(std::move(d));
			else
			{
				into->ring.insert(into->ring.end(), d.ring.begin(), d.ring.end());
				into->lo = std::min(into->lo, d.lo);
				into->hi = std::max(into->hi, d.hi);
				into->merged = true;
			}
		}
		for (DoorRing& d : strips)
		{
			if (d.merged)
				d.ring = hullXZ(std::move(d.ring));
			if (cutDoorStrip(world, d) > 0)
				cut.insert(d.key);
		}
	}
	for (const kworld::AreaBuilding& building : area.buildings)
		for (std::size_t i = 0; building.shapes && i < building.shapes->size(); ++i)
		{
			const kworld::WorldShape& shape = (*building.shapes)[i];
			DoorRing d;
			if (shape.use != kworld::NavUse::Door || shape.door == 0 || faced.count(shape.door) != 0 || !shapeDoorRing(shape, d))
				continue;
			d.hi = shape.max[1];
			if (cutDoorStrip(world, d) > 0 && cut.insert(shape.door).second)
				++fromShapes;
		}
	return cut;
}

// Door faces of the zone sides (data 4 / 5), painted on the ground mesh's faces whose centre lies inside them (the zone side's tops come out of
// knav::ground as plain faces: kenshi-k16.7.188 D2); a door with none keys the face nearest its middle within 3 u. Returns {door faces, faces
// painted, doors that keyed nothing}; a door in `cut` was keyed by its strip before the weld.
std::array<std::size_t, 3> paintDoors(native::Mesh& world, const std::vector<GeneratedBuilding>& generated, const std::set<std::uint64_t>& cut)
{
	std::size_t doors = 0, painted = 0, unkeyed = 0;
	for (const GeneratedBuilding& one : generated)
	{
		for (const native::Face& door : one.zoneSide.faces)
		{
			if (door.data != 4 && door.data != 5)
				continue;
			++doors;
			if (cut.count(door.door) != 0)
			{
				++painted;
				continue;
			}
			const DoorRing d = doorRing(one.zoneSide, door);
			const std::size_t before = painted;
			for (native::Face& face : world.faces)
			{
				if (face.data == 4 || face.data == 5)
					continue;
				const auto c = faceCentre(world, face);
				if (c[1] < d.lo - 2.0 || c[1] > d.hi + 2.0 || !centreInside(d, c[0], c[2]))
					continue;
				face.data = door.data;
				face.door = door.door;
				++painted;
			}
			if (painted != before)
				continue;
			if (native::Face* best = nearestFace(world, d))
			{
				best->data = door.data;
				best->door = door.door;
				++painted;
			} else {
				++unkeyed;
			}
		}
	}
	return { doors, painted, unkeyed };
}

} // namespace

std::vector<std::array<double, 2>> zoneBakeSeeds(const kworld::Heightmap& terrain, const kworld::AreaGeometry& area,
	const std::vector<Point>& seedsDef, kworld::ZoneCell zone, float waterLevel)
{
	std::vector<Point> points = zoneSeeds(terrain, area, seedsDef, zone, zone, waterLevel);
	const std::vector<Point> origins = buildingSeeds(area);
	points.insert(points.end(), origins.begin(), origins.end());
	std::vector<std::array<double, 2>> seeds;
	for (const Point& point : points)
		seeds.push_back({ point[0], point[2] });
	return seeds;
}

struct GroundWindows::Entry
{
	native::Mesh mesh;
	ground::Stats stats;
	std::vector<GeneratedBuilding> generated; // moved out by the zone's own bake
	ZoneGenReport gen; // generateBuildings' counts for it
};

void GroundWindows::invalidate(kworld::ZoneCell zone)
{
	for (int dz = -1; dz <= 1; ++dz)
		for (int dx = -1; dx <= 1; ++dx)
			entries.erase({ zone.x + dx, zone.z + dz });
}

std::vector<BakedTile> bakeZone(const NavConfig& config, const kworld::Heightmap& terrain, const kworld::AreaGeometry& area,
	const std::vector<std::array<double, 2>>& seeds, int threads, ZoneGenReport* report, GroundWindows* windows, kworld::ZoneCell zone)
{
	ZoneGenReport local;
	const bool wantWelded = report != nullptr && report->wantWelded;
	std::vector<GeneratedBuilding> generated;
	std::shared_ptr<GroundWindows::Entry> own;
	if (windows != nullptr)
	{
		auto found = windows->entries.find({ zone.x, zone.z });
		if (found != windows->entries.end())
			own = found->second;
	}
	if (own != nullptr)
	{
		generated = std::move(own->generated);
		local = own->gen;
	} else {
		const auto surfStart = std::chrono::steady_clock::now();
		generated = generateBuildings(area, &local, threads, &config);
		local.msSurf = msSince(surfStart);
	}
	ground::Params params;
	params.topOverlapCensus = wantWelded;
	params.slopeRefine = std::getenv("KSIM_NAV_SLOPE_REFINE_OFF") == nullptr;	// a trial switch
	const bool logWindows = std::getenv("KSIM_NAV_GEN_LOG") != nullptr;
	const double wx0 = config.originX + config.window.x0 * config.tileSize, wx1 = config.originX + (config.window.x1 + 1) * config.tileSize;
	const double wz0 = config.originZ + config.window.z0 * config.tileSize, wz1 = config.originZ + (config.window.z1 + 1) * config.tileSize;
	const double width = wx1 - wx0, depth = wz1 - wz0;
	// One window's ground: the area's cutters (no re-gather: the placements are in `area`), the zone sides of the generated buildings that reach it.
	const auto window = [&](const std::vector<GeneratedBuilding>& generated, const std::vector<std::array<double, 2>>& seeds, const kworld::AreaGeometry& source,
		double x0, double z0, double x1, double z1, ground::Stats* stats) -> native::Mesh
	{
		const ground::Grid grid = ground::makeGrid(terrain, x0, z0, x1, z1, params.stride);
		std::vector<ground::Cutter> cutters = ground::cuttersOfArea(source, terrain, grid.x0, grid.z0, grid.x0 + (grid.nx - 1) * grid.step, grid.z0 + (grid.nz - 1) * grid.step);
		for (const GeneratedBuilding& one : generated)
			if (!one.zoneSide.faces.empty() && one.max[0] >= x0 - 16.0 && one.min[0] <= x1 + 16.0 && one.max[1] >= z0 - 16.0 && one.min[1] <= z1 + 16.0)
				cutters.push_back(ground::zoneSideCutter(one.zoneSide, one.building->id));
		for (const GeneratedBuilding& one : generated)
			if (!one.interior.faces.empty() && one.max[0] >= x0 - 16.0 && one.min[0] <= x1 + 16.0 && one.max[1] >= z0 - 16.0 && one.min[1] <= z1 + 16.0)
			{
				std::vector<std::array<float, 4>> hull;
				if (one.building->mask && !one.building->mask->empty())
					hull = kworld::interiorMaskHull(*one.building->mask);
				cutters.push_back(ground::interiorFloorCutter(one.interior, one.building->id, 0.3, &hull, kInteriorCutReach));
			}
		if (!logWindows)
			return ground::generate(grid, seeds, cutters, params, stats);
		// one stderr line per window: what it was given and where its time went (kenshi-k16.7.212: finds the slow window and its phase)
		std::size_t tris = 0, biggest = 0;
		for (std::size_t i = 0; i < cutters.size(); ++i)
		{
			tris += cutters[i].tris.size() / 3;
			if (cutters[i].tris.size() > cutters[biggest].tris.size())
				biggest = i;
		}
		native::Mesh mesh = ground::generate(grid, seeds, cutters, params, stats);
		// face sizes in xz: a mesh of slivers shows here before it shows as a tile over the polygon cap
		std::size_t under1 = 0, under10 = 0;
		double area = 0;
		for (const native::Face& face : mesh.faces)
		{
			double area2 = 0;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const native::Edge& e = mesh.edges[face.startEdge + k];
				area2 += mesh.vertices[e.a][0] * mesh.vertices[e.b][2] - mesh.vertices[e.b][0] * mesh.vertices[e.a][2];
			}
			area += std::fabs(area2) / 2;
			under1 += std::fabs(area2) < 2;
			under10 += std::fabs(area2) < 20;
		}
		const std::pair<const std::string, double>* worst = nullptr;
		for (const auto& dropped : stats->topDropped)
			if (worst == nullptr || dropped.second > worst->second)
				worst = &dropped;
		std::fprintf(stderr, "knav: ground window %.0f,%.0f: %zu cutters, %zu triangles (largest %zu: %s), %zu top shapes (%zu by surfgen), %zu top pieces, %zu faces"
			" (%zu under 1 u2, %zu under 10 u2), area %.0f u2 (tops %.0f; %zu top faces pruned, %.0f u2, most %.0f: %s), %zu links;"
			" ms grid %.0f, cut %.0f, trim %.0f, simplify %.0f (%zu corners put on seams), tops %.0f, link %.0f, merge %.0f, prune %.0f;"
			" slope refined %zu (%.0f u2), walkable cut %zu (%.0f u2 lost)\n", x0, z0, cutters.size(), tris,
			cutters.empty() ? 0 : cutters[biggest].tris.size() / 3, cutters.empty() ? "" : cutters[biggest].label.c_str(), stats->topShapes, stats->topSurfgen,
			stats->topPieces, mesh.faces.size(), under1, under10, area, stats->topArea, stats->topDroppedFaces, stats->topDroppedArea, worst ? worst->second : 0.0,
			worst ? worst->first.c_str() : "", stats->topLinks, stats->msGrid, stats->msCut, stats->msTrim, stats->msSimplify, stats->conformed, stats->msTops, stats->msLink, stats->msMerge - stats->msLink, stats->msPrune,
			stats->slopeRefined, stats->slopeRefinedArea, stats->slopeRefinedWalkable, stats->slopeRefinedLost);
		return mesh;
	};
	const auto groundStart = std::chrono::steady_clock::now();
	// own window + four neighbours (E, W, S, N), the neighbours only for their rims: stitchRims makes the shared vertex sets equal.
	// With `windows` each is the zone's own window, built once for the whole run; without, the neighbours are built here from this zone's data.
	struct Side
	{
		double x0, z0, x1, z1;
		int axis;
		double edge;
		int dx, dz;
		std::shared_ptr<GroundWindows::Entry> entry;
	};
	std::array<Side, 4> sides = { {
		{ wx1, wz0, wx1 + width, wz1, 0, wx1, 1, 0, {} }, { wx0 - width, wz0, wx0, wz1, 0, wx0, -1, 0, {} },
		{ wx0, wz1, wx1, wz1 + depth, 2, wz1, 0, 1, {} }, { wx0, wz0 - depth, wx1, wz0, 2, wz0, 0, -1, {} } } };
	const auto inWorld = [](const Side& side) { return side.x0 >= kworld::kWorldMin && side.x1 <= -kworld::kWorldMin && side.z0 >= kworld::kWorldMin && side.z1 <= -kworld::kWorldMin; };
	// a window to build: its entry, the data it is built from, and its box
	struct Job
	{
		std::shared_ptr<GroundWindows::Entry> entry;
		const std::vector<GeneratedBuilding>* generated;
		std::vector<std::array<double, 2>> seeds;
		std::shared_ptr<const kworld::AreaGeometry> area;
		double x0, z0, x1, z1;
	};
	const std::shared_ptr<const kworld::AreaGeometry> ownArea(std::shared_ptr<void>(), &area); // not owned
	std::vector<Job> jobs;
	// another zone's own window, from its own gathered data and seeds, entered in `windows` (not built yet: the job does that)
	const auto neighbourJob = [&](kworld::ZoneCell other, double x0, double z0, double x1, double z1) -> Job
	{
		auto entry = std::make_shared<GroundWindows::Entry>();
		windows->entries[{ other.x, other.z }] = entry;
		auto otherArea = std::make_shared<const kworld::AreaGeometry>(windows->gather(other));
		const NavConfig otherConfig = configForWorldZones(other, other);
		entry->generated = generateBuildings(*otherArea, &entry->gen, threads, &otherConfig);
		return { entry, &entry->generated, zoneBakeSeeds(terrain, *otherArea, windows->seedsDef, other, config.waterLevel), otherArea, x0, z0, x1, z1 };
	};
	if (windows == nullptr)
	{
		own = std::make_shared<GroundWindows::Entry>();
		jobs.push_back({ own, &generated, seeds, ownArea, wx0, wz0, wx1, wz1 });
		for (Side& side : sides)
			if (inWorld(side))
			{
				side.entry = std::make_shared<GroundWindows::Entry>();
				// this zone's data stands for the neighbour's; its ground takes the plain 3 x 3 probes of its own window, so the world cull finds it seeded
				std::vector<std::array<double, 2>> probes = seeds;
				for (int j = 0; j < 3; ++j)
					for (int i = 0; i < 3; ++i)
						probes.push_back({ side.x0 + 1.0 + i * (width - 2.0) / 2.0, side.z0 + 1.0 + j * (depth - 2.0) / 2.0 });
				jobs.push_back({ side.entry, &generated, std::move(probes), ownArea, side.x0, side.z0, side.x1, side.z1 });
			}
	} else {
		if (own == nullptr)
		{
			own = std::make_shared<GroundWindows::Entry>();
			own->gen = local;
			windows->entries[{ zone.x, zone.z }] = own;
			jobs.push_back({ own, &generated, seeds, ownArea, wx0, wz0, wx1, wz1 });
		}
		for (Side& side : sides)
		{
			if (!inWorld(side))
				continue;
			const kworld::ZoneCell other{ zone.x + side.dx, zone.z + side.dz };
			auto found = windows->entries.find({ other.x, other.z });
			if (found != windows->entries.end())
			{
				side.entry = found->second;
				continue;
			}
			jobs.push_back(neighbourJob(other, side.x0, side.z0, side.x1, side.z1));
			side.entry = jobs.back().entry;
		}
	}
	std::atomic<int> next{ 0 };
	const auto drain = [&]
	{
		for (std::size_t i = next++; i < jobs.size(); i = next++)
		{
			Job& job = jobs[i];
			job.entry->mesh = window(*job.generated, job.seeds, *job.area, job.x0, job.z0, job.x1, job.z1, &job.entry->stats);
		}
	};
	std::vector<std::thread> pool;
	for (int t = 1; t < std::max(1, std::min<int>(threads, jobs.size())); ++t)
		pool.emplace_back([&drain] { runWorkerThreadInit(); drain(); });
	drain();
	for (std::thread& thread : pool)
		thread.join();
	ground::Stats stats = own->stats;
	native::Mesh world = own->mesh;
	for (Side& side : sides)
		if (side.entry != nullptr && !side.entry->mesh.faces.empty())
			local.stitched += ground::stitchRims(world, side.entry->mesh, side.axis, side.edge);
	{
		// The world cull (kenshi-k16.7.293): a component with no seed of its own stays only if it reaches seeded ground through the windows around
		// it. With `windows` the flood reads any zone's own window (built here when no bake has yet); without, only the four stand-ins are known and
		// what leads past them stays undecided (kept).
		std::vector<std::shared_ptr<GroundWindows::Entry>> held;
		const ground::CullFetch fetch = [&](int dx, int dz, ground::CullWindow& out) -> int
		{
			const double x0 = wx0 + dx * width, z0 = wz0 + dz * depth, x1 = wx1 + dx * width, z1 = wz1 + dz * depth;
			if (x0 < kworld::kWorldMin || x1 > -kworld::kWorldMin || z0 < kworld::kWorldMin || z1 > -kworld::kWorldMin)
				return 0;
			std::shared_ptr<GroundWindows::Entry> entry;
			for (const Side& side : sides)
				if (side.dx == dx && side.dz == dz)
					entry = side.entry;
			if (entry == nullptr && windows == nullptr)
				return 2;
			if (entry == nullptr)
			{
				const kworld::ZoneCell other{ zone.x + dx, zone.z + dz };
				const auto found = windows->entries.find({ other.x, other.z });
				if (found != windows->entries.end())
					entry = found->second;
				else
				{
					Job job = neighbourJob(other, x0, z0, x1, z1);
					job.entry->mesh = window(*job.generated, job.seeds, *job.area, x0, z0, x1, z1, &job.entry->stats);
					entry = job.entry;
				}
			}
			held.push_back(entry);
			out = { &entry->mesh, &entry->stats.faceSeeded, &entry->stats.topTouching, x0, z0, x1, z1 };
			return 1;
		};
		std::vector<std::uint8_t> seeded = stats.faceSeeded;
		const std::vector<std::uint8_t> ownSeeded = seeded;
		const ground::CullStats cull = ground::cullUnseeded(world, seeded, { &world, &ownSeeded, &stats.topTouching, wx0, wz0, wx1, wz1 }, fetch);
		local.seamPruned = local.cullFaces = cull.faces;
		local.cullWindows = cull.windows;
		local.cullCapped = cull.capped;
		local.cullTopArea = cull.topArea;
		local.cullGroundArea = cull.groundArea;
		local.cullKeptArea = cull.keptArea;
		stats.topFaces = 0;
		for (const native::Face& face : world.faces)
			stats.topFaces += face.top;
	}
	local.topsUnlinkedAfterCull = unlinkedTops(world);
	// a row-order scan: the window north-west of this one has served every zone that reads it (the cull of the next zone still reads the one north)
	if (windows != nullptr)
		windows->entries.erase({ zone.x - 1, zone.z - 1 });
	const std::set<std::uint64_t> cutDoors = cutUnkeyedDoors(world, generated, area, local.doorsFromShapes);
	if (wantWelded)
		local.preWeldWorld = world;
	// the generator's lattice (kenshi-k16.7.300): the corners on the tile grid before the pairing pass, so the tile converter rounds nothing
	// and a corner wherever an edge crosses a tile line (kenshi-k16.7.306), so it cuts a face at its own corners
	// the ground's own height at a point: the window grid's (the terrain, clamped to the sea plane, ground.cpp kSeaLevel)
	const auto groundY = [&terrain](double x, double z) { return std::max(100.0, terrain.height(x, z)); };
	const ground::TileLines tileLines{ static_cast<double>(config.tileSize), config.originX, config.originZ };
	// the doorways: the zone's mesh takes the interiors' doorway corners into its link edges; each interior then takes the zone's (below)
	ground::LatticeLinks doorways;
	for (const GeneratedBuilding& one : generated)
	{
		for (const std::array<double, 3>& corner : ground::linkCorners(one.interior, tileLines))
			doorways.corners.push_back(corner);
		for (const auto& edge : ground::linkEdges(one.interior, tileLines))
			doorways.edges.push_back(edge);
	}
	// where this pass puts the zone's seam corners: an interior made with a corner on the same point takes the same place (one corner set, decided here)
	std::vector<std::pair<std::uint32_t, std::array<double, 3>>> seamBefore;
	for (const native::Edge& e : world.edges)
		if (e.linked && e.oppositeFace < 0)
			for (const std::uint32_t v : { e.a, e.b })
				seamBefore.push_back({ v, world.vertices[v] });
	local.lattice = ground::latticeMesh(world, kGeneratedTileCell, 0.101, 1.0, tileLines, 0.04, &doorways, groundY);
	doorways.corners = ground::linkCorners(world, tileLines);
	doorways.edges = ground::linkEdges(world, tileLines);
	for (const auto& [v, from] : seamBefore)
		doorways.moved.push_back({ from, world.vertices[v] });
	doorways.snap = 1.0;
	const ground::WeldStats weld = ground::weldMesh(world);
	local.collinearDropped = ground::dropCollinearWallVertices(world, 0.01, 0.05, tileLines);
	local.welded = weld.welded;
	local.weldMoved = weld.moved;
	local.weldSplit = weld.split;
	local.weldCutRefused = weld.cutRefused;
	local.weldPaired = weld.paired;
	for (const native::Face& face : world.faces)
	{
		// reflex corner: a turn against the winding of the whole face; self overlap: the fan triangles' areas add up to more than the face's
		double twice = 0.0, fan = 0.0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const auto& a = world.vertices[world.edges[face.startEdge + k].a];
			const auto& b = world.vertices[world.edges[face.startEdge + (k + 1) % face.numEdges].a];
			twice += a[0] * b[2] - b[0] * a[2];
		}
		const double sign = twice < 0 ? -1.0 : 1.0;
		bool reflex = false;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const auto& a = world.vertices[world.edges[face.startEdge + k].a];
			const auto& b = world.vertices[world.edges[face.startEdge + (k + 1) % face.numEdges].a];
			const auto& c = world.vertices[world.edges[face.startEdge + (k + 2) % face.numEdges].a];
			reflex = reflex || sign * ((b[0] - a[0]) * (c[2] - b[2]) - (b[2] - a[2]) * (c[0] - b[0])) < -0.02;
		}
		const auto& o = world.vertices[world.edges[face.startEdge].a];
		for (std::uint32_t k = 1; k + 1 < face.numEdges; ++k)
		{
			const auto& a = world.vertices[world.edges[face.startEdge + k].a];
			const auto& b = world.vertices[world.edges[face.startEdge + k + 1].a];
			fan += std::fabs((a[0] - o[0]) * (b[2] - o[2]) - (a[2] - o[2]) * (b[0] - o[0]));
		}
		local.reflexFaces += reflex;
		local.selfOverlapFaces += fan > std::fabs(twice) + 0.02;
	}
	if (wantWelded)
		local.weldedWorld = world;
	local.groundFaces = world.faces.size();
	local.topFaces = stats.topFaces;
	if (wantWelded)
		local.groundStats = stats;
	local.topKept = stats.topKept;
	local.msGround = msSince(groundStart);
	const auto painted = paintDoors(world, generated, cutDoors);
	local.doorFaces = painted[0];
	local.doorFacesPainted = painted[1];
	local.doorsUnkeyed = painted[2];
	// the vertices that walkable faces surround on every side (kenshi-ffmi.31): after the doors are painted, so a door face is a class of its own.
	// The faces it makes have new inner edges; where one crosses a tile line the lattice pass gives it its corner, and the weld pairs the parts.
	ground::SurroundedParams surroundedParams;
	surroundedParams.tiles = tileLines;
	if (const char* nudge = std::getenv("KSIM_NAV_NUDGE"))
		surroundedParams.nudge = std::atof(nudge);	// a trial switch: 0 is off
	if (!std::getenv("KSIM_NAV_SURROUNDED_OFF"))
		local.surrounded = ground::removeSurroundedVertices(world, surroundedParams);
	if (local.surrounded.removed > 0 || local.surrounded.merged > 0 || local.surrounded.nudged > 0)
	{
		local.surroundedLattice = ground::latticeMesh(world, kGeneratedTileCell, 0.101, 1.0, tileLines, 0.04, nullptr, groundY, &local.lattice.lineAt);
		ground::weldMesh(world);
		local.surrounded.facesAfter = world.faces.size();
		local.groundFaces = world.faces.size();
	}
	// one nativeTiles call over the world mesh and the interiors
	const auto tileStart = std::chrono::steady_clock::now();
	local.topsUnlinkedFinal = unlinkedTops(world);
	if (wantWelded)
		local.finalWorld = world;
	std::vector<native::Mesh> meshes;
	meshes.push_back(std::move(world));
	for (GeneratedBuilding& one : generated)
		if (!one.interior.faces.empty())
		{
			meshes.push_back(one.interior);
			if (wantWelded)
			{
				local.preLatticeMeshes.resize(meshes.size());
				local.preLatticeMeshes.back() = one.interior;
			}
			{
				// an interior is on the lattice as the zone's mesh is (its own pass: the two are separate meshes, joined at the door by snapLinks)
				const ground::LatticeStats made = ground::latticeMesh(meshes.back(), kGeneratedTileCell, 0.101, 1.0, tileLines, 0.04, &doorways);
				local.interiorLattice.moved += made.moved;
				local.interiorLattice.joined += made.joined;
				local.interiorLattice.inserted += made.inserted;
				local.interiorLattice.pinched += made.pinched;
				local.interiorLattice.dropped += made.dropped;
				local.interiorLattice.flipped += made.flipped;
				local.interiorLattice.onTileLine += made.onTileLine;
				local.interiorLattice.pairedAcross += made.pairedAcross;
				local.interiorLattice.columned += made.columned;
				local.interiorLattice.shortEdges += made.shortEdges;
				local.interiorLattice.nearCorners += made.nearCorners;
				local.interiorLattice.turned += made.turned;
				local.interiorLattice.crossed += made.crossed;
				local.interiorLattice.earsCut += made.earsCut;
				local.interiorLattice.linkSnapped += made.linkSnapped;
				local.interiorLattice.linkLed += made.linkLed;
				local.interiorLattice.seamTaken += made.seamTaken;
				local.interiorLattice.ledToLink += made.ledToLink;
				local.interiorLattice.nearEdges += made.nearEdges;
				local.interiorLattice.areaIn += made.areaIn;
				local.interiorLattice.areaOut += made.areaOut;
			}
			ZoneGenReport::InteriorArea made{ one.interior.info, (one.min[0] + one.max[0]) / 2, (one.min[1] + one.max[1]) / 2, 0.0 };
			for (const native::Face& face : meshes.back().faces)
			{
				double twice = 0;
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const native::Edge& e = meshes.back().edges[face.startEdge + k];
					twice += meshes.back().vertices[e.a][0] * meshes.back().vertices[e.b][2] - meshes.back().vertices[e.b][0] * meshes.back().vertices[e.a][2];
				}
				made.area += std::fabs(twice) / 2;
			}
			local.interiors.push_back(std::move(made));
		}
	std::vector<TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	if (wantWelded)
		local.finalMeshes = meshes;
	NativeTileStats tileStats;
	std::vector<BakedTile> tiles = nativeTiles(config, meshes, coords, nativeDoorKeys(area.buildings), &tileStats, kGeneratedTileCell,
		[&terrain](double x, double z) { return terrain.height(x, z); });
	if (!tiles.empty())
	{
		// The last cut, on the tiles as Detour links them (kenshi-k16.7.293): the ground generator joins a top to the ground wherever their edges meet
		// the matcher's rule, but an edge links once and the weld drops thin faces, so a top can end with no link at all. A top polygon that no
		// link joins to a ground or interior polygon, or to the zone's rim (the cull above decided what crosses it), is cut like NavMesh::prune cuts.
		NavMesh linked = NavMesh::fromTiles(config, tiles);
		const auto isTop = [&](int x, int z, int p)
		{
			const auto marks = tileStats.topPolys.find({ x, z });
			const auto faces = tileStats.polyFace.find({ x, z });
			return marks != tileStats.topPolys.end() && static_cast<std::size_t>(p) < marks->second.size() && marks->second[static_cast<std::size_t>(p)] != 0
				&& !(faces != tileStats.polyFace.end() && static_cast<std::size_t>(p) < faces->second.size() && faces->second[static_cast<std::size_t>(p)] == 0xffffffffu);
		};
		local.cutPolys = linked.pruneFrom([&](int x, int z, int p) { return !isTop(x, z, p); }, true);
		if (local.cutPolys > 0)
			for (BakedTile& tile : tiles)
			{
				const BakedTile* cut = linked.tile(tile.x, tile.z);
				const dtMeshTile* detour = linked.detour().getTileAt(tile.x, tile.z, 0);
				for (int p = 0; cut != nullptr && p < detour->header->polyCount; ++p)
				{
					if (detour->polys[p].flags != 0)
						continue;
					double twice = 0;
					for (int k = 0; k < detour->polys[p].vertCount; ++k)
					{
						const float* a = &detour->verts[detour->polys[p].verts[k] * 3];
						const float* b = &detour->verts[detour->polys[p].verts[(k + 1) % detour->polys[p].vertCount] * 3];
						twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
					}
					local.cutArea += std::fabs(twice) / 2;
				}
				if (cut != nullptr)
					tile.data = cut->data;
			}
	}
	local.tiles = tiles.size();
	local.overfullTiles = tileStats.overfull;
	local.maxPolys = tileStats.maxPolys;
	local.openLinks = tileStats.openLinks;
	local.openShared = tileStats.openShared;
	local.stepsAcrossLine = tileStats.stepsAcrossLine;
	local.openSharedEdges = std::move(tileStats.openSharedEdges);
	local.tilePolys = tileStats.tilePolys;
	local.topPolys = std::move(tileStats.topPolys);
	local.polyFace = std::move(tileStats.polyFace);
	local.polySource = std::move(tileStats.polySource);
	local.nativeFanned = tileStats.fanned;
	local.nativeRepaired = tileStats.repaired;
	local.nativeOffGrid = tileStats.offGrid;
	local.tileAreaIn = tileStats.areaIn;
	local.partnerRule = tileStats.partnerRule;
	local.linkSnapped = tileStats.linkSnapped;
	local.linkSnapReach = tileStats.linkSnapReach;
	local.linkSplits = tileStats.linkSplits;
	local.tileAreaOut = tileStats.areaOut;
	local.tileAreaDuplicate = tileStats.areaDuplicate;
	local.nativeOwnCorners = tileStats.ownCorners;
	local.nativeRepairStep = tileStats.repairStep;
	local.fannedFaces = tileStats.fannedFaces;
	local.msTiles = msSince(tileStart);
	if (report != nullptr)
		*report = std::move(local);
	return tiles;
}

} // namespace knav
