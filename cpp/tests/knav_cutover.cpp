// The navmesh cutover (kenshi-k16.7.189): a zone's tiles from knav::ground + knav::surfgen (knav::bakeZone), no Recast, no shipped tile.
// Zone 46,16 (Heft, 12 x tops) and the Hub's zone: every building is generated or reported, the tiles over the polygon cap are listed, the tiles
// exist, the bake is the same twice, and the wall time of a cold bake is printed.

#include "clipper2/clipper.h"
#include "knav/surfgen.hpp"
#include "knav/area.hpp"
#include "knav/ground.hpp"
#include "knav/native.hpp"
#include "knav/native_tiles.hpp"
#include "knav/navmesh.hpp"
#include "knav/seeds.hpp"
#include "knav/zone_gen.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/navhash_source.hpp"

#include <DetourNavMesh.h>
#include "test_util.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <iomanip>
#include <iostream>
#include <set>

namespace
{

void useNodeCensus(const std::string& dataDir, const kworld::Heightmap& terrain, const char* name, kworld::ZoneCell cell, std::vector<knav::BakedTile> tiles);

// zones whose shipped mesh, through nativeTiles, still has one-face fold pairs: asserted in main after every zone has printed
std::vector<std::string> floorFailures;

// Final-mesh fold check (kenshi-k16.7.207, user 2026-11-25 "the final mesh should never fold in on itself"): two polygons of one tile that lie over each other in
// xz (shared area above `eps`) at heights within the climb are a fold. Counts the pairs and the worst overlap. Polygons are convex (Detour), so the overlap is a
// Sutherland-Hodgman clip.
struct FoldCensus
{
	std::size_t pairs = 0;
	double worst = 0.0;
	std::string where;
	// by source, told by provenance (the polygon's source face is an object top or ground): ground/ground, ground/top, top/top
	std::array<std::size_t, 3> byClass{};
	std::array<double, 3> worstByClass{};
	std::array<std::string, 3> whereByClass;
	std::array<std::array<double, 2>, 3> atByClass{};
	std::size_t over025 = 0, over1 = 0; // pairs above 0.25 u^2 (16 cells of the 1/8 u grid: above the quantization noise) and above 1 u^2
	std::size_t sameFace = 0; // pairs whose two polygons come from one welded face
	std::array<std::string, 3> shapeByClass; // the worst pair's two polygons, vertices (x,y,z)
	// R2 (kenshi-k16.7.266, review 264): the same pairs by source, told by the faces nativeTiles was given: two polygons of one face / two faces that do not
	// overlap there (made by the conversion) / two faces that do / no source known. Counts and u^2. Layers (overlaps more than 0.3 u apart at the centre) are not folds.
	std::array<std::size_t, 4> bySource{};
	std::array<double, 4> areaBySource{};
	std::size_t dumped = 0;
	// R3: pairs whose overlap has more than eps u2 within 0.3 u of height (a real fold; a steep face crossing a floor is a thin strip), by class / by source / by border band
	std::array<std::size_t, 3> coinByClass{};
	std::array<std::size_t, 4> coinBySource{};
	std::array<std::array<std::size_t, 4>, 4> coinByBorder{};
	std::array<double, 3> coinWorst{};
	std::array<std::string, 3> coinWhere;
	std::size_t layered = 0;
	double layeredArea = 0.0;
	// R3 (kenshi-k16.7.229): the final pairs by the overlap centre's distance to its tile's border: within 0.25 u (the tile clip and its quantization) / 0.25..2 u /
	// 2..8 u / farther (the conversion or the weld inside a tile); indexed [source][band]
	std::array<std::array<std::size_t, 4>, 4> byBorder{};
	// every fold pair left (kenshi-k16.7.307): tile, the two polygons, the overlap's centre and area
	struct Left
	{
		int tx, tz;
		std::size_t a, b;
		std::array<double, 2> at;
		double area;
	};
	std::vector<Left> left;
};

// face pairs (low, high) whose outlines overlap at the same height (FaceFolds::list)
using FacePairs = std::set<std::pair<std::size_t, std::size_t>>;

double clippedArea(const std::vector<std::array<double, 2>>& subject, const std::vector<std::array<double, 2>>& clip, std::array<double, 2>& centre)
{
	std::vector<std::array<double, 2>> out = subject;
	for (std::size_t i = 0; i < clip.size() && !out.empty(); ++i)
	{
		const auto& a = clip[i];
		const auto& b = clip[(i + 1) % clip.size()];
		const auto side = [&](const std::array<double, 2>& p) { return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]); };
		std::vector<std::array<double, 2>> in;
		for (std::size_t j = 0; j < out.size(); ++j)
		{
			const auto& p = out[j];
			const auto& q = out[(j + 1) % out.size()];
			const double sp = side(p), sq = side(q);
			if (sp >= 0)
				in.push_back(p);
			if ((sp >= 0) != (sq >= 0))
			{
				const double t = sp / (sp - sq);
				in.push_back({ p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t });
			}
		}
		out = std::move(in);
	}
	double area = 0.0;
	centre = { 0.0, 0.0 };
	for (const auto& p : out)
		centre = { centre[0] + p[0] / out.size(), centre[1] + p[1] / out.size() };
	for (std::size_t j = 0; j < out.size(); ++j)
		area += out[j][0] * out[(j + 1) % out.size()][1] - out[(j + 1) % out.size()][0] * out[j][1];
	return std::abs(area) * 0.5;
}

// Area of the overlap of two convex polygons (xz, with heights) where the two surfaces are within `band` of each other in y (kenshi-k16.7.229). A steep face
// rising out of a floor crosses it over a thin strip and lies above it elsewhere: the centre height says "fold", this says how much of the overlap is one.
// Each polygon is read as a fan; per fan-triangle pair the height difference is linear, so the band is two half-plane clips.
double coincidentArea(const std::vector<std::array<double, 2>>& axz, const std::vector<double>& ay, const std::vector<std::array<double, 2>>& bxz, const std::vector<double>& by, double band)
{
	double total = 0.0;
	const auto plane = [](const std::array<double, 2>* t, const double* h, double x, double z)
	{
		const double det = (t[1][0] - t[0][0]) * (t[2][1] - t[0][1]) - (t[2][0] - t[0][0]) * (t[1][1] - t[0][1]);
		if (std::abs(det) < 1e-12)
			return (h[0] + h[1] + h[2]) / 3.0;
		const double u = ((x - t[0][0]) * (t[2][1] - t[0][1]) - (t[2][0] - t[0][0]) * (z - t[0][1])) / det;
		const double v = ((t[1][0] - t[0][0]) * (z - t[0][1]) - (x - t[0][0]) * (t[1][1] - t[0][1])) / det;
		return h[0] + u * (h[1] - h[0]) + v * (h[2] - h[0]);
	};
	for (std::size_t i = 1; i + 1 < axz.size(); ++i)
		for (std::size_t j = 1; j + 1 < bxz.size(); ++j)
		{
			const std::array<double, 2> ta[3] = { axz[0], axz[i], axz[i + 1] }, tb[3] = { bxz[0], bxz[j], bxz[j + 1] };
			const double ha[3] = { ay[0], ay[i], ay[i + 1] }, hb[3] = { by[0], by[j], by[j + 1] };
			std::vector<std::array<double, 2>> out(ta, ta + 3);
			for (int k = 0; k < 3 && !out.empty(); ++k)
			{
				const auto& a = tb[k];
				const auto& b = tb[(k + 1) % 3];
				const auto side = [&](const std::array<double, 2>& p) { return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]); };
				std::vector<std::array<double, 2>> in;
				for (std::size_t m = 0; m < out.size(); ++m)
				{
					const auto& p = out[m];
					const auto& q = out[(m + 1) % out.size()];
					const double sp = side(p), sq = side(q);
					if (sp >= 0)
						in.push_back(p);
					if ((sp >= 0) != (sq >= 0))
					{
						const double t = sp / (sp - sq);
						in.push_back({ p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t });
					}
				}
				out = std::move(in);
			}
			if (out.size() < 3)
				continue;
			// d = height of A minus height of B, linear: clip by d <= band, then d >= -band
			for (const double sign : { 1.0, -1.0 })
			{
				std::vector<std::array<double, 2>> in;
				const auto d = [&](const std::array<double, 2>& p) { return band - sign * (plane(ta, ha, p[0], p[1]) - plane(tb, hb, p[0], p[1])); };
				for (std::size_t m = 0; m < out.size(); ++m)
				{
					const auto& p = out[m];
					const auto& q = out[(m + 1) % out.size()];
					const double dp = d(p), dq = d(q);
					if (dp >= 0)
						in.push_back(p);
					if ((dp >= 0) != (dq >= 0))
					{
						const double t = dp / (dp - dq);
						in.push_back({ p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t });
					}
				}
				out = std::move(in);
				if (out.size() < 3)
					break;
			}
			if (out.size() < 3)
				continue;
			double twice = 0.0;
			for (std::size_t m = 0; m < out.size(); ++m)
				twice += out[m][0] * out[(m + 1) % out.size()][1] - out[(m + 1) % out.size()][0] * out[m][1];
			total += std::abs(twice) * 0.5;
		}
	return total;
}

constexpr const char* kFoldSource[4] = { "of one face", "of two faces that do not overlap", "of two faces that overlap", "with an interior polygon" };

FoldCensus foldCensus(const knav::NavMesh& mesh, double eps, const std::map<std::pair<int, int>, std::vector<std::uint8_t>>& tops,
	const std::map<std::pair<int, int>, std::vector<std::uint32_t>>& faceOf, const FacePairs& facePairs, const knav::native::Mesh* finalMesh = nullptr)
{
	FoldCensus census;
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
		if (!tile)
			continue;
		struct Poly
		{
			std::vector<std::array<double, 2>> xz;
			std::vector<double> ys;
			int area = 0;
			double y = 0.0, x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
		};
		const auto from = faceOf.find({ baked.x, baked.z });
		const auto marks = tops.find({ baked.x, baked.z });
		const auto isTop = [&](std::size_t p) { return marks != tops.end() && p < marks->second.size() && marks->second[p] != 0; };
		std::vector<Poly> polys(static_cast<std::size_t>(tile->header->polyCount));
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& poly = tile->polys[p];
			Poly& out = polys[static_cast<std::size_t>(p)];
			out.area = poly.getArea();
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* v = &tile->verts[poly.verts[k] * 3];
				out.xz.push_back({ v[0], v[2] });
				out.ys.push_back(v[1]);
				out.y += v[1] / poly.vertCount;
				out.x0 = std::min<double>(out.x0, v[0]); out.x1 = std::max<double>(out.x1, v[0]);
				out.z0 = std::min<double>(out.z0, v[2]); out.z1 = std::max<double>(out.z1, v[2]);
			}
			double twice = 0.0;
			for (std::size_t j = 0; j < out.xz.size(); ++j)
				twice += out.xz[j][0] * out.xz[(j + 1) % out.xz.size()][1] - out.xz[(j + 1) % out.xz.size()][0] * out.xz[j][1];
			if (twice < 0)
			{
				std::reverse(out.xz.begin(), out.xz.end());
				std::reverse(out.ys.begin(), out.ys.end());
			}
		}
		for (std::size_t a = 0; a < polys.size(); ++a)
			for (std::size_t b = a + 1; b < polys.size(); ++b)
			{
				const Poly& pa = polys[a];
				const Poly& pb = polys[b];
				if (pa.x1 <= pb.x0 || pb.x1 <= pa.x0 || pa.z1 <= pb.z0 || pb.z1 <= pa.z0 || std::abs(pa.y - pb.y) > 40.0)
					continue;
				std::array<double, 2> at{};
				const double area = clippedArea(pa.xz, pb.xz, at);
				if (area <= eps)
					continue;
				// Same layer: the two surfaces within 0.3 u of each other over the overlap's centre (a bridge deck or a roof over the ground is another layer).
				const auto heightAt = [&](const Poly& poly)
				{
					for (std::size_t k = 1; k + 1 < poly.xz.size(); ++k)
					{
						const auto& p0 = poly.xz[0]; const auto& p1 = poly.xz[k]; const auto& p2 = poly.xz[k + 1];
						const double det = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (p1[1] - p0[1]);
						if (std::abs(det) < 1e-12)
							continue;
						const double u = ((at[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (at[1] - p0[1])) / det;
						const double v = ((p1[0] - p0[0]) * (at[1] - p0[1]) - (at[0] - p0[0]) * (p1[1] - p0[1])) / det;
						if (u >= -1e-6 && v >= -1e-6 && u + v <= 1 + 1e-6)
							return poly.ys[0] + u * (poly.ys[k] - poly.ys[0]) + v * (poly.ys[k + 1] - poly.ys[0]);
					}
					return poly.y;
				};
				{
					const double coin = coincidentArea(pa.xz, pa.ys, pb.xz, pb.ys, 0.3);
					if (coin > eps)
					{
						int source = 3;
						if (from != faceOf.end() && a < from->second.size() && b < from->second.size() && from->second[a] != 0xffffffffu && from->second[b] != 0xffffffffu)
						{
							const std::size_t fa = from->second[a], fb = from->second[b];
							source = fa == fb ? 0 : facePairs.count({ std::min(fa, fb), std::max(fa, fb) }) ? 2 : 1;
						}
						const int cls = (isTop(a) ? 1 : 0) + (isTop(b) ? 1 : 0);
						const double border = std::min({ at[0] - tile->header->bmin[0], tile->header->bmax[0] - at[0], at[1] - tile->header->bmin[2], tile->header->bmax[2] - at[1] });
						++census.coinByClass[cls];
						++census.coinBySource[source];
						++census.coinByBorder[source][border < 0.25 ? 0 : border < 2.0 ? 1 : border < 8.0 ? 2 : 3];
						if (coin > census.coinWorst[cls])
						{
							census.coinWorst[cls] = coin;
							census.coinWhere[cls] = "tile " + std::to_string(baked.x) + "," + std::to_string(baked.z) + " at " + std::to_string(at[0]) + "," + std::to_string(at[1]);
						}
					}
				}
				if (std::abs(heightAt(pa) - heightAt(pb)) > 0.3)
				{
					++census.layered;
					census.layeredArea += area;
					continue;
				}
				{
					int source = 3;
					if (from != faceOf.end() && a < from->second.size() && b < from->second.size() && from->second[a] != 0xffffffffu && from->second[b] != 0xffffffffu)
					{
						const std::size_t fa = from->second[a], fb = from->second[b];
						source = fa == fb ? 0 : facePairs.count({ std::min(fa, fb), std::max(fa, fb) }) ? 2 : 1;
					}
					if (source == 1 && area > 3.0 && census.dumped < 4)
					{
						++census.dumped;
						std::cout << "    DUMP notover faces " << from->second[a] << "/" << from->second[b] << " tile " << baked.x << "," << baked.z << " area " << area << " at " << at[0] << "," << at[1] << " top " << isTop(a) << isTop(b) << ":";
						for (const Poly* poly : { &pa, &pb })
						{
							std::cout << " [";
							for (std::size_t k = 0; k < poly->xz.size(); ++k)
								std::cout << " (" << poly->xz[k][0] << "," << poly->ys[k] << "," << poly->xz[k][1] << ")";
							std::cout << "]";
						}
						std::cout << "\n";
						if (finalMesh)
							for (const std::size_t f : { (std::size_t)from->second[a], (std::size_t)from->second[b] })
							{
								std::cout << "      face " << f << ":";
								for (std::uint32_t k = 0; k < finalMesh->faces[f].numEdges; ++k)
								{
									const auto& v = finalMesh->vertices[finalMesh->edges[finalMesh->faces[f].startEdge + k].a];
									std::cout << " (" << v[0] << "," << v[1] << "," << v[2] << ")";
								}
								std::cout << "\n";
							}
					}
					++census.bySource[source];
					census.areaBySource[source] += area;
					census.left.push_back({ baked.x, baked.z, a, b, at, area });
					if (finalMesh != nullptr)
						std::cout << "    left: fold pair " << kFoldSource[source] << ", " << (isTop(a) ? "top" : from != faceOf.end() && a < from->second.size() && from->second[a] == 0xffffffffu ? "interior" : "ground") << " / "
							<< (isTop(b) ? "top" : from != faceOf.end() && b < from->second.size() && from->second[b] == 0xffffffffu ? "interior" : "ground") << ", " << area << " u2 at " << at[0] << "," << at[1] << " (tile " << baked.x << "," << baked.z << ") heights " << heightAt(pa) << " / " << heightAt(pb) << " gap " << std::abs(heightAt(pa) - heightAt(pb)) << "\n";
					const double border = std::min({ at[0] - tile->header->bmin[0], tile->header->bmax[0] - at[0], at[1] - tile->header->bmin[2], tile->header->bmax[2] - at[1] });
					++census.byBorder[source][border < 0.25 ? 0 : border < 2.0 ? 1 : border < 8.0 ? 2 : 3];
				}
				// by provenance (the source face's top flag through nativeTiles), not by height: the simplifier lets ground sit up to heightError off the grid
				const int cls = (isTop(a) ? 1 : 0) + (isTop(b) ? 1 : 0);
				++census.byClass[cls];
				census.over025 += area > 0.25;
				census.over1 += area > 1.0;
				if (from != faceOf.end() && a < from->second.size() && b < from->second.size() && from->second[a] == from->second[b] && from->second[a] != 0xffffffffu && census.sameFace < 3)
				{
					std::cout << "    same-face pair tile " << baked.x << "," << baked.z << " face " << from->second[a] << " polys " << a << "/" << b << " overlap " << area << ":";
					for (const Poly* poly : { &pa, &pb })
					{
						std::cout << " [";
						for (std::size_t k = 0; k < poly->xz.size(); ++k)
							std::cout << " (" << poly->xz[k][0] << "," << poly->ys[k] << "," << poly->xz[k][1] << ")";
						std::cout << "]";
					}
					std::cout << "\n";
				}
				census.sameFace += from != faceOf.end() && a < from->second.size() && b < from->second.size() && from->second[a] == from->second[b] && from->second[a] != 0xffffffffu;
				++census.pairs;
				if (area > census.worstByClass[cls])
				{
					census.worstByClass[cls] = area;
					std::string shape;
					for (const Poly* poly : { &pa, &pb })
					{
						shape += " [area " + std::to_string(poly->area) + ":";
						for (std::size_t k = 0; k < poly->xz.size(); ++k)
							shape += " (" + std::to_string(poly->xz[k][0]).substr(0, 9) + "," + std::to_string(poly->ys[k]).substr(0, 7) + "," + std::to_string(poly->xz[k][1]).substr(0, 9) + ")";
						shape += "]";
					}
					census.shapeByClass[cls] = shape;
					census.atByClass[cls] = at;
					census.whereByClass[cls] = "tile " + std::to_string(baked.x) + "," + std::to_string(baked.z) + " at " + std::to_string(at[0]) + "," + std::to_string(at[1]);
				}
				if (area > census.worst)
				{
					census.worst = area;
					census.where = "tile " + std::to_string(baked.x) + "," + std::to_string(baked.z) + " polys " + std::to_string(a) + "/" + std::to_string(b) + " at "
						+ std::to_string(pa.xz[0][0]) + "," + std::to_string(pa.xz[0][1]);
				}
			}
	}
	return census;
}


