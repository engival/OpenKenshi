#include "knav/zone_gen.hpp"

#include "zone_doors.hpp"
#include "zone_floors.hpp"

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
			in.paintDoors = false;	// no door is painted on a building's own faces: the doors are made once, last, from their collision slabs (cutSlabDoors)
			// in the building's own frame (surfgen.hpp Input::pose); a caller that set no local copies: world axes
			const bool local = building.localShapes && building.localMask;
			if (local)
				in.pose = surfgen::Input::poseOf(building.placed);
			// a named building's special case (special/special.hpp specialShapes): some of its shapes replaced by made ones
			const std::vector<kworld::WorldShape> replaced = local ? specialShapes(building) : std::vector<kworld::WorldShape>{};
			for (const kworld::WorldShape& shape : !replaced.empty() ? replaced : local ? *building.localShapes : *building.shapes)
				in.shapes.push_back(&shape);
			for (const kworld::WorldShape& shape : local ? *building.localMask : *building.mask)
				in.mask.push_back(&shape);
			// a named building's special case (special/special.hpp): its wall as a ring of its own, open where the door crosses it
			if (local)
				if (const std::optional<RingWall> wall = specialRingWall(building))
				{
					surfgen::Input::ExtraCut extra;
					extra.solid.push_back(wall->outer);
					extra.open.push_back(wall->inner);
					extra.open.push_back({ wall->door.begin(), wall->door.end() });
					// the ring decides the sides too, for the floor and what leads up to it (the ramp): inside the wall and in its doorway is the interior's
					extra.inside.push_back(wall->inner);
					extra.inside.push_back({ wall->door.begin(), wall->door.end() });
					extra.sideLo = -1e300;
					extra.at = wall->at;
					extra.yLo = wall->yLo;
					extra.yHi = wall->yHi;
					in.extraCut.push_back(std::move(extra));
				}
			if (local)
				for (const UpperRing& ring : specialUpperRings(building))
				{
					surfgen::Input::ExtraCut extra;
					extra.solid.push_back(ring.outer);
					extra.open.push_back(ring.inner);
					extra.inside.push_back(ring.inner);
					for (const auto& opening : ring.opening)
					{
						extra.open.push_back(opening);
						extra.inside.push_back(opening);
					}
					extra.yLo = ring.yLo;
					extra.yHi = ring.yHi;
					in.extraCut.push_back(std::move(extra));
				}
			GeneratedBuilding& one = made[i];
			one.building = &building;
			one.id = building.id;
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
				if (report != nullptr && report->surfStages)
					intCfg.onStage = [&one](const char* name, const std::vector<std::vector<std::array<double, 3>>>& rings) { one.stages.push_back({ name, { rings, {} } }); };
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
			if (report != nullptr && report->surfStages)
				zoneCfg.onStage = [&one](const char* name, const std::vector<std::vector<std::array<double, 3>>>& rings)
				{
					for (GeneratedBuilding::Stage& stage : one.stages)
						if (stage.name == name)
						{
							stage.rings[1] = rings;
							return;
						}
					one.stages.push_back({ name, { std::vector<std::vector<std::array<double, 3>>>{}, rings } });
				};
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
	// debug (ZoneGenReport::onStep, kenshi-ffmi.57): the steps of this function in the order they run
	using StepPoly = ZoneGenReport::StepPoly;
	const std::function<void(const char*, const std::vector<StepPoly>&)> onStep = report != nullptr ? report->onStep : nullptr;
	// a mesh's faces as step polygons: `cls` < 0 takes the face's own class (a door, a top, else ground)
	const auto stepFaces = [](std::vector<StepPoly>& out, const native::Mesh& mesh, int cls)
	{
		for (const native::Face& face : mesh.faces)
		{
			StepPoly poly;
			poly.cls = cls >= 0 ? cls : face.door != 0 ? 2 : face.top ? 1 : 0;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
				poly.ring.push_back(mesh.vertices[mesh.edges[face.startEdge + k].a]);
			out.push_back(std::move(poly));
		}
	};
	const auto stepMesh = [&](const char* name, const native::Mesh& mesh)
	{
		if (!onStep)
			return;
		std::vector<StepPoly> polys;
		stepFaces(polys, mesh, -1);
		onStep(name, polys);
	};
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
		local.surfStages = static_cast<bool>(onStep);
		generated = generateBuildings(area, &local, threads, &config);
		local.msSurf = msSince(surfStart);
	}
	if (onStep)
	{
		// surfgen's own stages first, every building's together (classes 3 interior call, 4 zone side call; before "sides" a call holds both sides)
		for (const char* name : { "pieces", "cut", "merge+weld", "narrow", "sides", "partition", "faces" })
		{
			std::vector<StepPoly> stagePolys;
			for (const GeneratedBuilding& one : generated)
				for (const GeneratedBuilding::Stage& stage : one.stages)
					for (int side = 0; side < 2 && stage.name == name; ++side)
						for (const auto& ring : stage.rings[static_cast<std::size_t>(side)])
							stagePolys.push_back({ ring, 3 + side });
			if (!stagePolys.empty())
				onStep((std::string("surfgen ") + name).c_str(), stagePolys);
		}
		for (GeneratedBuilding& one : generated)
			one.stages = {};
		std::vector<StepPoly> polys;
		for (const GeneratedBuilding& one : generated)
		{
			stepFaces(polys, one.interior, 3);
			stepFaces(polys, one.zoneSide, 4);
		}
		onStep("buildings (surfgen): each building's interior and zone side", polys);
	}
	ground::Params params;
	params.topOverlapCensus = wantWelded;
	// KSIM_NAV_GROUND=grid: the grid-triangle ground and its simplifier, as before the contour ground (kenshi-ffmi.144; a comparison switch)
	if (const char* groundMode = std::getenv("KSIM_NAV_GROUND"); groundMode != nullptr && std::string(groundMode) == "grid")
		params.contour = false;
	const bool logWindows = std::getenv("KSIM_NAV_GEN_LOG") != nullptr;
	const double wx0 = config.originX + config.window.x0 * config.tileSize, wx1 = config.originX + (config.window.x1 + 1) * config.tileSize;
	const double wz0 = config.originZ + config.window.z0 * config.tileSize, wz1 = config.originZ + (config.window.z1 + 1) * config.tileSize;
	const double width = wx1 - wx0, depth = wz1 - wz0;
	// One window's ground: the area's cutters (no re-gather: the placements are in `area`), the zone sides of the generated buildings that reach it.
	const auto window = [&](const std::vector<GeneratedBuilding>& generated, const std::vector<std::array<double, 2>>& seeds, const kworld::AreaGeometry& source,
		double x0, double z0, double x1, double z1, ground::Stats* stats, const ground::Params& params) -> native::Mesh
	{
		const ground::Grid grid = ground::makeGrid(terrain, x0, z0, x1, z1, params.stride);
		ground::CutterCounts counts;
		std::vector<ground::Cutter> cutters = ground::cuttersOfArea(source, terrain, grid.x0, grid.z0, grid.x0 + (grid.nx - 1) * grid.step, grid.z0 + (grid.nz - 1) * grid.step, &counts);
		for (const GeneratedBuilding& one : generated)
			if (!one.zoneSide.faces.empty() && one.max[0] >= x0 - 16.0 && one.min[0] <= x1 + 16.0 && one.max[1] >= z0 - 16.0 && one.min[1] <= z1 + 16.0)
				cutters.push_back(ground::zoneSideCutter(one.zoneSide, one.building->id));
		ground::wallStripsGiveWay(cutters);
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
		for (const auto& [solid, owner, cut] : counts.culled)
			std::fprintf(stderr, "interior cull: %s cut inside %s, %zu triangles\n", solid.c_str(), owner.c_str(), cut);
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
	// the own window's stages as steps (one thread calls it: the job's). A ground snapshot waits for its "+tops" before it goes out; a stage that
	// drops (slope, pruned) and the tops' own stage go out over the ground before them.
	ground::Params ownParams = params;
	std::vector<StepPoly> stepPending, stepGround;
	std::string stepPendingName;
	const auto stepFlush = [&]
	{
		if (!stepPendingName.empty())
			onStep(stepPendingName.c_str(), stepPending);
		stepPendingName.clear();
		stepPending.clear();
	};
	if (onStep)
	{
		ownParams.stageTops = true;
		ownParams.onStage = [&](const char* stage, const std::vector<ground::Params::Poly>& polys)
		{
			const std::string name = stage;
			const int cls = name == "slope" || name == "pruned" ? 5 : name == "tops" || name == "+tops" ? 1 : 0;
			if (name != "+tops")
			{
				stepFlush();
				stepPendingName = "ground window: " + name;
				if (cls != 0)
					stepPending = stepGround;
				else
					stepGround.clear();
			}
			for (const ground::Params::Poly& ring : polys)
			{
				stepPending.push_back({ ring, cls });
				if (cls == 0)
					stepGround.push_back({ ring, 0 });
			}
		};
	}
	std::atomic<int> next{ 0 };
	const auto drain = [&]
	{
		for (std::size_t i = next++; i < jobs.size(); i = next++)
		{
			Job& job = jobs[i];
			job.entry->mesh = window(*job.generated, job.seeds, *job.area, job.x0, job.z0, job.x1, job.z1, &job.entry->stats, job.entry == own ? ownParams : params);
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
	if (onStep)
		stepFlush();
	stepMesh("ground window finished: ground and tops as one mesh (links, prune)", world);
	for (Side& side : sides)
		if (side.entry != nullptr && !side.entry->mesh.faces.empty())
			local.stitched += ground::stitchRims(world, side.entry->mesh, side.axis, side.edge);
	stepMesh("rims stitched to the four neighbour windows", world);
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
					job.entry->mesh = window(*job.generated, job.seeds, *job.area, x0, z0, x1, z1, &job.entry->stats, params);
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
	stepMesh("world cull: components that reach no seeded ground dropped", world);
	// a row-order scan: the window north-west of this one has served every zone that reads it (the cull of the next zone still reads the one north)
	if (windows != nullptr)
		windows->entries.erase({ zone.x - 1, zone.z - 1 });
	if (wantWelded)
		local.preWeldWorld = world;
	// the generator's lattice (kenshi-k16.7.300): the corners on the tile grid before the pairing pass, so the tile converter rounds nothing
	// and a corner wherever an edge crosses a tile line (kenshi-k16.7.306), so it cuts a face at its own corners
	// the ground's own height at a point: kworld's one ground height (the terrain over samples clamped to the sea plane)
	const auto groundY = [&terrain](double x, double z) { return terrain.groundHeight(x, z); };
	// the contour ground stands at that height and a top beside it at its own: the pairing pass declares a ground edge and a top edge up to
	// half a unit apart in height (kenshi-ffmi.144)
	const double weldStep = params.contour ? 0.5 : 0.0;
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
	const auto latticeWorld = [&]()
	{
		std::vector<std::pair<std::uint32_t, std::array<double, 3>>> seamBefore;
		for (const native::Edge& e : world.edges)
			if (e.linked && e.oppositeFace < 0)
				for (const std::uint32_t v : { e.a, e.b })
					seamBefore.push_back({ v, world.vertices[v] });
		const ground::LatticeStats stats = ground::latticeMesh(world, kGeneratedTileCell, 0.101, 1.0, tileLines, 0.04, &doorways, groundY);
		doorways = {};
		doorways.corners = ground::linkCorners(world, tileLines);
		doorways.edges = ground::linkEdges(world, tileLines);
		for (const auto& [v, from] : seamBefore)
			doorways.moved.push_back({ from, world.vertices[v] });
		doorways.snap = 1.0;
		return stats;
	};
	local.lattice = latticeWorld();
	stepMesh("lattice: corners on the 1/64 u grid and on tile lines", world);
	const ground::WeldStats weld = ground::weldMesh(world, 1e-3, 1e-3, weldStep);
	local.collinearDropped = ground::dropCollinearWallVertices(world, 0.01, 0.05, tileLines);
	stepMesh("weld, straight wall vertices dropped", world);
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
	// the vertices that walkable faces surround on every side (kenshi-ffmi.31)
	// The faces it makes have new inner edges; where one crosses a tile line the lattice pass gives it its corner, and the weld pairs the parts.
	// The contour ground has no inner vertex to remove (its polygons are the tile squares' walkable parts, merged back): skipped (kenshi-ffmi.144).
	ground::SurroundedParams surroundedParams;
	surroundedParams.tiles = tileLines;
	if (!params.contour)
		local.surrounded = ground::removeSurroundedVertices(world, surroundedParams);
	if (local.surrounded.removed > 0 || local.surrounded.merged > 0 || local.surrounded.nudged > 0)
	{
		local.surroundedLattice = ground::latticeMesh(world, kGeneratedTileCell, 0.101, 1.0, tileLines, 0.04, nullptr, groundY, &local.lattice.lineAt);
		ground::weldMesh(world, 1e-3, 1e-3, weldStep);
		local.surrounded.facesAfter = world.faces.size();
		local.groundFaces = world.faces.size();
	}
	// a step's mesh with the interiors beside it (class 3), so the door step shows what it cuts on both
	const auto stepWithInteriors = [&](const char* name)
	{
		if (!onStep)
			return;
		std::vector<StepPoly> polys;
		stepFaces(polys, world, -1);
		for (const GeneratedBuilding& one : generated)
			stepFaces(polys, one.interior, 3);
		onStep(name, polys);
	};
	stepWithInteriors("before the doors: the finished zone mesh and the interiors, no door yet");
	{
		// The doors, last and once (user 2026-12-07: "the door cutter should be one of the final stages, after ground, inside, outside all have merged
		// together"): each from its collision slab, on the finished zone mesh and its building's interior; then the lattice and the weld for the
		// corners the cut made, with the interiors' doorway corners as they are after it.
		local.doorFaces = cutSlabDoors(world, generated, area, local.doorsUnkeyed).size();
		// the floor label, after the doors (user 2026-12-12: "just do the tagging and cutting near the end of the process"): the 70 % lines cut
		// before the lattice and the weld below, so they place the corners the cut makes; faces of different labels never merge after it. Before
		// the doorway gather: a cut can put a corner on an interior's doorway edge (kenshi-k16.7.645)
		{
			std::vector<native::Mesh*> insides;
			for (GeneratedBuilding& one : generated)
				insides.push_back(&one.interior);
			const FloorLabelStats floors = labelFloors(world, insides, area);
			local.floorParts = floors.parts;
			local.floorStairs = floors.stairsParts;
			local.floorCut = floors.facesCut;
			local.floorUncut = floors.facesUncut;
			local.stairTopFaces = floors.stairTops;
			local.floorOutdoorsOnPart = floors.outdoorsOnPart;
			local.floorTouched = floors.facesTouched;
			local.floorPairsLost = floors.pairsLost;
			local.floorPartsUnpaired = floors.partsUnpaired;
			local.floorLinkedSplit = floors.linkedSplit;
			local.floorAsymmetry = floors.asymmetry;
			local.floorComponentsLost = floors.componentsLost;
		}
		doorways = {};
		for (const GeneratedBuilding& one : generated)
		{
			for (const std::array<double, 3>& corner : ground::linkCorners(one.interior, tileLines))
				doorways.corners.push_back(corner);
			for (const auto& edge : ground::linkEdges(one.interior, tileLines))
				doorways.edges.push_back(edge);
		}
		latticeWorld();
		ground::weldMesh(world, 1e-3, 1e-3, weldStep);
		local.groundFaces = world.faces.size();
		stepWithInteriors("doors: one face per door from its collision slab, on the finished mesh and the interior; lattice and weld");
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
				local.interiorLattice.nearOneSide += made.nearOneSide;
				local.interiorLattice.acrossTile += made.acrossTile;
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
	if (onStep)
	{
		std::vector<StepPoly> polys;
		for (std::size_t m = 0; m < meshes.size(); ++m)
			stepFaces(polys, meshes[m], m == 0 ? -1 : 3);
		onStep("handed to the tile builder: the zone mesh and the interiors (joined there, per tile)", polys);
	}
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
