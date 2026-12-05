// knav_pinch: the exe's per-portal clearance rule (kinspect rwh400) over the faces near a point, on the shipped tile or on one of
// our .knav zone files, side by side in one format.
//   knav_pinch (--native --zone I J | --mesh FILE) X Z Y0 Y1 [--near U] [--far U] [--radius R] [--minseg L]
// --zone I J: the tile (and its eight neighbours) to read; --minseg L: ignore obstacle segments shorter than L u (an experiment: does a stub decide it?).
// Also prints the obstacle segments within --near and the faces under or within 3 u of the point.
// Lists every portal edge of the faces within --near u (default 10) of (X, Z) and a height in [Y0, Y1]: its end points and its best
// point (the point along the edge farthest, in 3-D, from every obstacle segment: an edge with no neighbour and no streaming link, an
// edge flagged 0x20, or an edge whose neighbour is a closed door) with the clearance there. Then the widest chain of portals from the
// door face (the nearest face of data 4, else the nearest face) out to any face --far u (default 30) away: its bottleneck clearance,
// and the same with the last hop into the goal exempt. Geometry only; the tool never plans a route.
#include "knav/native.hpp"
#include "knav/navmesh.hpp"
#include "tool_args.hpp"

#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <map>
#include <queue>
#include <string>
#include <vector>