// Exact overlap census of a face mesh (kenshi-k16.7.207): face pairs whose xz outlines share area above 0.01 u^2 (Clipper2 intersection, the outlines as the
// faces hold them, non-convex or not) at heights within 0.3 u of each other at the overlap's first point (the faces are read per fan triangle, nearest wins).
// Classes: ground/ground, ground/top, top/top (native::Face::top).
struct FaceFolds
{
	std::array<std::size_t, 3> pairs{};
	std::array<double, 3> worst{};
	std::array<std::string, 3> where;
	std::array<double, 3> area{};
	FacePairs list;
};

FaceFolds faceFolds(const knav::native::Mesh& m)
{
	struct F
	{
		Clipper2Lib::Path64 path;
		std::vector<std::array<double, 3>> v;
		double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
	};
	std::vector<F> faces(m.faces.size());
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		const knav::native::Face& face = m.faces[f];
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const auto& p = m.vertices[m.edges[face.startEdge + k].a];
			faces[f].v.push_back(p);
			faces[f].path.push_back({ std::llround(p[0] * 1000.0), std::llround(p[2] * 1000.0) });
			faces[f].x0 = std::min(faces[f].x0, p[0]); faces[f].x1 = std::max(faces[f].x1, p[0]);
			faces[f].z0 = std::min(faces[f].z0, p[2]); faces[f].z1 = std::max(faces[f].z1, p[2]);
		}
	}
	const auto heightAt = [](const F& face, double x, double z)
	{
		double best = 1e300, y = face.v[0][1];
		for (std::size_t k = 1; k + 1 < face.v.size(); ++k)
		{
			const auto& p0 = face.v[0]; const auto& p1 = face.v[k]; const auto& p2 = face.v[k + 1];
			const double det = (p1[0] - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (p1[2] - p0[2]);
			if (std::abs(det) < 1e-12)
				continue;
			const double u = ((x - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (z - p0[2])) / det;
			const double w = ((p1[0] - p0[0]) * (z - p0[2]) - (x - p0[0]) * (p1[2] - p0[2])) / det;
			const double out = std::max({ -u, -w, u + w - 1.0, 0.0 });
			if (out < best)
			{
				best = out;
				y = p0[1] + u * (p1[1] - p0[1]) + w * (p2[1] - p0[1]);
			}
		}
		return y;
	};
	std::vector<std::size_t> order(faces.size());
	for (std::size_t i = 0; i < order.size(); ++i)
		order[i] = i;
	std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return faces[a].x0 < faces[b].x0; });
	FaceFolds out;
	for (std::size_t oi = 0; oi < order.size(); ++oi)
		for (std::size_t oj = oi + 1; oj < order.size() && faces[order[oj]].x0 < faces[order[oi]].x1; ++oj)
		{
			const std::size_t a = order[oi], b = order[oj];
			if (faces[a].z1 <= faces[b].z0 || faces[b].z1 <= faces[a].z0 || faces[a].path.size() < 3 || faces[b].path.size() < 3)
				continue;
			const Clipper2Lib::Paths64 hit = Clipper2Lib::Intersect({ faces[a].path }, { faces[b].path }, Clipper2Lib::FillRule::NonZero);
			double area = 0.0;
			for (const auto& path : hit)
				area += std::abs(Clipper2Lib::Area(path)) / 1e6;
			if (area <= 0.01 || hit.empty() || hit[0].empty())
				continue;
			const double x = hit[0][0].x / 1000.0, z = hit[0][0].y / 1000.0;
			if (std::abs(heightAt(faces[a], x, z) - heightAt(faces[b], x, z)) > 0.3)
				continue;
			const int cls = (m.faces[a].top ? 1 : 0) + (m.faces[b].top ? 1 : 0);
			++out.pairs[cls];
			out.area[cls] += area;
			out.list.insert({ std::min(a, b), std::max(a, b) });
			if (area > out.worst[cls])
			{
				out.worst[cls] = area;
				out.where[cls] = "faces " + std::to_string(a) + "/" + std::to_string(b) + " at " + std::to_string(x) + "," + std::to_string(z);
			}
		}
	return out;
}

// R2 table: one line per stage. `fold` is the final polygon census, `before` / `welded` the face folds (exact) of the meshes nativeTiles is given.
void stageTable(const std::string& label, const FaceFolds* before, const FaceFolds& welded, const FoldCensus& fold)
{
	const auto sum = [](const FaceFolds& f) { return std::array<double, 2>{ double(f.pairs[0] + f.pairs[1] + f.pairs[2]), f.area[0] + f.area[1] + f.area[2] }; };
	std::cout << "  stage table " << label << " (pairs / u2):";
	if (before)
		std::cout << " face overlaps before weld " << sum(*before)[0] << " / " << sum(*before)[1] << ";";
	std::cout << " in (after weld) " << sum(welded)[0] << " / " << sum(welded)[1] << "; final " << fold.pairs << " / " << fold.areaBySource[0] + fold.areaBySource[1] + fold.areaBySource[2] + fold.areaBySource[3]
		<< " = one face " << fold.bySource[0] << " / " << fold.areaBySource[0] << ", two faces not overlapping " << fold.bySource[1] << " / " << fold.areaBySource[1]
		<< ", two faces overlapping " << fold.bySource[2] << " / " << fold.areaBySource[2] << ", other " << fold.bySource[3] << " / " << fold.areaBySource[3]
		<< "; layers over 0.3 u apart (not folds) " << fold.layered << " / " << fold.layeredArea << "\n";
}

// Walkable area (xz, u2) of a mesh's polygons; `tops` (per tile, per polygon, 1 = from an object top) splits out the tops' share. Printed, not asserted
// (user 2026-11-28: the bar for a navmesh change is surface area against the shipped navtiles, not face counts).
double meshArea(const knav::NavMesh& mesh, const std::map<std::pair<int, int>, std::vector<std::uint8_t>>& tops, double* topsArea = nullptr)
{
	double total = 0, topsSum = 0;
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
		if (!tile)
			continue;
		const auto marks = tops.find({ baked.x, baked.z });
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& poly = tile->polys[p];
			double twice = 0.0;
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* a = &tile->verts[poly.verts[k] * 3];
				const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
				twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
			}
			total += std::fabs(twice) / 2;
			if (marks != tops.end() && static_cast<std::size_t>(p) < marks->second.size() && marks->second[static_cast<std::size_t>(p)] != 0)
				topsSum += std::fabs(twice) / 2;
		}
	}
	if (topsArea)
		*topsArea = topsSum;
	return total;
}

// The shipped zone through the same converter, the floor (kenshi-k16.7.266): a clean mesh is also folded by the conversion. Returns its census.
// The shipped zone's walkable area, outdoor mesh plus every interior mesh, xz u2 (the original's bakes split the area in their own order), and the stale
// verdict of its zone hash against ours (the original's loader check: a stale tile is rebaked on load, so it is no reference).
double shippedTotal(const std::string& dataDir, const kworld::Heightmap& terrain, kworld::ZoneCell cell, double& outdoor, std::string& verdict)
{
	knav::native::StoredHashes stored;
	double total = 0;
	outdoor = 0;
	for (const knav::native::Mesh& m : knav::native::loadTile(knav::native::navtilesDir(dataDir), cell.x, cell.z, &stored))
	{
		double sum = 0;
		for (const knav::native::Face& f : m.faces)
		{
			double twice = 0;
			for (std::uint32_t k = 0; k < f.numEdges; ++k)
			{
				const auto& a = m.vertices[m.edges[f.startEdge + k].a];
				const auto& b = m.vertices[m.edges[f.startEdge + (k + 1) % f.numEdges].a];
				twice += a[0] * b[2] - b[0] * a[2];
			}
			sum += std::fabs(twice) / 2;
		}
		total += sum;
		if (!m.interior())
			outdoor += sum;
	}
	kworld::AreaGatherer gatherer(dataDir, terrain);
	kworld::NavHashSource hashes(dataDir, gatherer.sources());
	const kworld::NavHashSource::ZoneHashes ours = hashes.zone(cell);
	char buf[96];
	std::snprintf(buf, sizeof buf, "stored %s%08x, ours %s%08x", stored.hasZone ? "" : "(none) ", stored.zone, ours.hash ? "" : "(none) ", ours.hash.value_or(0));
	verdict = std::string(!stored.hasZone || !ours.hash ? "unverifiable" : stored.zone == *ours.hash ? "CURRENT" : "STALE") + " (" + buf + ")";
	return total;
}

FoldCensus shippedFloor(const std::string& dataDir, const char* name, kworld::ZoneCell cell)
{
	const knav::NavConfig config = knav::configForWorldZones(cell, cell);
	std::vector<knav::TileCoord> coords;
	for (int z = config.window.z0; z <= config.window.z1; ++z)
		for (int x = config.window.x0; x <= config.window.x1; ++x)
			coords.push_back({ x, z });
	std::vector<knav::native::Mesh> shipped;
	for (knav::native::Mesh& m : knav::native::loadTile(knav::native::navtilesDir(dataDir), cell.x, cell.z))
		if (!m.interior())
			shipped.push_back(std::move(m));
	knav::NativeTileStats ts;
	const std::vector<knav::BakedTile> tiles = knav::nativeTiles(config, shipped, coords, {}, &ts);
	const knav::NavMesh whole = knav::NavMesh::fromTiles(config, tiles);
	const FaceFolds in = shipped.empty() ? FaceFolds{} : faceFolds(shipped[0]);
	const FoldCensus fold = foldCensus(whole, 0.01, {}, ts.polyFace, in.list);
	stageTable(std::string("SHIPPED floor ") + name + " " + std::to_string(cell.x) + "," + std::to_string(cell.z), nullptr, in, fold);
	std::cout << "    shipped through nativeTiles: " << tiles.size() << " tiles, " << ts.polys << " polys, open shared " << ts.openShared << ", left out " << ts.fanned << "\n";
	return fold;
}

// Thin faces (kenshi-k16.7.297): a face narrower than `width` (twice its xz area over its longest edge) or with an edge shorter than `width`. These are
// what the converter's 0.25 u collapse used to fold away. Counted by ground / top, with their area; the first few of each listed.
struct ThinCensus
{
	std::array<std::size_t, 2> narrow{}, shortEdge{};
	std::array<double, 2> narrowArea{};
	std::size_t total() const { return narrow[0] + narrow[1] + shortEdge[0] + shortEdge[1]; }
};
ThinCensus thinFaces(const knav::native::Mesh& m, const char* stage, double width = 0.25, std::size_t list = 4)
{
	ThinCensus out;
	std::array<std::size_t, 2> shown{};
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		const knav::native::Face& face = m.faces[f];
		const std::uint32_t n = face.numEdges;
		const auto at = [&](std::uint32_t k) -> const std::array<double, 3>& { return m.vertices[m.edges[face.startEdge + k % n].a]; };
		double twice = 0, longest = 0, shortest = 1e300;
		for (std::uint32_t k = 0; k < n; ++k)
		{
			twice += at(k)[0] * at(k + 1)[2] - at(k + 1)[0] * at(k)[2];
			const double length = std::hypot(at(k + 1)[0] - at(k)[0], at(k + 1)[2] - at(k)[2]);
			longest = std::max(longest, length);
			shortest = std::min(shortest, length);
		}
		const double wide = longest > 0 ? std::fabs(twice) / longest : 0.0;
		if (wide >= width && shortest >= width)
			continue;
		if (wide < width)
		{
			++out.narrow[face.top];
			out.narrowArea[face.top] += std::fabs(twice) / 2;
		} else
			++out.shortEdge[face.top];
		if (wide < width && shown[face.top]++ < list)
		{
			std::cout << std::setprecision(9) << "    thin " << stage << " face " << f << (face.top ? " top" : " ground") << ", width " << wide << ", shortest edge " << shortest << ", area " << std::fabs(twice) / 2 << ":";
			for (std::uint32_t k = 0; k < n; ++k)
			{
				const knav::native::Edge& e = m.edges[face.startEdge + k];
				std::cout << " (" << at(k)[0] << "," << at(k)[1] << "," << at(k)[2] << ")" << (e.oppositeFace >= 0 ? (m.faces[static_cast<std::size_t>(e.oppositeFace)].top ? "t" : "g") : e.linked ? "L" : "|");
			}
			std::cout << "\n" << std::setprecision(6);
		}
	}
	std::cout << "  thin faces " << stage << " (under " << width << " u): narrow ground " << out.narrow[0] << " (" << out.narrowArea[0] << " u2), narrow top " << out.narrow[1] << " (" << out.narrowArea[1]
		<< " u2); wide with a short edge: ground " << out.shortEdge[0] << ", top " << out.shortEdge[1] << "; of " << m.faces.size() << " faces\n";
	return out;
}

