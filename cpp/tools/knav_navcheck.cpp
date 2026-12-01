// knav_navcheck: dev tool (kenshi-k16.7.329). The whole-world navmesh check's reader: for every zone of a baked cache tree (zone_X_Z_*.knav,
// docs/formats/NAVMESH_CACHE.md "Patch cache") and the shipped navtiles, one row of numbers. It reads the cache and never bakes
// (knav_area_table bakes; its per-zone report figures need the bake and stay with it). tools/navcheck.sh runs it in bands and
// tools/navcheck_report.py turns the rows into report.tsv, summary.md and the verdict.
//   knav_navcheck [--navtiles DIR | --ref PACK] TREE [X0 Z0 X1 Z1]     rows on stdout, tab separated, two '#' header lines first
//   knav_navcheck --header                                the header lines alone (navcheck.sh: are kept rows this reader's?)
// --ref PACK: the original's own regenerated meshes (knav_refpack, kenshi-k16.7.337) are the shipped side in place of the navtiles; no hash is checked.
// --navtiles: the shipped tiles' directory in place of the game data's (an empty one: every zone "noship"; the tree test).
//   Z x z state hash, then the columns of kColumns (docs/formats/NAVMESH_CACHE.md "Whole-world navmesh check" explains each)
//   I x z id hash | our area over the interior's faces (clipped, at their height), shipped area, ratio | reach, shut: the share of that area
//     joined to the zone's largest component, with the doors open and with every door polygon taken as a wall
//   U x z instance record function range ux uy uz ours ship | an interactable (a placed BUILDING with a functionality record: container,
//     cage, bed, machine) that no polygon of the zone's largest component comes within its `use range` of: ours / ship = ok | island | none
// state: ok | unbaked (a shipped tile, no cache file) | noship (a cache file, no shipped tile) | fail (the file does not load).
// hash: the shipped unit's stored hash against ours (CURRENT / STALE / unverifiable / none): a STALE zone or interior is no reference.
// Not seen from the cache: which polygons the bake made as object tops (not stored; a split by height over the terrain was tried and is no
// measure: the simplified ground lies several u off the heightmap), the bake log's counters.
#include "knav/native.hpp"
#include "knav/navmesh.hpp"
#include "knav_mesh_scan.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/layouts.hpp"
#include "kworld/navhash_source.hpp"
#include "kworld/zones.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

using namespace knav::scan;

