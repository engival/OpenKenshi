// knav_area_table: the area table (kenshi-k16.7.293). For every zone of a range of the world, baked here by knav::bakeZone (the world bake's
// code per zone, ground windows shared in row order), one line of walkable area (xz u2) against the shipped navtiles:
//   Z x z | ours total (outdoor + interiors), tops, interiors | tops-only components: closed inside the zone, reaching the rim | shipped outdoor,
//     interiors, total | ours / shipped | shipped zone-hash verdict | town window (the zone's building boxes + 16 u) ours, shipped | faces the world
//     cull dropped (tops u2, ground u2), windows it read, components left undecided | top polygons cut on the finished tiles, their u2 | area more than 4 u under the sea level: ours, shipped |
//     with --join: the zone's tops in a component with no ground polygon over the zone and its four neighbours as one mesh (else -1) | bake ms
//   T x z | trace: top faces with no link to ground or a seam on the mesh after the cull, on the mesh given to the tile build (u2) | the linked
//     components beside the zone's largest that hold ground of their own: how many (roots counted), their tops u2, their ground u2 | area kept with
//     no seed in the zone's own window (a neighbour's seed reaches it)
//   I x z | our interior id, area | the shipped interior nearest its box centre (info, area)     (one per interior of either side)
// A measurement report, not a runtime structure. tools/knav_area_table.py turns the lines into the table and the list outside 10 %.
//   knav_area_table [--jobs N] [--join] [X0 Z0 X1 Z1]      (default: the whole world; N processes, each a band of rows)
// --join bakes each zone's four neighbours too (five bakes a zone): for named zones, to see what the rim figure hides.
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/coords.hpp"
#include "kworld/navhash_source.hpp"