// Faces whose outline crosses itself (two non-adjacent edges cross properly in xz): counted by ground / top, the first of each listed.
std::size_t selfCrossing(const knav::native::Mesh& m, const char* stage)
{
	std::array<std::size_t, 2> count{};
	std::array<std::string, 2> first;
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		const knav::native::Face& face = m.faces[f];
		const std::uint32_t n = face.numEdges;
		const auto at = [&](std::uint32_t k) -> const std::array<double, 3>& { return m.vertices[m.edges[face.startEdge + k % n].a]; };
		const auto orient = [](const auto& a, const auto& b, const auto& c) { return (b[0] - a[0]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[0] - a[0]); };
		bool crossing = false;
		for (std::uint32_t i = 0; i < n && !crossing; ++i)
			for (std::uint32_t j = i + 2; j < n && !crossing; ++j)
			{
				if (i == 0 && j == n - 1)
					continue;
				const auto& a = at(i); const auto& b = at(i + 1); const auto& c = at(j); const auto& d = at(j + 1);
				const double o1 = orient(a, b, c), o2 = orient(a, b, d), o3 = orient(c, d, a), o4 = orient(c, d, b);
				crossing = ((o1 > 1e-6 && o2 < -1e-6) || (o1 < -1e-6 && o2 > 1e-6)) && ((o3 > 1e-6 && o4 < -1e-6) || (o3 < -1e-6 && o4 > 1e-6));
			}
		if (!crossing)
			continue;
		++count[face.top];
		if (first[face.top].empty())
		{
			first[face.top] = "face " + std::to_string(f) + ":";
			for (std::uint32_t k = 0; k < n; ++k)
				first[face.top] += " (" + std::to_string(at(k)[0]).substr(0, 9) + "," + std::to_string(at(k)[2]).substr(0, 9) + ")";
		}
	}
	std::cout << "  self-crossing faces " << stage << ": ground " << count[0] << ", top " << count[1] << " of " << m.faces.size() << "; first ground " << first[0] << "; first top " << first[1] << "\n";
	return count[0] + count[1];
}

// Zero-area polygons (< 0.01 u2 in xz) after nativeTiles (kenshi-k16.7.236): the quantization slivers that bridge two faces. Counts them; lists the first few.
std::size_t zeroAreaPolys(const knav::NavMesh& mesh, const char* name, std::size_t* flat = nullptr)
{
	std::size_t count = 0;
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
		if (!tile)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& poly = tile->polys[p];
			double twice = 0.0;
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* a = &tile->verts[poly.verts[k] * 3];
				const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
				twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
			}
			if (std::abs(twice) * 0.5 >= 0.01)
				continue;
			if (flat != nullptr)
			{
				// exactly none: about the first corner (the tile's vertices are multiples of its cell from its own origin)
				double local = 0.0;
				const float* o = &tile->verts[poly.verts[0] * 3];
				for (int k = 1; k + 1 < poly.vertCount; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					const float* b = &tile->verts[poly.verts[k + 1] * 3];
					local += (static_cast<double>(a[0]) - o[0]) * (static_cast<double>(b[2]) - o[2]) - (static_cast<double>(a[2]) - o[2]) * (static_cast<double>(b[0]) - o[0]);
				}
				*flat += std::abs(local) < 1e-9;
			}
			if (++count <= 3)
			{
				std::cout << "    zero-area poly " << name << " tile " << baked.x << "," << baked.z << " poly " << p << " area " << int(poly.getArea()) << ":";
				for (int k = 0; k < poly.vertCount; ++k)
					std::cout << " (" << tile->verts[poly.verts[k] * 3] << "," << tile->verts[poly.verts[k] * 3 + 1] << "," << tile->verts[poly.verts[k] * 3 + 2] << ")";
				std::cout << "\n";
			}
		}
	}
	return count;
}

// Zero-area faces (< 0.01 u2) of a face mesh; those within 12 u of the Hub bar door are listed.
std::size_t zeroAreaFaces(const knav::native::Mesh& w, const char* stage)
{
	std::size_t count = 0;
	for (std::size_t f = 0; f < w.faces.size(); ++f)
	{
		const knav::native::Face& face = w.faces[f];
		double twice = 0.0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const auto& p = w.vertices[w.edges[face.startEdge + k].a];
			const auto& q = w.vertices[w.edges[face.startEdge + (k + 1) % face.numEdges].a];
			twice += p[0] * q[2] - q[0] * p[2];
		}
		if (std::abs(twice) * 0.5 >= 0.01)
			continue;
		++count;
		const auto& v = w.vertices[w.edges[face.startEdge].a];
		if (std::hypot(v[0] + 50620.0, v[2] + 1156.0) < 12.0)
		{
			std::cout << "    zero-area face " << stage << " " << f << " top " << int(face.top) << ":";
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& a = w.vertices[w.edges[face.startEdge + k].a];
				std::cout << " (" << a[0] << "," << a[1] << "," << a[2] << ")";
			}
			std::cout << "\n";
		}
	}
	return count;
}

// The polygons within `radius` of a point (the 828 spot): index, vertex count, mean y, and the edges with no neighbour (wall or open).
void spotReport(const knav::NavMesh& mesh, const char* label, double x, double z, double radius)
{
	std::size_t listed = 0;
	for (const knav::BakedTile& baked : mesh.tiles())
	{
		const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
		if (!tile)
			continue;
		for (int p = 0; p < tile->header->polyCount; ++p)
		{
			const dtPoly& poly = tile->polys[p];
			double cy = 0, near = 1e30;
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* v = &tile->verts[poly.verts[k] * 3];
				cy += v[1] / poly.vertCount;
				near = std::min<double>(near, std::hypot(v[0] - x, v[2] - z));
			}
			if (near > radius || listed >= 80)
				continue;
			++listed;
			std::cout << "    " << label << " tile " << baked.x << "," << baked.z << " poly " << p << " area " << int(poly.getArea()) << " y " << cy << " verts";
			int walls = 0;
			for (int k = 0; k < poly.vertCount; ++k)
			{
				const float* v = &tile->verts[poly.verts[k] * 3];
				std::cout << " (" << v[0] << "," << v[2] << ")";
				walls += poly.neis[k] == 0;
			}
			std::cout << " open/wall edges " << walls << "\n";
		}
	}
}

// The heights (within y0..y1) of the faces of `m` over (x, z), lowest first.
std::vector<double> layersAt(const knav::native::Mesh& m, double x, double z, double y0, double y1)
{
	std::vector<double> ys;
	for (const knav::native::Face& face : m.faces)
	{
		int pos = 0, neg = 0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const auto& a = m.vertices[m.edges[face.startEdge + k].a];
			const auto& b = m.vertices[m.edges[face.startEdge + (k + 1) % face.numEdges].a];
			const double side = (b[0] - a[0]) * (z - a[2]) - (b[2] - a[2]) * (x - a[0]);
			pos += side > 1e-9;
			neg += side < -1e-9;
		}
		if (pos != 0 && neg != 0)
			continue;
		// the height on the fan triangle with the most area
		const auto& p0 = m.vertices[m.edges[face.startEdge].a];
		double best = 0, y = p0[1];
		for (std::uint32_t k = 1; k + 1 < face.numEdges; ++k)
		{
			const auto& p1 = m.vertices[m.edges[face.startEdge + k].a];
			const auto& p2 = m.vertices[m.edges[face.startEdge + k + 1].a];
			const double det = (p1[0] - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (p1[2] - p0[2]);
			if (std::fabs(det) <= best)
				continue;
			best = std::fabs(det);
			y = p0[1] + ((x - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (z - p0[2])) / det * (p1[1] - p0[1]) + ((p1[0] - p0[0]) * (z - p0[2]) - (x - p0[0]) * (p1[2] - p0[2])) / det * (p2[1] - p0[1]);
		}
		if (y >= y0 && y <= y1)
			ys.push_back(y);
	}
	std::sort(ys.begin(), ys.end());
	return ys;
}

std::vector<knav::BakedTile> bake(const std::string& dataDir, const kworld::Heightmap& terrain, kworld::ZoneCell zone, knav::ZoneGenReport& report, double& ms, const kworld::PlacedInstance* stood = nullptr)
{
	kworld::AreaGatherer gatherer(dataDir, terrain);
	if (stood != nullptr)
		gatherer.addPlacement(*stood);
	const knav::AreaGeometry area = gatherer.gather(zone, zone);
	const knav::NavConfig config = knav::configForWorldZones(zone, zone);
	const std::vector<std::array<double, 2>> seeds = knav::zoneBakeSeeds(terrain, area, knav::readSeedsDef(dataDir + "/navtiles"), zone, config.waterLevel);
	report.wantWelded = true;
	knav::surfgen::resetStepTotals();
	const auto start = std::chrono::steady_clock::now();
	std::vector<knav::BakedTile> tiles = knav::bakeZone(config, terrain, area, seeds, 4, &report);
	ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	return tiles;
}

// The ground/top joins of a zone mesh before the weld (kenshi-k16.7.291): every pair of opposite edges with a ground face on one side and a top on the
// other, by xz length of the ground's edge. `shared`: one edge, the same two vertices. `step`: the two ends lie over each other in xz (1e-6 u), a step
// in height. `offset`: the edges run on one line (1e-3 u), their ends differ. `gap`: anything else, a strip with no face between the two; `riser`
// of those: a surface of a shape stands in the strip between the two edges' heights (the step's own riser: the top's edge is the riser's upper end,
// the ground's border its foot), the rest are `open`.
struct SeamCensus
{
	double shared = 0, step = 0, offset = 0, gap = 0, worstGap = 0, riser = 0;
	std::size_t pairs = 0, gaps = 0, risers = 0;
	std::array<double, 2> worstAt{};
	struct Odd
	{
		bool gap, riser;
		double len, off;
		std::array<double, 3> a, b, c, d;	// the ground edge a -> b, the top edge c -> d
	};
	std::vector<Odd> odd;	// the pairs that share no vertices, longest first
	double total() const { return shared + step + offset + gap; }
};
// Whether a surface of a shape lies over (x, z) between the heights y0 and y1.
bool surfaceBetween(const std::vector<knav::ground::Cutter>& cutters, double x, double z, double y0, double y1)
{
	for (const knav::ground::Cutter& c : cutters)
	{
		if (c.prebuilt || x < c.min[0] || x > c.max[0] || z < c.min[2] || z > c.max[2] || c.max[1] < y0 || c.min[1] > y1)
			continue;
		for (std::size_t k = 0; k + 2 < c.tris.size(); k += 3)
		{
			const auto& p = c.tris[k], & q = c.tris[k + 1], & r = c.tris[k + 2];
			const double d = (q[0] - p[0]) * (r[2] - p[2]) - (q[2] - p[2]) * (r[0] - p[0]);
			if (std::max({ p[1], q[1], r[1] }) < y0 || std::min({ p[1], q[1], r[1] }) > y1)
				continue;
			// a face that stands upright (or nearly) has no area in xz: it counts within 0.05 u of its footprint
			double nearest = 1e30;
			for (const auto& [a, b] : { std::pair{ &p, &q }, std::pair{ &q, &r }, std::pair{ &r, &p } })
			{
				const double ex = (*b)[0] - (*a)[0], ez = (*b)[2] - (*a)[2], len2 = ex * ex + ez * ez;
				const double t = len2 > 0 ? std::clamp(((x - (*a)[0]) * ex + (z - (*a)[2]) * ez) / len2, 0.0, 1.0) : 0.0;
				nearest = std::min(nearest, std::hypot(x - ((*a)[0] + t * ex), z - ((*a)[2] + t * ez)));
			}
			if (nearest <= 0.05)
				return true;
			if (std::fabs(d) < 1e-9)
				continue;
			const double u = ((x - p[0]) * (r[2] - p[2]) - (z - p[2]) * (r[0] - p[0])) / d, v = ((q[0] - p[0]) * (z - p[2]) - (q[2] - p[2]) * (x - p[0])) / d;
			if (u < -1e-6 || v < -1e-6 || u + v > 1 + 1e-6)
				continue;
			const double y = p[1] + u * (q[1] - p[1]) + v * (r[1] - p[1]);
			if (y >= y0 && y <= y1)
				return true;
		}
	}
	return false;
}

SeamCensus seamCensus(const knav::native::Mesh& m, const std::vector<knav::ground::Cutter>& cutters)
{
	SeamCensus c;
	std::vector<std::uint32_t> faceOf(m.edges.size(), 0);
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		for (std::uint32_t k = 0; k < m.faces[f].numEdges; ++k)
			faceOf[m.faces[f].startEdge + k] = static_cast<std::uint32_t>(f);
	const auto apart = [&](std::uint32_t p, std::uint32_t q) { return std::hypot(m.vertices[p][0] - m.vertices[q][0], m.vertices[p][2] - m.vertices[q][2]); };
	const auto offLine = [&](std::uint32_t p, const knav::native::Edge& e)
	{
		const auto& a = m.vertices[e.a], & b = m.vertices[e.b], & q = m.vertices[p];
		const double dx = b[0] - a[0], dz = b[2] - a[2], len = std::hypot(dx, dz);
		return len < 1e-12 ? apart(p, e.a) : std::fabs((q[0] - a[0]) * dz - (q[2] - a[2]) * dx) / len;
	};
	for (std::size_t k = 0; k < m.edges.size(); ++k)
	{
		const knav::native::Edge& e = m.edges[k];
		if (e.oppositeEdge < 0 || m.faces[faceOf[k]].top || !m.faces[faceOf[static_cast<std::size_t>(e.oppositeEdge)]].top)
			continue;
		const knav::native::Edge& o = m.edges[static_cast<std::size_t>(e.oppositeEdge)];
		const double len = apart(e.a, e.b);
		++c.pairs;
		if (e.a == o.b && e.b == o.a)
			c.shared += len;
		else if (apart(e.a, o.b) <= 1e-6 && apart(e.b, o.a) <= 1e-6)
			c.step += len;
		else
		{
			const double off = std::max({ offLine(o.a, e), offLine(o.b, e), offLine(e.a, o), offLine(e.b, o) });
			// the middle of the strip: between the middles of the two edges
			const auto& ga = m.vertices[e.a], & gb = m.vertices[e.b], & ta = m.vertices[o.a], & tb = m.vertices[o.b];
			const double gy = (ga[1] + gb[1]) / 2, ty = (ta[1] + tb[1]) / 2;
			// five places along the strip: between a point of the ground's edge and the top's edge point that faces it (the top edge runs the other way)
			bool riser = false;
			for (const double t : { 0.1, 0.3, 0.5, 0.7, 0.9 })
				riser = riser || (off > 1e-3 && surfaceBetween(cutters, (ga[0] + t * (gb[0] - ga[0]) + tb[0] + t * (ta[0] - tb[0])) / 2, (ga[2] + t * (gb[2] - ga[2]) + tb[2] + t * (ta[2] - tb[2])) / 2,
					std::min(gy, ty) - 0.5, std::max(gy, ty) + 0.5));
			c.odd.push_back({ off > 1e-3, riser, len, off, ga, gb, ta, tb });
			if (riser)
			{
				c.riser += len;
				++c.risers;
			}
			if (off <= 1e-3)
				c.offset += len;
			else
			{
				c.gap += len;
				++c.gaps;
				if (off > c.worstGap)
				{
					c.worstGap = off;
					c.worstAt = { (m.vertices[e.a][0] + m.vertices[e.b][0]) / 2, (m.vertices[e.a][2] + m.vertices[e.b][2]) / 2 };
				}
			}
		}
	}
	std::sort(c.odd.begin(), c.odd.end(), [](const SeamCensus::Odd& x, const SeamCensus::Odd& y) { return x.riser != y.riser ? !x.riser : x.len > y.len; });
	return c;
}

// A report run (zones named on the command line) prints a condition that is not met and goes on: the zone's other figures are what it is for.
bool reportRun = false;
// One face of a mesh, corner by corner, with what each edge leaves to: "->f<n>" an opposite face, "->link" a streaming link, "|" a wall.
void faceLine(const knav::native::Mesh& m, std::size_t f, const char* what)
{
	std::cout << std::setprecision(10) << "      " << what << " face " << f << (m.faces[f].top ? " top" : " ground") << ":";
	for (std::uint32_t k = 0; k < m.faces[f].numEdges; ++k)
	{
		const knav::native::Edge& e = m.edges[m.faces[f].startEdge + k];
		std::cout << " [" << e.a << "](" << m.vertices[e.a][0] << "," << m.vertices[e.a][1] << "," << m.vertices[e.a][2] << ")" << (e.oppositeFace >= 0 ? "->f" + std::to_string(e.oppositeFace) : e.linked ? "->link" : "|");
	}
	std::cout << "\n" << std::setprecision(6);
}

// The faces of `m` whose xz box, grown by `reach`, holds the point.
void facesNear(const knav::native::Mesh& m, double x, double z, double reach, const char* what)
{
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
		for (std::uint32_t k = 0; k < m.faces[f].numEdges; ++k)
		{
			const auto& v = m.vertices[m.edges[m.faces[f].startEdge + k].a];
			x0 = std::min(x0, v[0]); x1 = std::max(x1, v[0]);
			z0 = std::min(z0, v[2]); z1 = std::max(z1, v[2]);
		}
		if (x >= x0 - reach && x <= x1 + reach && z >= z0 - reach && z <= z1 + reach)
			faceLine(m, f, what);
	}
}