namespace
{
constexpr double kSea = kworld::kSeaPlane;
constexpr double kSliverArea = 0.5, kSliverAngle = 1.0; // a polygon under this many u2, or with a corner under this many degrees
constexpr double kStraightDev = 0.05; // u: a boundary vertex this near its neighbours' chord
constexpr double kStepGap = 0.25; // xz between the two ends of a link: a riser (as knav_fold_census --gaps)
constexpr double kFloorBand = 2.5; // u: our polygon lies on a shipped interior face when within this of the face's height span
constexpr double kLattice = 64.0; // per u: the generated mesh's xz lattice (knav::kGeneratedTileCell); one edge = the same lattice points
constexpr double kUseHeight = 20.0; // u: a polygon is in reach of an interactable when within its use range in xz and this of its origin in height (ours: under a storey)
constexpr double kInteriorMin = 50.0, kInteriorCover = 0.9; // a shipped interior of this many u2 or more is checked: our mesh covers this share of it

const char* const kColumns = "ours\tours_int\tours_sea\tours_shallow\tours_swim\tcut_area\tship\tship_out\tship_int\tship_sea"
	"\tfold_pairs\tfold_area\tfold_worst\tslivers\tship_slivers\tstraight\tship_straight\topen_edges\ttile_open\tsteps\tlinks"
	"\tcomps\tisland_area\tship_comps\tship_island\tint_n\tint_ref\tint_off\tint_worst\toffmesh"
	"\tint_cut\tint_sealed\tuse_n\tuse_edge\tuse_none\tuse_island\tuse_off\tuse_sealed\tship_use_off"
	"\tsl_ground\tsl_top\tsl_int\tst_ground\tst_top\tst_int\tship_sl_ground\tship_sl_top\tship_sl_int\tship_st_ground\tship_st_top\tship_st_int";

double signedArea(const std::vector<P2>& ring)
{
	double twice = 0.0;
	for (std::size_t k = 0; k < ring.size(); ++k)
		twice += ring[k][0] * ring[(k + 1) % ring.size()][1] - ring[(k + 1) % ring.size()][0] * ring[k][1];
	return twice / 2;
}

// a sliver: under kSliverArea u2, or a corner under kSliverAngle degrees
bool sliver(const std::vector<P2>& ring, double area)
{
	if (area < kSliverArea)
		return true;
	for (std::size_t k = 0; k < ring.size(); ++k)
	{
		const P2 &p0 = ring[(k + ring.size() - 1) % ring.size()], &p1 = ring[k], &p2 = ring[(k + 1) % ring.size()];
		const double ux = p0[0] - p1[0], uz = p0[1] - p1[1], vx = p2[0] - p1[0], vz = p2[1] - p1[1];
		if (std::hypot(ux, uz) * std::hypot(vx, vz) > 0 && std::atan2(std::fabs(ux * vz - uz * vx), ux * vx + uz * vz) * 180.0 / 3.14159265358979 < kSliverAngle)
			return true;
	}
	return false;
}

// the corner `at` between two boundary edges lies within kStraightDev u of the chord before -> after: a vertex the wall could do without
bool straightCorner(double bx, double bz, double ax, double az, double nx, double nz)
{
	const double chord = std::hypot(nx - bx, nz - bz);
	return chord > 0 && std::fabs((nx - bx) * (az - bz) - (nz - bz) * (ax - bx)) / chord < kStraightDev;
}

// a shipped face as a counter-clockwise ring with its height span
struct Face
{
	std::vector<P2> ring;
	double area = 0;
	double y0 = 1e30, y1 = -1e30, x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
	bool flat = true; // every corner on the sea plane
};

Face faceOf(const knav::native::Mesh& m, const knav::native::Face& f)
{
	Face out;
	for (std::uint32_t k = 0; k < f.numEdges; ++k)
	{
		const auto& v = m.vertices[m.edges[f.startEdge + k].a];
		out.ring.push_back({ v[0], v[2] });
		out.y0 = std::min(out.y0, v[1]); out.y1 = std::max(out.y1, v[1]);
		out.x0 = std::min(out.x0, v[0]); out.x1 = std::max(out.x1, v[0]);
		out.z0 = std::min(out.z0, v[2]); out.z1 = std::max(out.z1, v[2]);
		out.flat = out.flat && std::fabs(v[1] - kSea) < 0.5;
	}
	const double area = signedArea(out.ring);
	if (area < 0)
		std::reverse(out.ring.begin(), out.ring.end());
	out.area = std::fabs(area);
	return out;
}

// the point of a convex counter-clockwise ring nearest (x, z), and its distance (0 inside)
double nearestOn(const std::vector<P2>& ring, double x, double z, P2& at)
{
	bool inside = true;
	double best = 1e30;
	for (std::size_t k = 0; k < ring.size(); ++k)
	{
		const P2 &a = ring[k], &b = ring[(k + 1) % ring.size()];
		const double dx = b[0] - a[0], dz = b[1] - a[1], l2 = dx * dx + dz * dz;
		inside = inside && dx * (z - a[1]) - dz * (x - a[0]) >= 0;
		const double t = l2 > 0 ? std::clamp(((x - a[0]) * dx + (z - a[1]) * dz) / l2, 0.0, 1.0) : 0.0;
		const double d = std::hypot(a[0] + dx * t - x, a[1] + dz * t - z);
		if (d < best)
		{
			best = d;
			at = { a[0] + dx * t, a[1] + dz * t };
		}
	}
	if (inside)
		at = { x, z };
	return inside ? 0.0 : best;
}

// indices by 64 u cell
struct Grid
{
	std::map<std::pair<int, int>, std::vector<std::size_t>> cells;
	static int cellOf(double v) { return static_cast<int>(std::floor(v / 64)); }
	void add(double x0, double z0, double x1, double z1, std::size_t index)
	{
		for (int gz = cellOf(z0); gz <= cellOf(z1); ++gz)
			for (int gx = cellOf(x0); gx <= cellOf(x1); ++gx)
				cells[{ gx, gz }].push_back(index);
	}
	template <class Visit> void each(double x0, double z0, double x1, double z1, Visit&& visit) const
	{
		for (int gz = cellOf(z0); gz <= cellOf(z1) && !cells.empty(); ++gz)
			for (int gx = cellOf(x0); gx <= cellOf(x1); ++gx)
				if (const auto cell = cells.find({ gx, gz }); cell != cells.end())
					for (std::size_t index : cell->second)
						visit(index);
	}
};

// an interactable: a placed BUILDING with a functionality record
struct Use
{
	std::string instance, record;
	int function = 0;
	double range = 0, x = 0, y = 0, z = 0;
};

struct Dsu
{
	std::vector<std::size_t> parent;
	explicit Dsu(std::size_t n) : parent(n) { for (std::size_t i = 0; i < n; ++i) parent[i] = i; }
	std::size_t find(std::size_t v) { while (parent[v] != v) v = parent[v] = parent[parent[v]]; return v; }
	void join(std::size_t a, std::size_t b) { parent[find(a)] = find(b); }
};

// the root of the component with the most area (the zone's ground), or npos
std::size_t largestRoot(Dsu& dsu, const std::vector<double>& areas)
{
	std::unordered_map<std::size_t, double> byRoot;
	for (std::size_t i = 0; i < areas.size(); ++i)
		if (areas[i] > 0)
			byRoot[dsu.find(i)] += areas[i];
	std::size_t best = static_cast<std::size_t>(-1);
	double most = 0;
	for (const auto& [root, area] : byRoot)
		if (area > most || (area == most && root < best))
		{
			most = area;
			best = root;
		}
	return best;
}

// adds the component areas of areas[i] grouped by dsu roots
void components(Dsu& dsu, const std::vector<double>& areas, std::vector<double>& out)
{
	std::unordered_map<std::size_t, double> byRoot;
	for (std::size_t i = 0; i < areas.size(); ++i)
		if (areas[i] > 0)
			byRoot[dsu.find(i)] += areas[i];
	for (const auto& [root, area] : byRoot)
		out.push_back(area);
}

// the area outside the largest of the components
double outsideLargest(const std::vector<double>& comps)
{
	double total = 0, largest = 0;
	for (double area : comps)
	{
		total += area;
		largest = std::max(largest, area);
	}
	return total - largest;
}

struct Quant
{
	long long a[4];
	bool operator==(const Quant& o) const { return a[0] == o.a[0] && a[1] == o.a[1] && a[2] == o.a[2] && a[3] == o.a[3]; }
};
struct QuantHash
{
	std::size_t operator()(const Quant& q) const
	{
		std::size_t h = 1469598103934665603ull;
		for (long long v : q.a) h = (h ^ static_cast<std::size_t>(v)) * 1099511628211ull;
		return h;
	}
};

struct Row
{
	std::string state = "ok", hash = "none";
	double ours = 0, oursInt = 0, sea = 0, shallow = 0, swim = 0, cut = 0;
	double shipOut = 0, shipInt = 0, shipSea = 0;
	std::size_t foldPairs = 0;
	double foldArea = 0, foldWorst = 0;
	// by class: ground, top (ours: an object top or a door; shipped: face data other than -1), interior (kenshi-k16.7.348)
	std::array<std::size_t, 3> sliverBy{}, straightBy{}, shipSliverBy{}, shipStraightBy{};
	std::size_t slivers = 0, shipSlivers = 0, straight = 0, shipStraight = 0, open = 0, tileOpen = 0, steps = 0, links = 0, comps = 0;
	double island = 0;
	std::size_t shipComps = 0;
	double shipIsland = 0;
	std::size_t intN = 0, intRef = 0, intOff = 0;
	double intWorst = 1.0;
	std::size_t offmesh = 0;
	std::size_t intCut = 0, intSealed = 0, useN = 0, useEdge = 0, useNone = 0, useIsland = 0, useOff = 0, useSealed = 0, shipUseOff = 0;
};

struct ShipInterior
{
	std::string id, hash = "none";
	double area = 0, cover = 0, reach = 0, shut = 0; // reach / shut: the part of cover on the zone's largest component, doors open / every door a wall
	std::vector<Face> faces;
};

} // namespace

