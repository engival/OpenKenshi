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
#include "kworld/features.hpp"
#include "kworld/foliage.hpp"
#include "kworld/towns.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/layouts.hpp"
#include "kworld/navhash_source.hpp"
#include "kworld/zones.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "tool_args.hpp"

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
constexpr double kHeightGap = 8.0; // u: a ground polygon's centre this far from the heightmap is a height gap (the simplified ground lies several u off it, k16.7.14); the ratchet watches the count (kenshi-k16.15.175)
constexpr double kFoldIntMax = 0.3; // u2: an interior x top fold pair under this is one known class, counted apart (kenshi-ffmi.53; a rule will remove them, kenshi-k16.7.506)
constexpr double kInteriorMin = 50.0, kInteriorCover = 0.9; // a shipped interior of this many u2 or more is checked: our mesh covers this share of it

const char* const kColumns = "ours\tours_int\tours_sea\tours_shallow\tours_swim\tcut_area\tship\tship_out\tship_int\tship_sea"
	"\tfold_pairs\tfold_area\tfold_worst\tslivers\tship_slivers\tstraight\tship_straight\topen_edges\ttile_open\tsteps\tlinks"
	"\tcomps\tisland_area\tship_comps\tship_island\tint_n\tint_ref\tint_off\tint_worst\toffmesh"
	"\tint_cut\tint_sealed\tuse_n\tuse_edge\tuse_none\tuse_island\tuse_off\tuse_sealed\tship_use_off"
	"\tsl_ground\tsl_top\tsl_int\tst_ground\tst_top\tst_int\tship_sl_ground\tship_sl_top\tship_sl_int\tship_st_ground\tship_st_top\tship_st_int"
	"\tdd_slivers\tdd_straight\tdd_sl_ground\tdd_sl_top\tdd_sl_int\tdd_st_ground\tdd_st_top\tdd_st_int\tdd_fold_pairs\tdd_fold_area\tdd_open_edges\tdd_tile_open"
	"\tdd_steps\tdd_links\tdd_comps\tdd_island_area\tdd_cut_area"
	"\tstraight_poly\tship_straight_poly\tone_way\tfold_int\tfold_int_area\tstair_tops\tstair_area\tstair_unlabelled\theight_gap"; // the old in-polygon definition of straight, kept for comparison (kenshi-k16.7.390)
// the D rows' columns after x z source name px pz: the same dd_ counts, one doodad placement each
constexpr double kDoodadMargin = 2.0; // u: a polygon lies on a doodad when its centre is within the record's reach plus this of the placement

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

// the wall outline as chains (kenshi-k16.7.390): directed wall edges of a zone, joined at their end points whatever polygon or tile holds them.
// A chain vertex has exactly one wall edge in and one out; it counts when it lies within kStraightDev u of the chord of its neighbours. The count
// follows the outline, so splitting or merging the polygons behind it (or the tile line through it) leaves it alone.
struct WallChain
{
	struct Edge { Quant from, to; double ax, az, bx, bz; std::size_t cls; int site; };
	std::vector<Edge> edges;
	// `group` keeps stacked outlines (an interior, a class) apart where their xz coincide
	void add(long long group, double ax, double az, double bx, double bz, std::size_t cls, int site)
	{
		const auto q = [](double v) { return std::llround(v * kLattice); };
		edges.push_back({ Quant{ { q(ax), q(az), group, 0 } }, Quant{ { q(bx), q(bz), group, 0 } }, ax, az, bx, bz, cls, site });
	}
	// calls found(cls, site) for each straight corner
	template <class F> void straight(F&& found) const
	{
		std::unordered_map<Quant, std::vector<std::size_t>, QuantHash> out, in;
		for (std::size_t i = 0; i < edges.size(); ++i)
		{
			out[edges[i].from].push_back(i);
			in[edges[i].to].push_back(i);
		}
		for (const auto& [at, outs] : out)
		{
			const auto ins = in.find(at);
			if (outs.size() != 1 || ins == in.end() || ins->second.size() != 1)
				continue;
			const Edge &next = edges[outs[0]], &before = edges[ins->second[0]];
			if (straightCorner(before.ax, before.az, next.ax, next.az, next.bx, next.bz))
				found(next.cls, next.site);
		}
	}
};