void gate(bool met, const std::string& what)
{
	if (reportRun && !met)
		std::cout << "  NOT MET (report run): " << what << "\n";
	else
		test::require(met, what);
}

void zone(const std::string& dataDir, const kworld::Heightmap& terrain, const char* name, kworld::ZoneCell cell, const kworld::PlacedInstance* stood = nullptr)
{
	knav::ZoneGenReport report;
	double ms = 0;
	const std::vector<knav::BakedTile> tiles = bake(dataDir, terrain, cell, report, ms, stood);
	{
		const knav::surfgen::StepTotals& st = knav::surfgen::stepTotals();
		std::cout << "  surfgen steps " << name << ": buildings " << st.calls << ", pieces " << st.pieces << ", surfaces " << st.surfaces << "; region polygons / corners after cut " << st.cutPaths << " / " << st.cutCorners
			<< ", merge+weld " << st.mergePaths << " / " << st.mergeCorners << ", narrow " << st.narrowPaths << " / " << st.narrowCorners << "; parts " << st.parts << ", faces (step 7) " << st.faces7 << " / " << st.faceCorners7
			<< " corners, output " << st.faces << "; regions whose Clipper2 triangles were off their area: triangulated again " << st.retriangulated << ", left as they were " << st.miscovered << "\n";
	}
	std::cout << name << " zone " << cell.x << "," << cell.z << ": " << tiles.size() << " tiles, " << report.buildings << " buildings generated, " << report.buildingsFailed
		<< " failed, ground " << report.groundFaces << " faces (" << report.topFaces << " tops), stitched " << report.stitched << ", doors " << report.doorFacesPainted << "/"
		<< report.doorFaces << " (" << report.doorsUnkeyed << " doors unkeyed, " << report.doorsFromShapes << " cut from door shapes), seam prune dropped " << report.seamPruned << " tops, weld " << report.welded << " merged (" << report.weldMoved << " to another position) / " << report.weldSplit << " split / " << report.weldPaired << " paired, open links " << report.openLinks << ", open shared " << report.openShared << ", max polygons per tile " << report.maxPolys << ", over the cap " << report.overfullTiles << "; surfaces " << static_cast<long>(report.msSurf)
		<< " ms, ground " << static_cast<long>(report.msGround) << " ms, tiles " << static_cast<long>(report.msTiles) << " ms, total " << static_cast<long>(ms) << " ms\n";
	std::vector<std::array<int, 3>> polys = report.tilePolys;
	std::sort(polys.begin(), polys.end(), [](const auto& a, const auto& b) { return a[2] > b[2]; });
	std::cout << "  polygons per tile, most first:";
	for (std::size_t i = 0; i < polys.size() && i < 12; ++i)
		std::cout << " (" << polys[i][0] << "," << polys[i][1] << ")=" << polys[i][2];
	std::size_t over = 0;
	for (const auto& tile : polys)
		over += tile[2] > knav::kMaxPolysPerTile;
	std::cout << "; " << over << " of " << polys.size() << " tiles over " << knav::kMaxPolysPerTile << "\n";
	std::vector<std::pair<double, std::string>> kept;
	for (const auto& [label, area] : report.topKept)
		kept.push_back({ area, label });
	std::sort(kept.rbegin(), kept.rend());
	std::cout << "  top area by source, largest:";
	for (std::size_t i = 0; i < kept.size() && i < 8; ++i)
		std::cout << " [" << kept[i].second << " " << static_cast<long>(kept[i].first) << "]";
	std::cout << "\n";
	for (const std::string& id : report.failedIds)
		std::cout << "  building not generated: " << id << "\n";
	gate(!tiles.empty(), std::string(name) + ": the zone has tiles");
	{
		// Detour assumes convex polygons: a 0.01 u dent broke dtNavMeshQuery::raycast and straightWalk on route hub_720815 (kenshi-k16.7.389).
		const knav::NavMesh whole = knav::NavMesh::fromTiles(knav::configForWorldZones(cell, cell), tiles);
		std::size_t polyCount = 0, dented = 0;
		for (const knav::BakedTile& baked : whole.tiles())
		{
			const dtMeshTile* tile = whole.detour().getTileAt(baked.x, baked.z, 0);
			for (int p = 0; p < tile->header->polyCount; ++p)
			{
				const dtPoly& poly = tile->polys[p];
				const int n = poly.vertCount;
				double twice = 0;
				for (int k = 0; k < n; ++k)
				{
					const float* a = &tile->verts[poly.verts[k] * 3];
					const float* b = &tile->verts[poly.verts[(k + 1) % n] * 3];
					twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
				}
				bool bent = false;
				for (int k = 0; k < n && !bent; ++k)
				{
					const float* a = &tile->verts[poly.verts[(k + n - 1) % n] * 3];
					const float* b = &tile->verts[poly.verts[k] * 3];
					const float* c = &tile->verts[poly.verts[(k + 1) % n] * 3];
					const double turn = (static_cast<double>(b[0]) - a[0]) * (static_cast<double>(c[2]) - b[2]) - (static_cast<double>(b[2]) - a[2]) * (static_cast<double>(c[0]) - b[0]);
					bent = turn * (twice < 0 ? -1.0 : 1.0) < -1e-6;
				}
				++polyCount;
				dented += bent;
			}
		}
		std::cout << "  non-convex polygons " << dented << " of " << polyCount << "\n";
		gate(dented == 0, std::string(name) + ": every polygon is convex");
	}
	std::size_t floorOneFace = 0;
	{
		// the mesh's up-facing faces wind one way (positive shoelace in x, z here; weldMesh calls it cross2 < 0): a cut piece must keep it (kenshi-k16.7.218)
		const knav::native::Mesh& w = report.weldedWorld;
		std::size_t flipped = 0;
		for (const knav::native::Face& face : w.faces)
		{
			double twice = 0;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& p = w.vertices[w.edges[face.startEdge + k].a];
				const auto& q = w.vertices[w.edges[face.startEdge + (k + 1) % face.numEdges].a];
				twice += p[0] * q[2] - q[0] * p[2];
			}
			flipped += twice < -1e-6;
			if (twice < -1e-6 && flipped <= 3)
			{
				std::cout << "    welded face " << (&face - w.faces.data()) << " (top " << int(face.top) << ", twice the area " << twice << ") winds against the mesh:";
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const auto& p = w.vertices[w.edges[face.startEdge + k].a];
					std::cout << " (" << p[0] << "," << p[1] << "," << p[2] << ")";
				}
				std::cout << "\n";
			}
		}
		std::size_t flippedBefore = 0;
		for (const knav::native::Face& face : report.preWeldWorld.faces)
		{
			double twice = 0;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& p = report.preWeldWorld.vertices[report.preWeldWorld.edges[face.startEdge + k].a];
				const auto& q = report.preWeldWorld.vertices[report.preWeldWorld.edges[face.startEdge + (k + 1) % face.numEdges].a];
				twice += p[0] * q[2] - q[0] * p[2];
			}
			flippedBefore += twice < -1e-6;
		}
		std::cout << "  " << name << ": " << flippedBefore << " faces wind against the mesh before the weld\n";
		std::cout << "  " << name << ": " << flipped << " of " << w.faces.size() << " welded faces wind against the mesh; open shared edges " << report.openShared << "\n";
		gate(flipped == 0, std::string(name) + ": every welded face is up-facing");
		// opposite edges are mutual and name the face that holds them, before and after the weld (kenshi-k16.7.228: cutUnkeyedDoors left the old edges of a replaced face pointing at its neighbours)
		gate(knav::ground::oppositeAsymmetry(report.preWeldWorld) == 0 && knav::ground::oppositeAsymmetry(w) == 0, std::string(name) + ": every opposite edge is mutual");
		// open shared edges: reported against the base, never a ceiling (user 2026-11-28; they are the weld's, kenshi-k16.7.291). Base = ksim a2d51922 (recipe 90).
		const std::string zoneName = name;
		std::cout << "  open shared " << name << ": " << report.openShared << " (base " << (zoneName == "Hub bar" ? "0" : zoneName == "Heft" ? "16" : zoneName == "Heft with a stood TwoStorey" ? "18" : zoneName == "Hub" ? "25" : zoneName == "Hub east" ? "21" : "not measured") << "; reported, not gated)\n";
	}
	{
		// The tops' own output (before linkTops): no two top pieces over each other within 18 u (kenshi-k16.7.290).
		const knav::ground::Stats& gs = report.groundStats;
		std::cout << "  tops " << name << ": " << gs.topShapes << " walkable shapes in " << gs.topSurfgen << " groups (largest " << gs.topGroupMax << "), step 1 " << static_cast<long>(gs.msTopGroups) << " ms of tops "
			<< static_cast<long>(gs.msTops) << " ms; tops over each other within 18 u " << gs.topOverlapArea << " u2 in " << gs.topOverlapPairs << " pairs (narrower than 0.1 u, not counted: " << gs.topOverlapNoise << " u2; inside one building's zone side, the building bake's own: " << gs.topOverlapZoneSide << " u2); thin strips (under 0.1 u wide) the lower top gave up: " << gs.topThinTrim << " u2 in " << gs.topThinTrimPairs << " pairs\n";
		for (std::size_t i = 0; i < gs.topOverlaps.size() && i < 12; ++i)
			std::cout << "    overlap " << gs.topOverlaps[i].area << " u2 at " << gs.topOverlaps[i].x << "," << gs.topOverlaps[i].z << " (" << gs.topOverlaps[i].apart << " u apart): [" << gs.topOverlaps[i].a << "] / [" << gs.topOverlaps[i].b << "]\n";
		std::cout << "  simplifier " << name << ": concave removals refused over other ground " << gs.refusedGround << " (evaluations)\n";
		gate(gs.topOverlapPairs == 0, std::string(name) + ": no two top pieces lie over each other within 18 u (" + std::to_string(gs.topOverlapArea) + " u2)");
		// The ground/top joins before the weld (kenshi-k16.7.291): shared vertices by construction, no gap.
		const knav::NavConfig seamConfig = knav::configForWorldZones(cell, cell);
		kworld::AreaGatherer seamGatherer(dataDir, terrain);
		if (stood != nullptr)
			seamGatherer.addPlacement(*stood);
		const std::vector<knav::ground::Cutter> seamCutters = knav::ground::cuttersOfArea(seamGatherer.gather(cell, cell), terrain,
			seamConfig.originX + seamConfig.window.x0 * seamConfig.tileSize, seamConfig.originZ + seamConfig.window.z0 * seamConfig.tileSize,
			seamConfig.originX + (seamConfig.window.x1 + 1) * seamConfig.tileSize, seamConfig.originZ + (seamConfig.window.z1 + 1) * seamConfig.tileSize);
		const SeamCensus seam = seamCensus(report.preWeldWorld, seamCutters);
		const double joined = seam.total();
		std::cout << "  ground/top joins before the weld " << name << ": " << seam.pairs << " edge pairs, " << joined << " u; one edge (both vertices shared) " << seam.shared << " u, a step over the same xz ends " << seam.step
			<< " u, on one line with other ends " << seam.offset << " u, across a gap " << seam.gap << " u in " << seam.gaps << " pairs (over a riser, a shape's surface between the two edges: " << seam.riser << " u in " << seam.risers << "; open: " << seam.gap - seam.riser << " u in " << seam.gaps - seam.risers << "; widest " << seam.worstGap << " u at " << seam.worstAt[0] << "," << seam.worstAt[1]
			<< "); sharing both vertices " << (joined > 0 ? 100.0 * (seam.shared + seam.step) / joined : 100.0) << " % by length\n";
		if (const char* spot = std::getenv("KNAV_SEAM_SPOT"))
		{
			// dev: the faces of the mesh before the lattice and of the final one whose xz box, grown by the reach, holds the point: "x,z[,reach]", several
			// apart by ';'
			for (const char* at = spot; at != nullptr; at = std::strchr(at, ';') != nullptr ? std::strchr(at, ';') + 1 : nullptr)
			{
				double sx = 0, sz = 0, reach = 1.0;
				if (std::sscanf(at, "%lf,%lf,%lf", &sx, &sz, &reach) < 2)
					continue;
				facesNear(report.preWeldWorld, sx, sz, reach, "spot, before the lattice,");
				facesNear(report.finalWorld, sx, sz, reach, "spot, final,");
			}
		}
		// A step over a riser is a link across the riser's own run (the top's edge is its upper end, the ground's border its foot): real geometry,
		// as in the original (two edges linked up to 2 u apart). Of what is left the two sides share both vertices, and no gap is open.
		const double seamShare = joined - seam.riser > 0 ? 100.0 * (seam.shared + seam.step) / (joined - seam.riser) : 100.0;
		std::cout << "  ground/top joins " << name << ", the riser steps apart: sharing both vertices " << seamShare << " % by length, open gaps " << seam.gaps - seam.risers << "\n";
		gate(seamShare >= 95.0, std::string(name) + ": ground/top joins that are no riser step share both vertices over 95 % of their length");
		gate(report.weldMoved == 0, std::string(name) + ": the pairing pass after the generator moves no vertex");
		std::cout << "  converter " << name << ": area in " << report.tileAreaIn << " u2, out " << report.tileAreaOut << " + coincident copies left out " << report.tileAreaDuplicate << " (in - out - copies "
			<< report.tileAreaIn - report.tileAreaOut - report.tileAreaDuplicate << "); corners off the grid coming in " << report.nativeOffGrid << ", repaired by union " << report.nativeRepaired << ", on own corners " << report.nativeOwnCorners << "\n";
		std::cout << "  partners " << name << ": by the reversed edge " << report.partnerRule[1] << ", by the opposite edge's piece " << report.partnerRule[2] << ", through a missing face " << report.partnerRule[3]
			<< ", the same way round " << report.partnerRule[4] << ", a streaming link by its run " << report.partnerRule[5] << "; doorway corners moved by the link snap " << report.linkSnapped << " (furthest " << report.linkSnapReach
			<< " u), link edges split at " << report.linkSplits << " points\n";
		// the converter changes nothing (kenshi-k16.7.306): its repair rules for partners never fire on a generated mesh, and the area of its polygons
		// (with the coincident copies it leaves out) is the area of the faces it was given inside the zone's tiles. The doorway corners are made one in
		// the lattice pass; where the converter's own link snap or split still acts (a doorway on the window's rim) the area moves with it, reported.
		gate(report.partnerRule[3] == 0 && report.partnerRule[4] == 0, std::string(name) + ": no polygon edge finds its partner through a missing face or the same way round");
		gate(report.linkSnapped + report.linkSplits > 0 || std::fabs(report.tileAreaIn - report.tileAreaOut - report.tileAreaDuplicate) <= 1e-6,
			std::string(name) + ": the converter's area out is its area in (" + std::to_string(report.tileAreaIn - report.tileAreaOut - report.tileAreaDuplicate) + " u2)");
		// the generator's lattice (kenshi-k16.7.300): the converter rounds nothing, and its union repair has nothing to do
		gate(report.nativeOffGrid == 0, std::string(name) + ": every corner nativeTiles is given lies on its grid");
		gate(report.nativeRepaired == 0, std::string(name) + ": nativeTiles repairs no face by union");
		{
			std::cout << "  interiors " << name << ":";
			for (const auto& one : report.interiors)
				std::cout << " [" << one.id.substr(0, one.id.find(';')) << " @ " << static_cast<long>(one.x) << "," << static_cast<long>(one.z) << " " << static_cast<long>(one.area) << "]";
			std::cout << "\n";
		}
		std::cout << "  cull " << name << ": " << report.cullFaces << " faces over " << report.cullWindows << " windows, top " << report.cullTopArea << " u2, ground " << report.cullGroundArea << " u2 gone; kept with no seed of its own " << report.cullKeptArea << " u2\n";
		for (const auto& [what, lat] : { std::pair<const char*, const knav::ground::LatticeStats*>{ "ground", &report.lattice }, { "interiors", &report.interiorLattice } })
			std::cout << "  lattice " << name << " " << what << ": moved " << lat->moved << ", joined " << lat->joined << ", led into an edge " << lat->inserted << ", faces split " << lat->pinched << ", parts with no area " << lat->dropped
				<< ", wound the other way " << lat->flipped << " (rings an edge was led through a corner in for one that turned over " << lat->turned << ")" << ", outlines that crossed themselves " << lat->crossed << ", corners given up to a sliver over them " << lat->earsCut << ", corners made on tile lines " << lat->onTileLine << ", edge pairs joined over one run at two heights " << lat->pairedAcross << ", corners made one column with the linked edge's " << lat->columned << " (edges under the join made no edge " << lat->shortEdges << ", corners within it of another face's " << lat->nearCorners << ")" << ", linked ends led into the edge across " << lat->ledToLink << ", corners within the join of an edge outside their cell " << lat->nearEdges << " (runs led to one side of them " << lat->nearOneSide << "), pairs across a tile line made walls " << lat->acrossTile << ", doorway corners moved onto the other mesh's " << lat->linkSnapped << ", made on a doorway edge " << lat->linkLed << "; area in " << lat->areaIn << " out " << lat->areaOut << " (" << lat->areaOut - lat->areaIn << ")\n";
		for (std::size_t i = 0, shown[2] = { 0, 0 }; i < seam.odd.size(); ++i)
		{
			const SeamCensus::Odd& o = seam.odd[i];
			if (shown[o.gap]++ >= 12)
				continue;
			std::cout << std::setprecision(9) << "    " << (o.gap ? o.riser ? "riser gap" : "open gap" : "other ends") << " " << o.len << " u, off the line " << o.off << " u: ground (" << o.a[0] << "," << o.a[1] << "," << o.a[2] << ") -> (" << o.b[0] << "," << o.b[1] << "," << o.b[2]
				<< "), top (" << o.c[0] << "," << o.c[1] << "," << o.c[2] << ") -> (" << o.d[0] << "," << o.d[1] << "," << o.d[2] << ")\n" << std::setprecision(6);
		}
		if (cell.x == 46 && cell.z == 16 && !stood)
		{
			// The Heft stair (review k16.7.286 F2, shipped per review k16.7.278): one walkable layer at each point, the stair's under the stair (also where it
			// hovers 11 u over the roof and touches nothing), the roof's beside it. The roof is at y 1413.4 there.
			// With the made wall (docs/MADE_WALL.md) the roof here is the wall's strip, and where the stair's top is within 2 u of it the two are
			// one walkway and the strip's height is the layer (1413.85 at the first spot, the stair's own top was over 1414.4): still one layer.
			struct Spot
			{
				double x, z;
				bool stair;
			};
			for (const Spot& spot : { Spot{ 68809.5, -72499.8, true }, { 68807, -72496, true }, { 68812, -72503, true }, { 68806, -72488, false }, { 68800, -72490, false }, { 68815, -72495, false } })
			{
				const std::vector<double> ys = layersAt(report.weldedWorld, spot.x, spot.z, 1395, 1450);
				std::cout << "    Heft stair " << spot.x << "," << spot.z << " (" << (spot.stair ? "stair" : "roof") << "): layers";
				for (const double y : ys)
					std::cout << " " << y;
				std::cout << "\n";
				gate(ys.size() == 1 && (spot.stair ? ys[0] > 1413.4 && ys[0] < 1420 : std::fabs(ys[0] - 1413.4) < 1.0),
					"Heft stair: one layer, the " + std::string(spot.stair ? "stair" : "roof") + ", at " + std::to_string(spot.x) + "," + std::to_string(spot.z));
			}
		}
	}
	{
		const knav::NavMesh whole = knav::NavMesh::fromTiles(knav::configForWorldZones(cell, cell), tiles);
		const FaceFolds weldedFolds = faceFolds(report.weldedWorld);
		const FaceFolds finalFolds = faceFolds(report.finalWorld); // polyFace indexes the mesh nativeTiles got (collapsed faces dropped), not weldedWorld
		const FoldCensus fold = foldCensus(whole, 0.01, report.topPolys, report.polyFace, finalFolds.list, &report.finalWorld);
		const FaceFolds preFolds = faceFolds(report.preWeldWorld);
		// what is left, pair by pair and edge by edge (kenshi-k16.7.307): the source faces as nativeTiles got them, and the faces round the spot before the lattice
		const auto before = [&](std::uint32_t mesh) -> const knav::native::Mesh* { return mesh == 0 ? &report.preWeldWorld : mesh < report.preLatticeMeshes.size() ? &report.preLatticeMeshes[mesh] : nullptr; };
		std::size_t foldsInOneMesh = 0;
		double foldAreaAcross = 0;
		for (const FoldCensus::Left& one : fold.left)
		{
			const auto src = report.polySource.find({ one.tx, one.tz });
			if (src == report.polySource.end() || one.a >= src->second.size() || one.b >= src->second.size())
				continue;
			const std::array<std::uint32_t, 2> sa = src->second[one.a], sb = src->second[one.b];
			foldsInOneMesh += sa[0] == sb[0];
			foldAreaAcross += sa[0] == sb[0] ? 0.0 : one.area;
			std::cout << std::setprecision(10) << "    left pair " << one.area << " u2 at " << one.at[0] << "," << one.at[1] << ": mesh " << sa[0] << " face " << sa[1] << " / mesh " << sb[0] << " face " << sb[1] << "\n" << std::setprecision(6);
			faceLine(report.finalMeshes[sa[0]], sa[1], "final");
			faceLine(report.finalMeshes[sb[0]], sb[1], "final");
			for (const std::uint32_t mesh : { sa[0], sb[0] })
				if (const knav::native::Mesh* pre = before(mesh); pre != nullptr && (mesh == sa[0] || sa[0] != sb[0]))
					facesNear(*pre, one.at[0], one.at[1], 0.05, mesh == 0 ? "before the lattice, zone" : "before the lattice, interior");
		}
		for (const knav::NativeTileStats::OpenEdge& e : report.openSharedEdges)
		{
			static const char* const kCause[3] = { "the mesh edge names no opposite", "its opposite left no polygon edge in the tile", "no piece of its opposite runs along it" };
			std::cout << std::setprecision(10) << "    left open shared edge, tile " << e.tx << "," << e.tz << ": (" << e.a[0] << "," << e.a[1] << "," << e.a[2] << ") -> (" << e.b[0] << "," << e.b[1] << "," << e.b[2] << "), "
				<< std::hypot(e.b[0] - e.a[0], e.b[2] - e.a[2]) << " u, mesh " << e.mesh << " face " << e.face << ", opposite face " << e.oppositeFace << ": " << kCause[e.cause] << "\n" << std::setprecision(6);
			faceLine(report.finalMeshes[e.mesh], e.face, "final");
			if (e.oppositeFace >= 0)
				faceLine(report.finalMeshes[e.mesh], static_cast<std::size_t>(e.oppositeFace), "final, opposite");
			if (const knav::native::Mesh* pre = before(e.mesh))
				facesNear(*pre, (e.a[0] + e.b[0]) / 2, (e.a[2] + e.b[2]) / 2, 0.05, "before the lattice");
		}
		thinFaces(report.preWeldWorld, (std::string(name) + " before the weld").c_str());
		thinFaces(report.finalWorld, (std::string(name) + " final").c_str(), 0.25, 0);
		stageTable(std::string("OURS ") + name, &preFolds, weldedFolds, fold);
		// the converter folds nothing (kenshi-k16.7.306): no two polygons of one face lie over each other, and none of two faces that do not
		gate(fold.bySource[0] == 0 && fold.bySource[1] == 0, std::string(name) + ": every fold pair of the final mesh is two faces that overlap in the mesh nativeTiles was given, or an interior's");
		// The final mesh does not fold (kenshi-k16.7.307): no two polygons of one mesh (the zone's, or one interior's) lie over each other, no shared
		// edge is open, no ring turns over on the lattice. What is left between two meshes is an interior's floor against the zone's ground or its
		// own zone side where the interior reaches past its building (kenshi-k16.7.294; the Hub: 6.83 u2 in six pairs), listed above, pair by pair.
		std::cout << "  folds " << name << ": pairs inside one mesh " << foldsInOneMesh << ", area between an interior and the zone's mesh " << foldAreaAcross << " u2; open shared " << report.openShared << " + step links across a tile line " << report.stepsAcrossLine
			<< "; rings turned over on the lattice " << report.lattice.flipped + report.interiorLattice.flipped << "\n";
		gate(foldsInOneMesh == 0, std::string(name) + ": no two polygons of one mesh lie over each other");
		gate(report.openShared == 0 && report.stepsAcrossLine == 0, std::string(name) + ": no shared edge is left without its partner, none across a tile line (" + std::to_string(report.stepsAcrossLine) + " step links across a line)");
		gate(report.lattice.flipped + report.interiorLattice.flipped == 0, std::string(name) + ": no ring turns over on the lattice");
		if (std::string(name) == "zone 21,41")
		{
			// the swamp lake: the mesh lies on the sea plane (y = 100), the Shallow / Swim tag takes its depth from the terrain under the polygon (kenshi-k16.7.313)
			double byArea[8]{};
			for (const knav::BakedTile& baked : tiles)
			{
				const dtMeshTile* tile = whole.detour().getTileAt(baked.x, baked.z, 0);
				for (int p = 0; p < tile->header->polyCount; ++p)
				{
					double twice = 0.0;
					for (int k = 0; k < tile->polys[p].vertCount; ++k)
					{
						const float* a = &tile->verts[tile->polys[p].verts[k] * 3];
						const float* b = &tile->verts[tile->polys[p].verts[(k + 1) % tile->polys[p].vertCount] * 3];
						twice += static_cast<double>(a[0]) * b[2] - static_cast<double>(b[0]) * a[2];
					}
					byArea[tile->polys[p].getArea() & 7] += std::fabs(twice) / 2;
				}
			}
			std::cout << "  water " << name << " (u2): Shallow " << byArea[static_cast<int>(knav::Area::Shallow)] << ", Swim " << byArea[static_cast<int>(knav::Area::Swim)] << "\n";
			gate(byArea[static_cast<int>(knav::Area::Shallow)] > 0.0 && byArea[static_cast<int>(knav::Area::Swim)] > 0.0, std::string(name) + ": the lake keeps its Shallow and Swim polygons on the sea plane");
		}
		const double foldArea = fold.areaBySource[0] + fold.areaBySource[1] + fold.areaBySource[2] + fold.areaBySource[3];
		const double preArea = preFolds.area[0] + preFolds.area[1] + preFolds.area[2];
		std::cout << "  fold area " << name << " (u2): before the weld " << preArea << " (" << preFolds.pairs[0] + preFolds.pairs[1] + preFolds.pairs[2] << " pairs; top/top " << preFolds.area[2] << "), final " << foldArea << " (" << fold.pairs << " pairs)\n";
		// the final fold area is reported against the base, never a ceiling (user 2026-11-28; review k16.7.289 item T). Base = ksim a2d51922 (recipe 90).
		const std::string foldZone = name;
		// Fold 0 (kenshi-k16.7.310), the Hub's zone too since the ruin work (kenshi-k16.7.294, re-measured kenshi-k16.7.315): no fold pair in the zone's tiles, between two meshes either.
		gate(fold.pairs == 0, std::string(name) + ": the final mesh does not fold (no fold pair in its tiles)");
		std::cout << "  final fold area " << name << ": " << foldArea << " u2 (base " << (foldZone == "Hub bar" ? "0" : foldZone == "Heft" ? "106.4" : foldZone == "Hub" ? "198.2" : foldZone == "Hub east" ? "79.9" : foldZone == "Heft with a stood TwoStorey" ? "318.8" : "not measured") << "; reported, not gated)\n";
		if (!stood)
		{
			double shippedArea = 0, topsArea = 0, shippedOutdoor = 0;
			std::string verdict;
			const FoldCensus floor = shippedFloor(dataDir, name, cell);
			shippedArea = shippedTotal(dataDir, terrain, cell, shippedOutdoor, verdict);
			const double oursArea = meshArea(whole, report.topPolys, &topsArea);
			std::cout << "  walkable area " << name << " (u2, xz): ours " << oursArea << " (tops " << topsArea << ", ground " << oursArea - topsArea << "), shipped total (outdoor " << shippedOutdoor << " + interiors) " << shippedArea << ", shipped zone hash " << verdict
				<< ", ours / shipped " << (shippedArea > 0 ? oursArea / shippedArea : 0.0) << "\n";
			// R1 acceptance: the converter does not fold a clean mesh by itself (no pair of polygons of one face)
			floorOneFace = floor.bySource[0]; // asserted at the end of the zone, after the rest of the census has printed
		}
		std::cout << "  fold census " << name << ": " << fold.pairs << " overlapping polygon pairs (> 0.01 u^2), worst " << fold.worst << " u^2 " << fold.where << "\n";
		std::cout << "  final fold pairs from one welded face: " << fold.sameFace << " of " << fold.pairs << "; above 0.25 u2 (over the 1/8 u quantization noise): " << fold.over025 << ", above 1 u2: " << fold.over1 << "; faces nativeTiles left out (not simple) " << report.nativeFanned << "; placed on their own corners " << report.nativeOwnCorners << "; repaired by union " << report.nativeRepaired << ", worst height step vs nearest corner " << report.nativeRepairStep << " u\n";
		{
			std::size_t flat = 0;
			const std::size_t zeroFinal = zeroAreaPolys(whole, name, &flat);
			std::cout << "  zero-area (< 0.01 u2) " << name << ": faces before weld " << zeroAreaFaces(report.preWeldWorld, "preWeld") << ", after weld " << zeroAreaFaces(report.weldedWorld, "welded") << ", polygons after nativeTiles " << zeroFinal << ", of them with no area at all " << flat << "\n";
			// Before kenshi-k16.7.236 nativeTiles kept every quantization sliver as a bridge: 247 / 176 / 52 / 19 / 250 in Heft / Hub / Hub east / Hub bar / stood TwoStorey.
			// Now only a sliver an edge needs for its partner stays (a collinear bridge across a T-junction nothing else joins); the bound is the measured 52 / 42 / 13 / 6 / 53 plus slack.
			// without the 0.25 u collapse a face a few lattice steps across stays a polygon (kenshi-k16.7.300): the bridges are the ones with no area at all
			// and since kenshi-k16.7.306 none is made: a generated mesh is cut and triangulated on the lattice, every triangle has area
			gate(flat == 0, std::string(name) + ": nativeTiles makes no polygon without area");
		}
		for (std::size_t i = 0; i < report.fannedFaces.size() && i < 4; ++i)
		{
			const knav::native::Mesh& w = report.finalWorld /* fannedFaces index the mesh nativeTiles got */;
			const knav::native::Face& face = w.faces[report.fannedFaces[i]];
			std::cout << "    left-out face " << report.fannedFaces[i] << " top " << face.top << ":";
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& v = w.vertices[w.edges[face.startEdge + k].a];
				std::cout << " (" << v[0] << "," << v[1] << "," << v[2] << ")";
			}
			std::cout << "\n";
		}
		{
			// how big the left-out faces are: shoelace area (u2) of each in xz, the largest and the count over 0.1 / 1 u2
			const knav::native::Mesh& w = report.finalWorld /* fannedFaces index the mesh nativeTiles got */;
			double biggest = 0;
			std::size_t over01 = 0, over1 = 0;
			for (const std::uint32_t f : report.fannedFaces)
			{
				double area2 = 0;
				for (std::uint32_t k = 0; k < w.faces[f].numEdges; ++k)
				{
					const auto& p = w.vertices[w.edges[w.faces[f].startEdge + k].a];
					const auto& q = w.vertices[w.edges[w.faces[f].startEdge + (k + 1) % w.faces[f].numEdges].a];
					area2 += p[0] * q[2] - q[0] * p[2];
				}
				const double area = std::fabs(area2) / 2;
				double perim = 0;
				for (std::uint32_t k = 0; k < w.faces[f].numEdges; ++k)
				{
					const auto& p = w.vertices[w.edges[w.faces[f].startEdge + k].a];
					const auto& q = w.vertices[w.edges[w.faces[f].startEdge + (k + 1) % w.faces[f].numEdges].a];
					perim += std::hypot(q[0] - p[0], q[2] - p[2]);
				}
				std::cout << "    left-out face " << f << " top " << (int)w.faces[f].top << " corners " << w.faces[f].numEdges << " net area " << area << " width " << 4 * area / perim << "\n";
				biggest = std::max(biggest, area);
				over01 += area > 0.1;
				over1 += area > 1;
			}
			std::cout << "  left-out faces by area (net shoelace u2): largest " << biggest << ", above 0.1: " << over01 << ", above 1: " << over1 << " of " << report.fannedFaces.size() << "\n";
		}
		gate(report.nativeFanned == 0, std::string(name) + ": nativeTiles leaves no face out (a hole in walkable ground)");
		std::cout << "  welded mesh faces with a reflex corner " << report.reflexFaces << ", with a self-overlapping fan " << report.selfOverlapFaces << " of " << report.groundFaces << "\n";
		static const char* const kClass[3] = { "ground/ground", "ground/top", "top/top" };
		std::cout << "  COINCIDENT folds (overlap within 0.3 u of height) " << name << ": ground/ground " << fold.coinByClass[0] << " (worst " << fold.coinWorst[0] << " u2 " << fold.coinWhere[0] << "), ground/top " << fold.coinByClass[1]
			<< " (worst " << fold.coinWorst[1] << " u2 " << fold.coinWhere[1] << "), top/top " << fold.coinByClass[2] << " (worst " << fold.coinWorst[2] << " u2 " << fold.coinWhere[2] << "); by source one face " << fold.coinBySource[0] << ", not overlapping "
			<< fold.coinBySource[1] << ", overlapping " << fold.coinBySource[2] << ", other " << fold.coinBySource[3] << "\n";
		// the one zone at 0 stays at 0 (kenshi-k16.7.229); the others are measured, not asserted, until the top/top class is fixed
		if (std::string(name) == "Hub bar")
			gate(fold.coinByClass[0] + fold.coinByClass[1] + fold.coinByClass[2] == 0, std::string(name) + ": no coincident-height fold pair in the final mesh");
		for (int s = 0; s < 4; ++s)
			std::cout << "    coincident by tile border (<0.25 / <2 / <8 / farther u) source " << s << ": " << fold.coinByBorder[s][0] << " / " << fold.coinByBorder[s][1] << " / " << fold.coinByBorder[s][2] << " / " << fold.coinByBorder[s][3] << "\n";
		{
			static const char* const kSource[4] = { "one face", "two faces not overlapping", "two faces overlapping", "other" };
			for (int s = 0; s < 4; ++s)
				std::cout << "    by tile border (<0.25 / <2 / <8 / farther u) " << kSource[s] << ": " << fold.byBorder[s][0] << " / " << fold.byBorder[s][1] << " / " << fold.byBorder[s][2] << " / " << fold.byBorder[s][3] << "\n";
		}
		for (int c = 0; c < 3; ++c)
			std::cout << "    " << kClass[c] << ": " << fold.byClass[c] << " pairs, worst " << fold.worstByClass[c] << " u^2 " << fold.whereByClass[c] << fold.shapeByClass[c] << "\n";
		for (const auto& [stage, mesh] : { std::pair<const char*, const knav::native::Mesh*>{ "before weld", &report.preWeldWorld }, { "after weld", &report.weldedWorld } })
		{
			const std::size_t crossed = selfCrossing(*mesh, stage);
			if (mesh == &report.weldedWorld)
				gate(crossed == 0, std::string(name) + ": the welded mesh has no self-crossing face");
			if (mesh == &report.weldedWorld)
				std::cout << "  weld cuts refused (would cross): " << report.weldCutRefused << "\n";
			const FaceFolds ff = faceFolds(*mesh);
			std::cout << "  face folds " << name << " " << stage << " (exact):";
			for (int c = 0; c < 3; ++c)
				std::cout << " " << kClass[c] << " " << ff.pairs[c] << " (worst " << ff.worst[c] << " u2 " << ff.where[c] << ")";
			std::cout << "\n";
		}
		// the welded mesh's faces over each class's worst point: is the overlap already there before nativeTiles?
		for (int c = 0; c < 3; ++c)
		{
			const auto& at = fold.atByClass[c];
			const knav::native::Mesh& w = report.weldedWorld;
			for (std::size_t f = 0; f < w.faces.size(); ++f)
			{
				const knav::native::Face& face = w.faces[f];
				bool inside = false;
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const auto& a = w.vertices[w.edges[face.startEdge + k].a];
					const auto& b = w.vertices[w.edges[face.startEdge + (k + 1) % face.numEdges].a];
					if ((a[2] > at[1]) != (b[2] > at[1]) && at[0] < a[0] + (at[1] - a[2]) / (b[2] - a[2]) * (b[0] - a[0]))
						inside = !inside;
				}
				if (!inside)
					continue;
				std::cout << "    welded face " << f << " over " << kClass[c] << " worst point, top " << face.top << ":";
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const auto& a = w.vertices[w.edges[face.startEdge + k].a];
					std::cout << " (" << a[0] << "," << a[1] << "," << a[2] << ")";
				}
				std::cout << "\n";
			}
		}
		{
			// the tile-side edges Detour linked to nothing (kenshi-k16.7.306): one under 0.02 u long cannot be linked (Detour shrinks both ends by 0.01 u)
			const knav::NavConfig sideCfg = knav::configForWorldZones(cell, cell);
			std::size_t unlinked = 0, shortOnes = 0;
			for (const knav::BakedTile& baked : whole.tiles())
			{
				const dtMeshTile* tile = whole.detour().getTileAt(baked.x, baked.z, 0);
				for (int p = 0; tile != nullptr && p < tile->header->polyCount; ++p)
				{
					const dtPoly& poly = tile->polys[p];
					for (int k = 0; k < poly.vertCount; ++k)
					{
						if (!(poly.neis[k] & DT_EXT_LINK))
							continue;
						bool linked = false;
						for (unsigned int l = poly.firstLink; l != DT_NULL_LINK; l = tile->links[l].next)
							linked = linked || tile->links[l].edge == k;
						if (linked)
							continue;
						const float* a = &tile->verts[poly.verts[k] * 3];
						const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
						const double len = std::hypot(b[0] - a[0], b[2] - a[2]);
						// the window's own rim has no neighbour tile here
						const bool rim = baked.x == sideCfg.window.x0 && a[0] == b[0] && a[0] == tile->header->bmin[0];
						if (rim || (baked.x == sideCfg.window.x1 && a[0] == b[0] && a[0] == tile->header->bmax[0]) || (baked.z == sideCfg.window.z0 && a[2] == b[2] && a[2] == tile->header->bmin[2])
							|| (baked.z == sideCfg.window.z1 && a[2] == b[2] && a[2] == tile->header->bmax[2]))
							continue;
						++unlinked;
						shortOnes += len < 0.021;
						if (unlinked <= 12)
							std::cout << std::setprecision(10) << "    unlinked tile-side edge, tile " << baked.x << "," << baked.z << " poly " << p << ": (" << a[0] << "," << a[1] << "," << a[2] << ") -> (" << b[0] << "," << b[1] << "," << b[2] << "), " << len << " u\n" << std::setprecision(6);
					}
				}
			}
			std::cout << "  tile-side edges " << name << " inside the window that Detour linked to nothing: " << unlinked << ", of them under 0.021 u long " << shortOnes << "\n";
			gate(shortOnes == 0, std::string(name) + ": no tile-side edge is too short for Detour to link");
		}
		if (std::string(name) == "Hub bar")
			spotReport(whole, "barDoor", -50620, -1156, 9);
		if (cell.x == 46 && cell.z == 16)
		{
			spotReport(whole, "828a", 67037, -72177, 6);
			spotReport(whole, "828b", 67095, -72169, 6);
			spotReport(whole, "828c", 67086, -72160, 4);
			// is each spot on the mesh? (the nearest walkable point in xz, within 40 u)
			const knav::NavQuery spotQuery(whole);
			for (const std::array<float, 3> spot : { std::array<float, 3>{ 67037, 1270, -72177 }, { 67095, 1270, -72169 }, { 67086, 1270, -72160 } })
			{
				knav::Point hit{};
				const bool found = spotQuery.nearestPointXZ(spot, 40.0f, hit);
				std::cout << "    828 spot " << spot[0] << "," << spot[2] << ": nearest walkable " << (found ? std::hypot(hit[0] - spot[0], hit[2] - spot[2]) : -1.0) << " u at y " << (found ? hit[1] : 0.0) << "\n";
			}
			// the route the field trace walked: from where the Wanderer was ordered to the 828b point, and from the pin to it
			for (const std::array<float, 3> from : { std::array<float, 3>{ 67113.33f, 1250, -72102.62f }, { 67086, 1248, -72160 } })
			{
				knav::Point start{}, end{};
				spotQuery.nearestPointXZ(from, 40.0f, start);
				spotQuery.nearestPointXZ({ 67095, 1284, -72169 }, 40.0f, end);
				const knav::PathResult path = spotQuery.findPath(start, end, { 4, 6, 4 });
				std::cout << "    828 path from " << from[0] << "," << from[2] << " (y " << start[1] << ") to 828b (y " << end[1] << "): found " << path.found << " complete " << path.complete << " length " << path.length << " points " << path.points.size() << ":";
				for (const knav::Point& pt : path.points)
					std::cout << " (" << pt[0] << "," << pt[1] << "," << pt[2] << ")";
				std::cout << "\n";
			}
		}
	}
	useNodeCensus(dataDir, terrain, name, cell, tiles);
	// Heft's shipped mesh keeps two one-face pairs (0.1 u2 together): zero-width bridge triangles of a collinear remainder lying along their face's neighbour piece
	if (floorOneFace > (cell.x == 46 && cell.z == 16 ? 2u : 0u))
		floorFailures.push_back(std::string(name) + ": " + std::to_string(floorOneFace) + " one-face fold pairs");
	// The 512-polygon cap is REPORTED, not asserted (kenshi-k16.7.189, ksim 2026-11-25 F6: tops are 92 % of Heft's faces): tiles over it are left out of the mesh.
	if (report.overfullTiles != 0)
		std::cout << "  OVER THE CAP: " << report.overfullTiles << " tiles left out of the mesh\n";
	knav::ZoneGenReport again;
	double ms2 = 0;
	const std::vector<knav::BakedTile> second = bake(dataDir, terrain, cell, again, ms2, stood);
	gate(second.size() == tiles.size(), std::string(name) + ": the bake is the same twice (tile count)");
	for (std::size_t i = 0; i < tiles.size() && i < second.size(); ++i)
		gate(tiles[i].x == second[i].x && tiles[i].z == second[i].z && tiles[i].data == second[i].data, std::string(name) + ": the bake is the same twice (tile bytes)");
}