#include <DetourNavMesh.h>
#include <clipper2/clipper.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "tool_args.hpp"
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{

struct Box
{
	double x0, z0, x1, z1;
};

// The xz area of a polygon inside the union of `boxes` (the town window).
struct Town
{
	std::vector<Box> boxes;
	Clipper2Lib::Paths64 clip;
	static constexpr double S = 64.0;

	void close()
	{
		Clipper2Lib::Paths64 rects;
		for (const Box& b : boxes)
			rects.push_back({ { std::llround(b.x0 * S), std::llround(b.z0 * S) }, { std::llround(b.x1 * S), std::llround(b.z0 * S) },
				{ std::llround(b.x1 * S), std::llround(b.z1 * S) }, { std::llround(b.x0 * S), std::llround(b.z1 * S) } });
		clip = Clipper2Lib::Union(rects, Clipper2Lib::FillRule::NonZero);
	}

	double inside(const std::vector<std::array<double, 2>>& poly) const
	{
		double lo[2] = { 1e300, 1e300 }, hi[2] = { -1e300, -1e300 }, twice = 0;
		for (std::size_t k = 0; k < poly.size(); ++k)
		{
			for (int i = 0; i < 2; ++i)
			{
				lo[i] = std::min(lo[i], poly[k][i]);
				hi[i] = std::max(hi[i], poly[k][i]);
			}
			twice += poly[k][0] * poly[(k + 1) % poly.size()][1] - poly[(k + 1) % poly.size()][0] * poly[k][1];
		}
		bool touches = false;
		for (const Box& b : boxes)
		{
			if (lo[0] >= b.x0 && hi[0] <= b.x1 && lo[1] >= b.z0 && hi[1] <= b.z1)
				return std::fabs(twice) / 2;
			touches = touches || (hi[0] > b.x0 && lo[0] < b.x1 && hi[1] > b.z0 && lo[1] < b.z1);
		}
		if (!touches)
			return 0;
		Clipper2Lib::Path64 path;
		for (const auto& p : poly)
			path.push_back({ std::llround(p[0] * S), std::llround(p[1] * S) });
		double sum = 0;
		for (const Clipper2Lib::Path64& piece : Clipper2Lib::Intersect({ path }, clip, Clipper2Lib::FillRule::NonZero))
			sum += Clipper2Lib::Area(piece);
		return std::fabs(sum) / (S * S);
	}
};

std::vector<std::array<double, 2>> outline(const knav::native::Mesh& m, const knav::native::Face& f)
{
	std::vector<std::array<double, 2>> poly;
	for (std::uint32_t k = 0; k < f.numEdges; ++k)
		poly.push_back({ m.vertices[m.edges[f.startEdge + k].a][0], m.vertices[m.edges[f.startEdge + k].a][2] });
	return poly;
}

double areaOf(const std::vector<std::array<double, 2>>& poly)
{
	double twice = 0;
	for (std::size_t k = 0; k < poly.size(); ++k)
		twice += poly[k][0] * poly[(k + 1) % poly.size()][1] - poly[(k + 1) % poly.size()][0] * poly[k][1];
	return std::fabs(twice) / 2;
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_area_table [--jobs N] [--join ...] (see tools/knav_area_table.py)", { "--jobs", "--join" });
	int jobs = 1;
	if (argc >= 3 && std::string(argv[1]) == "--jobs")
	{
		jobs = std::max(1, std::atoi(argv[2]));
		argv += 2;
		argc -= 2;
	}
	bool join = false;
	if (argc >= 2 && std::string(argv[1]) == "--join")
	{
		join = true;
		++argv;
		--argc;
	}
	if (argc != 1 && argc != 5)
	{
		std::fprintf(stderr, "usage: knav_area_table [--jobs N] [X0 Z0 X1 Z1]\n");
		return 2;
	}
	int range[4] = { 0, 0, kworld::kZoneCellsPerAxis - 1, kworld::kZoneCellsPerAxis - 1 };
	for (int i = 0; i < 4 && argc == 5; ++i)
		range[i] = std::atoi(argv[1 + i]);
	// each job a band of rows, so its ground windows are shared along the scan
	const int rows = range[3] - range[1] + 1;
	jobs = std::min(jobs, rows);
	int job = 0;
#ifndef _WIN32
	std::vector<pid_t> children;
	for (int k = 1; k < jobs && job == 0; ++k)
	{
		const pid_t pid = fork();
		if (pid == 0)
			job = k;
		else if (pid > 0)
			children.push_back(pid);
	}
	if (job != 0)
		children.clear();
#else
	jobs = 1;
#endif
	int failed = 0;
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		kworld::AreaGatherer gatherer(dataDir, terrain);
		kworld::NavHashSource hashes(dataDir, gatherer.sources());
		const std::string navtiles = knav::native::navtilesDir(dataDir);
		knav::GroundWindows windows;
		windows.gather = [&](kworld::ZoneCell cell) { return gatherer.gather(cell, cell); };
		windows.seedsDef = knav::readSeedsDef(navtiles);
		for (int z = range[1] + rows * job / jobs; z < range[1] + rows * (job + 1) / jobs; ++z)
			for (int x = range[0]; x <= range[2]; ++x)
			{
				const kworld::ZoneCell zone{ x, z };
				if (x == range[0]) // rows behind the scan are read again only by a long chain of the cull, which builds them again
					std::erase_if(windows.entries, [&](const auto& entry) { return entry.first.second < z - 1; });
				try
				{
					const kworld::AreaGeometry area = gatherer.gather(zone, zone);
					const knav::NavConfig config = knav::configForWorldZones(zone, zone);
					const Box zoneBox{ config.originX + config.window.x0 * config.tileSize, config.originZ + config.window.z0 * config.tileSize,
						config.originX + (config.window.x1 + 1) * config.tileSize, config.originZ + (config.window.z1 + 1) * config.tileSize };
					Town town;
					for (const kworld::AreaBuilding& building : area.buildings)
					{
						if (!building.shapes || building.shapes->empty())
							continue;
						Box b{ 1e300, 1e300, -1e300, -1e300 };
						for (const kworld::WorldShape& shape : *building.shapes)
							b = { std::min<double>(b.x0, shape.min[0]), std::min<double>(b.z0, shape.min[2]), std::max<double>(b.x1, shape.max[0]), std::max<double>(b.z1, shape.max[2]) };
						b = { std::max(b.x0 - 16, zoneBox.x0), std::max(b.z0 - 16, zoneBox.z0), std::min(b.x1 + 16, zoneBox.x1), std::min(b.z1 + 16, zoneBox.z1) };
						if (b.x0 < b.x1 && b.z0 < b.z1)
							town.boxes.push_back(b);
					}
					town.close();
					knav::ZoneGenReport report;
					const auto start = std::chrono::steady_clock::now();
					const std::vector<knav::BakedTile> tiles = knav::bakeZone(config, terrain, area,
						knav::zoneBakeSeeds(terrain, area, windows.seedsDef, zone, config.waterLevel), 1, &report, &windows, zone);
					const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

					// ours, on the Detour tiles: areas, and the components over the links of the zone's own mesh
					double total = 0, tops = 0, interiors = 0, townOurs = 0, floatClosed = 0, floatRim = 0, deepOurs = 0, deepShip = 0, shallowOurs = 0, swimOurs = 0;
					std::size_t polys = 0, islands = 0;
					double islandTops = 0, islandGround = 0;
					if (!tiles.empty())
					{
						const knav::NavMesh mesh = knav::NavMesh::fromTiles(config, tiles);
						const dtNavMesh& nav = mesh.detour();
						std::unordered_map<const dtMeshTile*, std::size_t> base;
						for (const knav::BakedTile& baked : mesh.tiles())
						{
							const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
							base[tile] = polys;
							polys += static_cast<std::size_t>(tile->header->polyCount);
						}
						std::vector<std::size_t> parent(polys);
						for (std::size_t i = 0; i < polys; ++i)
							parent[i] = i;
						const std::function<std::size_t(std::size_t)> find = [&](std::size_t v) { while (parent[v] != v) v = parent[v] = parent[parent[v]]; return v; };
						std::vector<double> polyArea(polys, 0.0);
						std::vector<std::uint8_t> isTop(polys, 0), grounded(polys, 0), rim(polys, 0);
						for (const knav::BakedTile& baked : mesh.tiles())
						{
							const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
							const auto topMarks = report.topPolys.find({ baked.x, baked.z });
							const auto faceOf = report.polyFace.find({ baked.x, baked.z });
							for (int p = 0; p < tile->header->polyCount; ++p)
							{
								const dtPoly& poly = tile->polys[p];
								const std::size_t at = base[tile] + static_cast<std::size_t>(p);
								if (poly.flags == 0)
								{
									isTop[at] = 1; // cut by the bake (no filter takes it): not walkable, no area, in no component
									continue;
								}
								std::vector<std::array<double, 2>> pts;
								for (int k = 0; k < poly.vertCount; ++k)
									pts.push_back({ tile->verts[poly.verts[k] * 3], tile->verts[poly.verts[k] * 3 + 2] });
								polyArea[at] = areaOf(pts);
								total += polyArea[at];
								double meanY = 0;
								for (int k = 0; k < poly.vertCount; ++k)
									meanY += tile->verts[poly.verts[k] * 3 + 1] / poly.vertCount;
								deepOurs += meanY < config.waterLevel - 4.0 ? polyArea[at] : 0.0;
								shallowOurs += poly.getArea() == static_cast<unsigned>(knav::Area::Shallow) ? polyArea[at] : 0.0;
								swimOurs += poly.getArea() == static_cast<unsigned>(knav::Area::Swim) ? polyArea[at] : 0.0;
								townOurs += town.boxes.empty() ? 0.0 : town.inside(pts);
								const bool interior = faceOf != report.polyFace.end() && static_cast<std::size_t>(p) < faceOf->second.size() && faceOf->second[static_cast<std::size_t>(p)] == 0xffffffffu;
								isTop[at] = !interior && topMarks != report.topPolys.end() && static_cast<std::size_t>(p) < topMarks->second.size() && topMarks->second[static_cast<std::size_t>(p)] != 0;
								tops += isTop[at] ? polyArea[at] : 0.0;
								interiors += interior ? polyArea[at] : 0.0;
								for (std::size_t k = 0; k < pts.size(); ++k)
								{
									const auto& a = pts[k];
									const auto& b = pts[(k + 1) % pts.size()];
									for (int c = 0; c < 2; ++c)
										for (const double edge : { c == 0 ? zoneBox.x0 : zoneBox.z0, c == 0 ? zoneBox.x1 : zoneBox.z1 })
											rim[at] |= std::fabs(a[c] - edge) < 0.07 && std::fabs(b[c] - edge) < 0.07;
								}
								for (unsigned int link = poly.firstLink; link != DT_NULL_LINK; link = tile->links[link].next)
								{
									const dtMeshTile* other = nullptr;
									const dtPoly* otherPoly = nullptr;
									nav.getTileAndPolyByRefUnsafe(tile->links[link].ref, &other, &otherPoly);
									if (otherPoly->flags != 0)
										parent[find(at)] = find(base[other] + static_cast<std::size_t>(otherPoly - other->polys));
								}
							}
						}
						std::vector<std::uint8_t> rootRim(polys, 0);
						for (std::size_t i = 0; i < polys; ++i)
						{
							grounded[find(i)] |= !isTop[i];
							rootRim[find(i)] |= rim[i];
						}
						for (std::size_t i = 0; i < polys; ++i)
							if (!grounded[find(i)])
								(rootRim[find(i)] ? floatRim : floatClosed) += polyArea[i];
						// the grounded components beside the largest: islands that hold some ground of their own (a seed or a rim keeps them)
						std::vector<double> rootArea(polys, 0.0);
						std::size_t largest = 0;
						for (std::size_t i = 0; i < polys; ++i)
						{
							rootArea[find(i)] += polyArea[i];
							if (rootArea[find(i)] > rootArea[largest])
								largest = find(i);
						}
						for (std::size_t i = 0; i < polys; ++i)
							if (grounded[find(i)] && find(i) != largest && polyArea[i] > 0)
							{
								(isTop[i] ? islandTops : islandGround) += polyArea[i];
								islands += find(i) == i;
							}
					}

					// --join: the zone and its four neighbours as one mesh; the zone's top polygons in a component that holds no ground polygon in any of them
					double joined = -1;
					if (join && !tiles.empty())
					{
						std::vector<knav::BakedTile> all = tiles;
						std::map<std::pair<int, int>, std::vector<std::uint8_t>> topMarks = report.topPolys;
						std::map<std::pair<int, int>, std::vector<std::uint32_t>> faceMarks = report.polyFace;
						static constexpr int kDx[4] = { 1, -1, 0, 0 }, kDz[4] = { 0, 0, 1, -1 };
						for (int s = 0; s < 4; ++s)
						{
							const kworld::ZoneCell other{ x + kDx[s], z + kDz[s] };
							if (other.x < 0 || other.z < 0 || other.x >= kworld::kZoneCellsPerAxis || other.z >= kworld::kZoneCellsPerAxis)
								continue;
							const kworld::AreaGeometry otherArea = gatherer.gather(other, other);
							const knav::NavConfig otherConfig = knav::configForWorldZones(other, other);
							knav::ZoneGenReport otherReport;
							for (knav::BakedTile& tile : knav::bakeZone(otherConfig, terrain, otherArea, knav::zoneBakeSeeds(terrain, otherArea, windows.seedsDef, other, otherConfig.waterLevel), 1,
								&otherReport, &windows, other))
								all.push_back(std::move(tile));
							topMarks.insert(otherReport.topPolys.begin(), otherReport.topPolys.end());
							faceMarks.insert(otherReport.polyFace.begin(), otherReport.polyFace.end());
						}
						knav::NavConfig wide = knav::configForWorldZones({ std::max(x - 1, 0), std::max(z - 1, 0) },
							{ std::min(x + 1, kworld::kZoneCellsPerAxis - 1), std::min(z + 1, kworld::kZoneCellsPerAxis - 1) });
						const knav::NavMesh mesh = knav::NavMesh::fromTiles(wide, all);
						const dtNavMesh& nav = mesh.detour();
						std::unordered_map<const dtMeshTile*, std::size_t> base;
						std::size_t count = 0;
						for (const knav::BakedTile& baked : mesh.tiles())
						{
							base[nav.getTileAt(baked.x, baked.z, 0)] = count;
							count += static_cast<std::size_t>(nav.getTileAt(baked.x, baked.z, 0)->header->polyCount);
						}
						std::vector<std::size_t> parent(count);
						for (std::size_t i = 0; i < count; ++i)
							parent[i] = i;
						const std::function<std::size_t(std::size_t)> find = [&](std::size_t v) { while (parent[v] != v) v = parent[v] = parent[parent[v]]; return v; };
						std::vector<std::uint8_t> ground(count, 0);
						std::vector<double> own(count, 0.0);
						for (const knav::BakedTile& baked : mesh.tiles())
						{
							const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
							const auto marks = topMarks.find({ baked.x, baked.z });
							const auto faces = faceMarks.find({ baked.x, baked.z });
							const bool mine = baked.x >= config.window.x0 && baked.x <= config.window.x1 && baked.z >= config.window.z0 && baked.z <= config.window.z1;
							for (int p = 0; p < tile->header->polyCount; ++p)
							{
								const dtPoly& poly = tile->polys[p];
								if (poly.flags == 0)
									continue;
								const std::size_t at = base[tile] + static_cast<std::size_t>(p);
								const bool interior = faces != faceMarks.end() && static_cast<std::size_t>(p) < faces->second.size() && faces->second[static_cast<std::size_t>(p)] == 0xffffffffu;
								const bool top = !interior && marks != topMarks.end() && static_cast<std::size_t>(p) < marks->second.size() && marks->second[static_cast<std::size_t>(p)] != 0;
								ground[at] = !top;
								if (top && mine)
								{
									std::vector<std::array<double, 2>> pts;
									for (int k = 0; k < poly.vertCount; ++k)
										pts.push_back({ tile->verts[poly.verts[k] * 3], tile->verts[poly.verts[k] * 3 + 2] });
									own[at] = areaOf(pts);
								}
								for (unsigned int link = poly.firstLink; link != DT_NULL_LINK; link = tile->links[link].next)
								{
									const dtMeshTile* other = nullptr;
									const dtPoly* otherPoly = nullptr;
									nav.getTileAndPolyByRefUnsafe(tile->links[link].ref, &other, &otherPoly);
									if (otherPoly->flags != 0)
										parent[find(at)] = find(base[other] + static_cast<std::size_t>(otherPoly - other->polys));
								}
							}
						}
						std::vector<std::uint8_t> rootGround(count, 0);
						for (std::size_t i = 0; i < count; ++i)
							rootGround[find(i)] |= ground[i];
						joined = 0;
						for (std::size_t i = 0; i < count; ++i)
							if (!rootGround[find(i)])
								joined += own[i];
					}

					// shipped
					knav::native::StoredHashes stored;
					double shipOutdoor = 0, shipInterior = 0, townShip = 0;
					struct ShipInterior
					{
						std::string info;
						double x = 0, z = 0, area = 0;
						bool used = false;
					};
					std::vector<ShipInterior> shipped;
					const std::vector<knav::native::Mesh> meshes = knav::native::loadTile(navtiles, x, z, &stored);
					for (const knav::native::Mesh& m : meshes)
					{
						double sum = 0, cx = 0, cz = 0;
						for (const knav::native::Face& f : m.faces)
						{
							const auto pts = outline(m, f);
							sum += areaOf(pts);
							double meanY = 0;
							for (std::uint32_t k = 0; k < f.numEdges; ++k)
								meanY += m.vertices[m.edges[f.startEdge + k].a][1] / f.numEdges;
							deepShip += meanY < config.waterLevel - 4.0 ? areaOf(pts) : 0.0;
							townShip += m.interior() ? areaOf(pts) : town.boxes.empty() ? 0.0 : town.inside(pts);
						}
						for (const auto& v : m.vertices)
						{
							cx += v[0] / static_cast<double>(m.vertices.size());
							cz += v[2] / static_cast<double>(m.vertices.size());
						}
						if (m.interior())
						{
							shipInterior += sum;
							shipped.push_back({ m.info, cx, cz, sum, false });
						} else
							shipOutdoor += sum;
					}
					const kworld::NavHashSource::ZoneHashes ours = hashes.zone(zone);
					const char* verdict = meshes.empty() ? "none" : !stored.hasZone || !ours.hash ? "unverifiable" : stored.zone == *ours.hash ? "CURRENT" : "STALE";
					const double shipTotal = shipOutdoor + shipInterior;
					std::string lines;
					char buf[1024];
					std::snprintf(buf, sizeof buf, "Z\t%d\t%d\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.4f\t%s\t%.0f\t%.0f\t%zu\t%zu\t%zu\t%.0f\t%.0f\t%zu\t%zu\t%zu\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\n", x, z, total, tops, interiors,
						floatClosed, floatRim, shipOutdoor, shipInterior, shipTotal, shipTotal > 0 ? total / shipTotal : 0.0, verdict, townOurs, townShip, town.boxes.size(), polys,
						report.cullFaces, report.cullTopArea, report.cullGroundArea, report.cullWindows, report.cullCapped, report.cutPolys, report.cutArea, deepOurs, deepShip, joined, ms, shallowOurs, swimOurs);
					lines += buf;
					std::snprintf(buf, sizeof buf, "T\t%d\t%d\t%.0f\t%.0f\t%zu\t%.0f\t%.0f\t%.0f\n", x, z, report.topsUnlinkedAfterCull, report.topsUnlinkedFinal, islands, islandTops, islandGround, report.cullKeptArea);
					lines += buf;
					for (const knav::ZoneGenReport::InteriorArea& one : report.interiors)
					{
						ShipInterior* best = nullptr;
						double bestD = 400.0;
						for (ShipInterior& s : shipped)
							if (!s.used && std::hypot(s.x - one.x, s.z - one.z) < bestD)
							{
								bestD = std::hypot(s.x - one.x, s.z - one.z);
								best = &s;
							}
						if (best != nullptr)
							best->used = true;
						std::snprintf(buf, sizeof buf, "I\t%d\t%d\t%s\t%.0f\t%s\t%.0f\n", x, z, one.id.c_str(), one.area, best ? best->info.c_str() : "-", best ? best->area : 0.0);
						lines += buf;
					}
					for (const ShipInterior& s : shipped)
						if (!s.used)
						{
							std::snprintf(buf, sizeof buf, "I\t%d\t%d\t-\t0\t%s\t%.0f\n", x, z, s.info.c_str(), s.area);
							lines += buf;
						}
					std::fputs(lines.c_str(), stdout);
					std::fflush(stdout);
				} catch (const std::exception& e) {
					std::fprintf(stdout, "E\t%d\t%d\t%s\n", x, z, e.what());
					std::fflush(stdout);
					failed = 1;
				}
			}
	} catch (const std::exception& e) {
		std::fprintf(stderr, "knav_area_table: %s\n", e.what());
		failed = 1;
	}
#ifndef _WIN32
	for (const pid_t pid : children)
	{
		int status = 0;
		waitpid(pid, &status, 0);
		failed |= !WIFEXITED(status) || WEXITSTATUS(status) != 0;
	}
#endif
	return failed;
}