// the counts attributed to doodad footprints (kenshi-k16.7.387); the columns of the same names without dd_ are the rest
struct Tally
{
	std::size_t slivers = 0, straight = 0, foldPairs = 0, open = 0, tileOpen = 0, steps = 0, links = 0, comps = 0;
	std::array<std::size_t, 3> sliverBy{}, straightBy{};
	double foldArea = 0, island = 0, cut = 0;
	bool any() const { return slivers || straight || foldPairs || open || tileOpen || steps || comps || foldArea > 0 || island > 0 || cut > 0; }
	void print() const
	{
		std::printf("\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%.3f\t%zu\t%zu\t%zu\t%zu\t%zu\t%.0f\t%.0f", slivers, straight, sliverBy[0], sliverBy[1], sliverBy[2],
			straightBy[0], straightBy[1], straightBy[2], foldPairs, foldArea, open, tileOpen, steps, links, comps, island, cut);
	}
};

// a doodad placement's footprint: a circle round the placement's origin
struct Site
{
	double x = 0, z = 0, r = 0;
	std::string source, name;
};

struct DoodadRecord
{
	std::string name;
	double reach = 0;
};

// the IN records of navcheck_doodads.tsv by "source/record id"
std::unordered_map<std::string, DoodadRecord> loadDoodads(const std::string& path)
{
	std::unordered_map<std::string, DoodadRecord> out;
	std::ifstream in(path);
	if (!in)
		throw std::runtime_error("no doodads file " + path);
	std::string line;
	while (std::getline(in, line))
	{
		if (line.empty() || line[0] == '#' || line.rfind("source\t", 0) == 0)
			continue;
		std::vector<std::string> f;
		std::istringstream cells(line);
		for (std::string v; std::getline(cells, v, '\t');)
			f.push_back(v);
		if (f.size() >= 10 && f[9] == "1" && f[7] != "-")
			out[f[0] + "/" + f[1]] = { f[2], std::atof(f[7].c_str()) };
	}
	return out;
}