// The use nodes (bed, seat, machine, counter: where a user stands) of every building of the zone against the new mesh (kenshi-k16.7.189, ksim 815): a node
// is off the mesh when no walkable point lies within 0.75 u of it in the xz plane. Counts per zone and the worst ones by building.
void useNodeCensus(const std::string& dataDir, const kworld::Heightmap& terrain, const char* name, kworld::ZoneCell cell, std::vector<knav::BakedTile> tiles)
{
	const knav::AreaGeometry area = knav::gatherArea(dataDir, terrain, cell, cell);
	const knav::NavMesh mesh = knav::NavMesh::fromTiles(knav::configForWorldZones(cell, cell), std::move(tiles));
	const knav::NavQuery query(mesh);
	// KNAV_POLY_DUMP="X0 Z0 X1 Z1": our polygons whose box meets the rectangle, with their provenance flags (a trace of where a face of the reference is missing in ours)
	if (const char* box = std::getenv("KNAV_POLY_DUMP"))
	{
		double b[4] = {};
		std::sscanf(box, "%lf %lf %lf %lf", &b[0], &b[1], &b[2], &b[3]);
		for (const knav::BakedTile& baked : mesh.tiles())
		{
			const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
			if (!tile)
				continue;
			for (int p = 0; p < tile->header->polyCount; ++p)
			{
				const dtPoly& poly = tile->polys[p];
				double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* v = &tile->verts[poly.verts[k] * 3];
					x0 = std::min<double>(x0, v[0]); x1 = std::max<double>(x1, v[0]); z0 = std::min<double>(z0, v[2]); z1 = std::max<double>(z1, v[2]);
				}
				if (x1 < b[0] || x0 > b[2] || z1 < b[1] || z0 > b[3])
					continue;
				std::cout << "    poly " << baked.x << "," << baked.z << "/" << p << (poly.flags & knav::kTopFlag ? " top" : "") << (poly.flags & knav::kInteriorFlag ? " interior" : "") << ":";
				for (int k = 0; k < poly.vertCount; ++k)
					std::cout << " (" << tile->verts[poly.verts[k] * 3] << " " << tile->verts[poly.verts[k] * 3 + 1] << " " << tile->verts[poly.verts[k] * 3 + 2] << ")";
				std::cout << "\n";
			}
		}
	}
	// the shipped meshes of the zone (outdoor and every interior), to ask whether the original has walkable at a node (kenshi-k16.7.316): a face whose xz
	// outline lies within 0.75 u of it and whose vertex heights, widened by 2 u, hold the node's y
	// KNAV_REFPACK=FILE: the original's regenerated meshes (the reference pack) as the shipped side: the shipped tiles of a stale zone are no reference
	const char* refPack = std::getenv("KNAV_REFPACK");
	const std::vector<knav::native::Mesh> shippedMeshes = refPack != nullptr ? knav::native::loadRefPackZone(refPack, cell.x, cell.z) : knav::native::loadTile(knav::native::navtilesDir(dataDir), cell.x, cell.z);
	const auto shippedHas = [&](const std::array<float, 3>& node)
	{
		for (const knav::native::Mesh& m : shippedMeshes)
			for (const knav::native::Face& f : m.faces)
			{
				double lo = 1e18, hi = -1e18, best = 1e18;
				bool inside = false;
				for (std::uint32_t k = 0; k < f.numEdges; ++k)
				{
					const auto& a = m.vertices[m.edges[f.startEdge + k].a];
					const auto& b = m.vertices[m.edges[f.startEdge + (k + 1) % f.numEdges].a];
					lo = std::min(lo, a[1]);
					hi = std::max(hi, a[1]);
					const double ex = b[0] - a[0], ez = b[2] - a[2], len2 = ex * ex + ez * ez;
					const double t = len2 > 0 ? std::clamp(((node[0] - a[0]) * ex + (node[2] - a[2]) * ez) / len2, 0.0, 1.0) : 0.0;
					best = std::min(best, std::hypot(a[0] + t * ex - node[0], a[2] + t * ez - node[2]));
					if ((a[2] > node[2]) != (b[2] > node[2]) && node[0] < a[0] + (node[2] - a[2]) * ex / ez)
						inside = !inside;
				}
				if ((inside || best <= 0.75) && node[1] >= lo - 2.0 && node[1] <= hi + 2.0)
					return true;
			}
		return false;
	};
	// KNAV_REF_AT="X Z [R]": the reference's faces over the point (within R, default 0): mesh (world or interior info), face, y at the nearest corner span
	if (const char* at = std::getenv("KNAV_REF_AT"))
	{
		double px = 0, pz = 0, r = 0;
		std::sscanf(at, "%lf %lf %lf", &px, &pz, &r);
		for (const knav::native::Mesh& m : shippedMeshes)
			for (std::size_t fi = 0; fi < m.faces.size(); ++fi)
			{
				const knav::native::Face& f = m.faces[fi];
				bool inside = false;
				double lo = 1e18, hi = -1e18;
				for (std::uint32_t k = 0; k < f.numEdges; ++k)
				{
					const auto& a = m.vertices[m.edges[f.startEdge + k].a];
					const auto& b = m.vertices[m.edges[f.startEdge + (k + 1) % f.numEdges].a];
					lo = std::min(lo, a[1]);
					hi = std::max(hi, a[1]);
					if ((a[2] > pz) != (b[2] > pz) && px < a[0] + (pz - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
						inside = !inside;
				}
				if (inside)
					std::cout << "    REF_AT " << px << "," << pz << ": " << (m.interior() ? "interior " + m.info : std::string("world")) << " face " << fi << " y " << lo << ".." << hi << " corners " << f.numEdges << "\n";
			}
		(void)r;
	}
	// KNAV_REF_EXTRA=1: where our ground (not a top, not an interior) lies and the reference has no face at all (any mesh, xz), sampled every 4 u: the cells
	// grouped by the buildings whose shape boxes stand over them, with the shapes' lowest bottom and highest top over our ground there (kenshi-k16.7.358)
	if (std::getenv("KNAV_REF_EXTRA"))
	{
		const double step = 4.0;
		std::unordered_map<std::int64_t, std::vector<std::pair<const knav::native::Mesh*, std::size_t>>> grid;
		const auto key = [&](std::int64_t i, std::int64_t j) { return i * 1000003 + j; };
		for (const knav::native::Mesh& m : shippedMeshes)
			for (std::size_t fi = 0; fi < m.faces.size(); ++fi)
			{
				const knav::native::Face& f = m.faces[fi];
				double x0 = 1e18, x1 = -1e18, z0 = 1e18, z1 = -1e18;
				for (std::uint32_t k = 0; k < f.numEdges; ++k)
				{
					const auto& a = m.vertices[m.edges[f.startEdge + k].a];
					x0 = std::min(x0, a[0]); x1 = std::max(x1, a[0]); z0 = std::min(z0, a[2]); z1 = std::max(z1, a[2]);
				}
				for (std::int64_t i = (std::int64_t)std::floor(x0 / 32); i <= (std::int64_t)std::floor(x1 / 32); ++i)
					for (std::int64_t j = (std::int64_t)std::floor(z0 / 32); j <= (std::int64_t)std::floor(z1 / 32); ++j)
						grid[key(i, j)].push_back({ &m, fi });
			}
		const auto refHas = [&](double px, double pz)
		{
			const auto it = grid.find(key((std::int64_t)std::floor(px / 32), (std::int64_t)std::floor(pz / 32)));
			if (it == grid.end())
				return false;
			for (const auto& [m, fi] : it->second)
			{
				const knav::native::Face& f = m->faces[fi];
				bool inside = false;
				for (std::uint32_t k = 0; k < f.numEdges; ++k)
				{
					const auto& a = m->vertices[m->edges[f.startEdge + k].a];
					const auto& b = m->vertices[m->edges[f.startEdge + (k + 1) % f.numEdges].a];
					if ((a[2] > pz) != (b[2] > pz) && px < a[0] + (pz - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
						inside = !inside;
				}
				if (inside)
					return true;
			}
			return false;
		};
		struct Cell { std::size_t n = 0; std::map<std::string, std::array<double, 2>> over; double y = 0; };
		std::map<std::pair<std::int64_t, std::int64_t>, Cell> cells;
		std::size_t total = 0, missing = 0;
		for (const knav::BakedTile& baked : mesh.tiles())
		{
			const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
			if (!tile)
				continue;
			for (int p = 0; p < tile->header->polyCount; ++p)
			{
				const dtPoly& poly = tile->polys[p];
				if (poly.flags & (knav::kTopFlag | knav::kInteriorFlag))
					continue;
				double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30, ym = 0;
				for (int k = 0; k < poly.vertCount; ++k)
				{
					const float* v = &tile->verts[poly.verts[k] * 3];
					x0 = std::min<double>(x0, v[0]); x1 = std::max<double>(x1, v[0]); z0 = std::min<double>(z0, v[2]); z1 = std::max<double>(z1, v[2]);
					ym += v[1] / poly.vertCount;
				}
				for (double px = std::ceil(x0 / step) * step; px <= x1; px += step)
					for (double pz = std::ceil(z0 / step) * step; pz <= z1; pz += step)
					{
						int pos = 0, neg = 0;
						for (int k = 0; k < poly.vertCount; ++k)
						{
							const float* a = &tile->verts[poly.verts[k] * 3];
							const float* b = &tile->verts[poly.verts[(k + 1) % poly.vertCount] * 3];
							const double c = (b[0] - a[0]) * (pz - a[2]) - (b[2] - a[2]) * (px - a[0]);
							pos += c > 0;
							neg += c < 0;
						}
						if (pos && neg)
							continue;
						++total;
						if (refHas(px, pz))
							continue;
						++missing;
						Cell& c = cells[{ (std::int64_t)std::floor(px / 64), (std::int64_t)std::floor(pz / 64) }];
						++c.n;
						c.y = ym;
						for (const auto& building : area.buildings)
						{
							if (!building.shapes)
								continue;
							for (const kworld::WorldShape& shape : *building.shapes)
								if (px >= shape.min[0] && px <= shape.max[0] && pz >= shape.min[2] && pz <= shape.max[2])
								{
									auto it = c.over.try_emplace(building.id + (building.mask ? "(mask)" : "(nomask") + (building.mask ? "" : std::string(" mode ") + std::to_string((int)building.nav.pathMode) + " iterr " + std::to_string((int)building.nav.interiorTerrain) + ")"), std::array<double, 2>{ 1e18, -1e18 }).first;
									it->second[0] = std::min<double>(it->second[0], shape.min[1] - ym);
									it->second[1] = std::max<double>(it->second[1], shape.max[1] - ym);
								}
						}
					}
			}
		}
		std::cout << "    REF_EXTRA " << name << ": our ground samples " << total << ", with no reference face (any mesh) " << missing << " (" << missing * step * step << " u2)\n";
		std::vector<std::pair<std::size_t, std::pair<std::int64_t, std::int64_t>>> order;
		for (const auto& [at, c] : cells)
			order.push_back({ c.n, at });
		std::sort(order.rbegin(), order.rend());
		for (std::size_t i = 0; i < order.size() && i < 25; ++i)
		{
			const Cell& c = cells[order[i].second];
			std::cout << "    REF_EXTRA cell " << order[i].second.first * 64 << "," << order[i].second.second * 64 << " (64 u) " << c.n * step * step << " u2 at y " << c.y << "; shape boxes over:";
			for (const auto& [id, h] : c.over)
				std::cout << " " << id << " [" << h[0] << " .. " << h[1] << "]";
			std::cout << "\n";
		}
	}
	// KNAV_FURN_CENSUS: every furniture shape's box centre at its base height: does the reference walk it (inside a face, y within 1.5 u)?
	if (std::getenv("KNAV_FURN_CENSUS"))
	{
		std::size_t furn[2][2] = {};
		std::map<std::string, std::array<std::size_t, 2>> furnBy;
		for (const auto& building : area.buildings)
		{
			if (!building.shapes)
				continue;
			for (const kworld::WorldShape& shape : *building.shapes)
			{
				if (!shape.furniture)
					continue;
				const std::array<float, 3> centre{ (shape.min[0] + shape.max[0]) / 2, shape.min[1] + 0.3f, (shape.min[2] + shape.max[2]) / 2 };
				const kworld::ZoneCell at = kworld::zoneCellOf(centre[0], centre[2]);
				if (at.x != cell.x || at.z != cell.z)
					continue;
				bool walked = false;
				for (const knav::native::Mesh& m : shippedMeshes)
					for (const knav::native::Face& f : m.faces)
					{
						bool inside = false;
						double lo = 1e18, hi = -1e18;
						for (std::uint32_t k = 0; k < f.numEdges; ++k)
						{
							const auto& a = m.vertices[m.edges[f.startEdge + k].a];
							const auto& b = m.vertices[m.edges[f.startEdge + (k + 1) % f.numEdges].a];
							lo = std::min(lo, a[1]);
							hi = std::max(hi, a[1]);
							if ((a[2] > centre[2]) != (b[2] > centre[2]) && centre[0] < a[0] + (centre[2] - a[2]) * (b[0] - a[0]) / (b[2] - a[2]))
								inside = !inside;
						}
						walked = walked || (inside && centre[1] >= lo - 1.5 && centre[1] <= hi + 1.5);
					}
				++furn[shape.use == kworld::NavUse::Obstacle ? 0 : 1][walked];
				if (shape.use == kworld::NavUse::Obstacle)
					++furnBy[building.id][walked];
				if (std::getenv("KNAV_FURN_LIST"))
					std::cout << "    furn " << building.id << " (" << building.placed.buildingID << ") walked " << walked << " use " << static_cast<int>(shape.use) << " tris " << shape.indices.size() / 3 << " size " << std::lround(shape.max[0] - shape.min[0]) << "x" << std::lround(shape.max[1] - shape.min[1]) << "x" << std::lround(shape.max[2] - shape.min[2]) << " at " << centre[0] << " " << centre[1] << " " << centre[2] << " layout " << building.placed.interiorLayout << "\n";
			}
		}
		for (const auto& [id, c] : furnBy)
			if (c[1] > 0)
				std::cout << "    furniture walked in " << id << ": " << c[1] << " of " << c[0] + c[1] << "\n";
		std::cout << "  furniture census " << name << ": obstacle shapes, reference does not walk their centre " << furn[0][0] << ", walks it " << furn[0][1] << "; other uses " << furn[1][0] << " / " << furn[1][1] << "\n";
	}
	struct Off
	{
		double distance;
		std::string id;
		std::string record;
		knav::Point at;
		bool shipped = false; // the shipped navtiles have walkable at the node
		bool floorUnder = false; // a shape of the building has its top within 2 u under the node (xz inside its box)
		bool upperUnder = false; // ... and it is an upperPart / keepInside shape
		bool inShell = false; // the node lies inside the box of a non-furniture shape (a solid, data)
		double dy; // the xz-nearest mesh height minus the node's (1e9: no mesh within 8 u)
	};
	const kworld::WorldShape* lastDumped = nullptr;
	std::vector<Off> off;
	std::size_t nodes = 0, buildings = 0, buildingsOff = 0, wrongLayer = 0, dyBins[6] = {};
	for (const auto& building : area.buildings)
	{
		if (!building.shapes)
			continue;
		++buildings;
		std::size_t offHere = 0;
		// the nodes sit on the furniture shapes, not the shell (the first shape): every shape, each shared list once
		const std::vector<std::array<float, 3>>* seen = nullptr;
		for (const kworld::WorldShape& shape : *building.shapes)
		{
			if (!shape.useNodes || shape.useNodes.get() == seen)
				continue;
			seen = shape.useNodes.get();
			for (const std::array<float, 3>& node : *shape.useNodes)
			{
				const kworld::ZoneCell at = kworld::zoneCellOf(node[0], node[2]);
				if (at.x != cell.x || at.z != cell.z)
					continue;
				++nodes;
				knav::Point hit{};
				const double far = query.nearestPointXZ(node, 8.0f, hit) ? std::hypot(hit[0] - node[0], hit[2] - node[2]) : 1e9;
				// y too (kenshi-k16.7.316): the nearest walkable point of this node's own layer, within kLayer of its height
				const float y = node[1];
				knav::Point hitY{};
				const double farY = query.nearestPointXZ(node, 8.0f, hitY, [&](const knav::PolyLoc& loc) { return std::fabs(loc.point[1] - y) <= 2.0f; })
					? std::hypot(hitY[0] - node[0], hitY[2] - node[2]) : 1e9;
				if (far <= 0.75)
					++dyBins[std::min<std::size_t>(5, static_cast<std::size_t>(std::fabs(hit[1] - y) / 0.5f))];
				wrongLayer += far <= 0.75 && farY > 0.75;
				if (farY > 0.75)
				{
					Off o{ farY, building.id, building.placed.buildingID, node, shippedHas(node), false, false, false, far > 8.0 ? 1e9 : hit[1] - y };
					for (const kworld::WorldShape& under : *building.shapes)
					{
						const bool xzIn = node[0] >= under.min[0] && node[0] <= under.max[0] && node[2] >= under.min[2] && node[2] <= under.max[2];
						if (!xzIn)
							continue;
						if (under.max[1] <= y + 0.1f && under.max[1] >= y - 2.0f)
						{
							if (o.shipped && std::getenv("KNAV_NODE_TRACE"))
								std::cout << "    node-under " << building.id << " (" << building.placed.buildingID << ") node (" << node[0] << " " << node[1] << " " << node[2] << ") shape box (" << under.min[0] << " " << under.min[1] << " " << under.min[2] << ")-(" << under.max[0] << " " << under.max[1] << " " << under.max[2] << ") use " << static_cast<int>(under.use) << " closed " << under.closed << " solid " << under.solid << " furniture " << under.furniture << " upper " << under.upperPart << " keepInside " << (under.keepInside != nullptr) << " tris " << under.indices.size() / 3 << "\n";
							if (o.shipped && std::getenv("KNAV_NODE_TRACE") && std::getenv("KNAV_NODE_TRIS") && &under != lastDumped)
							{
								lastDumped = &under;
								for (std::size_t t = 0; t + 2 < under.indices.size(); t += 3)
								{
									const float* p0 = &under.vertices[3 * under.indices[t]];
									const float* p1 = &under.vertices[3 * under.indices[t + 1]];
									const float* p2 = &under.vertices[3 * under.indices[t + 2]];
									const float nx = (p1[1] - p0[1]) * (p2[2] - p0[2]) - (p1[2] - p0[2]) * (p2[1] - p0[1]);
									const float ny = (p1[2] - p0[2]) * (p2[0] - p0[0]) - (p1[0] - p0[0]) * (p2[2] - p0[2]);
									const float nz = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p1[1] - p0[1]) * (p2[0] - p0[0]);
									const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
									std::cout << "      tri ny " << (len > 0 ? ny / len : 0) << " (" << p0[0] << " " << p0[1] << " " << p0[2] << ") (" << p1[0] << " " << p1[1] << " " << p1[2] << ") (" << p2[0] << " " << p2[1] << " " << p2[2] << ")\n";
								}
							}
							o.floorUnder = true;
							o.upperUnder = o.upperUnder || under.upperPart || under.keepInside;
						}
						if (o.shipped && std::getenv("KNAV_NODE_TRACE") && std::getenv("KNAV_NODE_OVER") && under.max[1] > y - 0.1f && under.min[1] < y + 3.0f)
						{
						{
							double best = 1e30;
							for (std::size_t t = 0; t + 2 < under.indices.size(); t += 3)
							{
								const float* q[3] = { &under.vertices[3 * under.indices[t]], &under.vertices[3 * under.indices[t + 1]], &under.vertices[3 * under.indices[t + 2]] };
								bool in = true;
								for (int k = 0; k < 3; ++k)
								{
									const float* u = q[k]; const float* v = q[(k + 1) % 3];
									const double ex = v[0] - u[0], ez = v[2] - u[2], len2 = ex * ex + ez * ez;
									const double tt = len2 > 0 ? std::clamp(((node[0] - u[0]) * ex + (node[2] - u[2]) * ez) / len2, 0.0, 1.0) : 0.0;
									best = std::min(best, std::hypot(u[0] + tt * ex - node[0], u[2] + tt * ez - node[2]));
								}
								const double d0 = (q[1][0] - q[0][0]) * (node[2] - q[0][2]) - (q[1][2] - q[0][2]) * (node[0] - q[0][0]);
								const double d1 = (q[2][0] - q[1][0]) * (node[2] - q[1][2]) - (q[2][2] - q[1][2]) * (node[0] - q[1][0]);
								const double d2 = (q[0][0] - q[2][0]) * (node[2] - q[2][2]) - (q[0][2] - q[2][2]) * (node[0] - q[2][0]);
								in = (d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0);
								if (in) { best = 0; break; }
							}
							std::cout << "      hull-dist " << best << " (ours nearest walkable " << farY << ") ";
						}
							std::cout << "      over node (" << node[0] << " " << node[1] << " " << node[2] << ") shape box (" << under.min[0] << " " << under.min[1] << " " << under.min[2] << ")-(" << under.max[0] << " " << under.max[1] << " " << under.max[2] << ") use " << static_cast<int>(under.use) << " closed " << under.closed << " solid " << under.solid << " furniture " << under.furniture << " upper " << under.upperPart << " tris " << under.indices.size() / 3 << "\n";
						}
						o.inShell = o.inShell || (!under.furniture && under.min[1] < y - 0.1f && under.max[1] > y + 0.1f);
					}
					if (o.shipped && !o.floorUnder && std::getenv("KNAV_NODE_A"))
					{
						// the building's own furniture shapes whose box holds the node in xz and within 3 u in y (the layout furniture the bake cuts)
						std::size_t furn = 0;
						double nearest = 1e30;
						for (const kworld::WorldShape& f : *building.shapes)
						{
							if (!f.furniture || f.max[1] < y - 3.0f || f.min[1] > y + 3.0f)
								continue;
							const double dx = std::max({ f.min[0] - node[0], 0.0f, node[0] - f.max[0] }), dz = std::max({ f.min[2] - node[2], 0.0f, node[2] - f.max[2] });
							nearest = std::min(nearest, std::hypot(dx, dz));
							furn += dx == 0 && dz == 0;
						}
						if (std::getenv("KNAV_NODE_A_SHAPES"))
							for (const kworld::WorldShape& f : *building.shapes)
								if (node[0] >= f.min[0] && node[0] <= f.max[0] && node[2] >= f.min[2] && node[2] <= f.max[2])
								{
									std::cout << "      shape box y " << f.min[1] << ".." << f.max[1] << " x " << f.min[0] << ".." << f.max[0] << " z " << f.min[2] << ".." << f.max[2] << " use " << static_cast<int>(f.use) << " furniture " << f.furniture << " upper " << f.upperPart << " keepInside " << f.keepInside << " tris " << f.indices.size() / 3 << "\n";
									if (f.indices.size() / 3 <= 20 && std::getenv("KNAV_NODE_A_TRIS"))
										for (std::size_t t = 0; t + 2 < f.indices.size(); t += 3)
										{
											const float* p0 = &f.vertices[3 * f.indices[t]];
											const float* p1 = &f.vertices[3 * f.indices[t + 1]];
											const float* p2 = &f.vertices[3 * f.indices[t + 2]];
											const float ny = (p1[2] - p0[2]) * (p2[0] - p0[0]) - (p1[0] - p0[0]) * (p2[2] - p0[2]);
											const float nx = (p1[1] - p0[1]) * (p2[2] - p0[2]) - (p1[2] - p0[2]) * (p2[1] - p0[1]), nz = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p1[1] - p0[1]) * (p2[0] - p0[0]);
											std::cout << "        tri ny " << ny / std::sqrt(nx * nx + ny * ny + nz * nz) << " (" << p0[0] << " " << p0[1] << " " << p0[2] << ") (" << p1[0] << " " << p1[1] << " " << p1[2] << ") (" << p2[0] << " " << p2[1] << " " << p2[2] << ")\n";
										}
								}
						std::cout << "    a-node " << building.id << " (" << building.placed.buildingID << ") (" << node[0] << " " << node[1] << " " << node[2] << ") ours nearest " << farY
							<< " furniture box holds it " << furn << " nearest furniture box " << nearest << "\n";
					}
					off.push_back(std::move(o));
					++offHere;
				}
			}
		}
		buildingsOff += offHere != 0;
	}
	std::cout << "  use-node |dy| to the xz-nearest mesh, 0.5 u bins (last = 2.5+):";
	for (const std::size_t bin : dyBins)
		std::cout << " " << bin;
	std::cout << "\n";
	std::sort(off.begin(), off.end(), [](const Off& a, const Off& b) { return a.distance > b.distance; });
	std::cout << "  use-node census " << name << " " << cell.x << "," << cell.z << ": " << nodes << " nodes in " << buildings << " buildings, " << off.size() << " off the mesh (" << buildingsOff
		<< " buildings), " << std::count_if(off.begin(), off.end(), [](const Off& o) { return o.distance > 8.0; }) << " with no mesh within 8 u, " << std::count_if(off.begin(), off.end(), [](const Off& o) { return o.distance <= 8.0; }) << " within 8 u (y within 2 u; " << wrongLayer << " of them have mesh in xz only over another layer)\n";
	// traced by building (kenshi-k16.7.316): count, node heights, and what the mesh has under them: no mesh at all within 8 u (an unbaked interior, a
	// solid), a layer far above / below (a floor top not walkable, a missing storey), or one near (a node off a furniture edge)
	struct Group
	{
		std::size_t n = 0, noMesh = 0, near = 0, far = 0, shipped = 0, mine = 0, mineFloor = 0, mineUpper = 0, mineNoFloor = 0, mineShell = 0, gapShell = 0;
		double y0 = 1e9, y1 = -1e9;
	};
	std::map<std::string, Group> groups;
	for (const Off& o : off)
	{
		Group& g = groups[o.id + " (" + o.record + ")"];
		++g.n;
		(o.dy > 1e8 ? g.noMesh : std::fabs(o.dy) < 8.0 ? g.near : g.far) += 1;
		g.shipped += o.shipped;
		if (o.shipped)
		{
			++g.mine;
			g.mineFloor += o.floorUnder;
			g.mineUpper += o.upperUnder;
			g.mineNoFloor += !o.floorUnder;
			g.mineShell += o.inShell;
		} else {
			g.gapShell += o.inShell;
		}
		g.y0 = std::min<double>(g.y0, o.at[1]);
		g.y1 = std::max<double>(g.y1, o.at[1]);
	}
	for (const auto& [key, g] : groups)
		std::cout << "    group " << key << ": " << g.n << " nodes, y " << g.y0 << ".." << g.y1 << ", no mesh at any height " << g.noMesh << ", another layer " << g.far << ", same layer " << g.near << "\n        (a) mesh fault, shipped has walkable at the node: " << g.mine << " (a shape's top under it " << g.mineFloor << ", of those upperPart/keepInside " << g.mineUpper
			<< ", no shape top under it " << g.mineNoFloor << ", inside a non-furniture shape's box " << g.mineShell << "); (b) shipped has none either: " << g.n - g.mine << " (inside a shell box " << g.gapShell << ")\n";
	for (std::size_t i = 0; i < off.size() && i < 20; ++i)
		std::cout << "    " << off[i].id << " (" << off[i].record << ") node (" << off[i].at[0] << " " << off[i].at[1] << " " << off[i].at[2] << ") nearest walkable " << off[i].distance << " u\n";
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		if (argc > 1)
		{
			// a report run over other zones (heavy lane): knav_cutover X,Z [X,Z ...]
			reportRun = true;
			for (int i = 1; i < argc; ++i)
			{
				kworld::ZoneCell cell;
				if (std::sscanf(argv[i], "%d,%d", &cell.x, &cell.z) != 2)
					throw std::runtime_error(std::string("not a zone: ") + argv[i]);
				const std::string name = std::string("zone ") + argv[i];
				zone(dataDir, terrain, name.c_str(), cell);
			}
			std::cout << "knav_cutover report ok\n";
			return 0;
		}
		zone(dataDir, terrain, "Heft", { 46, 16 });
		zone(dataDir, terrain, "Hub", kworld::zoneCellOf(-51181.133, 2638.970));
		zone(dataDir, terrain, "Hub east", { 20, 33 });
		zone(dataDir, terrain, "Hub bar", kworld::zoneCellOf(-50612.7, -1158.0)); // the storm door (kenshi-k16.7.236)
		// the two zones that kept thin faces longest (kenshi-k16.7.307 / 310): a cut point chain at a top's corner, a strip under a top's edge, a slit
		zone(dataDir, terrain, "zone 18,35", { 18, 35 });
		zone(dataDir, terrain, "zone 52,52", { 52, 52 });
		// a step link across a tile line (kenshi-k16.7.313): six edges whose opposite lies in the next tile, borders in theirs, not open shared
		zone(dataDir, terrain, "zone 21,41", { 21, 41 });
		// the Rebirth tower's interior floor: two lobes pinched at one corner (a path visiting a corner twice) triangulated over 205 u2 too much (kenshi-k16.7.327): fold pairs 0 asserted
		zone(dataDir, terrain, "zone 55,54", { 55, 54 });
		// a ramp's foot over a platform 0.02 u apart, shadowed by the original's ray offset of 0.01 u (kenshi-k16.7.322): fold pairs 0 asserted
		zone(dataDir, terrain, "zone 35,42", { 35, 42 });
		// a stood (player / save) TwoStorey, kenshi-k16.7.218: its doors must key faces too
		kworld::PlacedInstance stood;
		stood.instanceID = "player/N";
		stood.buildingID = "4028-TwoStorey.mod";
		stood.x = 68322.0;
		stood.z = -71160.0;
		stood.y = terrain.terrainHeight(stood.x, stood.z); // the placement's y: BuildOrder::y, the ground height at the click (Simulation::placeBuilding)
		stood.qw = 1.0;
		stood.cell = stood.positionCell = kworld::zoneCellOf(stood.x, stood.z);
		zone(dataDir, terrain, "Heft with a stood TwoStorey", stood.cell, &stood);
		{
			// Drop-in (user 2026-11-28): the zone is baked, one building is placed, the zone is baked again with the same code; the result is the fresh
			// bake of the zone with the building (the stood zone above), tile for tile.
			kworld::AreaGatherer gatherer(dataDir, terrain);
			const knav::NavConfig config = knav::configForWorldZones(stood.cell, stood.cell);
			const std::vector<knav::Point> seedsDef = knav::readSeedsDef(dataDir + "/navtiles");
			knav::ZoneGenReport before, after, fresh;
			{
				const knav::AreaGeometry area = gatherer.gather(stood.cell, stood.cell);
				knav::bakeZone(config, terrain, area, knav::zoneBakeSeeds(terrain, area, seedsDef, stood.cell, config.waterLevel), 4, &before);
			}
			gatherer.addPlacement(stood);
			const knav::AreaGeometry area = gatherer.gather(stood.cell, stood.cell);
			const std::vector<knav::BakedTile> rebaked = knav::bakeZone(config, terrain, area, knav::zoneBakeSeeds(terrain, area, seedsDef, stood.cell, config.waterLevel), 4, &after);
			double ms = 0;
			const std::vector<knav::BakedTile> whole = bake(dataDir, terrain, stood.cell, fresh, ms, &stood);
			std::size_t differ = rebaked.size() == whole.size() ? 0 : 1;
			for (std::size_t i = 0; i < rebaked.size() && i < whole.size(); ++i)
				differ += !(rebaked[i].x == whole[i].x && rebaked[i].z == whole[i].z && rebaked[i].data == whole[i].data);
			std::cout << "drop-in, Heft + a TwoStorey: buildings " << before.buildings << " -> " << after.buildings << ", faces " << before.groundFaces << " -> " << after.groundFaces << " (fresh " << fresh.groundFaces << "), left out "
				<< after.nativeFanned << " (fresh " << fresh.nativeFanned << "), open shared " << after.openShared << " (fresh " << fresh.openShared << "), tiles that differ from the fresh bake " << differ << " of " << whole.size() << "\n";
			test::require(after.buildings == before.buildings + 1, "drop-in: the placed building is baked");
			test::require(differ == 0 && after.nativeFanned == 0 && after.openShared == fresh.openShared, "drop-in: the rebaked zone equals a fresh bake with the building");
		}
		for (const std::string& failure : floorFailures)
			std::cout << "FLOOR: " << failure << "\n";
		test::require(floorFailures.empty(), "the shipped zones through nativeTiles have no one-face fold pairs");
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << "\n";
		return 1;
	}
	std::cout << "knav_cutover ok\n";
	return 0;
}
