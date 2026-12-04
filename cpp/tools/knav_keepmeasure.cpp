// knav_keepmeasure (dev tool, kenshi-k16.7.474): what a branch's tree adds to (and takes from) a baseline tree, zone by zone, and how much of the
// added area lies on the shipped navtiles. A measure only; no bake rule reads it.
//   knav_keepmeasure MINE_TREE BASE_TREE [X0 Z0 X1 Z1]
// Zone files that are byte-identical are skipped. For the others, the live polygons of MINE not matched by an identical polygon of BASE are sampled
// (a lattice of at most 2 u inside each); a sample is ADDED when no BASE polygon lies under it within 4 u in height, and ONSHIP when a shipped face
// (the zone's world mesh or an interior's) lies under an added sample within 4 u. The same the other way round gives REMOVED.
// Output (tab separated):  Z x z added removed added_on_ship added_top   (u2)
//                          C x z area on_ship ymin ymax x0 z0 x1 z1 top_share nearest_placement px pz   (one line per connected added cluster over 100 u2)
#include "knav/native.hpp"
#include "knav/navmesh.hpp"
#include "knav_mesh_scan.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/navhash_source.hpp"
#include "kworld/zones.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "tool_args.hpp"

using namespace knav::scan;

namespace
{
constexpr double kDy = 4.0;

struct Live
{
	Poly poly;
	bool top = false;
};

struct Index
{
	std::vector<Live> polys;
	std::map<std::pair<int, int>, std::vector<std::size_t>> grid;
	void build()
	{
		for (std::size_t i = 0; i < polys.size(); ++i)
			for (int gz = cell(polys[i].poly.z0); gz <= cell(polys[i].poly.z1); ++gz)
				for (int gx = cell(polys[i].poly.x0); gx <= cell(polys[i].poly.x1); ++gx)
					grid[{ gx, gz }].push_back(i);
	}
	static int cell(double v) { return static_cast<int>(std::floor(v / 16.0)); }
};

bool inside(const std::vector<P2>& ring, double x, double z)
{
	for (std::size_t i = 0; i < ring.size(); ++i)
	{
		const P2& a = ring[i];
		const P2& b = ring[(i + 1) % ring.size()];
		if ((b[0] - a[0]) * (z - a[1]) - (b[1] - a[1]) * (x - a[0]) < -1e-9)
			return false;
	}
	return true;
}

std::uint64_t keyOf(const Poly& p)
{
	std::vector<std::array<long long, 3>> v;
	for (std::size_t i = 0; i < p.xz.size(); ++i)
		v.push_back({ std::llround(p.xz[i][0] * 64), std::llround(p.ys[i] * 16), std::llround(p.xz[i][1] * 64) });
	std::sort(v.begin(), v.end());
	std::uint64_t h = 1469598103934665603ull;
	for (const auto& c : v)
		for (long long n : c)
		{
			h ^= static_cast<std::uint64_t>(n);
			h *= 1099511628211ull;
		}
	return h;
}

Index loadLive(const std::string& file)
{
	Index out;
	const knav::NavMesh mesh = knav::NavMesh::load(file);
	const dtNavMesh& nav = mesh.detour();
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = nav.getTileAt(baked.x, baked.z, 0);
		if (!tile)
			continue;
		std::vector<Poly> shape = polysOfTile(tile);
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& poly = tile->polys[p];
			if (poly.flags == 0 || poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION || shape[static_cast<std::size_t>(p)].xz.size() < 3)
				continue;
			out.polys.push_back({ std::move(shape[static_cast<std::size_t>(p)]), (poly.flags & knav::kTopFlag) != 0 && !(poly.flags & knav::kInteriorFlag) });
		}
	}
	out.build();
	return out;
}