struct Row
{
	Tally dd;
	std::string state = "ok", hash = "none";
	double ours = 0, oursInt = 0, sea = 0, shallow = 0, swim = 0, cut = 0;
	double shipOut = 0, shipInt = 0, shipSea = 0;
	std::size_t foldPairs = 0, foldInt = 0; // foldInt: the interior fold pairs under kFoldIntMax, not in foldPairs (kenshi-ffmi.53)
	double foldArea = 0, foldWorst = 0, foldIntArea = 0;
	// by class: ground, top (ours: an object top or a door; shipped: face data other than -1), interior (kenshi-k16.7.348)
	std::array<std::size_t, 3> sliverBy{}, straightBy{}, shipSliverBy{}, shipStraightBy{};
	std::size_t straightPoly = 0, shipStraightPoly = 0, oneWay = 0; // oneWay: internal neighbours whose far polygon has no edge back (kenshi-k16.7.393)
	std::size_t slivers = 0, shipSlivers = 0, straight = 0, shipStraight = 0, open = 0, tileOpen = 0, steps = 0, links = 0, comps = 0;
	double island = 0;
	std::size_t shipComps = 0;
	double shipIsland = 0;
	std::size_t intN = 0, intRef = 0, intOff = 0;
	double intWorst = 1.0;
	std::size_t offmesh = 0;
	std::size_t stairTops = 0; // stair-top hotspots (the tagged polygons joined through links) and the area of their polygons (u2, xz)
	double stairArea = 0;
	std::size_t heightGap = 0; // ground-class polygons (not sea) whose centre lies over kHeightGap from the heightmap; 0 without the game data
	std::size_t stairUnlabelled = 0; // hotspot polygons with no floor label (bits 12..14 clear): the bake labels every hotspot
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
	tool_args(argc, argv, "knav_navcheck [--navtiles DIR | --ref PACK] [--doodads TSV] [--doodad-sites FILE] [--use-sites FILE] TREE [X0 Z0 X1 Z1] | --header", { "--header", "--navtiles", "--ref", "--doodads", "--doodad-sites", "--use-sites" });
	if (argc == 2 && std::strcmp(argv[1], "--header") == 0)
	{
		std::printf("#Z\tx\tz\tstate\thash\t%s\n#I\tx\tz\tid\thash\tours\tship\tratio\treach\tshut\n#D\tx\tz\tsource\tname\tpx\tpz%s\n", kColumns, std::strstr(kColumns, "\tdd_slivers"));
		return 0;
	}
	std::string shipDir, refPack, doodadsPath, sitesPath, useSitesPath;
	while (argc >= 3 && (std::strcmp(argv[1], "--navtiles") == 0 || std::strcmp(argv[1], "--ref") == 0 || std::strcmp(argv[1], "--doodads") == 0 || std::strcmp(argv[1], "--doodad-sites") == 0 || std::strcmp(argv[1], "--use-sites") == 0))
	{
		(argv[1][2] == 'u' ? useSitesPath : argv[1][2] == 'n' ? shipDir : argv[1][2] == 'r' ? refPack : argv[1][8] == '-' ? sitesPath : doodadsPath) = argv[2];
		argv += 2;
		argc -= 2;
	}
	if (argc != 2 && argc != 6)
	{
		std::cerr << "usage: knav_navcheck [--navtiles DIR | --ref PACK] [--doodads TSV] [--doodad-sites FILE] [--use-sites FILE] TREE [X0 Z0 X1 Z1] | --header\n";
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
		// the doodad class (kenshi-k16.7.387): the IN records of the doodads file; the placements of their foliage, features and zone buildings come from the game data
		std::unordered_map<std::string, DoodadRecord> doodads;
		if (!doodadsPath.empty())
			doodads = loadDoodads(doodadsPath);
		std::vector<Site> fixedSites; // --doodad-sites: x z r name per line, in every zone it touches (the tree test: no game data)
		if (!sitesPath.empty())
		{
			std::ifstream in(sitesPath);
			for (std::string line; std::getline(in, line);)
			{
				std::istringstream cells(line);
				Site site;
				if (line.empty() || line[0] == '#' || !(cells >> site.x >> site.z >> site.r >> site.name))
					continue;
				site.source = "site";
				fixedSites.push_back(site);
			}
		}
		std::vector<Use> fixedUses; // --use-sites: x y z range per line, judged in the zone that holds its range circle (the tree test: no game data)
		if (!useSitesPath.empty())
		{
			std::ifstream in(useSitesPath);
			for (std::string line; std::getline(in, line);)
			{
				std::istringstream cells(line);
				Use use;
				if (line.empty() || line[0] == '#' || !(cells >> use.x >> use.y >> use.z >> use.range))
					continue;
				use.instance = use.record = "site";
				fixedUses.push_back(use);
			}
		}
		std::optional<kworld::BiomeMap> biomes;
		std::optional<kworld::Towns> towns;
		std::optional<kworld::Features> features;
		std::map<std::pair<int, int>, std::vector<const kworld::FeaturePlacement*>> featuresByCell;
		if (shipDir.empty() && refPack.empty())
			try
			{
				terrain.emplace(kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif"));
				gatherer.emplace(dataDir, *terrain);
				hashes.emplace(dataDir, gatherer->sources());
				if (!doodads.empty())
				{
					biomes.emplace(kworld::BiomeMap::load(dataDir + "/newland/land/biomemap.png"));
					towns.emplace(kworld::Towns::join(gatherer->sources().gameData, dataDir));
					features.emplace(kworld::Features::join(gatherer->sources().gameData, dataDir));
					for (const kworld::FeaturePlacement& placement : features->placements())
						if (doodads.count("feature/" + placement.recordID))
							featuresByCell[{ placement.positionCell.x, placement.positionCell.z }].push_back(&placement);
				}
			} catch (const std::exception& e) {
				std::cerr << "knav_navcheck: no zone hashes (" << e.what() << ")\n";
			}
		std::printf("#Z\tx\tz\tstate\thash\t%s\n#I\tx\tz\tid\thash\tours\tship\tratio\treach\tshut\n#D\tx\tz\tsource\tname\tpx\tpz%s\n", kColumns, std::strstr(kColumns, "\tdd_slivers"));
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
				std::vector<Site> sites; // the doodad placements of the zone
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
							if (const auto d = doodads.find("building/" + entry.placed.buildingID); d != doodads.end())
								sites.push_back({ entry.placed.x, entry.placed.z, d->second.reach + kDoodadMargin, "building", d->second.name });
							for (const kworld::PlacedInstance& child : kworld::navInteriorChildren(entry, gameData, gatherer->sources().layouts))
								consider(child, y + child.y - entry.placed.y);
						}
					} catch (const std::exception& e) {
						std::cerr << "knav_navcheck: placements " << x << "," << z << ": " << e.what() << "\n";
					}
				for (const Use& fixed : fixedUses)
					if (fixed.x >= kworld::kWorldMin + x * kworld::kZoneSize && fixed.x < kworld::kWorldMin + (x + 1) * kworld::kZoneSize && fixed.z >= kworld::kWorldMin + z * kworld::kZoneSize && fixed.z < kworld::kWorldMin + (z + 1) * kworld::kZoneSize)
						uses.push_back(fixed);
				// the zone's foliage and features, and the fixed sites that touch it
				const double zoneX0 = kworld::kWorldMin + x * kworld::kZoneSize, zoneZ0 = kworld::kWorldMin + z * kworld::kZoneSize;
				if (gatherer && biomes)
					try
					{
						for (const kworld::FoliageInstance& inst : kworld::generateFoliage({ x, z }, *terrain, *biomes, gatherer->sources().gameData, *features, *towns))
							if (const auto d = doodads.find("foliage/" + inst.recordID); d != doodads.end())
								sites.push_back({ inst.x, inst.z, d->second.reach + kDoodadMargin, "foliage", d->second.name });
						if (const auto cell = featuresByCell.find({ x, z }); cell != featuresByCell.end())
							for (const kworld::FeaturePlacement* placement : cell->second)
							{
								const DoodadRecord& d = doodads.at("feature/" + placement->recordID);
								sites.push_back({ placement->x, placement->z, d.reach + kDoodadMargin, "feature", d.name });
							}
					} catch (const std::exception& e) {
						std::cerr << "knav_navcheck: doodads " << x << "," << z << ": " << e.what() << "\n";
					}
				for (const Site& fixed : fixedSites)
					if (fixed.x + fixed.r >= zoneX0 && fixed.x - fixed.r <= zoneX0 + kworld::kZoneSize && fixed.z + fixed.r >= zoneZ0 && fixed.z - fixed.r <= zoneZ0 + kworld::kZoneSize)
						sites.push_back(fixed);
				Grid siteGrid;
				for (std::size_t i = 0; i < sites.size(); ++i)
					siteGrid.add(sites[i].x - sites[i].r, sites[i].z - sites[i].r, sites[i].x + sites[i].r, sites[i].z + sites[i].r, i);
				// the nearest site whose footprint holds the point, or -1
				const auto siteAt = [&](double px, double pz)
				{
					int found = -1;
					double best = 1e30;
					siteGrid.each(px, pz, px, pz, [&](std::size_t i)
					{
						const double d = std::hypot(px - sites[i].x, pz - sites[i].z);
						if (d <= sites[i].r && d < best)
						{
							best = d;
							found = static_cast<int>(i);
						}
					});
					return found;
				};
				std::vector<Tally> perSite(sites.size());
				WallChain ourChain, shipChain; // wall outlines of ours and of the shipped meshes (kenshi-k16.7.390)
				const auto tally = [&](int site, auto&& add)
				{
					if (site >= 0)
					{
						add(row.dd);
						add(perSite[static_cast<std::size_t>(site)]);
					}
				};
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
							row.shipStraightPoly += m.wall(edge) && m.wall(before) && straightCorner(b[0], b[2], a[0], a[2], n[0], n[2]);
							if (m.wall(edge))
								shipChain.add(m.interior() ? 1000 + (&m - meshes.data()) : static_cast<long long>(shipClass), a[0], a[2], n[0], n[2], shipClass, -1);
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
						Dsu dsu(polys), dsuShut(polys), dsuStair(polys);
						std::vector<std::size_t> stairPolys;
						std::vector<double> areas(polys, 0.0);
						std::vector<int> zoneSite(polys, -1); // per live polygon: the doodad site it lies on
						std::vector<int> boundarySite; // per boundaryList entry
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
							// NAVCHECK_HEIGHT_CHECK=1: heightAt against Detour's getPolyHeight at 20 points per polygon (a stderr line per tile; the selftest wants bad 0)
							if (std::getenv("NAVCHECK_HEIGHT_CHECK"))
							{
								static dtNavMeshQuery query;
								query.init(&nav, 16);
								std::size_t samples = 0, bad = 0;
								double worst = 0;
								unsigned seed = 12345;
								const auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0; };
								for (std::size_t i = 0; i < shape.size(); ++i)
								{
									const Poly& sp = shape[i];
									if (tile->polys[i].getType() == DT_POLYTYPE_OFFMESH_CONNECTION || sp.xz.size() < 3)
										continue;
									double twice = 0;
									for (std::size_t j = 0; j < sp.xz.size(); ++j)
										twice += sp.xz[j][0] * sp.xz[(j + 1) % sp.xz.size()][1] - sp.xz[(j + 1) % sp.xz.size()][0] * sp.xz[j][1];
									if (twice < 8) // slivers (under 4 u2): the float position decides the triangle
										continue;
									const dtPolyRef ref = nav.getPolyRefBase(tile) | static_cast<dtPolyRef>(i);
									for (int n = 0; n < 20; ++n)
									{
										const std::size_t k = 1 + static_cast<std::size_t>(rnd() * (sp.xz.size() - 2));
										double u = rnd(), v = rnd();
										if (u + v > 1) { u = 1 - u; v = 1 - v; }
										const P2 at{ sp.xz[0][0] + u * (sp.xz[k][0] - sp.xz[0][0]) + v * (sp.xz[k + 1][0] - sp.xz[0][0]), sp.xz[0][1] + u * (sp.xz[k][1] - sp.xz[0][1]) + v * (sp.xz[k + 1][1] - sp.xz[0][1]) };
										const float pos[3] = { static_cast<float>(at[0]), 0.0f, static_cast<float>(at[1]) };
										float h = 0;
										if (dtStatusFailed(query.getPolyHeight(ref, pos, &h)))
											continue; // a point on a seam the float rounding put outside
										++samples;
										const double diff = std::abs(heightAt(sp, { pos[0], pos[2] }) - h); // at the float position Detour was given
										worst = std::max(worst, diff);
										bad += diff > 0.01;
									}
								}
								std::fprintf(stderr, "HEIGHTCHECK %d %d samples %zu bad %zu worst %.4f\n", x, z, samples, bad, worst);
							}
							// the doodad site a polygon lies on: a top polygon (kTopFlag, not interior) whose centre is within the site's reach; ground never (kenshi-k16.7.387)
							std::vector<int> siteOf(shape.size(), -1);
							for (std::size_t i = 0; i < shape.size() && !sites.empty(); ++i)
							{
								const dtPoly& tp = tile->polys[i];
								if (tp.flags == 0 || tp.getType() == DT_POLYTYPE_OFFMESH_CONNECTION || !(tp.flags & knav::kTopFlag) || (tp.flags & knav::kInteriorFlag))
									continue;
								double cx = 0, cz = 0;
								for (const P2& v : shape[i].xz)
								{
									cx += v[0];
									cz += v[1];
								}
								if (!shape[i].xz.empty())
									siteOf[i] = siteAt(cx / static_cast<double>(shape[i].xz.size()), cz / static_cast<double>(shape[i].xz.size()));
							}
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
									tally(siteOf[static_cast<std::size_t>(p)], [&](Tally& t) { t.cut += area; });
									continue;
								}
								live.push_back(p);
								const std::size_t at = base[tile] + static_cast<std::size_t>(p);
								areas[at] = area;
								zoneSite[at] = siteOf[static_cast<std::size_t>(p)];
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
								if (poly.flags & knav::kStairTopFlag)
								{
									row.stairArea += area;
									row.stairUnlabelled += knav::floorOfFlags(poly.flags) < 0;
									stairPolys.push_back(at);
								}
								if (terrain && cls == 0 && !flat)
								{
									double cx = 0, cz = 0, cy = 0;
									for (std::size_t k = 0; k < ring.xz.size(); ++k)
									{
										cx += ring.xz[k][0]; cz += ring.xz[k][1]; cy += ring.ys[k];
									}
									const double n = static_cast<double>(ring.xz.size());
									row.heightGap += n > 0 && std::fabs(cy / n - terrain->groundHeight(cx / n, cz / n)) > kHeightGap;
								}
								const bool thin = sliver(ring.xz, area);
								row.slivers += thin;
								row.sliverBy[cls] += thin;
								if (thin)
									tally(zoneSite[at], [&](Tally& t) { ++t.slivers; ++t.sliverBy[cls]; });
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
									if ((poly.flags & knav::kStairTopFlag) && (otherPoly->flags & knav::kStairTopFlag))
										dsuStair.join(at, base[other] + static_cast<std::size_t>(otherPoly - other->polys));
									// every door shut: a keyed door's polygon joins nothing
									if (!doorPolys[tile][static_cast<std::size_t>(p)] && !doorPolys[other][static_cast<std::size_t>(otherPoly - other->polys)])
										dsuShut.join(at, base[other] + static_cast<std::size_t>(otherPoly - other->polys));
								}
								for (int e = 0; e < poly.vertCount; ++e)
								{
									const unsigned short nei = poly.neis[e];
									const float* a = &tile->verts[poly.verts[e] * 3];
									const float* b = &tile->verts[poly.verts[(e + 1) % poly.vertCount] * 3];
									if (wall(poly, e))
									{
										ourChain.add(static_cast<long long>(cls), a[0], a[2], b[0], b[2], cls, zoneSite[at]);
										const int prev = (e + poly.vertCount - 1) % poly.vertCount;
										if (wall(poly, prev))
										{
											const float* before = &tile->verts[poly.verts[prev] * 3];
											row.straightPoly += straightCorner(before[0], before[2], a[0], a[2], b[0], b[2]);
										}
										const auto q = [](float v) { return std::llround(v * kLattice); };
										if (nei == 0)
										{
											boundaryList.push_back({ Quant{ { q(a[0]), q(a[2]), q(b[0]), q(b[2]) } }, { a[1], b[1] } });
											boundarySite.push_back(zoneSite[at]);
										}
									} else if (nei & DT_EXT_LINK) {
										bool linked = false;
										for (unsigned int link = poly.firstLink; link != DT_NULL_LINK && !linked; link = tile->links[link].next)
											linked = tile->links[link].edge == e;
										// the neighbour is the tile over the border the edge lies on
										const float* lo = tile->header->bmin;
										const float* hi = tile->header->bmax;
										const auto on = [&](int axis, float edge) { return std::fabs(a[axis] - edge) < 0.01 && std::fabs(b[axis] - edge) < 0.01; };
										const int dx = on(0, lo[0]) ? -1 : on(0, hi[0]) ? 1 : 0, dz = on(2, lo[2]) ? -1 : on(2, hi[2]) ? 1 : 0;
										const bool stub = !linked && (dx != 0 || dz != 0) && nav.getTileAt(tile->header->x + dx, tile->header->y + dz, 0);
										row.tileOpen += stub;
										if (stub)
											tally(sites.empty() ? -1 : siteAt((a[0] + b[0]) / 2, (a[2] + b[2]) / 2), [&](Tally& t) { ++t.tileOpen; });
									} else if (nei != 0) {
										// an internal neighbour must point back: a one-way edge is a wall to the clearance search from the far side
										const dtPoly& far = tile->polys[nei - 1];
										bool back = false;
										for (int f = 0; f < far.vertCount && !back; ++f)
											back = far.neis[f] == static_cast<unsigned short>(p + 1);
										row.oneWay += !back;
									}
									if (!wall(poly, e) && !(nei & DT_EXT_LINK) && static_cast<int>(nei) - 1 > p) {
										// an internal link: a riser when the partner's matching edge lies on another line in xz
										const int q = nei - 1;
										const dtPoly& other = tile->polys[q];
										++row.links;
										const int linkSite = siteOf[static_cast<std::size_t>(p)] >= 0 ? siteOf[static_cast<std::size_t>(p)] : siteOf[static_cast<std::size_t>(q)];
										tally(linkSite, [&](Tally& t) { ++t.links; });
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
												const bool riser = gap > kStepGap && std::max(across(a, c, d), across(b, c, d)) > kStepGap;
												row.steps += riser;
												if (riser)
													tally(linkSite, [&](Tally& t) { ++t.steps; });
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
									if (area < kFoldIntMax && ((tile->polys[live[i]].flags | tile->polys[live[j]].flags) & knav::kInteriorFlag))
									{
										++row.foldInt; // kenshi-ffmi.53: the known interior x top class, apart from the fold ratchets
										row.foldIntArea += area;
										continue;
									}
									++row.foldPairs;
									row.foldArea += area;
									const int foldSite = siteOf[static_cast<std::size_t>(live[i])] >= 0 ? siteOf[static_cast<std::size_t>(live[i])] : siteOf[static_cast<std::size_t>(live[j])];
									tally(foldSite, [&](Tally& t) { ++t.foldPairs; t.foldArea += area; });
									row.foldWorst = std::max(row.foldWorst, area);
								}
						}
						// open shared edges: a boundary edge whose reverse (the same lattice points, heights within 0.3 u) is a boundary edge too, counted once
						std::unordered_map<Quant, std::vector<std::array<double, 2>>, QuantHash> byEnds;
						for (const auto& [key, ys] : boundaryList)
							byEnds[key].push_back(ys);
						std::size_t pairedEdges = 0;
						std::vector<std::size_t> pairedBySite(sites.size(), 0);
						for (std::size_t entry = 0; entry < boundaryList.size(); ++entry)
						{
							const auto& [key, ys] = boundaryList[entry];
							const auto other = byEnds.find(Quant{ { key.a[2], key.a[3], key.a[0], key.a[1] } });
							if (other == byEnds.end() || (key.a[0] == key.a[2] && key.a[1] == key.a[3]))
								continue;
							for (const auto& rys : other->second)
								if (std::fabs(ys[0] - rys[1]) <= 0.3 && std::fabs(ys[1] - rys[0]) <= 0.3)
								{
									++pairedEdges; // seen from both sides: halved below
									if (boundarySite[entry] >= 0)
										++pairedBySite[static_cast<std::size_t>(boundarySite[entry])];
									break;
								}
						}
						row.open += pairedEdges / 2;
						for (std::size_t i = 0; i < pairedBySite.size(); ++i)
						{
							row.dd.open += pairedBySite[i];
							perSite[i].open += pairedBySite[i] / 2;
						}
						row.dd.open /= 2;
						std::vector<double> parts;
						components(dsu, areas, parts);
						row.comps = parts.size();
						{
							std::set<std::size_t> roots;
							for (const std::size_t at : stairPolys)
								roots.insert(dsuStair.find(at));
							row.stairTops = roots.size();
						}
						row.island = outsideLargest(parts);
						// reach: what joins the zone's largest component (its ground), with the doors open and with every door a wall
						const std::size_t ground = largestRoot(dsu, areas), groundShut = largestRoot(dsuShut, areas);
						// a component lying mostly on doodad footprints (never the ground's) is the doodad's: its count and area
						{
							std::unordered_map<std::size_t, std::array<double, 2>> byRoot; // area, area on a site
							std::unordered_map<std::size_t, int> rootSite;
							for (std::size_t i = 0; i < areas.size() && !sites.empty(); ++i)
								if (areas[i] > 0)
								{
									auto& part = byRoot[dsu.find(i)];
									part[0] += areas[i];
									if (zoneSite[i] >= 0)
									{
										part[1] += areas[i];
										rootSite.emplace(dsu.find(i), zoneSite[i]);
									}
								}
							for (const auto& [root, part] : byRoot)
								if (root != ground && part[1] * 2 > part[0])
									tally(rootSite[root], [&](Tally& t) { ++t.comps; t.island += part[0]; });
						}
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
				ourChain.straight([&](std::size_t cls, int site)
				{
					++row.straight;
					++row.straightBy[cls];
					if (site >= 0)
					{
						++row.dd.straight;
						++row.dd.straightBy[cls];
						++perSite[static_cast<std::size_t>(site)].straight;
						++perSite[static_cast<std::size_t>(site)].straightBy[cls];
					}
				});
				shipChain.straight([&](std::size_t cls, int) { ++row.shipStraight; ++row.shipStraightBy[cls]; });
				// the columns are the rest: what lies off the doodad footprints (the dd_ columns hold the part on them)
				const Tally dd = row.dd;
				row.slivers -= dd.slivers;
				row.straight -= dd.straight;
				for (std::size_t k = 0; k < 3; ++k)
				{
					row.sliverBy[k] -= dd.sliverBy[k];
					row.straightBy[k] -= dd.straightBy[k];
				}
				row.foldPairs -= dd.foldPairs;
				row.foldArea -= dd.foldArea;
				row.open -= dd.open;
				row.tileOpen -= dd.tileOpen;
				row.steps -= dd.steps;
				row.links -= dd.links;
				row.comps -= dd.comps;
				row.island -= dd.island;
				row.cut -= dd.cut;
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
				dd.print();
				std::printf("\t%zu\t%zu\t%zu\t%zu\t%.3f\t%zu\t%.1f\t%zu\t%zu\n", row.straightPoly, row.shipStraightPoly, row.oneWay, row.foldInt, row.foldIntArea, row.stairTops, row.stairArea, row.stairUnlabelled, row.heightGap);
				// D: one row per doodad placement that holds any of the counts (the report names them)
				for (std::size_t i = 0; i < perSite.size() && (row.state == "ok" || row.state == "noship"); ++i)
					if (perSite[i].any())
					{
						std::printf("D\t%d\t%d\t%s\t%s\t%.0f\t%.0f", x, z, sites[i].source.c_str(), sites[i].name.c_str(), sites[i].x, sites[i].z);
						perSite[i].print();
						std::printf("\n");
					}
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
