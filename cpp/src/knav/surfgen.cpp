#include "knav/surfgen.hpp"

#include "clipper2/clipper.h"
#include "clipper2/clipper.triangulation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace knav::surfgen
{

namespace
{

namespace c2 = Clipper2Lib;

using P2 = std::array<double, 2>; // x, z
using P3 = std::array<double, 3>;
using Poly = std::vector<P2>; // convex, counter-clockwise (positive shoelace area over x, z)

constexpr double kPi = 3.14159265358979323846;

double cross2(const P2& a, const P2& b, const P2& c) { return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]); }

double area(const Poly& p)
{
	double sum = 0.0;
	for (std::size_t i = 0; i < p.size(); ++i)
	{
		const P2& a = p[i];
		const P2& b = p[(i + 1) % p.size()];
		sum += a[0] * b[1] - b[0] * a[1];
	}
	return 0.5 * sum;
}

// Keeps the part of `p` where A x + B z + C >= 0 (Sutherland-Hodgman against one line).
Poly clipLine(const Poly& p, double A, double B, double C)
{
	Poly out;
	const std::size_t n = p.size();
	for (std::size_t i = 0; i < n; ++i)
	{
		const P2& a = p[i];
		const P2& b = p[(i + 1) % n];
		const double sa = A * a[0] + B * a[1] + C, sb = A * b[0] + B * b[1] + C;
		if (sa >= 0.0)
			out.push_back(a);
		if ((sa >= 0.0) != (sb >= 0.0))
		{
			const double t = sa / (sa - sb);
			out.push_back({ a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t });
		}
	}
	return out;
}

// The line of edge a->b normalised: side >= 0 is the left of the edge (the inside of a counter-clockwise polygon).
struct Line
{
	double A, B, C;
};

Line edgeLine(const P2& a, const P2& b)
{
	const double length = std::hypot(b[0] - a[0], b[1] - a[1]);
	const double dx = (b[0] - a[0]) / length, dz = (b[1] - a[1]) / length;
	return { -dz, dx, dz * a[0] - dx * a[1] };
}

Poly intersect(Poly p, const Poly& c)
{
	for (std::size_t i = 0; i < c.size() && !p.empty(); ++i)
	{
		const Line l = edgeLine(c[i], c[(i + 1) % c.size()]);
		p = clipLine(p, l.A, l.B, l.C);
	}
	return p;
}

Poly hull(std::vector<P2> points)
{
	std::sort(points.begin(), points.end());
	points.erase(std::unique(points.begin(), points.end(), [](const P2& a, const P2& b) { return std::fabs(a[0] - b[0]) < 1e-9 && std::fabs(a[1] - b[1]) < 1e-9; }), points.end());
	if (points.size() < 3)
		return {};
	Poly h(2 * points.size());
	std::size_t k = 0;
	for (std::size_t i = 0; i < points.size(); ++i)
	{
		while (k >= 2 && cross2(h[k - 2], h[k - 1], points[i]) <= 1e-12)
			--k;
		h[k++] = points[i];
	}
	for (std::size_t i = points.size() - 1, t = k + 1; i > 0; --i)
	{
		while (k >= t && cross2(h[k - 2], h[k - 1], points[i - 1]) <= 1e-12)
			--k;
		h[k++] = points[i - 1];
	}
	h.resize(k - 1);
	return h;
}

// A hull of points that came out flat (a wall's sheet, a vertical triangle): a rectangle of `half` either side of its longest chord.
Poly thick(const std::vector<P2>& points, double half)
{
	P2 best0{}, best1{};
	double longest = -1.0;
	for (const P2& a : points)
		for (const P2& b : points)
		{
			const double d = std::hypot(a[0] - b[0], a[1] - b[1]);
			if (d > longest)
			{
				longest = d;
				best0 = a;
				best1 = b;
			}
		}
	if (longest < 1e-6)
		return {};
	const double dx = (best1[0] - best0[0]) / longest * half, dz = (best1[1] - best0[1]) / longest * half;
	return hull({ { best0[0] - dx - dz, best0[1] - dz + dx }, { best0[0] - dx + dz, best0[1] - dz - dx },
		{ best1[0] + dx - dz, best1[1] + dz + dx }, { best1[0] + dx + dz, best1[1] + dz - dx } });
}

struct Plane
{
	double a = 0, b = 0, c = 0; // y = a x + b z + c
	double at(double x, double z) const { return a * x + b * z + c; }
};

// A walkable piece of one shape: a coplanar group of a convex solid's up-facing triangles, or one triangle of an open mesh.
struct Piece
{
	Poly poly;
	Plane plane;
	std::size_t shape = 0;
	std::size_t triangle = SIZE_MAX; // open mesh: the source triangle
};

struct Solid
{
	const kworld::WorldShape* shape = nullptr;
	std::vector<P3> v;
	std::vector<std::array<std::uint32_t, 2>> edges; // unique, for a convex solid
	bool convex = false; // closed || solid: a convex body
	bool projected = false;
	P3 min{}, max{};
};

Solid makeSolid(const kworld::WorldShape& s)
{
	Solid out;
	out.shape = &s;
	out.convex = s.closed || s.solid;
	out.projected = s.use == kworld::NavUse::Projected;
	out.min = { 1e30, 1e30, 1e30 };
	out.max = { -1e30, -1e30, -1e30 };
	for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
	{
		out.v.push_back({ s.vertices[i], s.vertices[i + 1], s.vertices[i + 2] });
		for (std::size_t k = 0; k < 3; ++k)
		{
			out.min[k] = std::min(out.min[k], out.v.back()[k]);
			out.max[k] = std::max(out.max[k], out.v.back()[k]);
		}
	}
	if (out.convex)
	{
		std::vector<std::array<std::uint32_t, 2>> edges;
		for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
			for (std::size_t k = 0; k < 3; ++k)
			{
				std::uint32_t a = s.indices[t + k], b = s.indices[t + (k + 1) % 3];
				edges.push_back({ std::min(a, b), std::max(a, b) });
			}
		std::sort(edges.begin(), edges.end());
		edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
		out.edges = std::move(edges);
	}
	return out;
}

// The xz regions of `solid` that obstruct a face on `plane` within [base, top] above it, as convex polygons. `bounds` (xz) rejects early.
// `skip` (sorted): triangles of an open shape that ARE the surface (never cut it).
void footprints(const Solid& solid, const Plane& plane, double base, double top, const P2& bmin, const P2& bmax, double halfWidth,
	std::vector<Poly>& out, const std::vector<std::size_t>* skip = nullptr)
{
	if (solid.max[0] < bmin[0] || solid.min[0] > bmax[0] || solid.max[2] < bmin[1] || solid.min[2] > bmax[1])
		return;
	if (solid.projected)
	{
		if (solid.convex)
		{
			std::vector<P2> pts;
			for (const P3& v : solid.v)
				pts.push_back({ v[0], v[2] });
			Poly h = hull(pts);
			if (h.size() >= 3)
				out.push_back(std::move(h));
		} else {
			for (std::size_t t = 0; t + 2 < solid.shape->indices.size(); t += 3)
			{
				std::vector<P2> pts;
				for (std::size_t k = 0; k < 3; ++k)
					pts.push_back({ solid.v[solid.shape->indices[t + k]][0], solid.v[solid.shape->indices[t + k]][2] });
				Poly h = hull(pts);
				if (h.size() < 3 || area(h) < 1e-4)
					h = thick(pts, halfWidth);
				if (h.size() >= 3)
					out.push_back(std::move(h));
			}
		}
		return;
	}
	const auto rise = [&](const P3& v) { return v[1] - plane.at(v[0], v[2]); };
	if (solid.convex)
	{
		std::vector<P2> pts;
		std::vector<double> r(solid.v.size());
		for (std::size_t i = 0; i < solid.v.size(); ++i)
		{
			r[i] = rise(solid.v[i]);
			if (r[i] > base && r[i] <= top)
				pts.push_back({ solid.v[i][0], solid.v[i][2] });
		}
		for (const auto& e : solid.edges)
		{
			const double r0 = r[e[0]], r1 = r[e[1]];
			for (const double level : { base, top })
				if ((r0 - level) * (r1 - level) < 0.0)
				{
					const double t = (level - r0) / (r1 - r0);
					pts.push_back({ solid.v[e[0]][0] + (solid.v[e[1]][0] - solid.v[e[0]][0]) * t, solid.v[e[0]][2] + (solid.v[e[1]][2] - solid.v[e[0]][2]) * t });
				}
		}
		if (pts.size() < 3)
			return;
		Poly h = hull(pts);
		if (h.size() < 3 || area(h) < 1e-4)
			h = thick(pts, halfWidth);
		if (h.size() >= 3)
			out.push_back(std::move(h));
		return;
	}
	for (std::size_t t = 0; t + 2 < solid.shape->indices.size(); t += 3)
	{
		if (skip != nullptr && std::binary_search(skip->begin(), skip->end(), t / 3))
			continue;
		struct V
		{
			double x, z, r;
		};
		std::vector<V> poly;
		for (std::size_t k = 0; k < 3; ++k)
		{
			const P3& v = solid.v[solid.shape->indices[t + k]];
			poly.push_back({ v[0], v[2], rise(v) });
		}
		const auto clipRise = [](const std::vector<V>& in, double level, bool keepAbove)
		{
			std::vector<V> res;
			for (std::size_t i = 0; i < in.size(); ++i)
			{
				const V& a = in[i];
				const V& b = in[(i + 1) % in.size()];
				const bool ina = keepAbove ? a.r > level : a.r <= level, inb = keepAbove ? b.r > level : b.r <= level;
				if (ina)
					res.push_back(a);
				if (ina != inb)
				{
					const double u = (level - a.r) / (b.r - a.r);
					res.push_back({ a.x + (b.x - a.x) * u, a.z + (b.z - a.z) * u, level });
				}
			}
			return res;
		};
		poly = clipRise(poly, base, true);
		if (poly.size() >= 3)
			poly = clipRise(poly, top, false);
		if (poly.size() < 3)
			continue;
		std::vector<P2> pts;
		for (const V& v : poly)
			pts.push_back({ v.x, v.z });
		Poly h = hull(pts);
		if (h.size() < 3 || area(h) < 1e-4)
			h = thick(pts, halfWidth);
		if (h.size() >= 3)
			out.push_back(std::move(h));
	}
}

// Walkable faces of one shape: a convex solid gives one polygon per coplanar group of up-facing triangles, an open mesh one per triangle.
void shapePieces(const Solid& solid, std::size_t shapeIndex, const Settings& cfg, std::vector<Piece>& out)
{
	const kworld::WorldShape& s = *solid.shape;
	const double minNy = std::cos(cfg.slopeDegrees * kPi / 180.0) - 1e-9;
	P3 centre{};
	for (const P3& v : solid.v)
		for (std::size_t k = 0; k < 3; ++k)
			centre[k] += v[k] / static_cast<double>(solid.v.size());
	struct Cluster
	{
		P3 n;
		double d;
		std::vector<P2> pts;
	};
	std::vector<Cluster> clusters;
	for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
	{
		const P3 &p0 = solid.v[s.indices[t]], &p1 = solid.v[s.indices[t + 1]], &p2 = solid.v[s.indices[t + 2]];
		const P3 u = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] }, w = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
		P3 n = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
		const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (len < 1e-9)
			continue;
		for (double& c : n)
			c /= len;
		if (solid.convex && n[0] * (p0[0] - centre[0]) + n[1] * (p0[1] - centre[1]) + n[2] * (p0[2] - centre[2]) < 0.0)
			for (double& c : n)
				c = -c; // outward
		if (n[1] <= 0.0)
			continue;
		if (cfg.up[0] != 0.0 || cfg.up[2] != 0.0)
		{
			// sheared frame (generate): the slope against world up is the angle of the building-frame normal S^T n to `up`, whose dot with it is n[1]
			const double sx = cfg.up[0] / cfg.up[1], sz = cfg.up[2] / cfg.up[1];
			const P3 m = { n[0], -sx * n[0] + n[1] / cfg.up[1] - sz * n[2], n[2] };
			if (n[1] < minNy * std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]))
				continue;
		} else if (n[1] < minNy) {
			continue;
		}
		// degenerate: the triangle's narrowest altitude, xz
		const P2 a{ p0[0], p0[2] }, b{ p1[0], p1[2] }, c{ p2[0], p2[2] };
		const double twiceArea = std::fabs(cross2(a, b, c));
		const double longestEdge = std::max({ std::hypot(b[0] - a[0], b[1] - a[1]), std::hypot(c[0] - b[0], c[1] - b[1]), std::hypot(a[0] - c[0], a[1] - c[1]) });
		if (twiceArea < 1e-9 || twiceArea / longestEdge < cfg.minWidth)
			continue;
		const double d = n[0] * p0[0] + n[1] * p0[1] + n[2] * p0[2];
		if (!solid.convex)
		{
			Piece piece;
			piece.poly = { a, b, c };
			if (area(piece.poly) < 0.0)
				std::reverse(piece.poly.begin(), piece.poly.end());
			piece.plane = { -n[0] / n[1], -n[2] / n[1], d / n[1] };
			piece.shape = shapeIndex;
			piece.triangle = t / 3;
			out.push_back(std::move(piece));
			continue;
		}
		Cluster* found = nullptr;
		for (Cluster& cl : clusters)
			if (n[0] * cl.n[0] + n[1] * cl.n[1] + n[2] * cl.n[2] > 0.9998 && std::fabs(d - cl.d) < 0.05)
			{
				found = &cl;
				break;
			}
		if (found == nullptr)
		{
			clusters.push_back({ n, d, {} });
			found = &clusters.back();
		}
		found->pts.insert(found->pts.end(), { a, b, c });
	}
	for (const Cluster& cl : clusters)
	{
		Piece piece;
		piece.poly = hull(cl.pts);
		if (piece.poly.size() < 3)
			continue;
		piece.plane = { -cl.n[0] / cl.n[1], -cl.n[2] / cl.n[1], cl.d / cl.n[1] };
		piece.shape = shapeIndex;
		out.push_back(std::move(piece));
	}
}

// ---- exact integer regions (Clipper2): corners on the lattice, x -> X, z -> Y

struct Grid
{
	double s; // grid steps per unit
	c2::Point64 to(const P2& p) const { return c2::Point64(std::llround(p[0] * s), std::llround(p[1] * s)); }
	P2 from(const c2::Point64& q) const { return { static_cast<double>(q.x) / s, static_cast<double>(q.y) / s }; }
	c2::Path64 path(const Poly& p) const
	{
		c2::Path64 out;
		for (const P2& v : p)
			out.push_back(to(v));
		return out;
	}
};

using Key = std::pair<std::int64_t, std::int64_t>;
Key keyOf(const c2::Point64& p) { return { p.x, p.y }; }