namespace {

using V3 = std::array<double, 3>;

struct PEdge
{
	V3 a, b;
	int to = -1; // neighbour face, -1 none
	bool linked = false; // a streaming link: neither wall nor local portal
	bool flag20 = false;
};

struct PFace
{
	std::vector<PEdge> edges;
	int data = 0;
	bool interior = false;
	std::string label;
};

double segDist(const V3& p, const V3& a, const V3& b)
{
	V3 ab{ b[0] - a[0], b[1] - a[1], b[2] - a[2] };
	const double len2 = ab[0] * ab[0] + ab[1] * ab[1] + ab[2] * ab[2];
	double t = len2 > 0 ? ((p[0] - a[0]) * ab[0] + (p[1] - a[1]) * ab[1] + (p[2] - a[2]) * ab[2]) / len2 : 0.0;
	t = std::clamp(t, 0.0, 1.0);
	const double dx = a[0] + ab[0] * t - p[0], dy = a[1] + ab[1] * t - p[1], dz = a[2] + ab[2] * t - p[2];
	return std::sqrt(dx * dx + dy * dy + dz * dz);
}

std::vector<PFace> faces;

bool obstacle(const PEdge& e)
{
	if (e.linked)
		return false;
	return e.to < 0 || e.flag20 || faces[static_cast<std::size_t>(e.to)].data == 5;
}

} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "knav_pinch (--native | --mesh FILE) X Z Y0 Y1 [--near U] [--far U] [--radius R] [--minseg L]", { "--native", "--mesh", "--near", "--far", "--radius", "--zone", "--minseg" });
	try
	{
		bool native = false;
		std::string meshFile;
		double near = 10, far = 30, radius = 4, minSeg = 0;
		int zi = 0, zj = 0;
		std::vector<double> pos;
		for (int a = 1; a < argc; ++a)
		{
			const std::string arg = argv[a];
			if (arg == "--native") native = true;
			else if (arg == "--mesh" && a + 1 < argc) meshFile = argv[++a];
			else if (arg == "--near" && a + 1 < argc) near = std::atof(argv[++a]);
			else if (arg == "--far" && a + 1 < argc) far = std::atof(argv[++a]);
			else if (arg == "--radius" && a + 1 < argc) radius = std::atof(argv[++a]);
			else if (arg == "--minseg" && a + 1 < argc) minSeg = std::atof(argv[++a]);
			else if (arg == "--zone" && a + 2 < argc) { zi = std::atoi(argv[a + 1]); zj = std::atoi(argv[a + 2]); a += 2; }
			else pos.push_back(std::atof(argv[a]));
		}
		if (pos.size() != 4 || (!native && meshFile.empty()))
		{
			std::cerr << "usage: knav_pinch (--native --zone I J | --mesh FILE) X Z Y0 Y1 [--near U] [--far U] [--radius R]\n";
			return 2;
		}
		const double X = pos[0], Z = pos[1], Y0 = pos[2], Y1 = pos[3];

		if (native)
		{
			const std::string dir = knav::native::navtilesDir(KENSHI_DATA);
			for (int dj = -1; dj <= 1; ++dj)
				for (int di = -1; di <= 1; ++di)
				{
					std::vector<knav::native::Mesh> meshes;
					try { meshes = knav::native::loadTile(dir, zi + di, zj + dj); } catch (const std::exception&) { continue; }
					for (const knav::native::Mesh& m : meshes)
					{
						const std::size_t base = faces.size();
						std::map<int, int> dummy;
						for (const knav::native::Face& f : m.faces)
						{
							PFace pf;
							pf.data = f.data;
							pf.interior = m.interior();
							pf.label = (m.interior() ? "int " + m.info : std::string("world")) + " tile " + std::to_string(zi + di) + "," + std::to_string(zj + dj);
							for (std::uint32_t e = f.startEdge; e < f.startEdge + f.numEdges; ++e)
							{
								const knav::native::Edge& ed = m.edges[e];
								PEdge pe;
								pe.a = m.vertices[ed.a];
								pe.b = m.vertices[ed.b];
								pe.to = ed.oppositeFace >= 0 ? static_cast<int>(base) + ed.oppositeFace : -1;
								pe.linked = ed.linked && ed.oppositeFace < 0;
								pe.flag20 = (ed.flags & 0x20) != 0;
								pf.edges.push_back(pe);
							}
							faces.push_back(std::move(pf));
						}
					}
				}
		} else {
			const knav::NavMesh mesh = knav::NavMesh::load(meshFile);
			const dtNavMesh& nav = mesh.detour();
			std::map<dtPolyRef, int> index;
			for (int t = 0; t < nav.getMaxTiles(); ++t)
			{
				const dtMeshTile* tile = nav.getTile(t);
				if (tile == nullptr || tile->header == nullptr) continue;
				const dtPolyRef base = nav.getPolyRefBase(tile);
				for (int p = 0; p < tile->header->polyCount; ++p)
					if (tile->polys[p].getType() == DT_POLYTYPE_GROUND)
					{
						index[base | static_cast<dtPolyRef>(p)] = static_cast<int>(faces.size());
						faces.emplace_back();
					}
			}
			for (int t = 0; t < nav.getMaxTiles(); ++t)
			{
				const dtMeshTile* tile = nav.getTile(t);
				if (tile == nullptr || tile->header == nullptr) continue;
				const dtPolyRef base = nav.getPolyRefBase(tile);
				for (int p = 0; p < tile->header->polyCount; ++p)
				{
					const dtPoly& poly = tile->polys[p];
					if (poly.getType() != DT_POLYTYPE_GROUND) continue;
					PFace& pf = faces[static_cast<std::size_t>(index[base | static_cast<dtPolyRef>(p)])];
					pf.data = poly.getArea();
					pf.label = "zone tile " + std::to_string(tile->header->x) + "," + std::to_string(tile->header->y);
					for (int e = 0; e < poly.vertCount; ++e)
					{
						PEdge pe;
						const float* a = &tile->verts[poly.verts[e] * 3];
						const float* b = &tile->verts[poly.verts[(e + 1) % poly.vertCount] * 3];
						pe.a = { a[0], a[1], a[2] };
						pe.b = { b[0], b[1], b[2] };
						for (unsigned k = poly.firstLink; k != DT_NULL_LINK; k = tile->links[k].next)
							if (tile->links[k].edge == e && index.count(tile->links[k].ref))
							{
								// several links on one edge (a split portal): the first stands for the edge; the part it covers is whole at our tiling
								if (pe.to < 0) pe.to = index[tile->links[k].ref];
							}
						pf.edges.push_back(pe);
					}
				}
			}
		}

		const auto centre = [](const PFace& f) { V3 c{ 0, 0, 0 }; for (const PEdge& e : f.edges) for (int k = 0; k < 3; ++k) c[k] += e.a[k] / static_cast<double>(f.edges.size()); return c; };
		const auto inBox = [&](const PFace& f, double d)
		{
			bool y = false, inside = false;
			double edgeDist = 1e9;
			for (const PEdge& e : f.edges)
			{
				y = y || (e.a[1] >= Y0 && e.a[1] <= Y1);
				if (((e.a[2] > Z) != (e.b[2] > Z)) && (X < (e.b[0] - e.a[0]) * (Z - e.a[2]) / (e.b[2] - e.a[2]) + e.a[0])) inside = !inside;
				edgeDist = std::min(edgeDist, segDist({ X, 0, Z }, { e.a[0], 0, e.a[2] }, { e.b[0], 0, e.b[2] }));
			}
			return y && (inside || edgeDist <= d);
		};
		// obstacle segments: all within 40 u of the point
		std::vector<std::pair<V3, V3>> segs;
		for (const PFace& f : faces)
			for (const PEdge& e : f.edges)
				if (obstacle(e) && std::hypot(e.a[0] - X, e.a[2] - Z) < 50 && std::hypot(std::hypot(e.b[0] - e.a[0], e.b[1] - e.a[1]), e.b[2] - e.a[2]) >= minSeg)
					segs.push_back({ e.a, e.b });
		std::cout << faces.size() << " faces loaded, " << segs.size() << " obstacle segments within 50 u\n";

		for (const auto& sg : segs)
			if (segDist({ X, (sg.first[1] + sg.second[1]) / 2, Z }, sg.first, sg.second) <= near && sg.first[1] >= Y0 && sg.first[1] <= Y1)
				std::cout << "obstacle (" << sg.first[0] << "," << sg.first[1] << "," << sg.first[2] << ")-(" << sg.second[0] << "," << sg.second[1] << "," << sg.second[2] << ")\n";
		const auto bestPoint = [&](const PEdge& e, V3& at)
		{
			const double len = std::sqrt(std::pow(e.b[0] - e.a[0], 2) + std::pow(e.b[1] - e.a[1], 2) + std::pow(e.b[2] - e.a[2], 2));
			const int n = std::max(1, static_cast<int>(len / 0.05));
			double best = -1;
			for (int s = 0; s <= n; ++s)
			{
				const double t = static_cast<double>(s) / n;
				const V3 p{ e.a[0] + (e.b[0] - e.a[0]) * t, e.a[1] + (e.b[1] - e.a[1]) * t, e.a[2] + (e.b[2] - e.a[2]) * t };
				double d = 1e9;
				for (const auto& sg : segs) d = std::min(d, segDist(p, sg.first, sg.second));
				if (d > best) { best = d; at = p; }
			}
			return best;
		};

		// the faces under or within 3 u (xz) of the point itself
		for (std::size_t i = 0; i < faces.size(); ++i)
		{
			if (!inBox(faces[i], near)) continue;
			bool inside = false;
			double edgeDist = 1e9;
			for (const PEdge& e : faces[i].edges)
			{
				if (((e.a[2] > Z) != (e.b[2] > Z)) && (X < (e.b[0] - e.a[0]) * (Z - e.a[2]) / (e.b[2] - e.a[2]) + e.a[0])) inside = !inside;
				const V3 p{ X, e.a[1], Z }, a2{ e.a[0], e.a[1], e.a[2] }, b2{ e.b[0], e.a[1], e.b[2] };
				edgeDist = std::min(edgeDist, segDist(p, a2, b2));
			}
			if (inside || edgeDist < 3) std::cout << "point " << (inside ? "INSIDE" : "near (" + std::to_string(edgeDist) + " u)") << " face " << i << " data " << faces[i].data << "\n";
		}
		// door face: nearest data-4 face to the point, else nearest face
		int door = -1;
		double dd = 1e9;
		for (std::size_t i = 0; i < faces.size(); ++i)
		{
			if (!inBox(faces[i], 6)) continue;
			const V3 c = centre(faces[i]);
			const double d = std::hypot(c[0] - X, c[2] - Z) + (faces[i].data == 4 ? 0 : 3);
			if (d < dd) { dd = d; door = static_cast<int>(i); }
		}
		std::cout << "door face: " << door << (door >= 0 ? " data " + std::to_string(faces[static_cast<std::size_t>(door)].data) + " " + faces[static_cast<std::size_t>(door)].label : "") << "\n";

		// portal clearances for every portal edge of faces near
		std::map<std::pair<int, int>, double> clear; // (face, edge index) -> best-point clearance
		for (std::size_t i = 0; i < faces.size(); ++i)
		{
			if (!inBox(faces[i], near)) continue;
			const V3 c = centre(faces[i]);
			std::cout << "face " << i << " data " << faces[i].data << " " << faces[i].label << " centre (" << c[0] << "," << c[1] << "," << c[2] << ")\n";
			for (std::size_t k = 0; k < faces[i].edges.size(); ++k)
			{
				const PEdge& e = faces[i].edges[k];
				std::cout << "   edge " << k << " (" << e.a[0] << "," << e.a[1] << "," << e.a[2] << ")-(" << e.b[0] << "," << e.b[1] << "," << e.b[2] << ") ";
				if (obstacle(e)) { std::cout << (e.to < 0 ? "WALL" : e.flag20 ? "FLAG20" : "CLOSEDDOOR-NB") << "\n"; continue; }
				if (e.linked) { std::cout << "LINK(streaming)\n"; continue; }
				V3 at{};
				const double c2 = bestPoint(e, at);
				clear[{ static_cast<int>(i), static_cast<int>(k) }] = c2;
				std::cout << "portal -> face " << e.to << " len " << std::hypot(e.b[0] - e.a[0], e.b[2] - e.a[2]) << " best (" << at[0] << "," << at[2] << ") clearance " << c2 << "\n";
			}
		}

		// widest chain from the door face out to a face >= far u away, over every face (clearances computed on demand)
		for (int exempt = 0; exempt < 2; ++exempt)
		{
			std::vector<double> width(faces.size(), -1);
			std::vector<int> from(faces.size(), -1), via(faces.size(), -1);
			std::priority_queue<std::pair<double, int>> q;
			if (door < 0) break;
			width[static_cast<std::size_t>(door)] = 1e9;
			q.push({ 1e9, door });
			int hit = -1;
			while (!q.empty())
			{
				auto [w, f] = q.top();
				q.pop();
				if (w < width[static_cast<std::size_t>(f)]) continue;
				const V3 c = centre(faces[static_cast<std::size_t>(f)]);
				(void)c; bool farV = false; for (const PEdge& fe : faces[static_cast<std::size_t>(f)].edges) farV = farV || std::hypot(fe.a[0] - X, fe.a[2] - Z) >= far; if (farV) { hit = f; break; }
				for (std::size_t k = 0; k < faces[static_cast<std::size_t>(f)].edges.size(); ++k)
				{
					const PEdge& e = faces[static_cast<std::size_t>(f)].edges[k];
					if (e.to < 0 || obstacle(e)) continue;
					double cl;
					auto it = clear.find({ f, static_cast<int>(k) });
					if (it != clear.end()) cl = it->second;
					else { V3 at{}; cl = bestPoint(e, at); clear[{ f, static_cast<int>(k) }] = cl; }
					// exempt: the hop out of the door face (the walker's goal sits in it) is not tested
					if (exempt && f == door) cl = 1e9;
					const double nw = std::min(w, cl);
					if (nw > width[static_cast<std::size_t>(e.to)]) { width[static_cast<std::size_t>(e.to)] = nw; from[static_cast<std::size_t>(e.to)] = f; via[static_cast<std::size_t>(e.to)] = static_cast<int>(k); q.push({ nw, e.to }); }
				}
			}
			std::cout << "widest chain door -> >=" << far << " u away" << (exempt ? " (hop out of the door face exempt)" : "") << ": ";
			if (hit < 0) { std::cout << "none\n"; continue; }
			std::cout << "bottleneck clearance " << width[static_cast<std::size_t>(hit)] << " (radius " << radius << (width[static_cast<std::size_t>(hit)] >= radius ? " PASSES" : " FAILS") << ")\n";
			for (int f = hit; from[static_cast<std::size_t>(f)] >= 0; f = from[static_cast<std::size_t>(f)])
			{
				const int pf = from[static_cast<std::size_t>(f)], k = via[static_cast<std::size_t>(f)];
				const double cl = clear.count({ pf, k }) ? clear[{ pf, k }] : -1;
				const PEdge& e = faces[static_cast<std::size_t>(pf)].edges[static_cast<std::size_t>(k)];
				std::cout << "   " << pf << "." << k << " -> " << f << "  clearance " << cl << " edge (" << e.a[0] << "," << e.a[2] << ")-(" << e.b[0] << "," << e.b[2] << ")\n";
			}
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_pinch: " << e.what() << "\n";
		return 1;
	}
}
