// knav_fold_census: dev tool (kenshi-k16.7.317). Reads baked navmesh files and counts fold pairs: two polygons of one tile whose xz overlap exceeds
// EPS u2 with surfaces within 0.3 u of each other over the overlap's centre (the final-mesh fold of knav_cutover, without its provenance).
//   knav_fold_census [--eps U2] [--box X0 Z0 X1 Z1] [--list] FILE...
// One line per file with the pair count, the area and the worst pair; --list prints every pair (tile, polygons, centre, heights, area); --box keeps the
// tiles whose polygons lie in the world rectangle.
#include "knav/navmesh.hpp"

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

namespace
{
using P2 = std::array<double, 2>;

struct Poly
{
	std::vector<P2> xz;
	std::vector<double> ys;
	double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
};

double clippedArea(const std::vector<P2>& subject, const std::vector<P2>& clip, P2& centre)
{
	std::vector<P2> out = subject;
	for (std::size_t i = 0; i < clip.size() && !out.empty(); ++i)
	{
		const P2& a = clip[i];
		const P2& b = clip[(i + 1) % clip.size()];
		const auto side = [&](const P2& p) { return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]); };
		std::vector<P2> in;
		for (std::size_t j = 0; j < out.size(); ++j)
		{
			const P2& p = out[j];
			const P2& q = out[(j + 1) % out.size()];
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
	for (const P2& p : out)
		centre = { centre[0] + p[0] / out.size(), centre[1] + p[1] / out.size() };
	for (std::size_t j = 0; j < out.size(); ++j)
		area += out[j][0] * out[(j + 1) % out.size()][1] - out[(j + 1) % out.size()][0] * out[j][1];
	return std::abs(area) * 0.5;
}

// the polygon's surface height at xz (fan triangles; the nearest corner's height when no triangle holds the point)
double heightAt(const Poly& poly, const P2& at)
{
	for (std::size_t k = 1; k + 1 < poly.xz.size(); ++k)
	{
		const P2 &p0 = poly.xz[0], &p1 = poly.xz[k], &p2 = poly.xz[k + 1];
		const double det = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (p1[1] - p0[1]);
		if (std::abs(det) < 1e-12)
			continue;
		const double u = ((at[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (at[1] - p0[1])) / det;
		const double v = ((p1[0] - p0[0]) * (at[1] - p0[1]) - (at[0] - p0[0]) * (p1[1] - p0[1])) / det;
		if (u >= -1e-6 && v >= -1e-6 && u + v <= 1 + 1e-6)
			return poly.ys[0] + u * (poly.ys[k] - poly.ys[0]) + v * (poly.ys[k + 1] - poly.ys[0]);
	}
	return poly.ys[0];
}
}

int main(int argc, char** argv)
{
	try
	{
		double eps = 0.01, maxDy = 0.3, gapMin = 0.25;
		bool list = false, box = false, dump = false, gaps = false;
		double bx0 = 0, bz0 = 0, bx1 = 0, bz1 = 0;
		std::vector<std::string> files;
		for (int i = 1; i < argc; ++i)
		{
			const std::string arg = argv[i];
			if (arg == "--eps" && i + 1 < argc)
				eps = std::atof(argv[++i]);
			else if (arg == "--gap" && i + 1 < argc)
				gapMin = std::atof(argv[++i]);
			else if (arg == "--dy" && i + 1 < argc)
				maxDy = std::atof(argv[++i]);
			else if (arg == "--gaps")
				gaps = true;
			else if (arg == "--dump")
				dump = true;
			else if (arg == "--list")
				list = true;
			else if (arg == "--box" && i + 4 < argc)
			{
				box = true;
				bx0 = std::atof(argv[i + 1]); bz0 = std::atof(argv[i + 2]); bx1 = std::atof(argv[i + 3]); bz1 = std::atof(argv[i + 4]);
				i += 4;
			} else
				files.push_back(arg);
		}
		if (files.empty())
		{
			std::cerr << "usage: knav_fold_census [--eps U2] [--box X0 Z0 X1 Z1] [--list] FILE...\n";
			return 2;
		}
		for (const std::string& file : files)
		{
			const knav::NavMesh mesh = knav::NavMesh::load(file);
			std::size_t pairs = 0, tilesWith = 0;
			std::size_t gapLinks = 0, allLinks = 0, partialLinks = 0;
			double total = 0.0, worst = 0.0, lx0 = 1e30, lx1 = -1e30, lz0 = 1e30, lz1 = -1e30;
			for (const knav::BakedTile& baked : mesh.tiles())
			{
				const dtMeshTile* tile = mesh.detour().getTileAt(baked.x, baked.z, 0);
				if (!tile)
					continue;
				std::vector<Poly> polys(static_cast<std::size_t>(tile->header->polyCount));
				for (int p = 0; p < tile->header->polyCount; ++p)
				{
					const dtPoly& poly = tile->polys[p];
					Poly& out = polys[static_cast<std::size_t>(p)];
					for (int k = 0; k < poly.vertCount; ++k)
					{
						const float* v = &tile->verts[poly.verts[k] * 3];
						out.xz.push_back({ v[0], v[2] });
						out.ys.push_back(v[1]);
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
				for (const Poly& poly : polys)
				{
					lx0 = std::min(lx0, poly.x0); lx1 = std::max(lx1, poly.x1); lz0 = std::min(lz0, poly.z0); lz1 = std::max(lz1, poly.z1);
				}
				if (dump && box)
					for (int p = 0; p < tile->header->polyCount; ++p)
					{
						const Poly& poly = polys[static_cast<std::size_t>(p)];
						if (poly.x1 < bx0 || poly.x0 > bx1 || poly.z1 < bz0 || poly.z0 > bz1)
							continue;
						std::printf("  poly tile %d,%d #%d (idx %d) area %d:", baked.x, baked.z, p, tile->polys[p].vertCount, tile->polys[p].getArea());
						for (std::size_t k = 0; k < poly.xz.size(); ++k)
							std::printf(" (%.3f %.3f %.3f)", poly.xz[k][0], poly.ys[k], poly.xz[k][1]);
						std::printf("\n");
					}
				if (gaps)
					for (int p = 0; p < tile->header->polyCount; ++p)
					{
						const dtPoly& poly = tile->polys[p];
						for (int e = 0; e < poly.vertCount; ++e)
						{
							const unsigned short nei = poly.neis[e];
							if (nei == 0 || (nei & DT_EXT_LINK) || static_cast<int>(nei) - 1 <= p)
								continue;
							const int q = nei - 1;
							const dtPoly& other = tile->polys[q];
							const float* a = &tile->verts[poly.verts[e] * 3];
							const float* b = &tile->verts[poly.verts[(e + 1) % poly.vertCount] * 3];
							for (int f = 0; f < other.vertCount; ++f)
								if (other.neis[f] == static_cast<unsigned short>(p + 1))
								{
									const float* c = &tile->verts[other.verts[f] * 3];
									const float* d = &tile->verts[other.verts[(f + 1) % other.vertCount] * 3];
									const double gap = std::max(std::hypot(a[0] - d[0], a[2] - d[2]), std::hypot(b[0] - c[0], b[2] - c[2]));
									const double rise = std::max(std::abs(a[1] - d[1]), std::abs(b[1] - c[1]));
									if (gap > gapMin)
									{
										// a step (a riser) has its edges on two lines apart in xz; a link over part of a longer edge has its ends on one line, apart along it
										const auto across = [](const float* p0, const float* c0, const float* d0)
										{
											const double dx = d0[0] - c0[0], dz = d0[2] - c0[2], l = std::hypot(dx, dz);
											return l < 1e-9 ? std::hypot(p0[0] - c0[0], p0[2] - c0[2]) : std::abs((p0[0] - c0[0]) * dz - (p0[2] - c0[2]) * dx) / l;
										};
										const bool partial = std::max(across(a, c, d), across(b, c, d)) <= gapMin;
										partialLinks += partial;
										++gapLinks;
										if (list)
											std::printf("  link gap tile %d,%d polys %d %d: xz %.2f u, y %.2f u at %.1f,%.1f%s | A %.3f %.3f %.3f > %.3f %.3f %.3f | B %.3f %.3f %.3f > %.3f %.3f %.3f\n", baked.x, baked.z, p, q, gap, rise, a[0], a[2], partial ? " (partial edge)" : " (step)", a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2], d[0], d[1], d[2]);
									}
									++allLinks;
									break;
								}
						}
					}
				bool any = false;
				for (std::size_t a = 0; a < polys.size(); ++a)
					for (std::size_t b = a + 1; b < polys.size(); ++b)
					{
						const Poly& pa = polys[a];
						const Poly& pb = polys[b];
						if (pa.x1 <= pb.x0 || pb.x1 <= pa.x0 || pa.z1 <= pb.z0 || pb.z1 <= pa.z0)
							continue;
						P2 at{};
						const double area = clippedArea(pa.xz, pb.xz, at);
						if (area <= eps)
							continue;
						if (box && (at[0] < bx0 || at[0] > bx1 || at[1] < bz0 || at[1] > bz1))
							continue;
						const double ha = heightAt(pa, at), hb = heightAt(pb, at);
						if (std::abs(ha - hb) > maxDy)
							continue;
						++pairs;
						total += area;
						worst = std::max(worst, area);
						any = true;
						if (list)
							std::printf("  tile %d,%d polys %zu %zu: %.3f u2 at %.2f,%.2f heights %.2f %.2f (%zu / %zu corners)\n", baked.x, baked.z, a, b, area, at[0], at[1], ha, hb, pa.xz.size(), pb.xz.size());
					}
				tilesWith += any;
			}
			std::printf("%s: fold pairs %zu in %zu tiles, area %.3f u2, worst %.3f u2 (extent x %.0f..%.0f z %.0f..%.0f)", file.c_str(), pairs, tilesWith, total, worst, lx0, lx1, lz0, lz1);
			if (gaps)
				std::printf("; links %zu, ends more than %.2f u apart in xz: %zu (steps %zu, partial-edge %zu)", allLinks, gapMin, gapLinks, gapLinks - partialLinks, partialLinks);
			std::printf("\n");
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_fold_census: " << e.what() << "\n";
		return 1;
	}
}
