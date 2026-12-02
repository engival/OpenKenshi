#pragma once
// Polygon helpers shared by the dev tools that read baked navmesh files (knav_fold_census, knav_navcheck): a tile's polygons as xz rings, the
// clipped overlap area of two of them, a polygon's surface height at a point.
#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace knav::scan
{
using P2 = std::array<double, 2>;

struct Poly
{
	std::vector<P2> xz;
	std::vector<double> ys;
	// the polygon's detail triangles (the tile's detail mesh): x, z, y per corner; empty when the tile has none
	struct Tri { std::array<P2, 3> xz; std::array<double, 3> ys; };
	std::vector<Tri> tris;
	double x0 = 1e30, x1 = -1e30, z0 = 1e30, z1 = -1e30;
};

inline double clippedArea(const std::vector<P2>& subject, const std::vector<P2>& clip, P2& centre)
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

// the polygon's surface height at xz: the detail triangles as Detour's getPolyHeight reads them (merged polygons are not planar, so the
// outline is no surface); a tile without a detail mesh falls back to the outline's fan triangles. A point on or a rounding off the border
// (the use test's nearest point is on it) takes the nearest triangle, its barycentrics clamped.
inline double heightAt(const Poly& poly, const P2& at)
{
	double bestScore = -1e30, bestY = poly.ys[0];
	const auto tri = [&](const P2& p0, const P2& p1, const P2& p2, double y0, double y1, double y2)
	{
		const double det = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (p1[1] - p0[1]);
		if (std::abs(det) < 1e-12)
			return;
		const double u = ((at[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (at[1] - p0[1])) / det;
		const double v = ((p1[0] - p0[0]) * (at[1] - p0[1]) - (at[0] - p0[0]) * (p1[1] - p0[1])) / det;
		const double score = std::min({ u, v, 1 - u - v });
		if (score <= bestScore)
			return;
		bestScore = score;
		const double cu = std::clamp(u, 0.0, 1.0), cv = std::clamp(v, 0.0, 1.0 - std::clamp(u, 0.0, 1.0));
		bestY = y0 + cu * (y1 - y0) + cv * (y2 - y0);
	};
	for (const Poly::Tri& t : poly.tris)
		tri(t.xz[0], t.xz[1], t.xz[2], t.ys[0], t.ys[1], t.ys[2]);
	if (poly.tris.empty())
		for (std::size_t k = 1; k + 1 < poly.xz.size(); ++k)
			tri(poly.xz[0], poly.xz[k], poly.xz[k + 1], poly.ys[0], poly.ys[k], poly.ys[k + 1]);
	return bestY;
}

// The polygons of a Detour tile as counter-clockwise xz rings with their heights (flags 0 = cut by the bake: kept, the caller filters).
inline std::vector<Poly> polysOfTile(const dtMeshTile* tile)
{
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
		if (tile->detailMeshes)
		{
			const dtPolyDetail& dm = tile->detailMeshes[p];
			const auto corner = [&](int index, P2& xz, double& y)
			{
				const float* v = index < poly.vertCount ? &tile->verts[poly.verts[index] * 3] : &tile->detailVerts[(dm.vertBase + index - poly.vertCount) * 3];
				xz = { v[0], v[2] };
				y = v[1];
			};
			for (int t = 0; t < dm.triCount; ++t)
			{
				const unsigned char* tri = &tile->detailTris[(dm.triBase + t) * 4];
				Poly::Tri& dst = out.tris.emplace_back();
				for (int c = 0; c < 3; ++c)
					corner(tri[c], dst.xz[static_cast<std::size_t>(c)], dst.ys[static_cast<std::size_t>(c)]);
			}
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
	return polys;
}

} // namespace knav::scan