std::int64_t cross64(const c2::Point64& a, const c2::Point64& b, const c2::Point64& c)
{
	return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

// A convex polygon moved in by w on every side.
Poly inset(Poly p, double w)
{
	const Poly ring = p;
	for (std::size_t i = 0; i < ring.size() && p.size() >= 3; ++i)
	{
		const Line l = edgeLine(ring[i], ring[(i + 1) % ring.size()]);
		p = clipLine(p, l.A, l.B, l.C - w);
	}
	return p;
}

Poly box(const P2& lo, const P2& hi) { return { lo, { hi[0], lo[1] }, hi, { lo[0], hi[1] } }; }

// The part of `area` where lo <= A x + B z + C <= hi.
Poly strip(Poly area, double A, double B, double C, double lo, double hi)
{
	area = clipLine(area, A, B, C - lo);
	if (area.size() >= 3)
		area = clipLine(area, -A, -B, hi - C);
	return area;
}

// A convex volume's section (n . p <= d planes, inside) in a plane, clipped to `area`.
Poly section(Poly area, const Plane& plane, const std::vector<std::array<float, 4>>& planes)
{
	for (const auto& h : planes)
	{
		area = clipLine(area, -(h[0] + h[1] * plane.a), -(h[2] + h[1] * plane.b), h[3] - h[1] * plane.c);
		if (area.size() < 3)
			return {};
	}
	return area;
}

c2::Paths64 inflate(const c2::Paths64& p, double delta, c2::JoinType join, double mitre = 2.0, double arc = 0.0)
{
	if (p.empty())
		return {};
	return c2::InflatePaths(p, delta, join, c2::EndType::Polygon, mitre, arc);
}

// The weld: a closing (cracks narrower than 2 w filled) then an opening (slivers narrower than 2 w removed), mitred so corners stay. The mitre
// limit is kWeldMitre: at Clipper2's default of 2 every corner sharper than 60 degrees came back squared off, two corners 0.01 to 0.1 u apart in
// place of one, and each triangle of a rock has such a corner: the facets round one apex ended on 8 corners within 0.15 u (kenshi-k16.7.300).
// At 20 a corner of 6 degrees and wider comes back whole.
constexpr double kWeldMitre = 20.0;
// A hole under the weld's own scale (0.1 u2) is dropped before the opening: ClipperOffset takes the orientation of the path owning the bottom-most
// point as the outer reference, and a -0.03 u2 hair hole there read the whole set as reversed and dropped every outer (Blister Hill Stationhouse
// slab, 67k u2 -> 0 paths; kenshi-k16.7.484). Holes are the paths against the sign of the set's total area.
constexpr double kHairHole = 0.1;
c2::Paths64 dropHairHoles(const c2::Paths64& r, double hairArea)
{
	double total = 0.0;
	for (const c2::Path64& p : r)
		total += c2::Area(p);
	c2::Paths64 out;
	for (const c2::Path64& p : r)
	{
		const double a = c2::Area(p);
		if (a * total < 0.0 && std::abs(a) < hairArea)
			continue;
		out.push_back(p);
	}
	return out;
}
c2::Paths64 weld(const c2::Paths64& r, double w, bool close, double hairArea = 0.0)
{
	if (w <= 0.0)
		return r;
	c2::Paths64 out = close ? inflate(inflate(r, w, c2::JoinType::Miter, kWeldMitre), -w, c2::JoinType::Miter, kWeldMitre) : r;
	if (hairArea > 0.0)
		out = dropHairHoles(out, hairArea);
	return inflate(inflate(out, -w, c2::JoinType::Miter, kWeldMitre), w, c2::JoinType::Miter, kWeldMitre);
}

// Corners a grid step or so off the line through their neighbours go: the staircase a boolean's rounding leaves at a shallow bend (one-step
// edges). Then a union, in case the simplification crossed an edge.
c2::Paths64 tidy(const c2::Paths64& r)
{
	c2::Paths64 out;
	for (c2::Path64& p : c2::SimplifyPaths(r, 1.5))
		if (p.size() >= 3)
			out.push_back(std::move(p));
	return c2::Union(out, c2::FillRule::NonZero);
}

// One plane's walkable region.
struct Surface
{
	Plane plane;
	std::size_t shape = SIZE_MAX; // the lowest shape index among its pieces
	std::vector<std::size_t> pieces;
	P2 bmin{ 1e30, 1e30 }, bmax{ -1e30, -1e30 };
	c2::Paths64 region;
};

// ---- links between edges

using Interval = std::array<double, 2>;
using Intervals = std::vector<Interval>;

void subtractInterval(Intervals& set, double a, double b)
{
	Intervals out;
	for (const Interval& v : set)
	{
		if (v[1] <= a || v[0] >= b)
		{
			out.push_back(v);
			continue;
		}
		if (v[0] < a)
			out.push_back({ v[0], a });
		if (v[1] > b)
			out.push_back({ b, v[1] });
	}
	set = std::move(out);
}

Intervals intersectIntervals(const Intervals& x, const Intervals& y)
{
	Intervals out;
	for (const Interval& a : x)
		for (const Interval& b : y)
			if (std::min(a[1], b[1]) > std::max(a[0], b[0]))
				out.push_back({ std::max(a[0], b[0]), std::min(a[1], b[1]) });
	std::sort(out.begin(), out.end());
	return out;
}

// Keeps the part of [t0, t1] where v0 + (v1 - v0) (t - t0) / (t1 - t0) lies in [lo, hi] (v linear in t).
bool clipLinear(double& t0, double& t1, double v0, double v1, double lo, double hi)
{
	const double dv = v1 - v0, dt = t1 - t0;
	if (std::fabs(dv) < 1e-12)
		return v0 >= lo && v0 <= hi;
	double a = t0 + (lo - v0) / dv * dt, b = t0 + (hi - v0) / dv * dt;
	if (a > b)
		std::swap(a, b);
	const double n0 = std::max(t0, a), n1 = std::min(t1, b);
	t0 = n0;
	t1 = n1;
	return t1 > t0;
}

// A directed boundary edge, its floor on the left.
struct Seg
{
	P2 a, b;
	const Plane* plane;
	std::size_t surface;
};

// Two edges linked over [t0, t1] of i (length from i.a) and [u0, u1] of j; i's t0 end meets j's u1 end.
struct Link
{
	std::size_t i, j;
	double t0, t1, u0, u1;
};

// Links between edges that face each other (antiparallel, B outside A by -0.05 .. matchSeparationMax), over the part where the height step is at
// most matchStep and nothing solid stands on the path between them (footprints rising more than cutBase above the plane through both edges:
// a bevelled riser lies on that path, a wall does not; across a crack under kCrack the shapes that supplied either edge's own surface never count (`owners`: a floor slab's
// own top beside a ramp that starts a hair under it is no wall between them), kenshi-k16.7.351). Nearest first, then the smaller step; each part of an edge links once, both ways.
// `allowed`: when set, the parts of edge i that may link to edge j.
std::vector<Link> matchEdges(const std::vector<Seg>& segs, const std::vector<Solid>& solids, const Settings& cfg,
	const std::function<Intervals(std::size_t, std::size_t)>& allowed, const std::vector<std::vector<std::size_t>>* owners = nullptr)
{
	constexpr double kSlack = 0.05; // B may overlap A this much (snap noise)
	constexpr double kAntiparallel = -0.985;
	constexpr double kCrack = 0.25; // two surfaces this near are one floor with a crack in it, not a stretch with a riser or a wall between
	constexpr double kCell = 4.0;
	const auto cellOf = [&](double v) { return static_cast<std::int64_t>(std::floor(v / kCell)); };
	std::map<Key, std::vector<std::size_t>> grid;
	for (std::size_t i = 0; i < segs.size(); ++i)
		for (std::int64_t cx = cellOf(std::min(segs[i].a[0], segs[i].b[0])); cx <= cellOf(std::max(segs[i].a[0], segs[i].b[0])); ++cx)
			for (std::int64_t cz = cellOf(std::min(segs[i].a[1], segs[i].b[1])); cz <= cellOf(std::max(segs[i].a[1], segs[i].b[1])); ++cz)
				grid[{ cx, cz }].push_back(i);
	struct Candidate
	{
		double gap, step;
		std::size_t i, j;
		double t0, t1;
	};
	std::vector<Candidate> candidates;
	std::vector<std::size_t> near;
	for (std::size_t i = 0; i < segs.size(); ++i)
	{
		const Seg& A = segs[i];
		const double li = std::hypot(A.b[0] - A.a[0], A.b[1] - A.a[1]);
		if (li < cfg.matchOverlap)
			continue;
		const double ux = (A.b[0] - A.a[0]) / li, uz = (A.b[1] - A.a[1]) / li;
		near.clear();
		const double reach = cfg.matchSeparationMax;
		for (std::int64_t cx = cellOf(std::min(A.a[0], A.b[0]) - reach); cx <= cellOf(std::max(A.a[0], A.b[0]) + reach); ++cx)
			for (std::int64_t cz = cellOf(std::min(A.a[1], A.b[1]) - reach); cz <= cellOf(std::max(A.a[1], A.b[1]) + reach); ++cz)
			{
				const auto cell = grid.find({ cx, cz });
				if (cell != grid.end())
					for (const std::size_t j : cell->second)
						if (j > i)
							near.push_back(j);
			}
		std::sort(near.begin(), near.end());
		near.erase(std::unique(near.begin(), near.end()), near.end());
		for (const std::size_t j : near)
		{
			const Seg& B = segs[j];
			const double lj = std::hypot(B.b[0] - B.a[0], B.b[1] - B.a[1]);
			if (lj < cfg.matchOverlap || ((B.b[0] - B.a[0]) * ux + (B.b[1] - B.a[1]) * uz) / lj > kAntiparallel)
				continue;
			// B's ends along A and their distance to A's right (outside)
			const double tb0 = (B.a[0] - A.a[0]) * ux + (B.a[1] - A.a[1]) * uz, tb1 = (B.b[0] - A.a[0]) * ux + (B.b[1] - A.a[1]) * uz;
			const double db0 = (B.a[0] - A.a[0]) * uz - (B.a[1] - A.a[1]) * ux, db1 = (B.b[0] - A.a[0]) * uz - (B.b[1] - A.a[1]) * ux;
			const auto gapAt = [&](double t) { return db0 + (db1 - db0) * (t - tb0) / (tb1 - tb0); };
			const auto onA = [&](double t) { return P2{ A.a[0] + ux * t, A.a[1] + uz * t }; };
			const auto onB = [&](double t) { const double d = gapAt(t); return P2{ A.a[0] + ux * t + uz * d, A.a[1] + uz * t - ux * d }; };
			const auto stepAt = [&](double t) { const P2 p = onA(t), q = onB(t); return B.plane->at(q[0], q[1]) - A.plane->at(p[0], p[1]); };
			double s0 = std::max(0.0, std::min(tb0, tb1)), s1 = std::min(li, std::max(tb0, tb1));
			if (s1 - s0 < cfg.matchOverlap)
				continue;
			if (!clipLinear(s0, s1, gapAt(s0), gapAt(s1), -kSlack, cfg.matchSeparationMax) || s1 - s0 < cfg.matchOverlap)
				continue;
			if (!clipLinear(s0, s1, stepAt(s0), stepAt(s1), -cfg.matchStep, cfg.matchStep) || s1 - s0 < cfg.matchOverlap)
				continue;
			Intervals parts{ { s0, s1 } };
			if (allowed)
				parts = intersectIntervals(parts, allowed(i, j));
			// blocked by a solid on the path between the edges?
			if (!parts.empty() && std::max(gapAt(s0), gapAt(s1)) > kSlack)
			{
				const P2 p0 = onA(s0), p1 = onA(s1), q = onB(0.5 * (s0 + s1));
				const P3 a3{ p0[0], A.plane->at(p0[0], p0[1]), p0[1] }, b3{ p1[0], A.plane->at(p1[0], p1[1]), p1[1] }, c3{ q[0], B.plane->at(q[0], q[1]), q[1] };
				// y = a x + b z + c through the three points
				const double det = (b3[0] - a3[0]) * (c3[2] - a3[2]) - (c3[0] - a3[0]) * (b3[2] - a3[2]);
				Plane path = *A.plane;
				if (std::fabs(det) > 1e-9)
				{
					path.a = ((b3[1] - a3[1]) * (c3[2] - a3[2]) - (c3[1] - a3[1]) * (b3[2] - a3[2])) / det;
					path.b = ((b3[0] - a3[0]) * (c3[1] - a3[1]) - (c3[0] - a3[0]) * (b3[1] - a3[1])) / det;
					path.c = a3[1] - path.a * a3[0] - path.b * a3[2];
				}
				const Poly quad = hull({ p0, p1, onB(s0), onB(s1) });
				if (quad.size() >= 3)
				{
					P2 lo{ 1e30, 1e30 }, hi{ -1e30, -1e30 };
					for (const P2& v : quad)
						for (std::size_t k = 0; k < 2; ++k)
						{
							lo[k] = std::min(lo[k], v[k]);
							hi[k] = std::max(hi[k], v[k]);
						}
					std::vector<Poly> cut;
					for (std::size_t si = 0; si < solids.size(); ++si)
					{
						const Solid& s = solids[si];
						if (owners != nullptr && std::max(gapAt(s0), gapAt(s1)) <= kCrack && (std::binary_search((*owners)[A.surface].begin(), (*owners)[A.surface].end(), si) || std::binary_search((*owners)[B.surface].begin(), (*owners)[B.surface].end(), si)))
							continue;
						footprints(s, path, cfg.cutBase, cfg.characterHeight, lo, hi, cfg.barrierHalfWidth, cut);
					}
					for (const Poly& c : cut)
					{
						const Poly over = intersect(quad, c);
						if (over.size() < 3 || area(over) < 1e-6)
							continue;
						double b0 = 1e30, b1 = -1e30;
						for (const P2& v : over)
						{
							const double t = (v[0] - A.a[0]) * ux + (v[1] - A.a[1]) * uz;
							b0 = std::min(b0, t);
							b1 = std::max(b1, t);
						}
						subtractInterval(parts, b0, b1);
					}
				}
			}
			for (const Interval& part : parts)
				if (part[1] - part[0] >= cfg.matchOverlap)
				{
					const double mid = 0.5 * (part[0] + part[1]);
					candidates.push_back({ std::max(0.0, gapAt(mid)), std::fabs(stepAt(mid)), i, j, part[0], part[1] });
				}
		}
	}
	std::sort(candidates.begin(), candidates.end(), [](const Candidate& x, const Candidate& y)
	{
		if (x.gap != y.gap)
			return x.gap < y.gap;
		if (x.step != y.step)
			return x.step < y.step;
		if (x.i != y.i)
			return x.i < y.i;
		if (x.j != y.j)
			return x.j < y.j;
		return x.t0 < y.t0;
	});
	std::vector<Intervals> taken(segs.size());
	const auto freeOf = [&](std::size_t s, double a, double b)
	{
		Intervals out{ { a, b } };
		for (const Interval& t : taken[s])
			subtractInterval(out, t[0], t[1]);
		return out;
	};
	std::vector<Link> links;
	for (const Candidate& c : candidates)
	{
		const Seg &A = segs[c.i], &B = segs[c.j];
		const double li = std::hypot(A.b[0] - A.a[0], A.b[1] - A.a[1]), lj = std::hypot(B.b[0] - B.a[0], B.b[1] - B.a[1]);
		const double ux = (A.b[0] - A.a[0]) / li, uz = (A.b[1] - A.a[1]) / li, vx = (B.b[0] - B.a[0]) / lj, vz = (B.b[1] - B.a[1]) / lj;
		// i's t -> j's u: the foot of A's point on B's line (B antiparallel: u falls as t rises); linear, so two points fix it
		const auto uOf = [&](double t) { const P2 p{ A.a[0] + ux * t, A.a[1] + uz * t }; return (p[0] - B.a[0]) * vx + (p[1] - B.a[1]) * vz; };
		const double uAt0 = uOf(0.0), uSlope = uOf(1.0) - uAt0;
		if (std::fabs(uSlope) < 1e-12)
			continue;
		for (const Interval& f : freeOf(c.i, c.t0, c.t1))
		{
			const double ua = std::clamp(uAt0 + uSlope * f[1], 0.0, lj), ub = std::clamp(uAt0 + uSlope * f[0], 0.0, lj);
			for (const Interval& g : freeOf(c.j, std::min(ua, ub), std::max(ua, ub)))
			{
				if (g[1] - g[0] < cfg.matchOverlap)
					continue;
				double t0 = (g[1] - uAt0) / uSlope, t1 = (g[0] - uAt0) / uSlope;
				if (t0 > t1)
					std::swap(t0, t1);
				t0 = std::max(t0, f[0]);
				t1 = std::min(t1, f[1]);
				if (t1 - t0 < cfg.matchOverlap)
					continue;
				links.push_back({ c.i, c.j, t0, t1, g[0], g[1] });
				taken[c.i].push_back({ t0, t1 });
				taken[c.j].push_back({ g[0], g[1] });
			}
		}
	}
	return links;
}

// ---- faces

struct FaceEdge
{
	P2 a; // start corner
	int uid = 0;
};

struct Face
{
	std::vector<FaceEdge> ring; // counter-clockwise; edge i runs ring[i].a -> ring[i+1].a
	Plane plane;
	std::int32_t data = 1;
	kworld::DoorKey door = 0;
	std::size_t shape = 0;
	std::size_t surface = 0;
	Side side = Side::Interior;
};

P2 edgeEnd(const Face& f, std::size_t i) { return f.ring[(i + 1) % f.ring.size()].a; }

Poly faceXz(const Face& f)
{
	Poly p;
	for (const FaceEdge& e : f.ring)
		p.push_back(e.a);
	return p;
}

double faceArea(const Face& f) { return area(faceXz(f)); }

// The side split's carve test (rwh.383 / rwh.381): how far outside the mask hull a piece's centroid may lie and the piece still be the interior's (the
// exe tests a 0.1 u box round the centroid; we take the distance to the worst plane).
constexpr double kCarveCentre = 0.1;

// A piece of one surface on one side, painted or not, before it is cut into faces.
struct Part
{
	std::size_t surface;
	Side side;
	std::int32_t data = 1;
	kworld::DoorKey door = 0;
	c2::Paths64 paths;
};

// One integer face during the decomposition.
struct IFace
{
	c2::Path64 ring;
	std::size_t part;
};

// One partition (kenshi-k16.7.300). Each surface's region is cut, welded and tidied on its own, so where two surfaces meet (the facets of a rock at
// an apex, a floor and the ramp beside it) each ends on corners of its own, a lattice step or two from the other's: the short edges and needles
// the tile converter then folded or collapsed. Here the parts are made to share them, exactly: corners of surfaces within `nearHeight` of each
// other there that lie a lattice step apart become one (the lower key; never a chain), and a corner within kOnEdge steps of another part's edge
// becomes a corner of that edge too (snap rounding: the edge is led through the corner). A part's paths are then cleaned (a corner twice in a
// row, a spike) and unioned, which splits a region the pinch closed. Repeated until nothing moves. Returns the corners still not shared.
std::size_t conformParts(std::vector<Part>& parts, const std::vector<Surface>& surfaces, const Grid& grid, double nearHeight, std::size_t& joined, std::size_t& inserted)
{
	constexpr std::int64_t kOnEdge4 = 9; // (2 * 1.5 steps)^2: a corner this close to an edge is on it
	const auto nearAt = [&](std::size_t sa, std::size_t sb, const c2::Point64& p)
	{
		if (sa == sb)
			return true;
		const P2 q = grid.from(p);
		return std::fabs(surfaces[sa].plane.at(q[0], q[1]) - surfaces[sb].plane.at(q[0], q[1])) <= nearHeight;
	};
	const auto nearAny = [&](std::size_t s, const std::vector<std::size_t>& list, const c2::Point64& p)
	{
		for (const std::size_t t : list)
			if (nearAt(s, t, p))
				return true;
		return false;
	};
	const auto clean = [](c2::Paths64& paths)
	{
		c2::Paths64 out;
		for (c2::Path64& p : paths)
		{
			for (bool again = true; again && p.size() >= 3;)
			{
				again = false;
				for (std::size_t k = 0; k < p.size() && p.size() >= 3; ++k)
				{
					const std::size_t n = p.size();
					if (p[k] == p[(k + 1) % n] || p[(k + n - 1) % n] == p[(k + 1) % n])
					{
						p.erase(p.begin() + static_cast<std::ptrdiff_t>(k));
						again = true;
						--k;
					}
				}
			}
			if (p.size() >= 3)
				out.push_back(std::move(p));
		}
		paths = out.empty() ? c2::Paths64{} : c2::Union(out, c2::FillRule::NonZero);
	};
	using Users = std::map<Key, std::vector<std::size_t>>;
	const auto usersOf = [&]
	{
		Users users;
		for (const Part& part : parts)
			for (const c2::Path64& path : part.paths)
				for (const c2::Point64& v : path)
				{
					std::vector<std::size_t>& list = users[keyOf(v)];
					if (std::find(list.begin(), list.end(), part.surface) == list.end())
						list.push_back(part.surface);
				}
		return users;
	};
	// the corners of other parts (or of this one) on the open edge a -> b of a part of surface s, in order along it
	const auto onEdge = [&](const Users& users, std::size_t s, const c2::Point64& a, const c2::Point64& b)
	{
		std::vector<std::pair<double, c2::Point64>> on;
		const std::int64_t dx = b.x - a.x, dy = b.y - a.y;
		const double len2 = static_cast<double>(dx) * static_cast<double>(dx) + static_cast<double>(dy) * static_cast<double>(dy);
		const std::int64_t y0 = std::min(a.y, b.y) - 2, y1 = std::max(a.y, b.y) + 2;
		for (auto it = users.lower_bound({ std::min(a.x, b.x) - 2, std::numeric_limits<std::int64_t>::min() }); it != users.end() && it->first.first <= std::max(a.x, b.x) + 2; ++it)
		{
			const c2::Point64 v(it->first.first, it->first.second);
			if (v.y < y0 || v.y > y1 || v == a || v == b)
				continue;
			const double t = static_cast<double>(v.x - a.x) * static_cast<double>(dx) + static_cast<double>(v.y - a.y) * static_cast<double>(dy);
			const double c = static_cast<double>(cross64(a, b, v));
			if (t <= 0.0 || t >= len2 || 4.0 * c * c > static_cast<double>(kOnEdge4) * len2 || !nearAny(s, it->second, v))
				continue;
			on.push_back({ t, v });
		}
		std::sort(on.begin(), on.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
		return on;
	};
	for (int pass = 0; pass < 6; ++pass)
	{
		bool changed = false;
		// corners a step apart
		{
			const Users users = usersOf();
			std::map<Key, Key> to;
			for (const auto& [key, list] : users)
			{
				if (to.count(key) != 0)
					continue;
				for (std::int64_t dx = 0; dx <= 1; ++dx)
					for (std::int64_t dy = -1; dy <= 1; ++dy)
					{
						const Key other{ key.first + dx, key.second + dy };
						const auto it = other > key ? users.find(other) : users.end();
						if (it == users.end() || to.count(other) != 0)
							continue;
						bool near = false;
						for (const std::size_t s : list)
							near = near || nearAny(s, it->second, c2::Point64(key.first, key.second));
						if (near)
							to[other] = key;
					}
			}
			if (!to.empty())
			{
				changed = true;
				joined += to.size();
				for (Part& part : parts)
				{
					bool moved = false;
					for (c2::Path64& path : part.paths)
						for (c2::Point64& v : path)
							if (const auto it = to.find(keyOf(v)); it != to.end())
							{
								v = c2::Point64(it->second.first, it->second.second);
								moved = true;
							}
					if (moved)
						clean(part.paths);
				}
			}
		}
		// corners on an edge
		{
			const Users users = usersOf();
			for (Part& part : parts)
			{
				bool cut = false;
				for (c2::Path64& path : part.paths)
				{
					c2::Path64 ring;
					for (std::size_t k = 0; k < path.size(); ++k)
					{
						ring.push_back(path[k]);
						for (const auto& [t, v] : onEdge(users, part.surface, path[k], path[(k + 1) % path.size()]))
						{
							ring.push_back(v);
							++inserted;
							cut = true;
						}
					}
					path = std::move(ring);
				}
				if (cut)
				{
					clean(part.paths);
					changed = true;
				}
			}
		}
		if (!changed)
			break;
	}
	std::size_t open = 0;
	const Users users = usersOf();
	for (const Part& part : parts)
		for (const c2::Path64& path : part.paths)
			for (std::size_t k = 0; k < path.size(); ++k)
				open += onEdge(users, part.surface, path[k], path[(k + 1) % path.size()]).size();
	return open;
}

// Twice the area the paths enclose (holes wind the other way and subtract), about their first corner: exact.
std::int64_t twiceArea(const c2::Paths64& paths)
{
	std::int64_t sum = 0;
	for (const c2::Path64& p : paths)
		for (std::size_t k = 1; k + 1 < p.size(); ++k)
			sum += cross64(p[0], p[k], p[k + 1]);
	return sum;
}

// Exact ear clipping of a counter-clockwise path with no hole. The path may touch itself (a hole that reached the outline leaves a corner on
// another edge, or a corner passed twice) but not cross itself: a corner inside another edge splits it first, and a corner that coincides with one
// of an ear's blocks the ear only when one of its own edges leaves into the ear. A corner on a straight line is never an ear's tip, and a corner
// on an ear's border blocks it, so no triangle reaches over another corner.
bool earClip(c2::Path64 p, c2::Paths64& tris)
{
	for (bool again = true; again;)
	{
		again = false;
		for (std::size_t i = 0; i < p.size() && !again; ++i)
		{
			const c2::Point64 a = p[i], b = p[(i + 1) % p.size()];
			const std::int64_t len2 = (b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y);
			for (std::size_t k = 0; k < p.size() && !again; ++k)
			{
				const std::int64_t along = (p[k].x - a.x) * (b.x - a.x) + (p[k].y - a.y) * (b.y - a.y);
				if (cross64(a, b, p[k]) != 0 || along <= 0 || along >= len2)
					continue;
				p.insert(p.begin() + static_cast<std::ptrdiff_t>(i) + 1, p[k]);
				again = true;
			}
		}
	}
	while (p.size() > 3)
	{
		const std::size_t n = p.size();
		std::size_t ear = n;
		for (std::size_t i = 0; i < n && ear == n; ++i)
		{
			const c2::Point64 &a = p[(i + n - 1) % n], &b = p[i], &c = p[(i + 1) % n];
			if (cross64(a, b, c) <= 0)
				continue;
			bool empty = true;
			for (std::size_t k = 0; k < n && empty; ++k)
			{
				if (k == i || k == (i + n - 1) % n || k == (i + 1) % n)
					continue;
				const c2::Point64& q = p[k];
				if (q == a || q == b || q == c)
				{
					// the same spot as a corner of the ear: its two edges must leave away from the ear
					for (const c2::Point64* next : { &p[(k + n - 1) % n], &p[(k + 1) % n] })
						empty = empty && !((q == a ? cross64(c, a, *next) > 0 && cross64(a, b, *next) > 0
							: q == b ? cross64(a, b, *next) > 0 && cross64(b, c, *next) > 0 : cross64(b, c, *next) > 0 && cross64(c, a, *next) > 0));
					continue;
				}
				empty = cross64(a, b, q) < 0 || cross64(b, c, q) < 0 || cross64(c, a, q) < 0;
			}
			if (empty)
				ear = i;
		}
		if (ear == n)
			return false;
		tris.push_back({ p[(ear + n - 1) % n], p[ear], p[(ear + 1) % n] });
		p.erase(p.begin() + static_cast<std::ptrdiff_t>(ear));
	}
	tris.push_back(std::move(p));
	return true;
}

// The region's triangles on its own corners. Clipper2's triangulation, checked: it can report success with triangles that cover more than the region
// (kenshi-k16.7.290: a simple 124-corner outline at the Hub, a wall top with teeth, came back as 3034 u2 of triangles over 2760 u2, so its faces
// lay over each other and over the neighbouring surfaces). When the triangles' area is off the region's by more than a strip one lattice step wide
// along its outline (a region's outline may cross itself by a step: the booleans round), a path with no hole is ear-clipped, and a region with holes
// is split on a vertical line through its first hole and each side done on its own. That result is used when it is nearer the region's area than
// Clipper2's, else Clipper2's stays, as it was before the check.
bool triangles(const c2::Paths64& pinched, c2::Paths64& tris, int depth = 0)
{
	// A path that visits one corner twice (two lobes touching at a point; the booleans leave them) is cut there into one loop per lobe: Clipper2's
	// triangulation and the ear clip both cover such a path wrongly (kenshi-k16.7.327: the Rebirth tower's floor, two lobes pinched at one corner,
	// came back as triangles over 205 u2 more than the region, and its faces lay over each other).
	c2::Paths64 paths;
	for (const c2::Path64& whole : pinched)
	{
		std::vector<c2::Point64> sorted(whole.begin(), whole.end());
		std::sort(sorted.begin(), sorted.end(), [](const c2::Point64& a, const c2::Point64& b) { return keyOf(a) < keyOf(b); });
		if (std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end())
		{
			paths.push_back(whole);
			continue;
		}
		std::vector<c2::Path64> open{ whole };
		while (!open.empty())
		{
			c2::Path64 p = std::move(open.back());
			open.pop_back();
			bool cut = false;
			for (std::size_t i = 0; i < p.size() && !cut; ++i)
				for (std::size_t j = i + 1; j < p.size() && !cut; ++j)
					if (p[i] == p[j])
					{
						open.emplace_back(p.begin() + static_cast<std::ptrdiff_t>(i), p.begin() + static_cast<std::ptrdiff_t>(j)); // the lobe between the two visits
						p.erase(p.begin() + static_cast<std::ptrdiff_t>(i), p.begin() + static_cast<std::ptrdiff_t>(j));
						open.push_back(std::move(p));
						cut = true;
					}
			if (!cut && p.size() >= 3)
				paths.push_back(std::move(p));
		}
	}
	const std::int64_t want = twiceArea(paths);
	double outline = 0;
	for (const c2::Path64& p : paths)
		for (std::size_t k = 0; k < p.size(); ++k)
			outline += std::hypot(static_cast<double>(p[(k + 1) % p.size()].x - p[k].x), static_cast<double>(p[(k + 1) % p.size()].y - p[k].y));
	const auto off = [&](const c2::Paths64& made)
	{
		std::int64_t sum = 0;
		for (const c2::Path64& t : made)
			sum += t.size() == 3 ? std::abs(cross64(t[0], t[1], t[2])) : 0;
		return std::abs(sum - want);
	};
	c2::Paths64 made;
	const bool clipper = c2::Triangulate(paths, made, true) == c2::TriangulateResult::success;
	if (clipper && static_cast<double>(off(made)) <= 2.0 * outline)
	{
		tris.insert(tris.end(), made.begin(), made.end());
		return true;
	}
	c2::Paths64 own;
	bool done = false;
	if (paths.size() == 1)
	{
		done = c2::Area(paths[0]) > 0.0 && earClip(paths[0], own);
	} else if (depth <= 24) {
		const c2::Path64* hole = nullptr;
		for (const c2::Path64& p : paths)
			if (hole == nullptr && c2::Area(p) < 0.0)
				hole = &p;
		done = true;
		if (hole == nullptr)
		{
			// several outlines, none inside another
			for (const c2::Path64& p : paths)
				done = done && triangles({ p }, own, depth + 1);
		} else {
			const c2::Rect64 all = c2::GetBounds(paths), inner = c2::GetBounds(*hole);
			const std::int64_t x = (inner.left + inner.right) / 2;
			for (const c2::Rect64& half : { c2::Rect64(all.left - 1, all.top - 1, x, all.bottom + 1), c2::Rect64(x, all.top - 1, all.right + 1, all.bottom + 1) })
			{
				const c2::Paths64 side = c2::Intersect(paths, { half.AsPath() }, c2::FillRule::NonZero);
				done = done && (side.empty() || triangles(side, own, depth + 1));
			}
		}
	}
	if (done && (!clipper || off(own) < off(made)))
	{
		if (depth == 0)
			stepTotals().retriangulated += 1;
		tris.insert(tris.end(), own.begin(), own.end());
		return true;
	}
	if (!clipper)
		return false;
	if (depth == 0)
		stepTotals().miscovered += 1;
	tris.insert(tris.end(), made.begin(), made.end());
	return true;
}

// Convex faces of a region: constrained Delaunay triangles merged across their longest shared edges first while the union stays convex
// (Hertel-Mehlhorn; exact integer tests).
bool decompose(const c2::Paths64& paths, std::size_t part, std::vector<IFace>& out)
{
	c2::Paths64 tris;
	if (!triangles(paths, tris))
		return false;
	std::vector<c2::Path64> faces;
	for (c2::Path64& t : tris)
	{
		if (t.size() != 3)
			continue;
		const std::int64_t c = cross64(t[0], t[1], t[2]);
		if (c == 0)
			continue;
		if (c < 0)
			std::reverse(t.begin(), t.end());
		faces.push_back(std::move(t));
	}
	// the interior edges, longest first
	std::map<std::pair<Key, Key>, std::size_t> owner; // directed edge -> face
	for (std::size_t f = 0; f < faces.size(); ++f)
		for (std::size_t k = 0; k < faces[f].size(); ++k)
			owner[{ keyOf(faces[f][k]), keyOf(faces[f][(k + 1) % faces[f].size()]) }] = f;
	struct Diagonal
	{
		double length;
		Key a, b;
	};
	std::vector<Diagonal> diagonals;
	for (const auto& [edge, f] : owner)
		if (edge.first < edge.second && owner.count({ edge.second, edge.first }) != 0)
			diagonals.push_back({ std::hypot(static_cast<double>(edge.second.first - edge.first.first), static_cast<double>(edge.second.second - edge.first.second)), edge.first, edge.second });
	std::sort(diagonals.begin(), diagonals.end(), [](const Diagonal& x, const Diagonal& y) { return x.length != y.length ? x.length > y.length : std::tie(x.a, x.b) < std::tie(y.a, y.b); });
	std::vector<char> alive(faces.size(), 1);
	for (const Diagonal& d : diagonals)
	{
		const auto ia = owner.find({ d.a, d.b }), ib = owner.find({ d.b, d.a });
		if (ia == owner.end() || ib == owner.end() || ia->second == ib->second)
			continue;
		const std::size_t A = ia->second, B = ib->second;
		const c2::Path64 &ra = faces[A], &rb = faces[B];
		// the shared chain: A's edges that B has reversed, consecutive; merged = A from the chain's end round to its start, then B's rest
		std::vector<char> sharedA(ra.size(), 0);
		std::size_t count = 0;
		for (std::size_t k = 0; k < ra.size(); ++k)
		{
			const auto it = owner.find({ keyOf(ra[(k + 1) % ra.size()]), keyOf(ra[k]) });
			sharedA[k] = it != owner.end() && it->second == B ? 1 : 0;
			count += sharedA[k];
		}
		std::size_t start = 0; // first shared edge of the run
		while (!(sharedA[start] && !sharedA[(start + ra.size() - 1) % ra.size()]))
			++start;
		bool run = true;
		for (std::size_t k = 0; k < count; ++k)
			run = run && sharedA[(start + k) % ra.size()];
		if (!run)
			continue;
		const c2::Point64 chainStart = ra[start], chainEnd = ra[(start + count) % ra.size()];
		c2::Path64 merged;
		for (std::size_t k = 0; k <= ra.size() - count; ++k)
			merged.push_back(ra[(start + count + k) % ra.size()]); // chainEnd ... chainStart
		std::size_t bStart = 0;
		while (!(rb[bStart] == chainStart))
			++bStart;
		for (std::size_t k = 1; k < rb.size(); ++k)
		{
			const c2::Point64& v = rb[(bStart + k) % rb.size()];
			if (v == chainEnd)
				break;
			merged.push_back(v);
		}
		bool convex = merged.size() >= 3;
		for (std::size_t k = 0; k < merged.size() && convex; ++k)
			convex = cross64(merged[(k + merged.size() - 1) % merged.size()], merged[k], merged[(k + 1) % merged.size()]) >= 0;
		std::vector<Key> seen;
		for (const c2::Point64& v : merged)
			seen.push_back(keyOf(v));
		std::sort(seen.begin(), seen.end());
		if (!convex || merged.size() >= 255 || std::adjacent_find(seen.begin(), seen.end()) != seen.end())	// 255: the original's maxNumEdgesPerFace (kenshi-rwh.337)
			continue;
		for (std::size_t f : { A, B })
			for (std::size_t k = 0; k < faces[f].size(); ++k)
				owner.erase({ keyOf(faces[f][k]), keyOf(faces[f][(k + 1) % faces[f].size()]) });
		faces[A] = std::move(merged);
		alive[B] = 0;
		for (std::size_t k = 0; k < faces[A].size(); ++k)
			owner[{ keyOf(faces[A][k]), keyOf(faces[A][(k + 1) % faces[A].size()]) }] = A;
	}
	for (std::size_t f = 0; f < faces.size(); ++f)
		if (alive[f])
			out.push_back({ std::move(faces[f]), part });
	return true;
}

using Clock = std::chrono::steady_clock;

// q * v * conj(q), q = (w, x, y, z) normalised; conj = true rotates by the inverse.
P3 rotate(const std::array<double, 4>& q, const P3& v, bool conj)
{
	const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	const double w = q[0] / n, s = conj ? -1.0 : 1.0;
	const double x = s * q[1] / n, y = s * q[2] / n, z = s * q[3] / n;
	// v + 2 w (u x v) + 2 u x (u x v), u = (x, y, z)
	const double cx = y * v[2] - z * v[1], cy = z * v[0] - x * v[2], cz = x * v[1] - y * v[0];
	return { v[0] + 2.0 * (w * cx + y * cz - z * cy), v[1] + 2.0 * (w * cy + z * cx - x * cz), v[2] + 2.0 * (w * cz + x * cy - y * cx) };
}

} // namespace

struct Obstruction::Impl
{
	Solid solid;
};

Obstruction::Obstruction(const kworld::WorldShape& shape) : impl_(new Impl{ makeSolid(shape) }) {}
Obstruction::~Obstruction() = default;
Obstruction::Obstruction(Obstruction&&) noexcept = default;

std::array<double, 4> Obstruction::box() const
{
	const Solid& s = impl_->solid;
	return { s.min[0], s.min[2], s.max[0], s.max[2] };
}

std::vector<std::vector<std::array<double, 2>>> Obstruction::footprints(double a, double b, double c, const Settings& settings,
	const std::array<double, 2>& lo, const std::array<double, 2>& hi) const
{
	std::vector<Poly> out;
	knav::surfgen::footprints(impl_->solid, Plane{ a, b, c }, settings.cutBase, settings.characterHeight, lo, hi, settings.barrierHalfWidth, out);
	return out;
}

StepTotals& stepTotals()
{
	static StepTotals totals;
	return totals;
}

void resetStepTotals()
{
	StepTotals& t = stepTotals();
	for (std::atomic<std::size_t>* c : { &t.calls, &t.pieces, &t.surfaces, &t.cutPaths, &t.cutCorners, &t.mergePaths, &t.mergeCorners, &t.narrowPaths, &t.narrowCorners, &t.parts, &t.faces7, &t.faceCorners7, &t.faces, &t.retriangulated, &t.miscovered, &t.weldEmpty })
		*c = 0;
}

native::Mesh generate(const Input& input, const Settings& cfgIn, Report* report)
{
	Settings cfgTraced;
	if (KSIM_DEV && !cfgIn.cutTrace)	// debug output only, a dev build's
		if (const char* at = std::getenv("KSIM_SURFGEN_CUT_AT"))
		{
			P3 p{};
			if (std::sscanf(at, "%lf,%lf,%lf", &p[0], &p[1], &p[2]) == 3)
			{
				cfgTraced = cfgIn;
				cfgTraced.cutTrace = p;
			}
		}
	const Settings& cfg = cfgTraced.cutTrace ? cfgTraced : cfgIn;
	if (input.pose)
	{
		// shapes in the building's frame: generate there, the mesh (and the narrow cut's triangles) out into the world; the seed comes in
		const Input::Pose& pose = *input.pose;
		const P3 up = rotate(pose.rotation, { 0.0, 1.0, 0.0 }, true); // world up in the building's frame
		// A tilted placement: the cut column and the slope test are world-vertical (Havok's), the building's are not. Shear the frame along y so that
		// `up` is the y axis (a unit step along it a unit step in y: heights stay distances along world up); the lattice axes x, z stay. Level: no-op.
		const bool tilted = std::fabs(up[0]) > 1e-9 || std::fabs(up[2]) > 1e-9;
		if (up[1] < 0.85)
		{
			// Leaning more than about 30 degrees (a ruin on its side): the shear's 1/up.y grows without bound. World axes are world up: bake the world-placed
			// shapes there, no pose (the lattice is off the walls' axes, as for any world-frame bake).
			Input world = input;
			world.pose.reset();
			world.extraCut.clear(); // in the building's frame: not carried into a world-frame bake
			std::vector<kworld::WorldShape> placed;
			placed.reserve(input.shapes.size() + input.mask.size());
			const auto make = [&](const kworld::WorldShape* w) -> const kworld::WorldShape*
			{
				if (w == nullptr)
					return nullptr;
				kworld::WorldShape c = *w;
				c.min = { 1e30f, 1e30f, 1e30f };
				c.max = { -1e30f, -1e30f, -1e30f };
				for (std::size_t i = 0; i + 2 < c.vertices.size(); i += 3)
				{
					const P3 r = rotate(pose.rotation, { c.vertices[i], c.vertices[i + 1], c.vertices[i + 2] }, false);
					for (std::size_t k = 0; k < 3; ++k)
					{
						c.vertices[i + k] = static_cast<float>(r[k] + pose.origin[k]);
						c.min[k] = std::min(c.min[k], c.vertices[i + k]);
						c.max[k] = std::max(c.max[k], c.vertices[i + k]);
					}
				}
				placed.push_back(std::move(c));
				return &placed.back();
			};
			for (const kworld::WorldShape*& w : world.shapes)
				w = make(w);
			for (const kworld::WorldShape*& w : world.mask)
				w = make(w);
			return generate(world, cfg, report);
		}
		const double sx = up[0] / up[1], sz = up[2] / up[1];
		const auto shear = [&](const P3& p) { return P3{ p[0] - sx * p[1], p[1] / up[1], p[2] - sz * p[1] }; };
		const auto unshear = [&](const P3& p) { return P3{ p[0] + up[0] * p[1], up[1] * p[1], p[2] + up[2] * p[1] }; };
		const auto toWorld = [&](const P3& p0)
		{
			const P3 p = tilted ? unshear(p0) : p0;
			const P3 r = rotate(pose.rotation, p, false);
			return P3{ r[0] + pose.origin[0], r[1] + pose.origin[1], r[2] + pose.origin[2] };
		};
		Input in = input;
		in.pose.reset();
		// the special-case cut is laid out in the building's frame at one floor's height: sheared with that height, as the floor it cuts is
		if (tilted)
			for (Input::ExtraCut& extra : in.extraCut)
			{
				const double y = 0.5 * (extra.yLo + extra.yHi);
				for (auto* rings : { &extra.solid, &extra.open, &extra.inside })
					for (auto& ring : *rings)
						for (std::array<double, 2>& p : ring)
							p = { p[0] - sx * y, p[1] - sz * y };
				extra.at = { extra.at[0] - sx * y, extra.at[1] - sz * y };
				extra.yLo /= up[1];
				extra.yHi /= up[1];
				if (std::abs(extra.sideLo) < 1e200)
					extra.sideLo /= up[1];
			}
		Settings sheared = cfg;
		if (cfg.cutTrace)
		{
			sheared.cutTrace = rotate(pose.rotation, { (*cfg.cutTrace)[0] - pose.origin[0], (*cfg.cutTrace)[1] - pose.origin[1], (*cfg.cutTrace)[2] - pose.origin[2] }, true);
			if (tilted)
				sheared.cutTrace = shear(*sheared.cutTrace);
		}
		if (cfg.onStage)
			sheared.onStage = [&](const char* name, const std::vector<std::vector<P3>>& rings)
			{
				std::vector<std::vector<P3>> placed = rings;
				for (std::vector<P3>& ring : placed)
					for (P3& v : ring)
						v = toWorld(v);
				cfg.onStage(name, placed);
			};
		std::vector<kworld::WorldShape> copies;
		if (tilted)
		{
			sheared.up = up;
			copies.reserve(input.shapes.size() + input.mask.size());
			const auto make = [&](const kworld::WorldShape* w) -> const kworld::WorldShape*
			{
				if (w == nullptr)
					return nullptr;
				kworld::WorldShape c = *w;
				c.min = { 1e30f, 1e30f, 1e30f };
				c.max = { -1e30f, -1e30f, -1e30f };
				for (std::size_t i = 0; i + 2 < c.vertices.size(); i += 3)
				{
					const P3 q = shear({ c.vertices[i], c.vertices[i + 1], c.vertices[i + 2] });
					for (std::size_t k = 0; k < 3; ++k)
					{
						c.vertices[i + k] = static_cast<float>(q[k]);
						c.min[k] = std::min(c.min[k], c.vertices[i + k]);
						c.max[k] = std::max(c.max[k], c.vertices[i + k]);
					}
				}
				copies.push_back(std::move(c));
				return &copies.back();
			};
			for (const kworld::WorldShape*& w : in.shapes)
				w = make(w);
			for (const kworld::WorldShape*& w : in.mask)
				w = make(w);
		}
		in.seedIsNode = input.seedIsNode;
		if (input.seed)
		{
			in.seed = rotate(pose.rotation, { (*input.seed)[0] - pose.origin[0], (*input.seed)[1] - pose.origin[1], (*input.seed)[2] - pose.origin[2] }, true);
			if (tilted)
				in.seed = shear(*in.seed);
		}
		for (const kworld::WorldShape* w : input.shapes)
			if (w != nullptr && w->boundary)
				in.rayFromOrigin = true; // a ruin: its interior job seeds from a ray down from the building origin (rwh.360)
		// no location node either: the exe's ray down from the origin (rwh.370); it applies only where no explicit seed is set, and no landing falls back to the lowest piece
		in.rayFromOrigin = in.rayFromOrigin || !input.seed;
		native::Mesh mesh = generate(in, sheared, report);
		for (P3& v : mesh.vertices)
			v = toWorld(v);
		if (report != nullptr)
			for (auto& tri : report->narrowQuads)
				for (P3& v : tri)
					v = toWorld(v);
		return mesh;
	}
	Report local;
	Report& rep = report != nullptr ? *report : local;
	rep = Report{};
	const Grid grid{ 1.0 / cfg.lattice };
	auto stageStart = Clock::now();
	const auto stage = [&](const char* name)
	{
		const auto now = Clock::now();
		rep.stages.push_back({ name, std::chrono::duration<double, std::milli>(now - stageStart).count() });
		stageStart = now;
	};
	// debug (Settings::onStage): the geometry a stage leaves, as rings in this call's frame
	const auto lift = [&](const c2::Path64& path, const Plane& plane)
	{
		std::vector<P3> ring;
		for (const c2::Point64& q : path)
		{
			const P2 v = grid.from(q);
			ring.push_back({ v[0], plane.at(v[0], v[1]), v[1] });
		}
		return ring;
	};

	// A ruin's destroyed boundary still cuts as a solid here, as on master. Leaving it out (the exe gives it to the interior job only, as vertical
	// cut-only sheets that cut no floor: kinspect findings/rwh421_ruin_destroyed_boundary_mesh_static.md; it fixed the porch slab of 35,10/6) broke
	// the Hub route hub_850815 (zone 20,32) in the world check of 2026-12-08, so it waits for the ruin generator (kenshi-ffmi.79, kenshi-ffmi.74).
	std::vector<Solid> solids;
	for (const kworld::WorldShape* s : input.shapes)
		if (s != nullptr && s->use != kworld::NavUse::Door && s->indices.size() >= 3)
			solids.push_back(makeSolid(*s));

	// 1. walkable pieces, grouped into surfaces (one plane each, against the first piece's plane)
	std::vector<Piece> pieces;
	for (std::size_t si = 0; si < solids.size(); ++si)
		if (solids[si].shape->use == kworld::NavUse::Walkable)
		{
			++rep.walkableShapes;
			shapePieces(solids[si], si, cfg, pieces);
		}
	rep.pieces = pieces.size();
	std::vector<Surface> surfaces;
	for (std::size_t pi = 0; pi < pieces.size(); ++pi)
	{
		const Piece& piece = pieces[pi];
		Surface* home = nullptr;
		for (Surface& s : surfaces)
		{
			bool near = true;
			for (const P2& v : piece.poly)
				near = near && std::fabs(s.plane.at(v[0], v[1]) - piece.plane.at(v[0], v[1])) <= cfg.ownerTolerance;
			if (near)
			{
				home = &s;
				break;
			}
		}
		if (home == nullptr)
		{
			home = &surfaces.emplace_back();
			home->plane = piece.plane;
		}
		home->pieces.push_back(pi);
		home->shape = std::min(home->shape, piece.shape);
		for (const P2& v : piece.poly)
			for (std::size_t k = 0; k < 2; ++k)
			{
				home->bmin[k] = std::min(home->bmin[k], v[k]);
				home->bmax[k] = std::max(home->bmax[k], v[k]);
			}
	}
	stage("pieces");
	if (cfg.onStage)
	{
		std::vector<std::vector<P3>> rings;
		for (const Piece& piece : pieces)
		{
			std::vector<P3>& ring = rings.emplace_back();
			for (const P2& v : piece.poly)
				ring.push_back({ v[0], piece.plane.at(v[0], v[1]), v[1] });
		}
		cfg.onStage("pieces", rings);
	}
	const auto regionsOut = [&](const char* name)
	{
		if (!cfg.onStage)
			return;
		std::vector<std::vector<P3>> rings;
		for (const Surface& s : surfaces)
			for (const c2::Path64& path : s.region)
				rings.push_back(lift(path, s.plane));
		cfg.onStage(name, rings);
	};

	// A ruin's destroyed boundary: its walls' plan bands, unioned, close a ring; the interior is the floor inside it (the exe's interior job floods
	// from a seed inside the outline; the floor beyond the walls is the zone's). No closed ring holding the seed (a fence with a gap): no clip, an ordinary building.
	c2::Paths64 boundaryRing;
	{
		c2::Paths64 bands;
		for (const kworld::WorldShape* b : input.shapes)
			if (b != nullptr && b->boundary)
				for (std::size_t t = 0; t + 2 < b->indices.size(); t += 3)
				{
					Poly tri;
					for (std::size_t k = 0; k < 3; ++k)
					{
						const std::size_t v = static_cast<std::size_t>(b->indices[t + k]) * 3;
						tri.push_back({ b->vertices[v], b->vertices[v + 2] });
					}
					if (area(tri) < 0.0)
						std::reverse(tri.begin(), tri.end());
					bands.push_back(grid.path(tri));
				}
		if (!bands.empty())
		{
			c2::PolyTree64 tree;
			c2::Clipper64 clipper;
			clipper.AddSubject(bands);
			clipper.Execute(c2::ClipType::Union, c2::FillRule::NonZero, tree);
			// the ring that clips is the closed ring that holds the interior's seed, the origin ray's xz (helper rule kenshi-ffmi.50 (1), k16.7.499); a closed
			// ring that does not hold it never clips, and none holding it is no clip
			const c2::Point64 seedPoint = grid.path({ { 0.0, 0.0 } })[0];
			for (const auto& outer : tree)
			{
				if (outer->Count() > 0 && c2::PointInPolygon(seedPoint, outer->Polygon()) != c2::PointInPolygonResult::IsOutside)
					boundaryRing.push_back(outer->Polygon());
			}
		}
	}
	// 2. regions: the surface's pieces minus every solid's footprint on its plane (a convex solid never cuts its own top, a triangle of an open
	// shape never cuts the surface it is part of). A piece up to ownerTolerance off the surface's plane is cut against its OWN plane when it
	// strays more than cutBase: against the surface's, two near-coplanar layers (a bridge deck's overlapping triangles, 0.03 - 0.08 u apart) each
	// read the other as over it by more than cutBase and both lose the overlap (kenshi-k16.7.330).
	// Whether each solid is a walkable one (input.stepShapes), once: a find per surface and solid was a third of zone 52,52's bake (kenshi-ffmi.164).
	std::vector<char> solidStep(solids.size(), 0);
	if (cfg.stepBase > cfg.cutBase)
	{
		std::vector<const kworld::WorldShape*> sortedSteps = input.stepShapes;
		std::sort(sortedSteps.begin(), sortedSteps.end());
		for (std::size_t sj = 0; sj < solids.size(); ++sj)
			solidStep[sj] = std::binary_search(sortedSteps.begin(), sortedSteps.end(), solids[sj].shape);
	}
	for (Surface& s : surfaces)
	{
		std::vector<std::size_t> near, strays;
		for (const std::size_t pi : s.pieces)
		{
			double dev = 0.0;
			for (const P2& v : pieces[pi].poly)
				dev = std::max(dev, std::fabs(s.plane.at(v[0], v[1]) - pieces[pi].plane.at(v[0], v[1])));
			(dev > cfg.cutBase ? strays : near).push_back(pi);
		}
		const auto regionOf = [&](const std::vector<std::size_t>& group, const Plane& plane)
		{
			c2::Paths64 own;
			P2 gmin{ 1e30, 1e30 }, gmax{ -1e30, -1e30 };
			std::vector<std::size_t> ownSolids;
			std::map<std::size_t, std::vector<std::size_t>> ownTriangles;
			// sorted for the membership tests below (kenshi-ffmi.164: a linear find per piece and per solid was a third of zone 52,52's bake)
			std::vector<std::size_t> sortedGroup = group;
			std::sort(sortedGroup.begin(), sortedGroup.end());
			for (const std::size_t pi : s.pieces)
			{
				const bool inGroup = std::binary_search(sortedGroup.begin(), sortedGroup.end(), pi);
				if (pieces[pi].triangle == SIZE_MAX)
					ownSolids.push_back(pieces[pi].shape);
				else if (inGroup)
					ownTriangles[pieces[pi].shape].push_back(pieces[pi].triangle);
			}
			for (const std::size_t pi : group)
			{
				own.push_back(grid.path(pieces[pi].poly));
				for (const P2& v : pieces[pi].poly)
					for (std::size_t k = 0; k < 2; ++k)
					{
						gmin[k] = std::min(gmin[k], v[k]);
						gmax[k] = std::max(gmax[k], v[k]);
					}
			}
			for (auto& [shape, tris] : ownTriangles)
				std::sort(tris.begin(), tris.end());
			std::sort(ownSolids.begin(), ownSolids.end());
			std::vector<Poly> cutters;
			for (std::size_t sj = 0; sj < solids.size(); ++sj)
			{
				if (std::binary_search(ownSolids.begin(), ownSolids.end(), sj))
					continue;
				const auto skip = ownTriangles.find(sj);
				const std::vector<std::size_t>* skipTriangles = skip != ownTriangles.end() ? &skip->second : nullptr;
				const bool step = solidStep[sj];
				if (cfg.confirmBase > cfg.cutBase)
				{
					std::vector<Poly> real;
					footprints(solids[sj], plane, cfg.confirmBase, cfg.characterHeight, gmin, gmax, cfg.barrierHalfWidth, real, skipTriangles);
					if (real.empty())
						continue;
				}
				const std::size_t cuttersBefore = cutters.size();
				if (!step)
				{
					footprints(solids[sj], plane, cfg.cutBase, cfg.characterHeight, gmin, gmax, cfg.barrierHalfWidth, cutters, skipTriangles);
				} else {
					// A walkable solid (kenshi-ffmi.64): each connected part of its footprint cuts as ever when the solid rises over stepBase somewhere
					// in it (a ramp running under a platform is cut along their crossing line, Heng 42,22 door 151), and not at all when it stays within
					// stepBase all over (two skewed wall tops overlapping: mergeOverlaps gives the whole overlap to one of them)
					std::vector<Poly> low, high;
					footprints(solids[sj], plane, cfg.cutBase, cfg.characterHeight, gmin, gmax, cfg.barrierHalfWidth, low, skipTriangles);
					footprints(solids[sj], plane, cfg.stepBase, cfg.characterHeight, gmin, gmax, cfg.barrierHalfWidth, high, skipTriangles);
					c2::Paths64 lowPaths, highPaths;
					for (const Poly& c : low)
						lowPaths.push_back(grid.path(c));
					for (const Poly& c : high)
						highPaths.push_back(grid.path(c));
					const c2::Paths64 parts = c2::Union(lowPaths, c2::FillRule::NonZero);
					highPaths = c2::Union(highPaths, c2::FillRule::NonZero);
					// a cutting part hands on the footprints it is made of, untouched: the cut then has the corners it has without the trial
					std::vector<bool> cuts(low.size(), false);
					for (const c2::Path64& part : parts)
						if (c2::Area(part) > 0 && !highPaths.empty() && std::fabs(c2::Area(c2::Intersect({ part }, highPaths, c2::FillRule::NonZero))) > 0)
							for (std::size_t li = 0; li < low.size(); ++li)
								if (!cuts[li] && std::fabs(c2::Area(c2::Intersect({ lowPaths[li] }, { part }, c2::FillRule::NonZero))) > 0)
									cuts[li] = true;
					for (std::size_t li = 0; li < low.size(); ++li)
						if (cuts[li])
							cutters.push_back(low[li]);
				}
				// debug: KSIM_SURFGEN_CUT_AT="x,y,z" (world) names the solids whose footprint on a surface within 3 u of that point holds it
				if (cfg.cutTrace)
				{
					const char* at = std::getenv("KSIM_SURFGEN_CUT_AT");
					const double px = (*cfg.cutTrace)[0], pz = (*cfg.cutTrace)[2];
					if (std::fabs(plane.at(px, pz) - (*cfg.cutTrace)[1]) < 3.0)
						for (std::size_t c = cuttersBefore; c < cutters.size(); ++c)
						{
							bool inside = cutters[c].size() >= 3;
							for (std::size_t k = 0; k < cutters[c].size() && inside; ++k)
							{
								const P2& a = cutters[c][k];
								const P2& b = cutters[c][(k + 1) % cutters[c].size()];
								inside = (b[0] - a[0]) * (pz - a[1]) - (b[1] - a[1]) * (px - a[0]) >= -1e-9;
							}
							if (inside)
								std::fprintf(stderr, "surfgen cut at %s: solid %zu boundary %d use %d closed %d solid %d, %zu vertices, box %.2f %.2f %.2f .. %.2f %.2f %.2f, surface plane y %.2f there, footprint %zu of %zu\n", at, sj, solids[sj].shape->boundary ? 1 : 0,
									static_cast<int>(solids[sj].shape->use), solids[sj].shape->closed ? 1 : 0, solids[sj].shape->solid ? 1 : 0, solids[sj].v.size(), solids[sj].min[0], solids[sj].min[1], solids[sj].min[2],
									solids[sj].max[0], solids[sj].max[1], solids[sj].max[2], plane.at(px, pz), c - cuttersBefore, cutters.size() - cuttersBefore);
						}
				}
			}
			c2::Paths64 cut;
			for (const Poly& c : cutters)
				cut.push_back(grid.path(c));
			cut = c2::Union(cut, c2::FillRule::NonZero);
			// a named building's special-case cut (Input::ExtraCut)
			for (const Input::ExtraCut& extra : input.extraCut)
			{
				// the surface's height where it lies (a small piece's own plane is not to be read far from it)
				const double y = plane.at(0.5 * (gmin[0] + gmax[0]), 0.5 * (gmin[1] + gmax[1]));
				if (y < extra.yLo || y > extra.yHi)
					continue;
				c2::Paths64 solid, open;
				for (const auto& ring : extra.solid)
					solid.push_back(grid.path(Poly(ring.begin(), ring.end())));
				for (const auto& ring : extra.open)
					open.push_back(grid.path(Poly(ring.begin(), ring.end())));
				cut = c2::Union(cut, c2::Difference(c2::Union(solid, c2::FillRule::NonZero), c2::Union(open, c2::FillRule::NonZero), c2::FillRule::NonZero), c2::FillRule::NonZero);
			}
			return c2::Difference(c2::Union(own, c2::FillRule::NonZero), cut, c2::FillRule::NonZero);
		};
		s.region = near.empty() ? c2::Paths64{} : regionOf(near, s.plane);
		for (const std::size_t pi : strays)
		{
			const c2::Paths64 more = regionOf({ pi }, pieces[pi].plane);
			s.region.insert(s.region.end(), more.begin(), more.end());
		}
		if (!strays.empty())
			s.region = c2::Union(s.region, c2::FillRule::NonZero);
	}
	const auto countRegions = [&](std::atomic<std::size_t>& paths, std::atomic<std::size_t>& corners)
	{
		for (const Surface& s : surfaces)
		{
			paths += s.region.size();
			for (const c2::Path64& path : s.region)
				corners += path.size();
		}
	};
	stepTotals().calls += 1;
	stepTotals().pieces += pieces.size();
	stepTotals().surfaces += surfaces.size();
	countRegions(stepTotals().cutPaths, stepTotals().cutCorners);
	stage("cut");
	regionsOut("cut");

	// 3. merge where two surfaces still overlap in plan within mergeHeight of each other (kenshi-k16.7.282): per connected piece of that overlap,
	// the higher surface there (its mean height over the piece; tie: the lower index) keeps all of it and the other loses all of it, so the loser's
	// edge lies on the winner's edge with a small step. One decision per piece, never per point: "higher wins" per point splits along the planes'
	// crossing line and leaves slivers either side (the Rebirth watchtower's stair top under its landing, kenshi-ffmi.27). Storeys stacked in the
	// same plan further apart than mergeHeight are not an overlap. Then the weld.
	const auto mergeOverlaps = [&]
	{
		for (std::size_t q = 0; q < surfaces.size(); ++q)
		{
			for (std::size_t p = 0; p < q && !surfaces[q].region.empty(); ++p)
			{
				Surface &P = surfaces[p], &Q = surfaces[q];
				const P2 lo{ std::max(P.bmin[0], Q.bmin[0]), std::max(P.bmin[1], Q.bmin[1]) }, hi{ std::min(P.bmax[0], Q.bmax[0]), std::min(P.bmax[1], Q.bmax[1]) };
				if (P.region.empty() || lo[0] >= hi[0] || lo[1] >= hi[1])
					continue;
				const Poly near = strip(box(lo, hi), P.plane.a - Q.plane.a, P.plane.b - Q.plane.b, P.plane.c - Q.plane.c, -cfg.mergeHeight, cfg.mergeHeight);
				if (near.size() < 3)
					continue;
				const c2::Paths64 overlap = c2::Intersect(c2::Intersect(P.region, Q.region, c2::FillRule::NonZero), { grid.path(near) }, c2::FillRule::NonZero);
				for (const c2::Path64& outer : overlap)
				{
					if (c2::Area(outer) <= 0.0)
						continue; // a hole: it goes with its outer
					const c2::Paths64 piece = c2::Intersect(overlap, { outer }, c2::FillRule::NonZero);
					// the piece's centroid, about its first corner (holes wind the other way and subtract)
					const P2 o = grid.from(outer[0]);
					double a2 = 0, cx = 0, cz = 0;
					for (const c2::Path64& path : piece)
						for (std::size_t k = 0; k < path.size(); ++k)
						{
							const P2 u = grid.from(path[k]), v = grid.from(path[(k + 1) % path.size()]);
							const double cross = (u[0] - o[0]) * (v[1] - o[1]) - (v[0] - o[0]) * (u[1] - o[1]);
							a2 += cross;
							cx += (u[0] + v[0] - 2.0 * o[0]) * cross;
							cz += (u[1] + v[1] - 2.0 * o[1]) * cross;
						}
					if (a2 == 0.0)
						continue;
					cx = o[0] + cx / (3.0 * a2);
					cz = o[1] + cz / (3.0 * a2);
					// heights within `weld` of each other are a tie (float noise between near-coplanar floors): the lower index keeps it. A tie decided by
					// that noise flips piece by piece and cut zone 46,16's building 357 off its entrance (kenshi-k16.7.282).
					Surface& loser = Q.plane.at(cx, cz) > P.plane.at(cx, cz) + cfg.weld ? P : Q;
					loser.region = c2::Difference(loser.region, piece, c2::FillRule::NonZero);
				}
			}
		}
	};
	mergeOverlaps();
	for (Surface& s : surfaces)
	{
		const bool had = !s.region.empty();
		s.region = tidy(weld(s.region, cfg.weld * grid.s, true, kHairHole * grid.s * grid.s));
		if (had && s.region.empty())
		{
			stepTotals().weldEmpty += 1;
			if (cfg.weldEmptied != nullptr)
				*cfg.weldEmptied += 1;
		}
		if (input.clip)
			s.region = c2::Intersect(s.region, { grid.path(box({ (*input.clip)[0], (*input.clip)[1] }, { (*input.clip)[2], (*input.clip)[3] })) }, c2::FillRule::NonZero);
	}
	// The weld works on each surface alone: its closing fills a crack between two parts of one surface although another surface lies in it, and the
	// two then overlap by up to 2 weld along that line (Heft 139 pairs of top faces over each other, 16 u2: the thin faces the tile converter folded
	// or collapsed, kenshi-k16.7.297). The same rule again takes the overlap from the loser, so the surfaces meet on one line.
	{
		std::vector<double> before;
		for (const Surface& s : surfaces)
			before.push_back(c2::Area(s.region));
		mergeOverlaps();
		// What a surface is left with where it lost: the weld's opening again, so no speck or hair stays between the two (one made a face that crossed
		// itself at Heft). The opening rounds its corners to the lattice, a step over the winner's edge at most: the rule once more, last, so the two
		// regions end on one line.
		bool opened = false;
		for (std::size_t i = 0; i < surfaces.size(); ++i)
			if (c2::Area(surfaces[i].region) != before[i])
			{
				surfaces[i].region = weld(surfaces[i].region, cfg.weld * grid.s, false);
				opened = true;
			}
		if (opened)
			mergeOverlaps();
		// The merges' Differences leave untidied paths (collinear runs, touching spikes); Clipper2's Delaunay ran away on them at zone 55,53
		// (27 GB, kenshi-k16.7.302). Tidy as after the weld.
		for (Surface& s : surfaces)
			s.region = tidy(s.region);
	}
	countRegions(stepTotals().mergePaths, stepTotals().mergeCorners);
	stage("merge+weld");
	regionsOut("merge+weld");

	// 4. links between the regions (whole building, before the hull): what is not linked is a wall
	std::vector<std::vector<std::size_t>> owners(surfaces.size()); // per surface: the solids that supplied its pieces
	for (std::size_t si = 0; si < surfaces.size(); ++si)
	{
		for (const std::size_t pi : surfaces[si].pieces)
			owners[si].push_back(pieces[pi].shape);
		std::sort(owners[si].begin(), owners[si].end());
	}
	std::vector<Seg> regionSegs;
	for (std::size_t si = 0; si < surfaces.size(); ++si)
		for (const c2::Path64& path : surfaces[si].region)
			for (std::size_t k = 0; k < path.size(); ++k)
				regionSegs.push_back({ grid.from(path[k]), grid.from(path[(k + 1) % path.size()]), &surfaces[si].plane, si });
	std::vector<Link> regionLinks = matchEdges(regionSegs, solids, cfg, nullptr, &owners);
	if (cfg.minPassage > 0.0)
	{
		// A passage between two surfaces is as wide as its run of links: links of one surface pair whose ends touch chain into a run, and a run
		// shorter than minPassage is a wall (user 2026-11-24, a panel beside a ramp linked over 1.2 u at its corner: "It's only a hop up from the
		// extreme corner. It should be rejected because the far end is too much of a hop"). The same rule as the narrow cut: no passage narrower
		// than a character.
		struct End
		{
			std::pair<std::size_t, std::size_t> pair; // (lower surface, higher surface)
			P2 a, b; // the link's ends on the lower surface's boundary
		};
		const auto at = [](const Seg& s, double t)
		{
			const double len = std::hypot(s.b[0] - s.a[0], s.b[1] - s.a[1]);
			return P2{ s.a[0] + (s.b[0] - s.a[0]) * t / len, s.a[1] + (s.b[1] - s.a[1]) * t / len };
		};
		std::vector<End> ends;
		for (const Link& l : regionLinks)
		{
			const Seg &A = regionSegs[l.i], &B = regionSegs[l.j];
			if (A.surface <= B.surface)
				ends.push_back({ { A.surface, B.surface }, at(A, l.t0), at(A, l.t1) });
			else
				ends.push_back({ { B.surface, A.surface }, at(B, l.u0), at(B, l.u1) });
		}
		std::vector<std::size_t> run(ends.size());
		for (std::size_t k = 0; k < run.size(); ++k)
			run[k] = k;
		const std::function<std::size_t(std::size_t)> root = [&](std::size_t k) { return run[k] == k ? k : run[k] = root(run[k]); };
		const double touch = 2.0 * cfg.weld;
		const auto near = [&](const P2& p, const P2& q) { return std::hypot(p[0] - q[0], p[1] - q[1]) <= touch; };
		for (std::size_t k = 0; k < ends.size(); ++k)
			for (std::size_t m = k + 1; m < ends.size(); ++m)
				if (ends[k].pair == ends[m].pair
					&& (near(ends[k].a, ends[m].a) || near(ends[k].a, ends[m].b) || near(ends[k].b, ends[m].a) || near(ends[k].b, ends[m].b)))
					run[root(k)] = root(m);
		std::vector<double> length(ends.size(), 0.0);
		for (std::size_t k = 0; k < ends.size(); ++k)
			length[root(k)] += std::hypot(ends[k].b[0] - ends[k].a[0], ends[k].b[1] - ends[k].a[1]);
		std::vector<Link> kept;
		for (std::size_t k = 0; k < ends.size(); ++k)
			if (length[root(k)] >= cfg.minPassage)
				kept.push_back(regionLinks[k]);
			else
				++rep.shortLinks;
		regionLinks = std::move(kept);
	}
	// per surface pair, the linked stretches of the first's boundary (start -> end along it), for the face links
	struct Stretch
	{
		P2 a, b;
	};
	std::map<std::pair<std::size_t, std::size_t>, std::vector<Stretch>> linkedStretches;
	std::vector<Intervals> linkedOn(regionSegs.size());
	for (const Link& l : regionLinks)
	{
		const Seg &A = regionSegs[l.i], &B = regionSegs[l.j];
		const auto at = [](const Seg& s, double t)
		{
			const double len = std::hypot(s.b[0] - s.a[0], s.b[1] - s.a[1]);
			return P2{ s.a[0] + (s.b[0] - s.a[0]) * t / len, s.a[1] + (s.b[1] - s.a[1]) * t / len };
		};
		linkedStretches[{ A.surface, B.surface }].push_back({ at(A, l.t0), at(A, l.t1) });
		linkedStretches[{ B.surface, A.surface }].push_back({ at(B, l.u0), at(B, l.u1) });
		linkedOn[l.i].push_back({ l.t0, l.t1 });
		linkedOn[l.j].push_back({ l.u0, l.u1 });
	}
	stage("region links");

	// 5. the narrow cut: an opening of the floor by a disc of minPassage. Centres: each region minus its walls grown round by r (the walls of every
	// surface within characterHeight in height there: a disc on a stair tread meets the next tread's side wall). The kept floor: the centres of
	// every surface within characterHeight, grown back by r with mitred corners (a room corner comes back whole, a tip sharper than cornerMitre is
	// squared off), cut to the region. A link is not a wall: a tread is narrow only across the stair.
	if (cfg.minPassage > 0.0)
	{
		const double r = 0.5 * cfg.minPassage;
		struct Wall
		{
			c2::Path64 path;
			std::size_t surface;
			P2 mid;
		};
		std::vector<Wall> walls;
		for (std::size_t i = 0; i < regionSegs.size(); ++i)
		{
			const Seg& s = regionSegs[i];
			const double len = std::hypot(s.b[0] - s.a[0], s.b[1] - s.a[1]);
			Intervals open{ { 0.0, len } };
			for (const Interval& l : linkedOn[i])
				subtractInterval(open, l[0], l[1]);
			for (const Interval& w : open)
			{
				if (w[1] - w[0] < 2.0 / grid.s)
					continue;
				const P2 a{ s.a[0] + (s.b[0] - s.a[0]) * w[0] / len, s.a[1] + (s.b[1] - s.a[1]) * w[0] / len };
				const P2 b{ s.a[0] + (s.b[0] - s.a[0]) * w[1] / len, s.a[1] + (s.b[1] - s.a[1]) * w[1] / len };
				walls.push_back({ { grid.to(a), grid.to(b) }, s.surface, { 0.5 * (a[0] + b[0]), 0.5 * (a[1] + b[1]) } });
			}
		}
		const auto nearBox = [](const Surface& s, const P2& p, double margin)
		{
			return p[0] >= s.bmin[0] - margin && p[0] <= s.bmax[0] + margin && p[1] >= s.bmin[1] - margin && p[1] <= s.bmax[1] + margin;
		};
		std::vector<c2::Paths64> grown(surfaces.size());
		for (std::size_t q = 0; q < surfaces.size(); ++q)
		{
			const Surface& Q = surfaces[q];
			if (Q.region.empty())
				continue;
			c2::Paths64 mine;
			for (const Wall& w : walls)
			{
				const double halfLength = 0.5 * std::hypot(static_cast<double>(w.path[1].x - w.path[0].x), static_cast<double>(w.path[1].y - w.path[0].y)) / grid.s;
				if (!nearBox(Q, w.mid, r + halfLength))
					continue;
				if (std::fabs(surfaces[w.surface].plane.at(w.mid[0], w.mid[1]) - Q.plane.at(w.mid[0], w.mid[1])) >= cfg.characterHeight)
					continue;
				mine.push_back(w.path);
			}
			const c2::Paths64 reach = mine.empty() ? c2::Paths64{} : c2::InflatePaths(mine, r * grid.s, c2::JoinType::Round, c2::EndType::Round, 2.0, cfg.weld * grid.s);
			const c2::Paths64 centres = c2::Difference(Q.region, reach, c2::FillRule::NonZero);
			grown[q] = inflate(centres, r * grid.s, c2::JoinType::Miter, cfg.cornerMitre);
		}
		for (std::size_t p = 0; p < surfaces.size(); ++p)
		{
			Surface& P = surfaces[p];
			if (P.region.empty())
				continue;
			c2::Paths64 cover = grown[p];
			for (std::size_t s = 0; s < surfaces.size(); ++s)
			{
				const Surface& S = surfaces[s];
				if (s == p || grown[s].empty() || S.bmax[0] + r < P.bmin[0] || S.bmin[0] - r > P.bmax[0] || S.bmax[1] + r < P.bmin[1] || S.bmin[1] - r > P.bmax[1])
					continue;
				const Poly band = strip(box(P.bmin, P.bmax), S.plane.a - P.plane.a, S.plane.b - P.plane.b, S.plane.c - P.plane.c, -cfg.characterHeight, cfg.characterHeight);
				if (band.size() < 3)
					continue;
				// a neighbour's floor reaches into this one only across a link between them, at most r past it (a tread is narrow only across
				// the stair); elsewhere an overlap in xz is two levels stacked, and the one above must not keep a sliver below it (user
				// 2026-11-24, Heft roof face at -91.8, 72.3, 17.8 kept by a level 10.6 u above)
				const auto stretches = linkedStretches.find({ p, s });
				if (stretches == linkedStretches.end())
					continue;
				c2::Paths64 lines;
				for (const Stretch& st : stretches->second)
					lines.push_back(grid.path({ st.a, st.b }));
				const c2::Paths64 nearLink = c2::InflatePaths(lines, r * grid.s, c2::JoinType::Round, c2::EndType::Round, 2.0, cfg.weld * grid.s);
				const c2::Paths64 part = c2::Intersect(c2::Intersect(grown[s], { grid.path(band) }, c2::FillRule::NonZero), nearLink, c2::FillRule::NonZero);
				if (!part.empty())
					cover = c2::Union(cover, part, c2::FillRule::NonZero);
			}
			const c2::Paths64 kept = tidy(weld(c2::Intersect(P.region, cover, c2::FillRule::NonZero), cfg.weld * grid.s, false));
			const c2::Paths64 removed = c2::Difference(P.region, kept, c2::FillRule::NonZero);
			for (const c2::Path64& path : removed)
			{
				const double a = c2::Area(path) / (grid.s * grid.s);
				rep.narrowArea += a; // a hole counts negative
				if (a > 0.0)
					++rep.narrowCuts;
			}
			// the removed floor as triangles: outlines can be non-convex and hold holes, which a viewer cannot fill as drawn. Viewer output only:
			// when the whole set fails, one polygon (with its holes) at a time; one that still fails goes out as its outline
			c2::Paths64 tris;
			// (no caller report, no viewer: the world bake skips it; Clipper2's triangulation ran out of memory on a tilted Squin building's 3 paths with holes)
			if (report != nullptr && !removed.empty() && c2::Triangulate(removed, tris, false) != c2::TriangulateResult::success)
			{
				tris.clear();
				c2::PolyTree64 tree;
				c2::Clipper64 clipper;
				clipper.AddSubject(removed);
				clipper.Execute(c2::ClipType::Union, c2::FillRule::NonZero, tree);
				std::function<void(const c2::PolyPath64&)> walk = [&](const c2::PolyPath64& node)
				{
					for (const auto& child : node)
					{
						c2::Paths64 one{ child->Polygon() }, part;
						for (const auto& hole : *child)
							one.push_back(hole->Polygon());
						if (c2::Triangulate(one, part, false) == c2::TriangulateResult::success)
							tris.insert(tris.end(), part.begin(), part.end());
						else
						{
							++rep.narrowOutlines;
							tris.push_back(child->Polygon());
						}
						for (const auto& hole : *child)
							walk(*hole);
					}
				};
				walk(tree);
			}
			for (const c2::Path64& path : tris)
			{
				std::vector<std::array<double, 3>> ring;
				for (const c2::Point64& v : path)
				{
					const P2 q = grid.from(v);
					ring.push_back({ q[0], P.plane.at(q[0], q[1]), q[1] });
				}
				rep.narrowQuads.push_back(std::move(ring));
			}
			P.region = kept;
		}
	}
	countRegions(stepTotals().narrowPaths, stepTotals().narrowCorners);
	stage("narrow");
	regionsOut("narrow");

	// 6. sides and doors: the hull's section splits each region exactly (zone = region minus interior); a door's volume paints its part
	std::vector<std::array<float, 4>> hullPlanes;
	{
		std::vector<kworld::WorldShape> mask;
		for (const kworld::WorldShape* m : input.mask)
			if (m != nullptr)
				mask.push_back(*m);
		if (!mask.empty())
			hullPlanes = kworld::interiorMaskHull(mask);
	}
	std::vector<std::pair<const kworld::WorldShape*, std::vector<std::array<float, 4>>>> doors;
	if (input.paintDoors)
		for (const kworld::WorldShape* d : input.shapes)
			if (d != nullptr && d->use == kworld::NavUse::Door && d->indices.size() >= 3)
			{
				std::vector<std::array<float, 4>> volume = kworld::interiorMaskHull({ *d });
				// The exe's door volume is the hull of the door's closed shape moved 5 u down, no other padding (kenshi-rwh.401, findings
				// rwh401_door_painter_volume_query_box_static.md): a gate's floor 0.45-1.0 u under its slab is door by rule (kenshi-k16.7.467).
				for (std::array<float, 4>& plane : volume)
					plane[3] -= 5.0f * plane[1];
				if (!volume.empty())
					doors.push_back({ d, std::move(volume) });
			}
	c2::Paths64 boundaryArea = boundaryRing; // the ring, found before the cut stage
	if (hullPlanes.empty())
		boundaryArea.clear();
	const bool ruin = !boundaryArea.empty();
	const bool ruinInterior = ruin && input.side == Side::Interior; // floods from its own seed over its own floor
	std::vector<Part> parts;
	for (std::size_t si = 0; si < surfaces.size(); ++si)
	{
		const Surface& S = surfaces[si];
		if (S.region.empty())
			continue;
		const Poly area0 = box({ S.bmin[0] - 10.0, S.bmin[1] - 10.0 }, { S.bmax[0] + 10.0, S.bmax[1] + 10.0 });
		c2::Paths64 inside = S.region, outside;
		// a named building's special case decides this surface's sides (Input::ExtraCut::inside)
		const Input::ExtraCut* special = nullptr;
		for (const Input::ExtraCut& extra : input.extraCut)
		{
			const double y = S.plane.at(0.5 * (S.bmin[0] + S.bmax[0]), 0.5 * (S.bmin[1] + S.bmax[1]));
			if (!extra.inside.empty() && y >= std::min(extra.yLo, extra.sideLo) && y <= extra.yHi)
				special = &extra;
		}
		if (special != nullptr && !hullPlanes.empty() && !input.noInterior)
		{
			c2::Paths64 in;
			for (const auto& ring : special->inside)
				in.push_back(grid.path(Poly(ring.begin(), ring.end())));
			inside = tidy(c2::Intersect(S.region, c2::Union(in, c2::FillRule::NonZero), c2::FillRule::NonZero));
			outside = c2::Difference(S.region, inside, c2::FillRule::NonZero);
		}
		else if (!hullPlanes.empty())
		{
			const Poly h = section(area0, S.plane, hullPlanes);
			inside = h.size() >= 3 ? tidy(c2::Intersect(S.region, { grid.path(h) }, c2::FillRule::NonZero)) : c2::Paths64{};
			outside = c2::Difference(S.region, inside, c2::FillRule::NonZero);
			// The original clips nothing to the hull (rwh.383 steps 1-2, rwh.381): each job tests a generated piece by its centroid and keeps or drops it
			// whole, the interior job keeping those inside the hull, the zone job the rest. Its piece is what the cutters leave of one input triangle;
			// ours is the same: what the surface's region holds of one source piece (a triangle of an open mesh; a convex solid's top fanned into
			// triangles from its first corner), per connected part. So a piece that straddles a hull plane goes whole to the side its centroid is on
			// (the Armoury's door sill reaches 4.96 u past the plane in the original). Where two pieces overlap the first decides; what the weld's closing
			// added between pieces keeps the exact split. A ruin and a ruined gate keep the exact split.
			if (boundaryArea.empty() && !input.noInterior && !inside.empty() && !outside.empty())
			{
				const auto beyond = [&](const P2& q)
				{
					double worst = -1e30;
					for (const auto& h : hullPlanes)
						worst = std::max(worst, (h[0] * q[0] + h[1] * S.plane.at(q[0], q[1]) + h[2] * q[1] - h[3]) / std::sqrt(double(h[0]) * h[0] + double(h[1]) * h[1] + double(h[2]) * h[2]));
					return worst;
				};
				c2::Paths64 decided, toInterior, toZone;
				for (const std::size_t pi : S.pieces)
				{
					const Poly& poly = pieces[pi].poly;
					bool in = false, out = false;
					for (const P2& v : poly)
						(beyond(v) > 0.0 ? out : in) = true;
					if (!in || !out)
						continue; // wholly on one side of the hull's section, or outside one plane: the exact split is the piece's
					for (std::size_t k = 1; k + 1 < poly.size(); ++k)
					{
						const c2::Paths64 mine = c2::Difference(c2::Intersect(S.region, { grid.path({ poly[0], poly[k], poly[k + 1] }) }, c2::FillRule::NonZero), decided, c2::FillRule::NonZero);
						for (const c2::Path64& outer : mine)
						{
							if (c2::Area(outer) <= 0.0)
								continue; // a hole: it goes with its outer
							const c2::Paths64 part = c2::Intersect(mine, { outer }, c2::FillRule::NonZero);
							const P2 o = grid.from(outer[0]);
							double a2 = 0, cx = 0, cz = 0;
							for (const c2::Path64& path : part)
								for (std::size_t j = 0; j < path.size(); ++j)
								{
									const P2 u = grid.from(path[j]), v = grid.from(path[(j + 1) % path.size()]);
									const double cross = (u[0] - o[0]) * (v[1] - o[1]) - (v[0] - o[0]) * (u[1] - o[1]);
									a2 += cross;
									cx += (u[0] + v[0] - 2.0 * o[0]) * cross;
									cz += (u[1] + v[1] - 2.0 * o[1]) * cross;
								}
							if (a2 <= 0.0)
								continue;
							c2::Paths64& side = beyond({ o[0] + cx / (3.0 * a2), o[1] + cz / (3.0 * a2) }) <= kCarveCentre ? toInterior : toZone;
							side.insert(side.end(), part.begin(), part.end());
							decided.insert(decided.end(), part.begin(), part.end());
						}
						decided = c2::Union(decided, c2::FillRule::NonZero);
					}
				}
				if (!decided.empty())
				{
					inside = tidy(c2::Union(c2::Difference(inside, toZone, c2::FillRule::NonZero), toInterior, c2::FillRule::NonZero));
					outside = c2::Difference(S.region, inside, c2::FillRule::NonZero);
				}
			}
			// a ruin's floor in the hull beyond its walls is in neither mesh: no zone face may meet the ring, off the hull's planes
			if (!boundaryArea.empty())
				inside = tidy(c2::Intersect(inside, boundaryArea, c2::FillRule::NonZero));
			// no interior job (a ruined gate): the floor inside the hull is the zone's too
			if (input.noInterior)
			{
				outside = S.region;
				inside.clear();
			}
		}
		for (auto& [paths, side] : { std::pair{ inside, Side::Interior }, std::pair{ outside, Side::Zone } })
		{
			c2::Paths64 rest = paths;
			for (const auto& [shape, volume] : doors)
			{
				if (rest.empty())
					break;
				const Poly v = section(area0, S.plane, volume);
				if (v.size() < 3)
					continue;
				const c2::Paths64 painted = tidy(c2::Intersect(rest, { grid.path(v) }, c2::FillRule::NonZero));
				if (c2::Area(painted) / (grid.s * grid.s) <= cfg.minPieceArea)
					continue;
				rest = c2::Difference(rest, painted, c2::FillRule::NonZero);
				parts.push_back({ si, side, 4, shape->door, painted }); // the baked state is open (the capture's faces); the runtime door book repaints by the key
			}
			if (!rest.empty())
				parts.push_back({ si, side, 1, 0, rest });
		}
	}
	stage("sides");
	const auto partsOut = [&](const char* name)
	{
		if (!cfg.onStage)
			return;
		std::vector<std::vector<P3>> rings;
		for (const Part& part : parts)
			for (const c2::Path64& path : part.paths)
				if (part.side == input.side)
					rings.push_back(lift(path, surfaces[part.surface].plane));
		cfg.onStage(name, rings);
	};
	partsOut("sides");

	// 7. convex faces per part; straight corners no other face of the surface uses are dropped; a corner of one face lying exactly on another's
	// edge (same surface) becomes a corner there too
	rep.unsharedCorners = conformParts(parts, surfaces, grid, cfg.mergeHeight, rep.joinedCorners, rep.edgeCorners);
	stage("partition");
	partsOut("partition");
	std::vector<IFace> iFaces;
	for (std::size_t p = 0; p < parts.size(); ++p)
		if (!decompose(parts[p].paths, p, iFaces))
		{
			// one polygon (with its holes) at a time
			c2::PolyTree64 tree;
			c2::Clipper64 clipper;
			clipper.AddSubject(parts[p].paths);
			clipper.Execute(c2::ClipType::Union, c2::FillRule::NonZero, tree);
			std::function<void(const c2::PolyPath64&)> walk = [&](const c2::PolyPath64& node)
			{
				for (const auto& child : node)
				{
					c2::Paths64 one{ child->Polygon() };
					for (const auto& hole : *child)
						one.push_back(hole->Polygon());
					if (!decompose(one, p, iFaces))
						++rep.triangulationFailures;
					for (const auto& hole : *child)
						walk(*hole);
				}
			};
			walk(tree);
		}
	{
		// (any surface's: a corner the next surface ends on stays, the two share it)
		std::map<Key, std::size_t> uses;
		for (const IFace& f : iFaces)
			for (const c2::Point64& v : f.ring)
				++uses[keyOf(v)];
		for (IFace& f : iFaces)
			for (std::size_t k = 0; k < f.ring.size() && f.ring.size() > 3;)
			{
				const std::size_t n = f.ring.size();
				if (cross64(f.ring[(k + n - 1) % n], f.ring[k], f.ring[(k + 1) % n]) == 0 && uses[keyOf(f.ring[k])] == 1)
					f.ring.erase(f.ring.begin() + static_cast<std::ptrdiff_t>(k));
				else
					++k;
			}
		std::map<std::size_t, std::vector<c2::Point64>> corners;
		for (const IFace& f : iFaces)
			for (const c2::Point64& v : f.ring)
				corners[parts[f.part].surface].push_back(v);
		for (auto& [s, list] : corners)
		{
			std::sort(list.begin(), list.end(), [](const c2::Point64& x, const c2::Point64& y) { return keyOf(x) < keyOf(y); });
			list.erase(std::unique(list.begin(), list.end()), list.end());
		}
		for (IFace& f : iFaces)
		{
			const std::vector<c2::Point64>& list = corners[parts[f.part].surface];
			c2::Path64 ring;
			for (std::size_t k = 0; k < f.ring.size(); ++k)
			{
				const c2::Point64 a = f.ring[k], b = f.ring[(k + 1) % f.ring.size()];
				ring.push_back(a);
				std::vector<std::pair<std::int64_t, c2::Point64>> on;
				const std::int64_t len2 = (b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y);
				const auto first = std::lower_bound(list.begin(), list.end(), c2::Point64(std::min(a.x, b.x), std::numeric_limits<std::int64_t>::min()),
					[](const c2::Point64& x, const c2::Point64& y) { return keyOf(x) < keyOf(y); });
				for (auto it = first; it != list.end() && it->x <= std::max(a.x, b.x); ++it)
				{
					const c2::Point64& v = *it;
					if (v == a || v == b || v.y < std::min(a.y, b.y) || v.y > std::max(a.y, b.y) || cross64(a, b, v) != 0)
						continue;
					const std::int64_t t = (v.x - a.x) * (b.x - a.x) + (v.y - a.y) * (b.y - a.y);
					if (t > 0 && t < len2)
						on.push_back({ t, v });
				}
				std::sort(on.begin(), on.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
				for (const auto& [t, v] : on)
					ring.push_back(v);
			}
			f.ring = std::move(ring);
		}
	}
	stepTotals().parts += parts.size();
	stepTotals().faces7 += iFaces.size();
	for (const IFace& f : iFaces)
		stepTotals().faceCorners7 += f.ring.size();
	stage("faces");
	if (cfg.onStage)
	{
		std::vector<std::vector<P3>> rings;
		for (const IFace& f : iFaces)
			if (parts[f.part].side == input.side)
				rings.push_back(lift(f.ring, surfaces[parts[f.part].surface].plane));
		cfg.onStage("faces", rings);
	}

	// 8. face links: within a surface the exact shared edges; across surfaces (and across a crack in one) the matcher, only on stretches the regions
	// linked, so nothing links across floor the narrow cut removed
	std::vector<Face> faces;
	for (const IFace& f : iFaces)
	{
		const Part& part = parts[f.part];
		Face face;
		face.plane = surfaces[part.surface].plane;
		face.data = part.data;
		face.door = part.door;
		face.shape = surfaces[part.surface].shape;
		face.surface = part.surface;
		face.side = part.side;
		for (const c2::Point64& v : f.ring)
			face.ring.push_back({ grid.from(v), 0 });
		faces.push_back(std::move(face));
	}
	struct Attach
	{
		double t0, t1;
		std::size_t link; // index into the pairs below
		int end; // 0 or 1
	};
	std::vector<std::vector<std::vector<Attach>>> attach(faces.size());
	for (std::size_t f = 0; f < faces.size(); ++f)
		attach[f].resize(faces[f].ring.size());
	std::vector<std::array<int, 2>> pairUids; // per link: the uid of each end's sub-edge
	{
		std::map<std::pair<std::size_t, std::pair<Key, Key>>, std::pair<std::size_t, std::size_t>> exact;
		for (std::size_t f = 0; f < iFaces.size(); ++f)
			for (std::size_t k = 0; k < iFaces[f].ring.size(); ++k)
				exact[{ faces[f].surface, { keyOf(iFaces[f].ring[k]), keyOf(iFaces[f].ring[(k + 1) % iFaces[f].ring.size()]) } }] = { f, k };
		std::vector<std::vector<char>> paired(faces.size());
		for (std::size_t f = 0; f < faces.size(); ++f)
			paired[f].assign(faces[f].ring.size(), 0);
		for (std::size_t f = 0; f < iFaces.size(); ++f)
			for (std::size_t k = 0; k < iFaces[f].ring.size(); ++k)
			{
				if (paired[f][k])
					continue;
				const auto it = exact.find({ faces[f].surface, { keyOf(iFaces[f].ring[(k + 1) % iFaces[f].ring.size()]), keyOf(iFaces[f].ring[k]) } });
				if (it == exact.end() || it->second.first == f)
					continue;
				const auto [g, h] = it->second;
				const double len = std::hypot(edgeEnd(faces[f], k)[0] - faces[f].ring[k].a[0], edgeEnd(faces[f], k)[1] - faces[f].ring[k].a[1]);
				attach[f][k].push_back({ 0.0, len, pairUids.size(), 0 });
				attach[g][h].push_back({ 0.0, len, pairUids.size(), 1 });
				pairUids.push_back({ 0, 0 });
				paired[f][k] = paired[g][h] = 1;
			}
		std::vector<Seg> segs;
		std::vector<std::pair<std::size_t, std::size_t>> segEdge;
		for (std::size_t f = 0; f < faces.size(); ++f)
			for (std::size_t k = 0; k < faces[f].ring.size(); ++k)
				if (!paired[f][k])
				{
					segs.push_back({ faces[f].ring[k].a, edgeEnd(faces[f], k), &faces[f].plane, faces[f].surface });
					segEdge.push_back({ f, k });
				}
		// a face edge lies on its region's edge within the lattice's rounding of its ends, which a long edge extended past them magnifies (a 29 u stair
		// flank missed 2 steps by 0.0003 u, and the Squin tower's upper floors fell off the seed: kenshi-k16.7.299)
		const double onLine = 4.0 / grid.s;
		const auto allowed = [&](std::size_t i, std::size_t j)
		{
			Intervals out;
			const auto it = linkedStretches.find({ segs[i].surface, segs[j].surface });
			if (it == linkedStretches.end())
				return out;
			const Seg& s = segs[i];
			const double len = std::hypot(s.b[0] - s.a[0], s.b[1] - s.a[1]);
			const double ux = (s.b[0] - s.a[0]) / len, uz = (s.b[1] - s.a[1]) / len;
			for (const Stretch& st : it->second)
			{
				const double da = (st.a[0] - s.a[0]) * uz - (st.a[1] - s.a[1]) * ux, db = (st.b[0] - s.a[0]) * uz - (st.b[1] - s.a[1]) * ux;
				const double ta = (st.a[0] - s.a[0]) * ux + (st.a[1] - s.a[1]) * uz, tb = (st.b[0] - s.a[0]) * ux + (st.b[1] - s.a[1]) * uz;
				if (std::fabs(da) > onLine || std::fabs(db) > onLine || tb <= ta)
					continue;
				const double lo = std::max(0.0, ta), hi = std::min(len, tb);
				if (hi > lo)
					out.push_back({ lo, hi });
			}
			std::sort(out.begin(), out.end());
			return out;
		};
		for (const Link& l : matchEdges(segs, solids, cfg, allowed, &owners))
		{
			const auto [f, k] = segEdge[l.i];
			const auto [g, h] = segEdge[l.j];
			attach[f][k].push_back({ l.t0, l.t1, pairUids.size(), 0 });
			attach[g][h].push_back({ l.u0, l.u1, pairUids.size(), 1 });
			pairUids.push_back({ 0, 0 });
		}
	}
	// split each edge at its links' ends (ends closer than two grid steps are one), each piece a new uid
	int nextUid = 1;
	for (std::size_t f = 0; f < faces.size(); ++f)
	{
		std::vector<FaceEdge> ring;
		for (std::size_t k = 0; k < faces[f].ring.size(); ++k)
		{
			const P2 a = faces[f].ring[k].a, b = edgeEnd(faces[f], k);
			const double len = std::hypot(b[0] - a[0], b[1] - a[1]);
			std::vector<double> cuts{ 0.0, len };
			for (const Attach& at : attach[f][k])
				for (const double t : { at.t0, at.t1 })
					cuts.push_back(std::clamp(t, 0.0, len));
			std::sort(cuts.begin(), cuts.end());
			std::vector<double> merged{ 0.0 };
			for (const double t : cuts)
				if (t - merged.back() >= 2.0 / grid.s)
					merged.push_back(t);
			if (len - merged.back() < 2.0 / grid.s && merged.size() > 1)
				merged.back() = len;
			else if (merged.back() != len)
				merged.push_back(len);
			for (std::size_t c = 0; c + 1 < merged.size(); ++c)
			{
				const int uid = nextUid++;
				ring.push_back({ { a[0] + (b[0] - a[0]) * merged[c] / len, a[1] + (b[1] - a[1]) * merged[c] / len }, uid });
				const double mid = 0.5 * (merged[c] + merged[c + 1]);
				for (const Attach& at : attach[f][k])
					if (mid > at.t0 && mid < at.t1)
						pairUids[at.link][static_cast<std::size_t>(at.end)] = uid;
			}
		}
		faces[f].ring = std::move(ring);
	}
	std::map<int, std::size_t> faceByUid;
	for (std::size_t f = 0; f < faces.size(); ++f)
		for (const FaceEdge& e : faces[f].ring)
			faceByUid[e.uid] = f;
	std::map<int, int> partner, seam; // same side / interior-zone
	for (const auto& [u, v] : pairUids)
	{
		if (u == 0 || v == 0 || u == v)
			continue;
		auto& to = faces[faceByUid[u]].side == faces[faceByUid[v]].side ? partner : seam;
		to[u] = v;
		to[v] = u;
	}
	stage("face links");

	// 9a. islands before jumping (user 2026-11-24: "identify the islands before jumping. The final merge counts the jump, but the total island size
	// can be used to discard an island"): faces joined by edges that coincide (xz within 2 weld, height within cutBase: a shared edge, the seam, a
	// ramp meeting a floor flush), not by a step or a gap. An island under minIslandArea (both sides) goes before the flood, and no jump crosses it.
	std::vector<char> tinyIsland(faces.size(), 0);
	{
		const auto ends = [&](int uid)
		{
			const Face& face = faces[faceByUid[uid]];
			std::size_t k = 0;
			while (face.ring[k].uid != uid)
				++k;
			const P2 a = face.ring[k].a, b = face.ring[(k + 1) % face.ring.size()].a;
			return std::array<std::array<double, 3>, 2>{ { { a[0], face.plane.at(a[0], a[1]), a[1] }, { b[0], face.plane.at(b[0], b[1]), b[1] } } };
		};
		const auto same = [&](const std::array<double, 3>& p, const std::array<double, 3>& q)
		{
			return std::hypot(p[0] - q[0], p[2] - q[2]) <= 2.0 * cfg.weld && std::fabs(p[1] - q[1]) <= cfg.cutBase;
		};
		const auto joined = [&](int u, int v)
		{
			const auto e = ends(u), o = ends(v);
			return same(e[0], o[1]) && same(e[1], o[0]);
		};
		std::vector<std::size_t> island(faces.size(), SIZE_MAX);
		std::vector<double> islandArea;
		for (std::size_t f = 0; f < faces.size(); ++f)
		{
			if (island[f] != SIZE_MAX)
				continue;
			const std::size_t c = islandArea.size();
			islandArea.push_back(0.0);
			std::vector<std::size_t> stack{ f };
			island[f] = c;
			while (!stack.empty())
			{
				const std::size_t cur = stack.back();
				stack.pop_back();
				islandArea[c] += faceArea(faces[cur]);
				for (const FaceEdge& e : faces[cur].ring)
					for (const std::map<int, int>* links : { &partner, &seam })
					{
						const auto it = links->find(e.uid);
						if (it == links->end() || !joined(e.uid, it->second))
							continue;
						const std::size_t other = faceByUid[it->second];
						if (island[other] == SIZE_MAX)
						{
							island[other] = c;
							stack.push_back(other);
						}
					}
			}
		}
		for (std::size_t f = 0; f < faces.size(); ++f)
			if (islandArea[island[f]] < cfg.minIslandArea)
			{
				tinyIsland[f] = 1;
				rep.tinyIslandArea += faceArea(faces[f]);
			}
		for (std::size_t c = 0; c < islandArea.size(); ++c)
			if (islandArea[c] < cfg.minIslandArea)
				++rep.tinyIslands;
	}

	// 9. one graph over both sides (same-side links and the seam): the component holding the lowest walkable piece (or the seed) stays; every other component
	// goes, interior and zone side alike (user 2026-11-24: "Any navmesh tile that can be reached from this point is the walkable area"). The
	// building's only way in is through its own faces (the entrance stair meets the ground), so nothing outside the seed's component is reachable.
	std::vector<std::size_t> component(faces.size(), SIZE_MAX);
	std::vector<std::array<double, 2>> componentArea; // per side: interior, zone
	for (std::size_t f = 0; f < faces.size(); ++f)
	{
		if (component[f] != SIZE_MAX || tinyIsland[f])
			continue;
		const std::size_t c = componentArea.size();
		componentArea.push_back({ 0.0, 0.0 });
		std::vector<std::size_t> stack{ f };
		component[f] = c;
		while (!stack.empty())
		{
			const std::size_t cur = stack.back();
			stack.pop_back();
			componentArea[c][faces[cur].side == Side::Interior ? 0 : 1] += faceArea(faces[cur]);
			for (const FaceEdge& e : faces[cur].ring)
				for (const std::map<int, int>* links : { &partner, &seam })
				{
					if (ruinInterior && links == &seam)
						continue; // a ruin's interior floods over its own floor, never round through the zone side
					const auto it = links->find(e.uid);
					if (it == links->end())
						continue;
					const std::size_t other = faceByUid[it->second];
					if (component[other] == SIZE_MAX && !tinyIsland[other])
					{
						component[other] = c;
						stack.push_back(other);
					}
				}
		}
	}
	// The flood starts at the lowest walkable piece (user 2026-11-24: "All buildings are designed to have a low point of entry, and are designed
	// to sink into the ground. So it's literally the lowest walkable piece that counts"; a centre or origin point has no floor under it in the
	// Deadlands warehouse). An explicit seed overrides (tests).
	std::vector<std::size_t> seedFaces;
	// A building with no location node, a ruin or not (rwh.360, rwh.350, rwh.370). A ruin: setDestroyed destroys every LocationNode, so the one seed is the downward ray from the building origin;
	// Havok keeps every region within 4 u of where it lands. No list of seed rooms, no ring logic.
	bool rayLanded = false;
	bool useRay = input.rayFromOrigin && !input.seed;
	if (useRay)
	{
		const P2 q{ 0.0, 0.0 };
		const auto distanceTo = [&](std::size_t f)
		{
			const Poly xz = faceXz(faces[f]);
			bool inside = true;
			double distance = 1e30;
			for (std::size_t k = 0; k < xz.size(); ++k)
			{
				const P2 &a = xz[k], &b = xz[(k + 1) % xz.size()];
				inside = inside && cross2(a, b, q) >= 0.0;
				const double length2 = (b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]);
				const double t = length2 > 0.0 ? std::clamp(((q[0] - a[0]) * (b[0] - a[0]) + (q[1] - a[1]) * (b[1] - a[1])) / length2, 0.0, 1.0) : 0.0;
				distance = std::min(distance, std::hypot(q[0] - a[0] - t * (b[0] - a[0]), q[1] - a[1] - t * (b[1] - a[1])));
			}
			return inside ? 0.0 : distance;
		};
		std::size_t landing = SIZE_MAX;
		double landingY = -1e30;
		if (ruin)
		{
			// a ruin: the slab under the origin; the highest floor under it (a floor within 1 u above counts, the origin sits on the slab)
			for (std::size_t f = 0; f < faces.size(); ++f)
			{
				if (tinyIsland[f] || distanceTo(f) > 0.0)
					continue;
				const double y = faces[f].plane.at(q[0], q[1]);
				if (y <= 1.0 && y > landingY)
				{
					landingY = y;
					landing = f;
				}
			}
		} else {
			// The exe's seed ray (rwh.370): from 1000 u above the origin straight down, against the building's group-9 shapes only (floor-0 parts, walls included),
			// the highest triangle on that line. Tilted placements: the sheared frame's vertical stands for the building's own. No hit, or no face of ours within 4 u
			// of it: no seed here, the lowest piece below (rwh.370 (3), our declared deviation).
			for (const Solid& solid : solids)
			{
				if (!solid.shape->group9)
					continue;
				for (std::size_t t = 0; t + 2 < solid.shape->indices.size(); t += 3)
				{
					const P3 &a = solid.v[solid.shape->indices[t]], &b = solid.v[solid.shape->indices[t + 1]], &c = solid.v[solid.shape->indices[t + 2]];
					const double area = (b[0] - a[0]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[0] - a[0]);
					if (std::abs(area) < 1e-9)
						continue;
					const double wa = ((b[0] - 0.0) * (c[2] - 0.0) - (b[2] - 0.0) * (c[0] - 0.0)) / area; // barycentric of the origin's xz
					const double wb = ((c[0] - 0.0) * (a[2] - 0.0) - (c[2] - 0.0) * (a[0] - 0.0)) / area;
					const double wc = 1.0 - wa - wb;
					if (wa < 0.0 || wb < 0.0 || wc < 0.0)
						continue;
					landingY = std::max(landingY, wa * a[1] + wb * b[1] + wc * c[1]);
					landing = 0;
				}
			}
			if (landing != SIZE_MAX)
			{
				bool near = false;
				for (std::size_t f = 0; f < faces.size() && !near; ++f)
					near = !tinyIsland[f] && distanceTo(f) <= 4.0 && std::abs(faces[f].plane.at(q[0], q[1]) - landingY) <= 4.0;
				if (!near)
					landing = SIZE_MAX;
			}
		}
		if (landing != SIZE_MAX)
		{
			rayLanded = true;
			if (cfg.rayLanded != nullptr)
				*cfg.rayLanded = true;
			for (std::size_t f = 0; f < faces.size(); ++f)
				if (!tinyIsland[f] && distanceTo(f) <= 4.0 && std::abs(faces[f].plane.at(q[0], q[1]) - landingY) <= 4.0)
					seedFaces.push_back(f);
		}
	}
	if (rayLanded)
	{
		// seeded above
	} else if (ruin && !input.seed) {
		// a closed ring and no landing (nothing under the origin): the largest room of its interior, as before
		std::size_t room = SIZE_MAX;
		for (std::size_t c = 0; c < componentArea.size(); ++c)
			if (room == SIZE_MAX || componentArea[c][0] > componentArea[room][0])
				room = c;
		for (std::size_t f = 0; f < faces.size() && room != SIZE_MAX; ++f)
			if (component[f] == room && faces[f].side == Side::Interior)
			{
				seedFaces.push_back(f);
				break;
			}
	} else if (input.seed) {
		// the lowest face (either side) containing the seed in xz; none contains it (a table stands there): the nearest
		double bestDistance = 1e30, bestY = 1e30;
		std::size_t best = SIZE_MAX;
		const P2 q{ (*input.seed)[0], (*input.seed)[2] };
		for (std::size_t f = 0; f < faces.size(); ++f)
		{
			const Poly xz = faceXz(faces[f]);
			bool inside = true;
			double distance = 1e30;
			for (std::size_t k = 0; k < xz.size(); ++k)
			{
				const P2 &a = xz[k], &b = xz[(k + 1) % xz.size()];
				inside = inside && cross2(a, b, q) >= 0.0;
				const double length2 = (b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]);
				const double t = length2 > 0.0 ? std::clamp(((q[0] - a[0]) * (b[0] - a[0]) + (q[1] - a[1]) * (b[1] - a[1])) / length2, 0.0, 1.0) : 0.0;
				distance = std::min(distance, std::hypot(q[0] - a[0] - t * (b[0] - a[0]), q[1] - a[1] - t * (b[1] - a[1])));
			}
			if (tinyIsland[f])
				continue;
			const double y = faces[f].plane.at(q[0], q[1]);
			if (inside)
				distance = 0.0;
			const double rank = input.seedIsNode ? std::abs(y - (*input.seed)[1]) : y;
			if (distance < bestDistance - 1e-9 || (distance < bestDistance + 1e-9 && rank < bestY))
			{
				bestDistance = distance;
				bestY = rank;
				best = f;
			}
		}
		if (best != SIZE_MAX)
			seedFaces.push_back(best);
	} else {
		// the face with the lowest corner, either side
		double lowest = 1e30;
		std::size_t best = SIZE_MAX;
		for (std::size_t f = 0; f < faces.size(); ++f)
			for (const FaceEdge& e : faces[f].ring)
				if (!tinyIsland[f] && faces[f].plane.at(e.a[0], e.a[1]) < lowest)
				{
					lowest = faces[f].plane.at(e.a[0], e.a[1]);
					best = f;
				}
		if (best != SIZE_MAX)
			seedFaces.push_back(best);
	}
	std::vector<char> seeded(componentArea.size(), 0);
	for (const std::size_t f : seedFaces)
		seeded[component[f]] = 1;
	// Sanity check (user 2026-11-24: "After flood check, warn if it's less than 60% of all the face-up mesh tiles you're working with. Just by
	// pure numbers, the biggest should win"; then: "I pulled 60% out of my ass"): no share threshold (the Deadlands warehouse is right at 62 %, its
	// deck sealed off); the warning is a seeded component that is not the largest. The share is reported. A warning only; the seed still decides.
	{
		double total = 0.0, reached = 0.0, largest = 0.0, largestSeeded = 0.0;
		for (std::size_t c = 0; c < componentArea.size(); ++c)
		{
			const double a = componentArea[c][0] + componentArea[c][1];
			total += a;
			largest = std::max(largest, a);
			if (seeded[c])
			{
				reached += a;
				largestSeeded = std::max(largestSeeded, a);
			}
		}
		rep.reachedShare = total > 0.0 ? reached / total : 1.0;
		rep.seedSuspect = largestSeeded < largest;
	}
	std::vector<char> keep(faces.size(), 0);
	for (std::size_t f = 0; f < faces.size(); ++f)
		keep[f] = !tinyIsland[f] && (seeded[component[f]] || cfg.keepIslands || (cfg.keepZoneIslands && faces[f].side == Side::Zone)) ? 1 : 0;
	if (cfg.keepZoneIslands && !(input.side == Side::Zone && hullPlanes.empty()))
		for (std::size_t f = 0; f < faces.size(); ++f)
			if (keep[f] && !seeded[component[f]] && !cfg.keepIslands)
			{
				if (cfg.keptIslandFaces != nullptr)
					++*cfg.keptIslandFaces;
				if (cfg.keptIslandArea != nullptr)
					*cfg.keptIslandArea += faceArea(faces[f]);
			}
	if (input.side == Side::Zone && hullPlanes.empty())
		std::fill(keep.begin(), keep.end(), 0);
	const int sideIndex = input.side == Side::Interior ? 0 : 1;
	for (const std::array<double, 2>& area : componentArea)
		if (area[sideIndex] > 0.0)
		{
			++rep.components;
			rep.componentAreas.push_back(area[sideIndex]);
		}
	stage("prune");

	// 10. the native mesh of the asked side
	std::vector<std::size_t> out;
	for (std::size_t f = 0; f < faces.size(); ++f)
	{
		if (faces[f].side != input.side)
			continue;
		if (keep[f])
		{
			if (std::find(seedFaces.begin(), seedFaces.end(), f) != seedFaces.end())
				rep.seedFaces.push_back(out.size());
			out.push_back(f);
		}
		else
		{
			++rep.droppedFaces;
			rep.droppedArea += faceArea(faces[f]);
		}
	}
	native::Mesh mesh;
	mesh.info = "surfgen";
	std::map<std::array<std::int64_t, 3>, std::uint32_t> vertexIds;
	std::map<int, std::pair<std::size_t, std::size_t>> edgeOfUid; // uid -> (mesh face, mesh edge)
	for (const std::size_t f : out)
	{
		native::Face face;
		face.startEdge = static_cast<std::uint32_t>(mesh.edges.size());
		face.numEdges = static_cast<std::uint16_t>(faces[f].ring.size());
		face.data = faces[f].data;
		face.door = faces[f].door;
		const auto vertexOf = [&](const P2& p)
		{
			const double y = faces[f].plane.at(p[0], p[1]);
			const std::array<std::int64_t, 3> key{ std::llround(p[0] * grid.s), std::llround(y / 0.01), std::llround(p[1] * grid.s) };
			const auto it = vertexIds.find(key);
			if (it != vertexIds.end())
				return it->second;
			mesh.vertices.push_back({ p[0], y, p[1] });
			return vertexIds[key] = static_cast<std::uint32_t>(mesh.vertices.size() - 1);
		};
		for (std::size_t k = 0; k < faces[f].ring.size(); ++k)
		{
			native::Edge edge;
			const auto s = seam.find(faces[f].ring[k].uid);
			edge.linked = s != seam.end() && keep[faceByUid[s->second]];
			const P2 a = faces[f].ring[k].a, b = edgeEnd(faces[f], k);
			if (edge.linked)
			{
				++rep.seamEdges;
				rep.seamLength += std::hypot(std::hypot(b[0] - a[0], b[1] - a[1]), faces[f].plane.at(b[0], b[1]) - faces[f].plane.at(a[0], a[1]));
			}
			edge.a = vertexOf(a);
			edge.b = vertexOf(b);
			edgeOfUid[faces[f].ring[k].uid] = { mesh.faces.size(), mesh.edges.size() };
			mesh.edges.push_back(edge);
		}
		mesh.faces.push_back(face);
	}
	for (const auto& [uid, other] : partner)
	{
		const auto a = edgeOfUid.find(uid), b = edgeOfUid.find(other);
		if (a == edgeOfUid.end() || b == edgeOfUid.end())
			continue;
		mesh.edges[a->second.second].oppositeEdge = static_cast<std::int32_t>(b->second.second);
		mesh.edges[a->second.second].oppositeFace = static_cast<std::int32_t>(b->second.first);
		rep.matchedEdges += uid < other ? 1 : 0;
	}
	for (const native::Edge& e : mesh.edges)
		rep.boundaryEdges += e.oppositeFace < 0 ? 1 : 0;

	// the invariants: convex, no corner twice, no edge under a grid step; no xz overlap within characterHeight in height beyond the weld (two
	// linked surfaces may share their boundary within a few grid steps: each region's outline was simplified on its own)
	rep.faces = out.size();
	stepTotals().faces += out.size();
	std::vector<Poly> insets;
	std::vector<std::array<double, 4>> insetBox; // x0, z0, x1, z1: a cluster of tops has thousands of faces, every pair is too many to clip
	for (const std::size_t f : out)
	{
		insets.push_back(inset(faceXz(faces[f]), cfg.weld));
		std::array<double, 4> b{ 1e300, 1e300, -1e300, -1e300 };
		for (const P2& v : insets.back())
			b = { std::min(b[0], v[0]), std::min(b[1], v[1]), std::max(b[2], v[0]), std::max(b[3], v[1]) };
		insetBox.push_back(b);
	}
	for (std::size_t i = 0; i < out.size(); ++i)
	{
		const Face& F = faces[out[i]];
		rep.faceShape.push_back(F.shape);
		rep.area += faceArea(F);
		if (F.door != 0)
		{
			++rep.doorFaces;
			rep.doorArea += faceArea(F);
		}
		rep.steepFaces += std::atan(std::hypot(F.plane.a, F.plane.b)) * 180.0 / kPi > 48.0 ? 1.0 : 0.0;
		const Poly xz = faceXz(F);
		bool valid = xz.size() >= 3;
		std::vector<P2> sorted = xz;
		std::sort(sorted.begin(), sorted.end());
		valid = valid && std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end();
		for (std::size_t k = 0; k < xz.size() && valid; ++k)
		{
			const P2 &p0 = xz[(k + xz.size() - 1) % xz.size()], &p1 = xz[k], &p2 = xz[(k + 1) % xz.size()];
			valid = std::hypot(p2[0] - p1[0], p2[1] - p1[1]) >= 1.0 / grid.s - 1e-9 && cross2(p0, p1, p2) >= -1e-9 * std::hypot(p2[0] - p0[0], p2[1] - p0[1]);
		}
		rep.invalidFaces += valid ? 0 : 1;
		for (std::size_t j = i + 1; j < out.size(); ++j)
		{
			if (insets[i].size() < 3 || insets[j].size() < 3 || insetBox[i][0] > insetBox[j][2] || insetBox[j][0] > insetBox[i][2] || insetBox[i][1] > insetBox[j][3] || insetBox[j][1] > insetBox[i][3])
				continue;
			const Poly over = intersect(insets[i], insets[j]);
			if (over.size() < 3)
				continue;
			bool close = false;
			for (const P2& v : over)
				close = close || std::fabs(F.plane.at(v[0], v[1]) - faces[out[j]].plane.at(v[0], v[1])) < cfg.characterHeight;
			if (close)
				rep.overlapArea += std::max(0.0, area(over));
		}
	}
	stage("mesh");
	return mesh;
}