// the shipped faces of a zone: fan from the first corner for the height
struct Ship
{
	std::vector<knav::native::Mesh> meshes;
	std::map<std::pair<int, int>, std::vector<std::pair<std::size_t, std::size_t>>> grid;
	void build()
	{
		for (std::size_t m = 0; m < meshes.size(); ++m)
			for (std::size_t f = 0; f < meshes[m].faces.size(); ++f)
			{
				const knav::native::Face& face = meshes[m].faces[f];
				double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const auto& v = meshes[m].vertices[meshes[m].edges[face.startEdge + k].a];
					x0 = std::min(x0, v[0]); x1 = std::max(x1, v[0]); z0 = std::min(z0, v[2]); z1 = std::max(z1, v[2]);
				}
				for (int gz = Index::cell(z0); gz <= Index::cell(z1); ++gz)
					for (int gx = Index::cell(x0); gx <= Index::cell(x1); ++gx)
						grid[{ gx, gz }].push_back({ m, f });
			}
	}
	bool under(double x, double z, double y) const
	{
		const auto it = grid.find({ Index::cell(x), Index::cell(z) });
		if (it == grid.end())
			return false;
		for (const auto& [m, f] : it->second)
		{
			const knav::native::Mesh& mesh = meshes[m];
			const knav::native::Face& face = mesh.faces[f];
			const auto at = [&](std::uint32_t k) -> const std::array<double, 3>& { return mesh.vertices[mesh.edges[face.startEdge + k].a]; };
			for (std::uint32_t k = 1; k + 1 < face.numEdges; ++k)
			{
				const auto &a = at(0), &b = at(k), &c = at(k + 1);
				const double det = (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
				if (std::abs(det) < 1e-12)
					continue;
				const double u = ((x - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (z - a[2])) / det;
				const double v = ((b[0] - a[0]) * (z - a[2]) - (x - a[0]) * (b[2] - a[2])) / det;
				if (u < -1e-9 || v < -1e-9 || u + v > 1 + 1e-9)
					continue;
				if (std::abs(a[1] + u * (b[1] - a[1]) + v * (c[1] - a[1]) - y) <= kDy)
					return true;
			}
		}
		return false;
	}
};

struct Sample { double x, z, y, w; bool top; bool ship; };

// samples of every polygon of `a` that `b` has no identical polygon for, those with nothing of `b` under them (within kDy)
std::vector<Sample> differ(const Index& a, const Index& b, const Ship* ship)
{
	std::set<std::uint64_t> have;
	for (const Live& l : b.polys)
		have.insert(keyOf(l.poly));
	std::vector<Sample> out;
	for (const Live& l : a.polys)
	{
		if (have.count(keyOf(l.poly)))
			continue;
		const Poly& p = l.poly;
		double twice = 0;
		for (std::size_t j = 0; j < p.xz.size(); ++j)
			twice += p.xz[j][0] * p.xz[(j + 1) % p.xz.size()][1] - p.xz[(j + 1) % p.xz.size()][0] * p.xz[j][1];
		const double area = std::abs(twice) * 0.5;
		if (area < 1e-6)
			continue;
		const double step = std::clamp(std::sqrt(area) / 4.0, 0.25, 2.0);
		for (double z = std::ceil(p.z0 / step) * step + step * 0.5; z < p.z1; z += step)
		{
			double lo = 1e30, hi = -1e30;
			for (std::size_t i = 0; i < p.xz.size(); ++i)
			{
				const P2& s = p.xz[i];
				const P2& e = p.xz[(i + 1) % p.xz.size()];
				if ((s[1] <= z) == (e[1] <= z))
					continue;
				const double x = s[0] + (z - s[1]) * (e[0] - s[0]) / (e[1] - s[1]);
				lo = std::min(lo, x);
				hi = std::max(hi, x);
			}
			for (double x = std::ceil(lo / step) * step + step * 0.5; x < hi; x += step)
			{
				const double y = heightAt(p, { x, z });
				bool covered = false;
				const auto it = b.grid.find({ Index::cell(x), Index::cell(z) });
				if (it != b.grid.end())
					for (std::size_t k : it->second)
					{
						const Poly& q = b.polys[k].poly;
						if (x < q.x0 || x > q.x1 || z < q.z0 || z > q.z1 || !inside(q.xz, x, z))
							continue;
						if (std::abs(heightAt(q, { x, z }) - y) <= kDy)
						{
							covered = true;
							break;
						}
					}
				if (!covered)
					out.push_back({ x, z, y, step * step, l.top, ship != nullptr && ship->under(x, z, y) });
			}
		}
	}
	return out;
}
}

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_keepmeasure MINE_TREE BASE_TREE [X0 Z0 X1 Z1]");
	if (argc < 3)
	{
		std::cerr << "usage: knav_keepmeasure MINE_TREE BASE_TREE [X0 Z0 X1 Z1]\n";
		return 2;
	}
	const int range[4] = { argc >= 7 ? std::atoi(argv[3]) : 0, argc >= 7 ? std::atoi(argv[4]) : 0, argc >= 7 ? std::atoi(argv[5]) : 63, argc >= 7 ? std::atoi(argv[6]) : 63 };
	try
	{
		const auto zones = [](const std::string& tree)
		{
			std::map<std::pair<int, int>, std::string> files;
			for (const auto& entry : std::filesystem::directory_iterator(tree))
			{
				const std::string name = entry.path().filename().string();
				int x = 0, z = 0;
				if (name.rfind("zone_", 0) == 0 && name.size() > 5 && name.compare(name.size() - 5, 5, ".knav") == 0 && std::sscanf(name.c_str(), "zone_%d_%d_", &x, &z) == 2)
					files[{ x, z }] = entry.path().string();
			}
			return files;
		};
		const auto mine = zones(argv[1]);
		const auto base = zones(argv[2]);
		const std::string dataDir = KENSHI_DATA;
		const std::string navtiles = knav::native::navtilesDir(dataDir);
		kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		kworld::AreaGatherer gatherer(dataDir, terrain);
		const auto slurp = [](const std::string& path) { std::ifstream in(path, std::ios::binary); return std::string(std::istreambuf_iterator<char>(in), {}); };
		for (const auto& [cell, file] : mine)
		{
			const auto [x, z] = cell;
			if (x < range[0] || x > range[2] || z < range[1] || z > range[3])
				continue;
			const auto other = base.find(cell);
			if (other == base.end() || slurp(file) == slurp(other->second))
				continue;
			const Index a = loadLive(file), b = loadLive(other->second);
			Ship ship;
			try { ship.meshes = knav::native::loadTile(navtiles, x, z); } catch (const std::exception&) {}
			ship.build();
			const std::vector<Sample> added = differ(a, b, &ship), removed = differ(b, a, nullptr);
			double addU = 0, remU = 0, onShip = 0, topU = 0;
			for (const Sample& s : added) { addU += s.w; onShip += s.ship ? s.w : 0; topU += s.top ? s.w : 0; }
			for (const Sample& s : removed) remU += s.w;
			std::printf("Z\t%d\t%d\t%.0f\t%.0f\t%.0f\t%.0f\n", x, z, addU, remU, onShip, topU);
			// clusters: 8 u cells, a neighbour within one cell in xz and one 6 u bucket in height
			std::unordered_map<std::uint64_t, std::vector<std::size_t>> cells;
			const auto cellKey = [](long long cx, long long cz, long long cy) { return (static_cast<std::uint64_t>(cx + 100000) << 40) ^ (static_cast<std::uint64_t>(cz + 100000) << 16) ^ static_cast<std::uint64_t>(cy + 1000); };
			for (std::size_t i = 0; i < added.size(); ++i)
				cells[cellKey(std::llround(std::floor(added[i].x / 8)), std::llround(std::floor(added[i].z / 8)), std::llround(std::floor(added[i].y / 6)))].push_back(i);
			std::vector<std::size_t> parent(added.size());
			std::iota(parent.begin(), parent.end(), 0);
			const auto find = [&](std::size_t i) { while (parent[i] != i) i = parent[i] = parent[parent[i]]; return i; };
			for (std::size_t i = 0; i < added.size(); ++i)
			{
				const long long cx = std::llround(std::floor(added[i].x / 8)), cz = std::llround(std::floor(added[i].z / 8)), cy = std::llround(std::floor(added[i].y / 6));
				for (int dx = -1; dx <= 1; ++dx)
					for (int dz = -1; dz <= 1; ++dz)
						for (int dy = -1; dy <= 1; ++dy)
						{
							const auto it = cells.find(cellKey(cx + dx, cz + dz, cy + dy));
							if (it != cells.end())
								for (std::size_t j : it->second)
									if (std::abs(added[j].y - added[i].y) <= 8 && find(i) != find(j))
										parent[find(i)] = find(j);
						}
			}
			struct Cluster { double area = 0, ship = 0, top = 0, y0 = 1e30, y1 = -1e30, x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30; };
			std::map<std::size_t, Cluster> clusters;
			for (std::size_t i = 0; i < added.size(); ++i)
			{
				Cluster& c = clusters[find(i)];
				c.area += added[i].w; c.ship += added[i].ship ? added[i].w : 0; c.top += added[i].top ? added[i].w : 0;
				c.y0 = std::min(c.y0, added[i].y); c.y1 = std::max(c.y1, added[i].y);
				c.x0 = std::min(c.x0, added[i].x); c.x1 = std::max(c.x1, added[i].x);
				c.z0 = std::min(c.z0, added[i].z); c.z1 = std::max(c.z1, added[i].z);
			}
			std::vector<kworld::NavPlaced> placed;
			bool loaded = false;
			for (const auto& [root, c] : clusters)
			{
				if (c.area < 100)
					continue;
				if (!loaded)
				{
					loaded = true;
					try { if (kworld::navZoneFileExists(dataDir, { x, z })) placed = kworld::loadNavZone(dataDir, { x, z }, gatherer.sources().gameData); } catch (const std::exception&) {}
				}
				const kworld::NavPlaced* near = nullptr;
				double best = 1e30;
				for (const kworld::NavPlaced& p : placed)
				{
					const double dx = std::clamp<double>(p.placed.x, c.x0, c.x1) - p.placed.x, dz = std::clamp<double>(p.placed.z, c.z0, c.z1) - p.placed.z;
					const double d = std::hypot(dx, dz);
					if (d < best) { best = d; near = &p; }
				}
				std::printf("C\t%d\t%d\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.2f\t%s\t%.0f\t%.0f\n", x, z, c.area, c.ship, c.y0, c.y1, c.x0, c.z0, c.x1, c.z1, c.top / c.area,
					near ? near->buildingID.c_str() : "-", near ? near->placed.x : 0.0, near ? near->placed.z : 0.0);
			}
			std::fflush(stdout);
		}
	} catch (const std::exception& e) {
		std::cerr << "knav_keepmeasure: " << e.what() << "\n";
		return 1;
	}
	return 0;
}