int main(int argc, char** argv)
{
	if (argc == 2 && std::strcmp(argv[1], "--header") == 0)
	{
		std::printf("#Z\tx\tz\tstate\thash\t%s\n#I\tx\tz\tid\thash\tours\tship\tratio\treach\tshut\n", kColumns);
		return 0;
	}
	std::string shipDir, refPack;
	if (argc >= 3 && (std::strcmp(argv[1], "--navtiles") == 0 || std::strcmp(argv[1], "--ref") == 0))
	{
		(argv[1][2] == 'n' ? shipDir : refPack) = argv[2];
		argv += 2;
		argc -= 2;
	}
	if (argc != 2 && argc != 6)
	{
		std::cerr << "usage: knav_navcheck [--navtiles DIR | --ref PACK] TREE [X0 Z0 X1 Z1] | --header\n";
		return 2;
	}
	namespace fs = std::filesystem;
	const std::string tree = argv[1];
	int range[4] = { 0, 0, kworld::kZoneCellsPerAxis - 1, kworld::kZoneCellsPerAxis - 1 };
	for (int i = 0; i < 4 && argc == 6; ++i)
		range[i] = std::atoi(argv[2 + i]);
	try
	{
		std::map<std::pair<int, int>, std::string> files;
		for (const fs::directory_entry& entry : fs::directory_iterator(tree))
		{
			const std::string name = entry.path().filename().string();
			int x = 0, z = 0;
			if (name.rfind("zone_", 0) == 0 && name.size() > 5 && name.compare(name.size() - 5, 5, ".knav") == 0 && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2)
				files[{ x, z }] = entry.path().string();
		}
		// the game data: the shipped tiles and the zone / interior hashes. With --navtiles none of it is read and no hash is checked.
		const std::string dataDir = KENSHI_DATA;
		const std::string navtiles = shipDir.empty() ? knav::native::navtilesDir(dataDir) : shipDir;
		std::optional<kworld::Heightmap> terrain;
		std::optional<kworld::AreaGatherer> gatherer;
		std::optional<kworld::NavHashSource> hashes;
		if (shipDir.empty() && refPack.empty())
			try
			{
				terrain.emplace(kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif"));
				gatherer.emplace(dataDir, *terrain);
				hashes.emplace(dataDir, gatherer->sources());
			} catch (const std::exception& e) {
				std::cerr << "knav_navcheck: no zone hashes (" << e.what() << ")\n";
			}
		std::printf("#Z\tx\tz\tstate\thash\t%s\n#I\tx\tz\tid\thash\tours\tship\tratio\treach\tshut\n", kColumns);
		for (int z = range[1]; z <= range[3]; ++z)
			for (int x = range[0]; x <= range[2]; ++x)
			{
				Row row;
				const auto file = files.find({ x, z });
				knav::native::StoredHashes stored;
				std::vector<knav::native::Mesh> meshes;
				try
				{
					meshes = refPack.empty() ? knav::native::loadTile(navtiles, x, z, &stored) : knav::native::loadRefPackZone(refPack, x, z);
				} catch (const std::exception& e) {
					std::cerr << "knav_navcheck: shipped " << x << "," << z << ": " << e.what() << "\n";
				}
				if (meshes.empty() && file == files.end())
					continue;
				row.state = file == files.end() ? "unbaked" : meshes.empty() ? "noship" : "ok";
				if (!meshes.empty() && hashes)
				{
					const auto ours = hashes->zone({ x, z });
					row.hash = !stored.hasZone || !ours.hash ? "unverifiable" : stored.zone == *ours.hash ? "CURRENT" : "STALE";
				}

				// shipped: area (the outdoor meshes, interiors), the sea plane, the outdoor components, slivers, the interiors' faces
				std::vector<ShipInterior> interiors;
				std::vector<double> shipParts;
				// every shipped face for the interactables' test: its component's area (an interior's: -1, taken as joined: its streaming links are not followed)
				struct ShipFace { Face face; double part; };
				std::vector<ShipFace> shipFaces;
				// the interactables of the zone: its placements and their layouts' furniture
				std::vector<Use> uses;
				if (gatherer && kworld::navZoneFileExists(dataDir, { x, z }))
					try
					{
						const kdata::GameData& gameData = gatherer->sources().gameData;
						const auto consider = [&](const kworld::PlacedInstance& placed, double y)
						{
							const kdata::Record* record = gameData.find(placed.buildingID);
							const kdata::RefCategory* functions = record != nullptr ? record->findRefs("functionality") : nullptr;
							for (std::size_t i = 0; functions != nullptr && i < functions->entries.size(); ++i)
								if (const kdata::Record* function = functions->entries[i].v0 == kdata::kReferenceRemoved ? nullptr : gameData.find(functions->entries[i].targetID))
								{
									uses.push_back({ placed.instanceID, record->name, function->intOr("function", 0), static_cast<double>(function->floatOr("use range", 20.0f)), placed.x, y, placed.z });
									break;
								}
						};
						for (const kworld::NavPlaced& entry : kworld::loadNavZone(dataDir, { x, z }, gameData))
						{
							// a placement's y is over its ground (kworld::zoneBuildingY); its furniture keeps its offset from it
							const double y = kworld::zoneBuildingY(*terrain, entry.placed.x, entry.placed.z, entry.placed.y);
							consider(entry.placed, y);
							for (const kworld::PlacedInstance& child : kworld::navInteriorChildren(entry, gameData, gatherer->sources().layouts))
								consider(child, y + child.y - entry.placed.y);
						}
					} catch (const std::exception& e) {
						std::cerr << "knav_navcheck: placements " << x << "," << z << ": " << e.what() << "\n";
					}
				for (const knav::native::Mesh& m : meshes)
				{
					std::vector<double> areas(m.faces.size());
					Dsu dsu(m.faces.size());
					ShipInterior inner;
					const std::size_t firstFace = shipFaces.size();
					for (std::size_t i = 0; i < m.faces.size(); ++i)
					{
						const knav::native::Face& f = m.faces[i];
						Face face = faceOf(m, f);
						areas[i] = face.area;
						const std::size_t shipClass = m.interior() ? 2 : f.data == -1 ? 0 : 1; // -1: terrain material (ground, features, foliage); 1 / 4: building faces and doors
						row.shipSlivers += sliver(face.ring, face.area);
						row.shipSliverBy[shipClass] += sliver(face.ring, face.area);
						for (std::uint32_t k = 0; k < f.numEdges; ++k)
						{
							const std::size_t edge = f.startEdge + k, before = f.startEdge + (k + f.numEdges - 1) % f.numEdges;
							const auto &a = m.vertices[m.edges[edge].a], &b = m.vertices[m.edges[before].a], &n = m.vertices[m.edges[edge].b];
							const bool shipStraight = m.wall(edge) && m.wall(before) && straightCorner(b[0], b[2], a[0], a[2], n[0], n[2]);
							row.shipStraight += shipStraight;
							row.shipStraightBy[shipClass] += shipStraight;
							const std::int32_t opposite = m.edges[edge].oppositeFace;
							if (opposite >= 0 && static_cast<std::size_t>(opposite) < m.faces.size())
								dsu.join(i, static_cast<std::size_t>(opposite));
						}
						if (!uses.empty())
							shipFaces.push_back({ face, -1.0 });
						if (m.interior())
						{
							inner.area += face.area;
							inner.faces.push_back(std::move(face));
						} else {
							row.shipOut += face.area;
							row.shipSea += face.flat ? face.area : 0.0;
						}
					}
					if (m.interior())
					{
						row.shipInt += inner.area;
						inner.id = m.info;
						const std::size_t index = interiors.size();
						if (hashes)
							try
							{
								const auto ours = hashes->interior({ x, z }, std::stoull(m.info, nullptr, 16));
								const bool have = index < stored.interiors.size() && stored.interiors[index] && ours.hash;
								// our child order is not the game's (NAVHASH.md "Gaps"): a mismatch of an interior with children proves nothing
								inner.hash = !have ? "unverifiable" : *stored.interiors[index] == *ours.hash ? "CURRENT"
									: ours.basis == kworld::NavHashSource::Basis::Exact ? "STALE" : "unverifiable";
							} catch (const std::exception&) {
								inner.hash = "unverifiable";
							}
						interiors.push_back(std::move(inner));
					} else {
						components(dsu, areas, shipParts);
						std::unordered_map<std::size_t, double> byRoot;
						for (std::size_t i = 0; i < areas.size(); ++i)
							byRoot[dsu.find(i)] += areas[i];
						for (std::size_t i = 0; i < areas.size() && !uses.empty(); ++i)
							shipFaces[firstFace + i].part = byRoot[dsu.find(i)];
					}
				}
				row.shipComps = shipParts.size();
				row.shipIsland = outsideLargest(shipParts);
				row.intN = interiors.size();

				std::string unreached; // the U rows
				if (file != files.end())
				{
					try
					{
						const knav::NavMesh mesh = knav::NavMesh::load(file->second);
						const dtNavMesh& nav = mesh.detour();
						std::size_t polys = 0;
						std::unordered_map<const dtMeshTile*, std::size_t> base;
						std::unordered_map<const dtMeshTile*, std::vector<char>> doorPolys; // per tile, per polygon: a keyed door's (a ruin's doorway has no key and no door)
						std::vector<const dtMeshTile*> tiles;
						for (const knav::BakedTile& baked : mesh.tiles())
						{
							const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
							if (!tile)
								continue;
							base[tile] = polys;
							std::vector<char>& keyed = doorPolys[tile];
							keyed.assign(static_cast<std::size_t>(tile->header->polyCount), 0);
							for (const knav::DoorPoly& door : baked.doors)
								keyed[door.poly] = 1;
							polys += static_cast<std::size_t>(tile->header->polyCount);
							tiles.push_back(tile);
						}
						Dsu dsu(polys), dsuShut(polys);
						std::vector<double> areas(polys, 0.0);
						std::vector<std::vector<Poly>> shapes; // per tile, kept for the interactables' test
						struct Covered { std::size_t interior, poly; double area; };
						std::vector<Covered> covered;
						Grid polyGrid; // live polygons: index into polyAt
						std::vector<std::array<std::size_t, 3>> polyAt; // tile (index into shapes), polygon, index in the zone
						// shipped interior faces on a 32 u grid; `seen` keeps a face from being clipped twice against one polygon
						std::vector<std::pair<std::size_t, std::size_t>> faceList;
						std::map<std::pair<int, int>, std::vector<std::size_t>> grid;
						const auto cellOf = [](double v) { return static_cast<int>(std::floor(v / 32)); };
						for (std::size_t i = 0; i < interiors.size(); ++i)
							for (std::size_t f = 0; f < interiors[i].faces.size(); ++f)
							{
								const Face& face = interiors[i].faces[f];
								for (int gz = cellOf(face.z0); gz <= cellOf(face.z1); ++gz)
									for (int gx = cellOf(face.x0); gx <= cellOf(face.x1); ++gx)
										grid[{ gx, gz }].push_back(faceList.size());
								faceList.push_back({ i, f });
							}
						std::vector<std::size_t> seen(faceList.size(), 0);
						std::size_t stamp = 0;
						std::vector<std::pair<Quant, std::array<double, 2>>> boundaryList;
						for (const dtMeshTile* tile : tiles)
						{
							shapes.push_back(polysOfTile(tile));
							const std::vector<Poly>& shape = shapes.back();
							const auto dead = [&](int p) { return tile->polys[p].flags == 0 || tile->polys[p].getType() == DT_POLYTYPE_OFFMESH_CONNECTION; };
							// a wall of the live mesh: no neighbour, or one the bake cut
							const auto wall = [&](const dtPoly& poly, int e) { return poly.neis[e] == 0 || (!(poly.neis[e] & DT_EXT_LINK) && dead(poly.neis[e] - 1)); };
							std::vector<int> live;
							for (int p = 0; p < tile->header->polyCount; ++p)
							{
								const dtPoly& poly = tile->polys[p];
								const Poly& ring = shape[static_cast<std::size_t>(p)];
								if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
								{
									++row.offmesh; // a use node's hop (kenshi-k16.7.316): counted, no area
									continue;
								}
								const double area = std::fabs(signedArea(ring.xz));
								if (poly.flags == 0)
								{
									row.cut += area; // cut by the bake (the world cull, a prune): not walkable
									continue;
								}
								live.push_back(p);
								const std::size_t at = base[tile] + static_cast<std::size_t>(p);
								areas[at] = area;
								row.ours += area;
								bool flat = true;
								for (double y : ring.ys)
									flat = flat && std::fabs(y - kSea) < 0.5;
								row.sea += flat ? area : 0.0;
								row.shallow += poly.getArea() == static_cast<unsigned>(knav::Area::Shallow) ? area : 0.0;
								row.swim += poly.getArea() == static_cast<unsigned>(knav::Area::Swim) ? area : 0.0;
								// the class the bake tagged (knav::kTopFlag / kInteriorFlag); a door polygon has neither tag: a door is a top
								const bool door = poly.getArea() == static_cast<unsigned>(knav::Area::DoorOpen) || poly.getArea() == static_cast<unsigned>(knav::Area::DoorClosed);
								const std::size_t cls = (poly.flags & knav::kInteriorFlag) ? 2 : ((poly.flags & knav::kTopFlag) || door) ? 1 : 0;
								const bool thin = sliver(ring.xz, area);
								row.slivers += thin;
								row.sliverBy[cls] += thin;
								if (!uses.empty())
								{
									polyGrid.add(ring.x0, ring.z0, ring.x1, ring.z1, polyAt.size());
									polyAt.push_back({ shapes.size() - 1, static_cast<std::size_t>(p), at });
								}
								// the part over a shipped interior's faces, at their height: clipped, so a face is covered by no more than its own area
								double inside = 0;
								++stamp;
								for (int gz = cellOf(ring.z0); gz <= cellOf(ring.z1) && !grid.empty(); ++gz)
									for (int gx = cellOf(ring.x0); gx <= cellOf(ring.x1); ++gx)
										if (const auto cell = grid.find({ gx, gz }); cell != grid.end())
											for (std::size_t index : cell->second)
											{
												if (seen[index] == stamp)
													continue;
												seen[index] = stamp;
												const Face& face = interiors[faceList[index].first].faces[faceList[index].second];
												if (ring.x1 <= face.x0 || face.x1 <= ring.x0 || ring.z1 <= face.z0 || face.z1 <= ring.z0)
													continue;
												P2 centre{};
												const double over = clippedArea(ring.xz, face.ring, centre);
												const double y = over > 0 ? heightAt(ring, centre) : 0.0;
												if (over <= 0 || y < face.y0 - kFloorBand || y > face.y1 + kFloorBand)
													continue;
												interiors[faceList[index].first].cover += over;
												covered.push_back({ faceList[index].first, at, over });
												inside += over;
											}
								inside = std::min(inside, area);
								row.oursInt += inside;
								for (unsigned int link = poly.firstLink; link != DT_NULL_LINK; link = tile->links[link].next)
								{
									const dtMeshTile* other = nullptr;
									const dtPoly* otherPoly = nullptr;
									nav.getTileAndPolyByRefUnsafe(tile->links[link].ref, &other, &otherPoly);
									if (otherPoly->flags == 0)
										continue;
									dsu.join(at, base[other] + static_cast<std::size_t>(otherPoly - other->polys));
									// every door shut: a keyed door's polygon joins nothing
									if (!doorPolys[tile][static_cast<std::size_t>(p)] && !doorPolys[other][static_cast<std::size_t>(otherPoly - other->polys)])
										dsuShut.join(at, base[other] + static_cast<std::size_t>(otherPoly - other->polys));
								}
								for (int e = 0; e < poly.vertCount; ++e)
								{
									const unsigned short nei = poly.neis[e];
									const int prev = (e + poly.vertCount - 1) % poly.vertCount;
									const float* a = &tile->verts[poly.verts[e] * 3];
									const float* b = &tile->verts[poly.verts[(e + 1) % poly.vertCount] * 3];
									if (wall(poly, e))
									{
										const float* before = &tile->verts[poly.verts[prev] * 3];
										const bool straightHere = wall(poly, prev) && straightCorner(before[0], before[2], a[0], a[2], b[0], b[2]);
										row.straight += straightHere;
										row.straightBy[cls] += straightHere;
										const auto q = [](float v) { return std::llround(v * kLattice); };
										if (nei == 0)
											boundaryList.push_back({ Quant{ { q(a[0]), q(a[2]), q(b[0]), q(b[2]) } }, { a[1], b[1] } });
									} else if (nei & DT_EXT_LINK) {
										bool linked = false;
										for (unsigned int link = poly.firstLink; link != DT_NULL_LINK && !linked; link = tile->links[link].next)
											linked = tile->links[link].edge == e;
										// the neighbour is the tile over the border the edge lies on
										const float* lo = tile->header->bmin;
										const float* hi = tile->header->bmax;
										const auto on = [&](int axis, float edge) { return std::fabs(a[axis] - edge) < 0.01 && std::fabs(b[axis] - edge) < 0.01; };
										const int dx = on(0, lo[0]) ? -1 : on(0, hi[0]) ? 1 : 0, dz = on(2, lo[2]) ? -1 : on(2, hi[2]) ? 1 : 0;
										row.tileOpen += !linked && (dx != 0 || dz != 0) && nav.getTileAt(tile->header->x + dx, tile->header->y + dz, 0);
									} else if (static_cast<int>(nei) - 1 > p) {
										// an internal link: a riser when the partner's matching edge lies on another line in xz
										const int q = nei - 1;
										const dtPoly& other = tile->polys[q];
										++row.links;
										for (int f = 0; f < other.vertCount; ++f)
											if (other.neis[f] == static_cast<unsigned short>(p + 1))
											{
												const float* c = &tile->verts[other.verts[f] * 3];
												const float* d = &tile->verts[other.verts[(f + 1) % other.vertCount] * 3];
												const double gap = std::max(std::hypot(a[0] - d[0], a[2] - d[2]), std::hypot(b[0] - c[0], b[2] - c[2]));
												const auto across = [](const float* p0, const float* c0, const float* d0)
												{
													const double dx = d0[0] - c0[0], dz = d0[2] - c0[2], l = std::hypot(dx, dz);
													return l < 1e-9 ? std::hypot(p0[0] - c0[0], p0[2] - c0[2]) : std::abs((p0[0] - c0[0]) * dz - (p0[2] - c0[2]) * dx) / l;
												};
												row.steps += gap > kStepGap && std::max(across(a, c, d), across(b, c, d)) > kStepGap;
												break;
											}
									}
								}
							}
							for (std::size_t i = 0; i < live.size(); ++i)
								for (std::size_t j = i + 1; j < live.size(); ++j)
								{
									const Poly& pa = shape[static_cast<std::size_t>(live[i])];
									const Poly& pb = shape[static_cast<std::size_t>(live[j])];
									if (pa.x1 <= pb.x0 || pb.x1 <= pa.x0 || pa.z1 <= pb.z0 || pb.z1 <= pa.z0)
										continue;
									P2 at{};
									const double area = clippedArea(pa.xz, pb.xz, at);
									if (area <= 0.01 || std::abs(heightAt(pa, at) - heightAt(pb, at)) > 0.3)
										continue;
									++row.foldPairs;
									row.foldArea += area;
									row.foldWorst = std::max(row.foldWorst, area);
								}
						}
						// open shared edges: a boundary edge whose reverse (the same lattice points, heights within 0.3 u) is a boundary edge too, counted once
						std::unordered_map<Quant, std::vector<std::array<double, 2>>, QuantHash> byEnds;
						for (const auto& [key, ys] : boundaryList)
							byEnds[key].push_back(ys);
						std::size_t pairedEdges = 0;
						for (const auto& [key, ys] : boundaryList)
						{
							const auto other = byEnds.find(Quant{ { key.a[2], key.a[3], key.a[0], key.a[1] } });
							if (other == byEnds.end() || (key.a[0] == key.a[2] && key.a[1] == key.a[3]))
								continue;
							for (const auto& rys : other->second)
								if (std::fabs(ys[0] - rys[1]) <= 0.3 && std::fabs(ys[1] - rys[0]) <= 0.3)
								{
									++pairedEdges; // seen from both sides: halved below
									break;
								}
						}
						row.open += pairedEdges / 2;
						std::vector<double> parts;
						components(dsu, areas, parts);
						row.comps = parts.size();
						row.island = outsideLargest(parts);
						// reach: what joins the zone's largest component (its ground), with the doors open and with every door a wall
						const std::size_t ground = largestRoot(dsu, areas), groundShut = largestRoot(dsuShut, areas);
						for (const Covered& c : covered)
						{
							interiors[c.interior].reach += dsu.find(c.poly) == ground ? c.area : 0.0;
							interiors[c.interior].shut += dsuShut.find(c.poly) == groundShut ? c.area : 0.0;
						}
						Grid shipGrid;
						double shipGround = 0;
						for (std::size_t i = 0; i < shipFaces.size(); ++i)
						{
							shipGrid.add(shipFaces[i].face.x0, shipFaces[i].face.z0, shipFaces[i].face.x1, shipFaces[i].face.z1, i);
							shipGround = std::max(shipGround, shipFaces[i].part);
						}
						const double zx0 = kworld::kWorldMin + x * kworld::kZoneSize, zz0 = kworld::kWorldMin + z * kworld::kZoneSize;
						for (const Use& use : uses)
						{
							// a neighbour zone's polygons may be the ones in reach: not judged from one zone's file
							if (use.x - use.range < zx0 || use.z - use.range < zz0 || use.x + use.range > zx0 + kworld::kZoneSize || use.z + use.range > zz0 + kworld::kZoneSize)
							{
								++row.useEdge;
								continue;
							}
							++row.useN;
							// the walk ends at the mesh point nearest the object (its use point's stand-in): the nearest polygon in reach decides, so
							// ground beyond a wall does not count for a box inside
							int ours = 0, oursShut = 0, ship = 0; // 0 none, 1 island, 2 ok
							double nearest = use.range, shipNearest = use.range;
							polyGrid.each(use.x - use.range, use.z - use.range, use.x + use.range, use.z + use.range, [&](std::size_t index)
							{
								const Poly& poly = shapes[polyAt[index][0]][polyAt[index][1]];
								P2 at{};
								const double d = nearestOn(poly.xz, use.x, use.z, at);
								if (d > nearest || std::fabs(heightAt(poly, at) - use.y) > kUseHeight)
									return;
								nearest = d;
								ours = dsu.find(polyAt[index][2]) == ground ? 2 : 1;
								oursShut = dsuShut.find(polyAt[index][2]) == groundShut ? 2 : 1;
							});
							shipGrid.each(use.x - use.range, use.z - use.range, use.x + use.range, use.z + use.range, [&](std::size_t index)
							{
								const Face& face = shipFaces[index].face;
								P2 at{};
								const double d = nearestOn(face.ring, use.x, use.z, at);
								if (d > shipNearest || use.y < face.y0 - kUseHeight || use.y > face.y1 + kUseHeight)
									return;
								shipNearest = d;
								ship = shipFaces[index].part < 0 || shipFaces[index].part == shipGround ? 2 : 1;
							});
							row.useNone += ours == 0;
							row.useIsland += ours == 1;
							row.shipUseOff += ship != 2;
							row.useOff += ours != 2 && ship == 2;
							row.useSealed += ours == 2 && oursShut != 2;
							static const char* const kState[] = { "none", "island", "ok" };
							if (ours != 2)
								unreached += "U\t" + std::to_string(x) + "\t" + std::to_string(z) + "\t" + use.instance + "\t" + use.record + "\t" + std::to_string(use.function) + "\t" + std::to_string(static_cast<int>(use.range))
									+ "\t" + std::to_string(static_cast<long long>(use.x)) + "\t" + std::to_string(static_cast<long long>(use.y)) + "\t" + std::to_string(static_cast<long long>(use.z)) + "\t" + kState[ours] + "\t" + kState[ship] + "\n";
						}
					} catch (const std::exception& e) {
						std::cerr << "knav_navcheck: " << file->second << ": " << e.what() << "\n";
						const std::string hash = row.hash;
						row = Row{};
						row.state = "fail";
						row.hash = hash;
						row.intN = interiors.size();
					}
				}
				// an interior is a reference when it is big enough and its stored hash is not STALE
				for (const ShipInterior& inner : interiors)
					if (row.state == "ok" && inner.area >= kInteriorMin && inner.hash != "STALE")
					{
						const double ratio = inner.cover / inner.area;
						++row.intRef;
						row.intOff += ratio < kInteriorCover;
						row.intWorst = std::min(row.intWorst, ratio);
						// an upper floor or a room no link joins to the ground; an interior only its doors join to it
						row.intCut += inner.cover > 0 && inner.reach < 0.95 * inner.cover;
						row.intSealed += inner.cover > 0 && inner.reach >= 0.95 * inner.cover && inner.shut < 0.05 * inner.cover;
					}
				const double ship = row.shipOut + row.shipInt;
				std::printf("Z\t%d\t%d\t%s\t%s\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%zu\t%.3f\t%.3f\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%.0f\t%zu\t%.0f\t%zu\t%zu\t%zu\t%.3f\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu",
					x, z, row.state.c_str(), row.hash.c_str(),
					row.ours, row.oursInt, row.sea, row.shallow, row.swim, row.cut,
					ship, row.shipOut, row.shipInt, row.shipSea,
					row.foldPairs, row.foldArea, row.foldWorst, row.slivers, row.shipSlivers, row.straight, row.shipStraight, row.open, row.tileOpen, row.steps, row.links,
					row.comps, row.island, row.shipComps, row.shipIsland, row.intN, row.intRef, row.intOff, row.intWorst, row.offmesh,
					row.intCut, row.intSealed, row.useN, row.useEdge, row.useNone, row.useIsland, row.useOff, row.useSealed, row.shipUseOff);
				for (const auto* by : { &row.sliverBy, &row.straightBy, &row.shipSliverBy, &row.shipStraightBy })
					std::printf("\t%zu\t%zu\t%zu", (*by)[0], (*by)[1], (*by)[2]);
				std::printf("\n");
				if (row.state == "ok")
					for (const ShipInterior& inner : interiors)
						std::printf("I\t%d\t%d\t%s\t%s\t%.0f\t%.0f\t%.3f\t%.3f\t%.3f\n", x, z, inner.id.c_str(), inner.hash.c_str(), inner.cover, inner.area, inner.area > 0 ? inner.cover / inner.area : 0.0,
							inner.cover > 0 ? inner.reach / inner.cover : 0.0, inner.cover > 0 ? inner.shut / inner.cover : 0.0);
				std::fputs(unreached.c_str(), stdout);
				std::fflush(stdout);
			}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_navcheck: " << e.what() << "\n";
		return 1;
	}
}