SeamGap seamMismatch(const native::Mesh& a, const native::Mesh& b, double step)
{
	const auto segments = [](const native::Mesh& m)
	{
		std::vector<std::array<P3, 2>> out;
		for (const native::Edge& e : m.edges)
			if (e.linked)
				out.push_back({ m.vertices[e.a], m.vertices[e.b] });
		return out;
	};
	// nearest point of a segment in xz: the xz distance and the height difference there
	const auto probe = [](const P3& p, const std::array<P3, 2>& s)
	{
		const double dx = s[1][0] - s[0][0], dz = s[1][2] - s[0][2];
		const double l2 = dx * dx + dz * dz;
		const double t = l2 > 0.0 ? std::clamp(((p[0] - s[0][0]) * dx + (p[2] - s[0][2]) * dz) / l2, 0.0, 1.0) : 0.0;
		return SeamGap{ std::hypot(p[0] - s[0][0] - t * dx, p[2] - s[0][2] - t * dz), std::fabs(p[1] - (s[0][1] + t * (s[1][1] - s[0][1]))) };
	};
	const auto one = [&](const std::vector<std::array<P3, 2>>& from, const std::vector<std::array<P3, 2>>& to)
	{
		SeamGap worst;
		for (const auto& s : from)
		{
			const double length = std::hypot(s[1][0] - s[0][0], s[1][2] - s[0][2]);
			const int n = std::max(1, static_cast<int>(std::ceil(length / step)));
			for (int k = 0; k <= n; ++k)
			{
				const double t = static_cast<double>(k) / n;
				const P3 p{ s[0][0] + t * (s[1][0] - s[0][0]), s[0][1] + t * (s[1][1] - s[0][1]), s[0][2] + t * (s[1][2] - s[0][2]) };
				SeamGap best{ std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity() };
				for (const auto& o : to)
				{
					const SeamGap g = probe(p, o);
					if (g.xz < best.xz)
						best = g;
				}
				worst.xz = std::max(worst.xz, best.xz);
				worst.y = std::max(worst.y, best.y);
			}
		}
		return worst;
	};
	const SeamGap x = one(segments(a), segments(b)), y = one(segments(b), segments(a));
	return { std::max(x.xz, y.xz), std::max(x.y, y.y) };
}

} // namespace knav::surfgen
