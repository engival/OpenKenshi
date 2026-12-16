// The made-navmesh layout proposer (kenshi-k16.7.662). From the building's own collision data it lays the walkable surface out as the fewest plain
// blocks, the rules of the Storm House's hand layout (storm_house_3384/entry.cpp):
//  - the walkable area is what surfgen keeps (the interior and the zone side, pruned to the entrance), grouped into surfaces of one plane;
//  - a surface is cut along its collision boxes' tops first (a roof of three boxes is three blocks), then each piece is a convex block, or is swept
//    into trapezoids along x or z (the direction with fewer blocks, then the shorter cuts) that merge back where their union stays convex;
//  - outlines are straightened (features under 1 u go), a run that leaves a doorway is no wider than the door, corners within 0.15 u are one corner,
//    a corner on a neighbour's edge is listed in both, a ramp's end takes the height of the flat it meets;
//  - a stairs part's ramp is split at its 70 % hotspot line; tags come from the interior volume (the mask mesh), the shape's floor and the door faces.
// Where it chooses without a measurement it says so (Proposal::polyNote / unsure); it never guesses silently.
#include "madenav_propose.hpp"

#include "clipper2/clipper.h"
#include "knav/surfgen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>

namespace knav
{

namespace
{

namespace c2 = Clipper2Lib;
using V3 = std::array<double, 3>;
using V2 = std::array<double, 2>;

constexpr double kS = 256.0;	// lattice steps per unit
constexpr double kPlaneTol = 0.15;	// a face / triangle on a surface's plane
constexpr double kSimplify = 1.0;	// an outline feature within this of its straight line goes
constexpr double kSnap = 0.15;	// corners this close are one corner
constexpr double kFlat = 0.02;	// slope (rise per run) under this is a floor
constexpr double kMinArea = 2.0;	// a block under this is a speck

c2::Point64 lat(double x, double z) { return c2::Point64(std::llround(x * kS), std::llround(z * kS)); }
V2 unlat(const c2::Point64& p) { return { static_cast<double>(p.x) / kS, static_cast<double>(p.y) / kS }; }
double pathArea(const c2::Path64& p) { return c2::Area(p) / (kS * kS); }
double pathsArea(const c2::Paths64& p)
{
	double a = 0;
	for (const c2::Path64& q : p)
		a += pathArea(q);
	return a;
}

struct Plane
{
	double a = 0, b = 0, c = 0;	// y = a x + b z + c
	double at(double x, double z) const { return a * x + b * z + c; }
};

bool planeOf(const std::vector<V3>& ring, Plane& out)
{
	const V3 n = solid::ringNormal(ring);
	if (std::fabs(n[1]) < 0.3)
		return false;
	double d = 0;
	for (const V3& p : ring)
		d += (n[0] * p[0] + n[1] * p[1] + n[2] * p[2]) / ring.size();
	out = { -n[0] / n[1], -n[2] / n[1], d / n[1] };
	return true;
}

c2::Path64 positive(c2::Path64 p)
{
	if (c2::Area(p) < 0)
		std::reverse(p.begin(), p.end());
	return p;
}

// In line within `tol` (lattice units): the middle one goes.
c2::Path64 noCollinear(const c2::Path64& in, double tol = 1.5)
{
	c2::Path64 p = in;
	bool again = true;
	while (again && p.size() > 3)
	{
		again = false;
		for (std::size_t i = 0; i < p.size(); ++i)
		{
			const c2::Point64& a = p[(i + p.size() - 1) % p.size()];
			const c2::Point64& b = p[i];
			const c2::Point64& c = p[(i + 1) % p.size()];
			const double len = std::hypot(double(c.x - a.x), double(c.y - a.y));
			const double cross = double(b.x - a.x) * double(c.y - a.y) - double(b.y - a.y) * double(c.x - a.x);
			if (len < 1e-9 || std::fabs(cross) / len <= tol || (b.x == a.x && b.y == a.y))
			{
				p.erase(p.begin() + i);
				again = true;
				break;
			}
		}
	}
	return p;
}

bool convex(const c2::Path64& p)
{
	if (p.size() < 3)
		return false;
	for (std::size_t i = 0; i < p.size(); ++i)
	{
		const c2::Point64& a = p[i];
		const c2::Point64& b = p[(i + 1) % p.size()];
		const c2::Point64& c = p[(i + 2) % p.size()];
		const double cross = double(b.x - a.x) * double(c.y - b.y) - double(b.y - a.y) * double(c.x - b.x);
		if (cross < -2.0 * kS)	// a right turn of more than a fraction of a lattice step times a unit
			return false;
	}
	return true;
}

double perimeter(const c2::Paths64& ps)
{
	double len = 0;
	for (const c2::Path64& p : ps)
		for (std::size_t i = 0; i < p.size(); ++i)
			len += std::hypot(double(p[(i + 1) % p.size()].x - p[i].x), double(p[(i + 1) % p.size()].y - p[i].y)) / kS;
	return len;
}

// Douglas-Peucker on a closed ring: corners within `eps` of the line between their kept neighbours go.
c2::Path64 straighten(const c2::Path64& ring, double eps)
{
	if (ring.size() <= 4)
		return ring;
	std::size_t far = 0;
	double best = -1;
	for (std::size_t i = 1; i < ring.size(); ++i)
	{
		const double d = std::hypot(double(ring[i].x - ring[0].x), double(ring[i].y - ring[0].y));
		if (d > best)
		{
			best = d;
			far = i;
		}
	}
	std::vector<bool> keep(ring.size(), false);
	keep[0] = keep[far] = true;
	const auto run = [&](auto&& self, std::size_t lo, std::size_t hi) -> void	// indices lo < hi on the unrolled ring
	{
		if (hi <= lo + 1)
			return;
		const c2::Point64& a = ring[lo % ring.size()];
		const c2::Point64& b = ring[hi % ring.size()];
		const double len = std::hypot(double(b.x - a.x), double(b.y - a.y));
		double worst = -1;
		std::size_t at = lo;
		for (std::size_t i = lo + 1; i < hi; ++i)
		{
			const c2::Point64& p = ring[i % ring.size()];
			const double d = len < 1e-9 ? std::hypot(double(p.x - a.x), double(p.y - a.y))
				: std::fabs(double(b.x - a.x) * double(p.y - a.y) - double(b.y - a.y) * double(p.x - a.x)) / len;
			if (d > worst)
			{
				worst = d;
				at = i;
			}
		}
		if (worst > eps * kS)
		{
			keep[at % ring.size()] = true;
			self(self, lo, at);
			self(self, at, hi);
		}
	};
	run(run, 0, far);
	run(run, far, ring.size());
	c2::Path64 out;
	for (std::size_t i = 0; i < ring.size(); ++i)
		if (keep[i])
			out.push_back(ring[i]);
	return out.size() >= 3 ? out : ring;
}

c2::Path64 straightenAll(c2::Path64 q)
{
	for (int pass = 0; pass < 3; ++pass)
	{
		const std::size_t before = q.size();
		q = noCollinear(straighten(q, kSimplify));
		std::rotate(q.begin(), q.begin() + q.size() / 2, q.end());	// the corners the first pass had to keep as anchors get their turn
		if (q.size() == before)
			break;
	}
	return q;
}

c2::Paths64 clean(const c2::Paths64& in, bool straightenToo, bool opening = true)
{
	// opening by half a unit (a sliver under a unit wide goes), then specks
	// (a door's strip is a unit deep or less: no opening)
	c2::Paths64 open = opening ? c2::InflatePaths(c2::InflatePaths(in, -0.5 * kS, c2::JoinType::Miter, c2::EndType::Polygon, 4.0), 0.5 * kS, c2::JoinType::Miter, c2::EndType::Polygon, 4.0) : in;
	c2::Paths64 out;
	for (const c2::Path64& p : open)
	{
		if (std::fabs(pathArea(p)) < kMinArea)
			continue;
		const c2::Path64 q = noCollinear(p);
		out.push_back(straightenToo ? straightenAll(q) : q);
	}
	return out;
}

// Trapezoids of `region` between the lines through its corners along one axis (0: x slabs, 1: z slabs), merged where the union stays convex.
std::vector<c2::Path64> sweep(const c2::Paths64& region, int axis, double& cutLength)
{
	std::vector<std::int64_t> cuts;
	for (const c2::Path64& p : region)
		for (const c2::Point64& q : p)
			cuts.push_back(axis == 0 ? q.x : q.y);
	std::sort(cuts.begin(), cuts.end());
	cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
	constexpr std::int64_t kBig = std::int64_t(1) << 40;
	std::vector<c2::Path64> pieces;
	for (std::size_t i = 0; i + 1 < cuts.size(); ++i)
	{
		c2::Path64 slab = axis == 0 ? c2::Path64{ { cuts[i], -kBig }, { cuts[i + 1], -kBig }, { cuts[i + 1], kBig }, { cuts[i], kBig } }
			: c2::Path64{ { -kBig, cuts[i] }, { kBig, cuts[i] }, { kBig, cuts[i + 1] }, { -kBig, cuts[i + 1] } };
		for (const c2::Path64& piece : c2::Intersect(region, { slab }, c2::FillRule::NonZero))
		{
			c2::Path64 q = noCollinear(positive(piece));
			if (q.size() >= 3 && pathArea(q) >= 0.05)
				pieces.push_back(q);
		}
	}
	// merge: the union of two pieces is one convex ring
	bool again = true;
	while (again)
	{
		again = false;
		for (std::size_t i = 0; i < pieces.size() && !again; ++i)
			for (std::size_t j = i + 1; j < pieces.size() && !again; ++j)
			{
				const c2::Paths64 u = c2::Union({ pieces[i] }, { pieces[j] }, c2::FillRule::NonZero);
				if (u.size() != 1)
					continue;
				const c2::Path64 m = noCollinear(positive(u[0]));
				if (convex(m) && std::fabs(pathArea(m) - pathArea(pieces[i]) - pathArea(pieces[j])) < 0.01)
				{
					pieces[i] = m;
					pieces.erase(pieces.begin() + j);
					again = true;
				}
			}
	}
	cutLength = (perimeter(pieces.empty() ? c2::Paths64{} : c2::Paths64(pieces.begin(), pieces.end())) - perimeter(region)) / 2.0;
	return pieces;
}

// A run that leaves a doorway is no wider than the door: where its outline touches one edge of the door's quad it is cut by the lines of the two
// sides next to that edge (never widened).
c2::Paths64 leaveDoor(const c2::Paths64& run, const c2::Path64& door)
{
	constexpr double kBig = 1e5;
	for (std::size_t e = 0; e < 4; ++e)
	{
		const V2 p = unlat(door[e]), q = unlat(door[(e + 1) % 4]);
		const double len = std::hypot(q[0] - p[0], q[1] - p[1]);
		if (len < 1e-9)
			continue;
		int touching = 0;
		for (const c2::Path64& ring : run)
			for (const c2::Point64& r : ring)
			{
				const V2 v = unlat(r);
				const double t = ((v[0] - p[0]) * (q[0] - p[0]) + (v[1] - p[1]) * (q[1] - p[1])) / (len * len);
				const double off = std::fabs((q[0] - p[0]) * (v[1] - p[1]) - (q[1] - p[1]) * (v[0] - p[0])) / len;
				touching += off < 0.3 && t > -0.2 && t < 1.2;
			}
		if (touching < 2)
			continue;
		c2::Paths64 out = run;
		for (const std::size_t side : { (e + 3) % 4, (e + 1) % 4 })
		{
			const V2 a = unlat(door[side]), c = unlat(door[(side + 1) % 4]);
			const double l = std::hypot(c[0] - a[0], c[1] - a[1]);
			const V2 d = { (c[0] - a[0]) / l, (c[1] - a[1]) / l };
			const V2 in = { -d[1], d[0] };	// the left of a counter-clockwise ring: the inside
			const c2::Path64 half = { lat(a[0] - d[0] * kBig, a[1] - d[1] * kBig), lat(a[0] + d[0] * kBig, a[1] + d[1] * kBig),
				lat(a[0] + d[0] * kBig + in[0] * kBig, a[1] + d[1] * kBig + in[1] * kBig), lat(a[0] - d[0] * kBig + in[0] * kBig, a[1] - d[1] * kBig + in[1] * kBig) };
			out = c2::Intersect(out, { positive(half) }, c2::FillRule::NonZero);
		}
		return out;
	}
	return run;
}

std::vector<c2::Path64> blocksOf(const c2::Paths64& region)
{
	if (region.size() == 1 && convex(region[0]))
		return { positive(region[0]) };
	double cutX = 0, cutZ = 0;
	std::vector<c2::Path64> byX = sweep(region, 0, cutX), byZ = sweep(region, 1, cutZ);
	if (byX.size() != byZ.size())
		return byX.size() < byZ.size() ? byX : byZ;
	return cutX < cutZ - 1e-6 ? byX : byZ;
}

// ---------------- the gathered faces and surfaces ----------------

struct Surface
{
	Plane plane;
	c2::Paths64 faces;
	c2::Paths64 region;
	bool flat = true;
	bool door = false;
};

struct Block
{
	c2::Path64 ring;
	Plane plane;
	bool flat = true;
	bool door = false;
	int shape = -1;	// index in the gathered shapes
	std::string note;
	std::vector<V3> corners;
};

// What the tops of a walkable shape cover at a surface's plane, as lattice rings.
c2::Paths64 topOf(const kworld::WorldShape& s, const Plane& plane)
{
	c2::Paths64 tris;
	for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
	{
		std::vector<V3> v;
		bool on = true;
		for (int k = 0; k < 3; ++k)
		{
			const float* f = &s.vertices[3 * s.indices[t + k]];
			v.push_back({ f[0], f[1], f[2] });
			on = on && std::fabs(f[1] - plane.at(f[0], f[2])) <= kPlaneTol;
		}
		if (!on)
			continue;
		c2::Path64 p = positive({ lat(v[0][0], v[0][2]), lat(v[1][0], v[1][2]), lat(v[2][0], v[2][2]) });
		if (std::fabs(c2::Area(p)) > 0)
			tris.push_back(p);
	}
	return tris.empty() ? tris : c2::Union(tris, c2::FillRule::NonZero);
}


// ---------------- the interior volume ----------------

std::vector<V2> hull(std::vector<V2> pts)
{
	std::sort(pts.begin(), pts.end());
	pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
	if (pts.size() < 3)
		return pts;
	const auto cross = [](const V2& o, const V2& a, const V2& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); };
	std::vector<V2> h(2 * pts.size());
	std::size_t k = 0;
	for (std::size_t i = 0; i < pts.size(); ++i)
	{
		while (k >= 2 && cross(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
		h[k++] = pts[i];
	}
	for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i)
	{
		while (k >= t && cross(h[k - 2], h[k - 1], pts[i - 1]) <= 0) --k;
		h[k++] = pts[i - 1];
	}
	h.resize(k - 1);
	return h;	// counter-clockwise (x right, z up): positive x/z area
}

double ringArea(const std::vector<V2>& r)
{
	double a = 0;
	for (std::size_t i = 0; i < r.size(); ++i)
		a += r[i][0] * r[(i + 1) % r.size()][1] - r[(i + 1) % r.size()][0] * r[i][1];
	return a / 2;
}

// Four corners of a point set's hull: the smallest-triangle corner goes until four are left; `lost` is the share of the hull's area that cost.
std::vector<V2> fourCorners(std::vector<V2> h, double& lost)
{
	const double whole = std::fabs(ringArea(h));
	while (h.size() > 4)
	{
		std::size_t at = 0;
		double least = 1e300;
		for (std::size_t i = 0; i < h.size(); ++i)
		{
			const V2& a = h[(i + h.size() - 1) % h.size()];
			const V2& b = h[i];
			const V2& c = h[(i + 1) % h.size()];
			const double tri = std::fabs((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])) / 2;
			if (tri < least)
			{
				least = tri;
				at = i;
			}
		}
		h.erase(h.begin() + at);
	}
	lost = whole > 0 ? 1.0 - std::fabs(ringArea(h)) / whole : 0.0;
	return h;
}

void rotateToStart(std::vector<V2>& r)	// start at the corner with the smallest x + z
{
	std::size_t at = 0;
	for (std::size_t i = 1; i < r.size(); ++i)
		if (r[i][0] + r[i][1] < r[at][0] + r[at][1])
			at = i;
	std::rotate(r.begin(), r.begin() + at, r.end());
}

bool volumeOf(const std::vector<V3>& pts, MadeVolume& vol, const std::string& which, std::vector<std::string>& unsure)
{
	if (pts.size() < 8)
		return false;
	double lo = 1e300, hi = -1e300;
	for (const V3& p : pts)
	{
		lo = std::min(lo, p[1]);
		hi = std::max(hi, p[1]);
	}
	std::array<std::vector<V3>, 2> rings;
	std::array<std::vector<V2>, 2> corners;
	for (int top = 0; top < 2; ++top)
	{
		std::vector<V2> xz;
		std::vector<V3> in;
		for (const V3& p : pts)
			if (top ? p[1] >= hi - 1.0 : p[1] <= lo + 1.0)
			{
				xz.push_back({ p[0], p[2] });
				in.push_back(p);
			}
		double lost = 0;
		corners[top] = fourCorners(hull(xz), lost);
		if (corners[top].size() != 4)
			return false;
		if (lost > 0.03)
			unsure.push_back("interior volume" + which + ": its " + (top ? "top" : "floor") + " is not a four-cornered ring (" + std::to_string(int(lost * 100)) + " % of its hull is outside the four corners used)");
		rotateToStart(corners[top]);
		rings[top] = in;
	}
	for (int top = 0; top < 2; ++top)
		for (std::size_t i = 0; i < 4; ++i)
		{
			double y = 0, best = 1e300;
			for (const V3& p : rings[top])
			{
				const double d = std::hypot(p[0] - corners[top][i][0], p[2] - corners[top][i][1]);
				if (d < best)
				{
					best = d;
					y = p[1];
				}
			}
			(top ? vol.top : vol.bottom)[i] = { corners[top][i][0], y, corners[top][i][1] };
		}
	return true;
}


// ---------------- the base ----------------

// The volume of a convex solid given as triangles (sum of the pyramids from its middle; any winding, convex only).
double convexVolume(const std::vector<std::array<V3, 3>>& tris)
{
	V3 c{};
	for (const auto& t : tris)
		for (const V3& p : t)
			for (int k = 0; k < 3; ++k)
				c[k] += p[k] / (3.0 * tris.size());
	double v = 0;
	for (const auto& t : tris)
	{
		const V3 a = { t[1][0] - t[0][0], t[1][1] - t[0][1], t[1][2] - t[0][2] };
		const V3 b = { t[2][0] - t[0][0], t[2][1] - t[0][1], t[2][2] - t[0][2] };
		const V3 n = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
		v += std::fabs((t[0][0] - c[0]) * n[0] + (t[0][1] - c[1]) * n[1] + (t[0][2] - c[2]) * n[2]) / 6.0;
	}
	return v;
}

// A shape's base solid: the hull of its lowest vertices and of its highest, joined corner to corner (two rings of one count). `fit` is the
// share of the shape's hull volume the solid holds.
bool baseSolidOf(const kworld::WorldShape& s, MadeSolid& out, double& fit)
{
	std::vector<V3> pts;
	for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
		pts.push_back({ s.vertices[i], s.vertices[i + 1], s.vertices[i + 2] });
	if (pts.size() < 6)
		return false;
	double lo = 1e300, hi = -1e300;
	for (const V3& p : pts)
	{
		lo = std::min(lo, p[1]);
		hi = std::max(hi, p[1]);
	}
	if (hi - lo < 0.05)
		return false;
	std::array<std::vector<V2>, 2> rings;
	std::array<std::vector<V3>, 2> ends;
	for (int top = 0; top < 2; ++top)
	{
		std::vector<V2> xz;
		for (const V3& p : pts)
			if (top ? p[1] >= hi - 1.0 : p[1] <= lo + 1.0)
			{
				xz.push_back({ p[0], p[2] });
				ends[top].push_back(p);
			}
		rings[top] = hull(xz);
		if (rings[top].size() < 3)
			return false;
	}
	if (rings[0].size() != rings[1].size())
	{
		double lost = 0;
		for (int top = 0; top < 2; ++top)
			rings[top] = fourCorners(rings[top], lost);
	}
	for (int top = 0; top < 2; ++top)
		rotateToStart(rings[top]);
	MadeSolid m;
	m.floor = -1e300;
	for (int top = 0; top < 2; ++top)
		for (const V2& c : rings[top])
		{
			double y = 0, best = 1e300;
			for (const V3& p : ends[top])
			{
				const double d = std::hypot(p[0] - c[0], p[2] - c[1]);
				if (d < best)
				{
					best = d;
					y = p[1];
				}
			}
			(top ? m.b : m.a).push_back({ c[0], y, c[1] });
		}
	const std::vector<solid::Poly> faces = madeSolidFaces(m);
	std::vector<std::array<V3, 3>> mine, theirs;
	for (const solid::Poly& f : faces)
		for (std::size_t i = 1; i + 1 < f.size(); ++i)
			mine.push_back({ f[0], f[i], f[i + 1] });
	for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
		theirs.push_back({ pts[s.indices[t]], pts[s.indices[t + 1]], pts[s.indices[t + 2]] });
	// the shape's own hull volume, from its vertices' hull is not at hand: the mesh's triangles' pyramid sum stands for it (exact for a closed convex mesh)
	const double want = convexVolume(theirs), got = convexVolume(mine);
	fit = want > 1e-6 ? got / want : 1.0;
	out = std::move(m);
	return true;
}

} // namespace

Proposal proposeMadeNav(kworld::CollisionLibrary& library, const kworld::PlacedInstance& placed, const kdata::GameData* gameData)
{
	Proposal out;
	out.building = placed.buildingID;
	kworld::PlacedInstance local = placed;
	local.x = local.y = local.z = 0.0;
	local.qw = 1.0;
	local.qx = local.qy = local.qz = 0.0;
	std::vector<kworld::WorldShape> all, mask, maskMesh;
	kworld::CollisionCoverage coverage;
	const auto nav = library.addBuilding(local, all, coverage);
	std::size_t doorShapes = 0, doorKeyed = 0;
	for (const kworld::WorldShape& s : all)
		if (s.use == kworld::NavUse::Door)
		{
			++doorShapes;
			doorKeyed += s.door != 0;
		}
	std::string doorRefs;	// the building's `doors` list, for the door notes
	if (gameData != nullptr)
		if (const kdata::Record* b = gameData->find(placed.buildingID))
		{
			const auto* refs = b->findRefs("doors");
			std::size_t n = 0;
			if (refs != nullptr)
				for (const auto& e : refs->entries)
					if (e.v0 != kdata::kReferenceRemoved)
					{
						doorRefs += (n++ ? "," : "") + e.targetID;
					}
			doorRefs = std::to_string(n) + " `doors` refs" + (n ? " (" + doorRefs + ")" : "");
		}
	if (!nav || all.empty())
	{
		out.unsure.push_back("no collision: the building has no shapes");
		return out;
	}
	if (!library.addInteriorMask(local, mask) || mask.empty())
	{
		out.unsure.push_back("no interior mask");
		return out;
	}
	std::vector<kworld::WorldShape> shapes;
	for (kworld::WorldShape& s : all)
		if (!s.furniture)
			shapes.push_back(std::move(s));

	// ---- the interior volume, from the mask's drawn mesh ----
	// A mask of several boxes is the union of one prism per piece: the drawn mesh's connected pieces, else each box's own corners.
	std::vector<std::vector<V3>> pieces;
	bool drawn = library.addInteriorMaskMesh(local, maskMesh);
	if (drawn)
	{
		std::map<std::array<long, 3>, std::size_t> ids;
		std::vector<V3> pts;
		std::vector<std::size_t> parent;
		const auto find = [&](std::size_t i)
		{
			while (parent[i] != i)
				i = parent[i] = parent[parent[i]];
			return i;
		};
		for (const kworld::WorldShape& s : maskMesh)
		{
			std::vector<std::size_t> at;
			for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
			{
				const std::array<long, 3> key = { std::lround(s.vertices[i] * 50), std::lround(s.vertices[i + 1] * 50), std::lround(s.vertices[i + 2] * 50) };
				const auto [it, fresh] = ids.emplace(key, pts.size());
				if (fresh)
				{
					pts.push_back({ s.vertices[i], s.vertices[i + 1], s.vertices[i + 2] });
					parent.push_back(parent.size());
				}
				at.push_back(it->second);
			}
			for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
			{
				parent[find(at[s.indices[t]])] = find(at[s.indices[t + 1]]);
				parent[find(at[s.indices[t + 1]])] = find(at[s.indices[t + 2]]);
			}
		}
		std::map<std::size_t, std::vector<V3>> groups;
		for (std::size_t i = 0; i < pts.size(); ++i)
			groups[find(i)].push_back(pts[i]);
		for (auto& [root, g] : groups)
			if (g.size() >= 8)
				pieces.push_back(std::move(g));
	} else
		out.unsure.push_back("the interior mask has no drawn mesh: the volume is taken from its collision boxes");
	if (nav && nav->ruined)
	{
		std::size_t boundaries = 0;
		for (const kworld::WorldShape& sh : shapes)
			boundaries += sh.boundary;
		out.unsure.push_back("a ruin: " + std::to_string(boundaries) + " destroyed-boundary shape(s), " + std::to_string(shapes.size()) + " shapes in all; the shipped ruin's interior is only what the origin ray's landing reaches inside the boundary, which this proposal does not prune to");
	}
	if (mask.size() > 1 && pieces.size() < mask.size())
	{
		// the drawn mesh does not give a piece per box (one surface over all, or none): each box's own corners
		std::vector<std::vector<V3>> perBox;
		for (const kworld::WorldShape& s : mask)
		{
			std::vector<V3> g;
			for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
				g.push_back({ s.vertices[i], s.vertices[i + 1], s.vertices[i + 2] });
			if (g.size() >= 8)
				perBox.push_back(std::move(g));
		}
		if (drawn)
			out.unsure.push_back("the interior mask is " + std::to_string(mask.size()) + " boxes but its drawn mesh has " + std::to_string(pieces.size()) + " piece(s): the volume is one prism per collision box");
		pieces = std::move(perBox);
	} else if (pieces.empty())
	{
		std::vector<V3> g;
		for (const kworld::WorldShape& s : mask)
			for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
				g.push_back({ s.vertices[i], s.vertices[i + 1], s.vertices[i + 2] });
		pieces.push_back(std::move(g));
	}
	std::vector<MadeVolume> prisms;
	for (std::size_t i = 0; i < pieces.size(); ++i)
	{
		MadeVolume v{};
		if (volumeOf(pieces[i], v, pieces.size() > 1 ? " piece " + std::to_string(i) : std::string(), out.unsure))
			prisms.push_back(v);
	}
	// the largest floor first: it is MadeNav's own volume
	const auto footprint = [](const MadeVolume& v)
	{
		double a = 0;
		for (std::size_t i = 0; i < 4; ++i)
			a += v.bottom[i][0] * v.bottom[(i + 1) % 4][2] - v.bottom[(i + 1) % 4][0] * v.bottom[i][2];
		return std::fabs(a);
	};
	std::stable_sort(prisms.begin(), prisms.end(), [&](const MadeVolume& a, const MadeVolume& b) { return footprint(a) > footprint(b); });
	const bool haveVolume = !prisms.empty();
	if (haveVolume)
	{
		out.nav.bottom = prisms[0].bottom;
		out.nav.top = prisms[0].top;
		out.nav.volumes.assign(prisms.begin() + 1, prisms.end());
	} else
		out.unsure.push_back("no interior volume could be read from the mask");

	// ---- the walkable faces, both sides of the mask ----
	std::vector<Surface> surfaces;
	std::vector<std::pair<c2::Path64, Plane>> doorFaces;
	for (int side = 0; side < 2; ++side)
	{
		surfgen::Input in;
		for (const kworld::WorldShape& s : shapes)
			in.shapes.push_back(&s);
		for (const kworld::WorldShape& s : mask)
			in.mask.push_back(&s);
		in.side = side ? surfgen::Side::Zone : surfgen::Side::Interior;
		in.pose = surfgen::Input::Pose{};	// the bake's branch: a ruin's boundary and the ray from the origin pick what stays (rwh.360, rwh.370)
		const native::Mesh mesh = surfgen::generate(in);
		for (const native::Face& f : mesh.faces)
		{
			std::vector<V3> ring;
			for (std::uint32_t e = f.startEdge; e < f.startEdge + f.numEdges; ++e)
				ring.push_back(mesh.vertices[mesh.edges[e].a]);
			Plane plane;
			if (ring.size() < 3 || !planeOf(ring, plane))
				continue;
			c2::Path64 path;
			for (const V3& v : ring)
				path.push_back(lat(v[0], v[2]));
			path = positive(path);
			if (f.data == 4 || f.data == 5)
			{
				doorFaces.push_back({ path, plane });
				continue;
			}
			Surface* home = nullptr;
			for (Surface& s : surfaces)
			{
				bool near = true;
				const double tol = s.flat && std::hypot(plane.a, plane.b) < kFlat ? kPlaneTol : 0.4;	// a long run's plane is known to a few tenths
				for (const V3& v : ring)
					near = near && std::fabs(s.plane.at(v[0], v[2]) - v[1]) <= tol;
				if (near)
				{
					home = &s;
					break;
				}
			}
			if (home == nullptr)
			{
				home = &surfaces.emplace_back();
				home->plane = plane;
				home->flat = std::hypot(plane.a, plane.b) < kFlat;
			}
			home->faces.push_back(path);
		}
	}
	if (surfaces.empty())
	{
		out.unsure.push_back("no walkable surface reached from the entrance");
		return out;
	}
	if (!doorFaces.empty())
	{
		// door faces by plane: the door polygon is the largest group; the rest (the door volume's reach over the steps outside) are those steps'
		std::vector<Surface> groups;
		for (const auto& [path, plane] : doorFaces)
		{
			Surface* home = nullptr;
			for (Surface& g : groups)
				if (std::fabs(g.plane.at(0, 0) - plane.at(0, 0)) <= kPlaneTol && std::hypot(g.plane.a - plane.a, g.plane.b - plane.b) < 0.01)
					home = &g;
			if (home == nullptr)
			{
				home = &groups.emplace_back();
				home->plane = plane;
				home->flat = std::hypot(plane.a, plane.b) < kFlat;
			}
			home->faces.push_back(path);
		}
		std::size_t big = 0;
		std::vector<double> areas;
		for (Surface& g : groups)
			areas.push_back(pathsArea(c2::Union(g.faces, c2::FillRule::NonZero)));
		for (std::size_t i = 1; i < groups.size(); ++i)
			if (areas[i] > areas[big])
				big = i;
		for (std::size_t i = 0; i < groups.size(); ++i)
		{
			if (i == big)
			{
				groups[i].door = true;
				surfaces.push_back(groups[i]);
				continue;
			}
			if (areas[i] > 0.9 * areas[big])
				out.unsure.push_back("the door's volume covers two surfaces of nearly one size: the door polygon is the first");
			Surface* home = nullptr;
			for (Surface& t : surfaces)
				if (!t.door && std::fabs(t.plane.at(0, 0) - groups[i].plane.at(0, 0)) <= kPlaneTol && std::hypot(t.plane.a - groups[i].plane.a, t.plane.b - groups[i].plane.b) < 0.01)
					home = &t;
			if (home != nullptr)
				home->faces.insert(home->faces.end(), groups[i].faces.begin(), groups[i].faces.end());
			else
				surfaces.push_back(groups[i]);
		}
	} else
		out.unsure.push_back("no door faces: the building has no door polygon (" + doorRefs + "; " + std::to_string(doorShapes) + " door shapes, " + std::to_string(doorKeyed) + " with a door key; "
			+ std::to_string(coverage.doors) + " doors with collision, " + std::to_string(coverage.doorsWithoutCollision) + " without; " + (nav && nav->ruined ? "a ruin" : "intact") + ")" + (doorShapes == 0 && doorRefs.rfind("0 ", 0) == 0 ? ": the type has no door record, its entrance is open and has no door polygon" : doorShapes > 0 ? ": the door volume paints no floor" : ""));

	// ---- blocks ----
	std::stable_sort(surfaces.begin(), surfaces.end(), [](const Surface& a, const Surface& b) { return a.door && !b.door; });	// the door first: the runs that leave it are cut by its sides
	std::vector<Block> blocks;
	c2::Path64 doorRing;
	for (Surface& s : surfaces)
	{
		s.region = c2::Union(s.faces, c2::FillRule::NonZero);
		c2::Paths64 region = clean(s.region, true);
		if (region.empty() && s.door)
			region = clean(s.region, true, false);	// a door's strip a unit deep or less: not opened
		if (s.door && region.size() == 1)
			doorRing = region[0];
		if (!s.flat && !s.door && doorRing.size() == 4)
			region = clean(leaveDoor(region, doorRing), true);
		if (region.empty())
			continue;
		// the pieces by source shape: each walkable shape's top at this plane, the larger first
		std::vector<std::pair<double, int>> order;
		std::map<int, c2::Paths64> tops;
		if (!s.door)
			for (std::size_t i = 0; i < shapes.size(); ++i)
				if (shapes[i].use == kworld::NavUse::Walkable)
				{
					c2::Paths64 t = topOf(shapes[i], s.plane);
					if (!t.empty())
					{
						order.push_back({ -std::fabs(pathsArea(t)), int(i) });
						tops[int(i)] = t;
					}
				}
		std::sort(order.begin(), order.end());
		c2::Paths64 left = region;
		std::vector<std::pair<int, c2::Paths64>> pieces;
		if (!s.flat)	// a run is one block, whatever shapes its steps come from: its source is the shape whose top covers most of it
		{
			int best = -1;
			double most = 0;
			for (const auto& [area, i] : order)
			{
				(void)area;
				const double a = pathsArea(c2::Intersect(region, tops[i], c2::FillRule::NonZero));
				if (a > most)
				{
					most = a;
					best = i;
				}
			}
			order.clear();
			if (best >= 0)
				pieces.push_back({ best, region });
		}
		std::set<std::int64_t> forcedX, forcedZ;
		for (const c2::Path64& ring : region)
			for (const c2::Point64& q : ring)
			{
				forcedX.insert(q.x);
				forcedZ.insert(q.y);
			}
		for (std::size_t o = 0; o < order.size(); ++o)
		{
			const int i = order[o].second;
			c2::Paths64 mine = c2::Intersect(left, tops[i], c2::FillRule::NonZero);
			// where this top overlaps a smaller one in a strip, the line between them is a corner's line of the surface when there is one in the strip
			for (std::size_t o2 = o + 1; o2 < order.size(); ++o2)
			{
				const int j = order[o2].second;
				const c2::Paths64 strip = c2::Intersect(tops[i], tops[j], c2::FillRule::NonZero);
				if (strip.empty())
					continue;
				c2::Rect64 box = c2::GetBounds(strip);
				const c2::Rect64 bi = c2::GetBounds(tops[i]), bj = c2::GetBounds(tops[j]);
				for (int ax = 0; ax < 2; ++ax)
				{
					const std::int64_t lo = ax == 0 ? box.left : box.top, hi = ax == 0 ? box.right : box.bottom;
					if (hi - lo > 1.5 * kS || hi - lo <= 0)
						continue;
					const std::set<std::int64_t>& forced = ax == 0 ? forcedX : forcedZ;
					const auto it = forced.lower_bound(lo - 2);
					if (it == forced.end() || *it > hi + 2)
						continue;
					const std::int64_t c = *it;
					const double mi = ax == 0 ? double(bi.left + bi.right) : double(bi.top + bi.bottom);
					const double mj = ax == 0 ? double(bj.left + bj.right) : double(bj.top + bj.bottom);
					constexpr std::int64_t kBig = std::int64_t(1) << 40;
					const bool jHigh = mj > mi;
					const std::int64_t a0 = jHigh ? c : -kBig, a1 = jHigh ? kBig : c;
					c2::Path64 half = ax == 0 ? c2::Path64{ { a0, -kBig }, { a1, -kBig }, { a1, kBig }, { a0, kBig } } : c2::Path64{ { -kBig, a0 }, { kBig, a0 }, { kBig, a1 }, { -kBig, a1 } };
					mine = c2::Difference(mine, c2::Intersect(strip, { half }, c2::FillRule::NonZero), c2::FillRule::NonZero);
				}
			}
			const c2::Paths64 piece = clean(mine, true);
			if (!piece.empty())
			{
				pieces.push_back({ i, piece });
				left = c2::Difference(left, mine, c2::FillRule::NonZero);
			}
		}
		const c2::Paths64 rest = s.flat || pieces.empty() ? (s.door ? left : clean(left, true)) : c2::Paths64{};
		if (!rest.empty())
			pieces.push_back({ -1, rest });
		for (const auto& [shape, piece] : pieces)
		{
			// the shapes' pieces keep the straightened outline of the whole surface where they share it: a piece's own outline is straightened again
			for (const c2::Path64& ring : blocksOf(piece))
			{
				Block b;
				b.ring = ring;
				b.plane = s.plane;
				b.flat = s.flat;
				b.door = s.door;
				b.shape = shape;
				blocks.push_back(b);
			}
		}
	}
	// pieces from different shapes of one flat surface that together are convex are one block
	for (bool again = true; again;)
	{
		again = false;
		for (std::size_t i = 0; i < blocks.size() && !again; ++i)
			for (std::size_t j = i + 1; j < blocks.size() && !again; ++j)
			{
				if (blocks[i].door != blocks[j].door || blocks[i].flat != blocks[j].flat)
					continue;
				if (std::fabs(blocks[i].plane.at(0, 0) - blocks[j].plane.at(0, 0)) > kPlaneTol || std::hypot(blocks[i].plane.a - blocks[j].plane.a, blocks[i].plane.b - blocks[j].plane.b) > 1e-3)
					continue;
				const c2::Paths64 u = c2::Union({ blocks[i].ring }, { blocks[j].ring }, c2::FillRule::NonZero);
				if (u.size() != 1)
					continue;
				const c2::Path64 m = noCollinear(positive(u[0]));
				if (convex(m) && std::fabs(pathArea(m) - pathArea(blocks[i].ring) - pathArea(blocks[j].ring)) < 0.01)
				{
					blocks[i].ring = m;
					if (blocks[i].shape < 0) blocks[i].shape = blocks[j].shape;
					blocks.erase(blocks.begin() + j);
					again = true;
				}
			}
	}

	// ---- corners: one plan position per cluster within kSnap ----
	std::vector<V2> clusters;
	const auto snapPoint = [&](const c2::Point64& q) -> V2
	{
		const V2 v = unlat(q);
		for (const V2& c : clusters)
			if (std::hypot(c[0] - v[0], c[1] - v[1]) <= kSnap)
				return c;
		clusters.push_back(v);
		return v;
	};
	std::vector<std::vector<V2>> rings;
	for (const Block& b : blocks)
	{
		std::vector<V2> r;
		for (const c2::Point64& q : b.ring)
		{
			const V2 v = snapPoint(q);
			if (r.empty() || r.back() != v)
				r.push_back(v);
		}
		if (r.size() > 1 && r.front() == r.back())
			r.pop_back();
		rings.push_back(r);
	}
	// a door's corner within half a unit of a neighbour's edge (the door volume ends a hair past the step's edge) moves onto the edge, to be listed there
	for (std::size_t i = 0; i < rings.size(); ++i)
	{
		if (!blocks[i].door)
			continue;
		for (V2& c : rings[i])
		{
			double bestOff = 0.5;
			V2 at = c;
			for (std::size_t j = 0; j < rings.size(); ++j)
				for (std::size_t e = 0; !blocks[j].door && j != i && e < rings[j].size(); ++e)
				{
					const V2& p = rings[j][e];
					const V2& q = rings[j][(e + 1) % rings[j].size()];
					const double len = std::hypot(q[0] - p[0], q[1] - p[1]);
					if (len < 1e-9)
						continue;
					const double t = ((c[0] - p[0]) * (q[0] - p[0]) + (c[1] - p[1]) * (q[1] - p[1])) / (len * len);
					const double off = std::fabs((q[0] - p[0]) * (c[1] - p[1]) - (q[1] - p[1]) * (c[0] - p[0])) / len;
					if (t > 0 && t < 1 && off > kSnap && off < bestOff && std::fabs(blocks[j].plane.at(c[0], c[1]) - blocks[i].plane.at(c[0], c[1])) < 1.0)
					{
						bestOff = off;
						at = { p[0] + t * (q[0] - p[0]), p[1] + t * (q[1] - p[1]) };
					}
				}
			c = at;
		}
	}
	// a corner on a neighbour's edge is listed in this polygon too
	for (std::size_t i = 0; i < rings.size(); ++i)
		for (std::size_t j = 0; j < rings.size(); ++j)
		{
			if (i == j)
				continue;
			for (const V2& c : rings[j])
				for (std::size_t e = 0; e < rings[i].size(); ++e)
				{
					const V2& p = rings[i][e];
					const V2& q = rings[i][(e + 1) % rings[i].size()];
					const double len = std::hypot(q[0] - p[0], q[1] - p[1]);
					if (len < 1e-9)
						continue;
					const double t = ((c[0] - p[0]) * (q[0] - p[0]) + (c[1] - p[1]) * (q[1] - p[1])) / (len * len);
					const double off = std::fabs((q[0] - p[0]) * (c[1] - p[1]) - (q[1] - p[1]) * (c[0] - p[0])) / len;
					if (t > 1e-6 && t < 1 - 1e-6 && off <= kSnap && std::fabs(blocks[i].plane.at(c[0], c[1]) - blocks[j].plane.at(c[0], c[1])) < 1.0)
					{
						rings[i].insert(rings[i].begin() + e + 1, c);
						break;
					}
				}
		}
	for (std::size_t i = 0; i < blocks.size(); ++i)
		for (const V2& v : rings[i])
			blocks[i].corners.push_back({ v[0], blocks[i].plane.at(v[0], v[1]), v[1] });
	// a ramp's corner on a flat polygon's corner or edge takes the flat's height
	for (std::size_t i = 0; i < blocks.size(); ++i)
	{
		if (blocks[i].flat)
			continue;
		for (V3& c : blocks[i].corners)
			for (std::size_t j = 0; j < blocks.size(); ++j)
			{
				if (!blocks[j].flat)
					continue;
				const auto& r = rings[j];
				for (std::size_t e = 0; e < r.size(); ++e)
				{
					const V2& p = r[e];
					const V2& q = r[(e + 1) % r.size()];
					const double len = std::hypot(q[0] - p[0], q[1] - p[1]);
					if (len < 1e-9)
						continue;
					const double t = ((c[0] - p[0]) * (q[0] - p[0]) + (c[2] - p[1]) * (q[1] - p[1])) / (len * len);
					const double off = std::fabs((q[0] - p[0]) * (c[2] - p[1]) - (q[1] - p[1]) * (c[0] - p[0])) / len;
					const double y = blocks[j].corners[0][1];
					if (t >= -1e-6 && t <= 1 + 1e-6 && off <= kSnap && std::fabs(y - c[1]) < 1.0)
						c[1] = y;
				}
			}
	}

	// a corner position shared by polygons is one vertex: where their heights are within 0.6 u they are one height (the mean of the non-door ones: a
	// door is flat and takes its neighbours'), so the polygons' shared edges are the same two points
	{
		std::map<V2, std::vector<std::pair<std::size_t, std::size_t>>> at;
		for (std::size_t i = 0; i < blocks.size(); ++i)
			for (std::size_t k = 0; k < blocks[i].corners.size(); ++k)
				at[{ blocks[i].corners[k][0], blocks[i].corners[k][2] }].push_back({ i, k });
		for (auto& [xz, list] : at)
		{
			std::sort(list.begin(), list.end(), [&](const auto& a, const auto& b) { return blocks[a.first].corners[a.second][1] < blocks[b.first].corners[b.second][1]; });
			for (std::size_t g = 0; g < list.size();)
			{
				std::size_t e = g + 1;
				while (e < list.size() && blocks[list[e].first].corners[list[e].second][1] - blocks[list[e - 1].first].corners[list[e - 1].second][1] < 0.6)
					++e;
				double sum = 0, sumAll = 0;
				std::size_t n = 0;
				for (std::size_t m = g; m < e; ++m)
				{
					const double y = blocks[list[m].first].corners[list[m].second][1];
					sumAll += y;
					if (!blocks[list[m].first].door)
					{
						sum += y;
						++n;
					}
				}
				const double y = n > 0 ? sum / n : sumAll / (e - g);
				for (std::size_t m = g; m < e; ++m)
					blocks[list[m].first].corners[list[m].second][1] = y;
				g = e;
			}
		}
	}

	// ---- the polygons, hotspot splits and tags ----
	const auto partBox = [&](int partIndex, double& lo, double& hi)
	{
		lo = 1e300;
		hi = -1e300;
		for (const kworld::WorldShape& s : shapes)
			if (s.partIndex == partIndex)
			{
				lo = std::min<double>(lo, s.min[1]);
				hi = std::max<double>(hi, s.max[1]);
			}
	};
	const auto add = [&](MadeNavPoly::Kind kind, int floor, bool top, std::vector<V3> corners, const std::string& note, int shape)
	{
		MadeNavPoly poly;
		poly.kind = kind;
		poly.interior = false;
		poly.floor = floor;
		poly.stairTop = top;
		poly.corners = std::move(corners);
		V3 mid{};
		for (const V3& c : poly.corners)
			for (int k = 0; k < 3; ++k)
				mid[k] += c[k] / poly.corners.size();
		poly.interior = kind == MadeNavPoly::Kind::Door || (haveVolume && madeNavInterior(out.nav, mid));
		out.nav.polys.push_back(std::move(poly));
		out.polyNote.push_back(note);
		out.polyShape.push_back(shape);
	};
	for (const Block& b : blocks)
	{
		if (b.corners.size() < 3)
			continue;
		std::string note = b.note;
		const kworld::WorldShape* src = b.shape >= 0 ? &shapes[b.shape] : nullptr;
		if (src == nullptr && !b.door)
			note += "no collision shape's top under this block; ";
		else if (src != nullptr && !src->closed && !src->solid && b.flat)
			note += "its collision shape is an open triangle mesh; ";
		int floor = src != nullptr ? std::max<int>(src->floor, 0) : 0;
		if (b.door)
		{
			add(MadeNavPoly::Kind::Door, 0, false, b.corners, note, -1);
			continue;
		}
		V3 mid{};
		for (const V3& c : b.corners)
			for (int k = 0; k < 3; ++k)
				mid[k] += c[k] / b.corners.size();
		const bool inside = haveVolume && madeNavInterior(out.nav, mid);
		if (!inside && floor == 0)
			floor = -1;
		if (b.flat)
		{
			add(MadeNavPoly::Kind::Floor, floor, false, b.corners, note, b.shape);
			continue;
		}
		// a ramp: split at its stairs part's 70 % line
		double lo = 0, hi = 0;
		if (src == nullptr || !src->stairPart || src->partIndex < 0)
		{
			add(MadeNavPoly::Kind::Ramp, floor, false, b.corners, note, b.shape);
			continue;
		}
		partBox(src->partIndex, lo, hi);
		const double hot = lo + 0.7 * (hi - lo);
		std::vector<V3> low, high;
		const auto& c = b.corners;
		for (std::size_t i = 0; i < c.size(); ++i)
		{
			const V3& p = c[i];
			const V3& q = c[(i + 1) % c.size()];
			const double dp = p[1] - hot, dq = q[1] - hot;
			(dp <= 0 ? low : high).push_back(p);
			if (dp == 0)
				high.push_back(p);
			if ((dp < 0 && dq > 0) || (dp > 0 && dq < 0))
			{
				const double t = dp / (dp - dq);
				const V3 x = { p[0] + t * (q[0] - p[0]), hot, p[2] + t * (q[2] - p[2]) };
				low.push_back(x);
				high.push_back(x);
			}
		}
		if (low.size() >= 3 && high.size() >= 3)
		{
			add(MadeNavPoly::Kind::Ramp, floor, false, low, note, b.shape);
			add(MadeNavPoly::Kind::Ramp, floor + 1, true, high, note, b.shape);
		} else if (high.size() >= 3 && low.size() < 3)
			add(MadeNavPoly::Kind::Ramp, floor + 1, true, c, note + "the whole run is over its hotspot line; ", b.shape);
		else
			add(MadeNavPoly::Kind::Ramp, floor, false, c, note + "the run never reaches its hotspot line; ", b.shape);
	}
	for (std::size_t i = 0; i < out.nav.polys.size(); ++i)
		if (out.nav.polys[i].kind == MadeNavPoly::Kind::Door && std::count_if(out.nav.polys.begin(), out.nav.polys.end(), [](const MadeNavPoly& p) { return p.kind == MadeNavPoly::Kind::Door; }) > 1)
			out.polyNote[i] += "more than one door polygon; ";
	// ---- the base: the closed collision shapes that reach under the floor, as convex solids (the Storm House's madeNavBaseSolids) ----
	{
		double floorY = 1e300, anyY = 1e300;
		for (const MadeNavPoly& q : out.nav.polys)
			for (const V3& c : q.corners)
			{
				anyY = std::min(anyY, c[1]);
				if (q.interior && q.floor == 0 && q.kind == MadeNavPoly::Kind::Floor)
					floorY = std::min(floorY, c[1]);
			}
		if (floorY > 1e299)
			floorY = anyY;
		std::size_t open = 0;
		for (const kworld::WorldShape& sh : shapes)
		{
			if (sh.use == kworld::NavUse::Door || sh.boundary || sh.min[1] >= floorY - 0.5)
				continue;
			if (!sh.closed && !sh.solid)
			{
				++open;
				continue;
			}
			MadeSolid m;
			double fit = 1;
			if (!baseSolidOf(sh, m, fit))
				continue;
			char buf[160];
			std::string note;
			if (fit < 0.9 || fit > 1.1)
			{
				std::snprintf(buf, sizeof buf, "its two rings hold %.0f %% of the shape's volume", fit * 100);
				note = buf;
			}
			if (sh.part != nullptr)
				note = (note.empty() ? "" : note + "; ") + "part " + sh.part->stringID;
			out.baseNote.push_back(fit < 0.9 || fit > 1.1 ? "UNSURE: " + note : note);
			out.nav.base.push_back(std::move(m));
		}
		if (open > 0)
			out.unsure.push_back("base: " + std::to_string(open) + " open mesh shape(s) reach under the floor (y " + std::to_string(int(floorY)) + ") and are not in the base");
		if (out.nav.base.empty())
			out.unsure.push_back("base: no closed collision shape reaches under the floor");
	}
	return out;
}

std::string formatProposal(const Proposal& p, const std::string& name)
{
	std::ostringstream os;
	char buf[200];
	os << "# madenav 1\t" << p.building << "\t" << name << "\n";
	std::vector<MadeVolume> prisms = { { p.nav.bottom, p.nav.top } };
	prisms.insert(prisms.end(), p.nav.volumes.begin(), p.nav.volumes.end());
	for (const MadeVolume& v : prisms)
		for (const char* which : { "bottom", "top" })
		{
			os << "volume\t" << which;
			for (const V3& c : which[0] == 'b' ? v.bottom : v.top)
			{
				std::snprintf(buf, sizeof buf, "\t%.2f,%.2f,%.2f", c[0], c[1], c[2]);
				os << buf;
			}
			os << "\n";
		}
	for (std::size_t i = 0; i < p.nav.polys.size(); ++i)
	{
		const MadeNavPoly& q = p.nav.polys[i];
		os << "poly\t" << i << "\t" << (q.kind == MadeNavPoly::Kind::Floor ? "floor" : q.kind == MadeNavPoly::Kind::Door ? "door" : "ramp") << "\t"
			<< (q.interior ? "in" : "out") << "\t" << q.floor << "\t" << (q.stairTop ? "hotspot" : "-") << "\t";
		for (std::size_t k = 0; k < q.corners.size(); ++k)
		{
			std::snprintf(buf, sizeof buf, "%s%.2f,%.2f,%.2f", k ? ";" : "", q.corners[k][0], q.corners[k][1], q.corners[k][2]);
			os << buf;
		}
		os << "\t" << (p.polyNote[i].empty() ? "-" : "UNSURE: " + p.polyNote[i]) << "\n";
	}
	for (std::size_t i = 0; i < p.nav.base.size(); ++i)
	{
		os << "base\t" << i << "\t";
		for (const auto* ring : { &p.nav.base[i].a, &p.nav.base[i].b })
		{
			for (std::size_t k = 0; k < ring->size(); ++k)
			{
				std::snprintf(buf, sizeof buf, "%s%.2f,%.2f,%.2f", k ? ";" : "", (*ring)[k][0], (*ring)[k][1], (*ring)[k][2]);
				os << buf;
			}
			os << "\t";
		}
		os << (i < p.baseNote.size() && !p.baseNote[i].empty() ? p.baseNote[i] : "-") << "\n";
	}
	for (const MadeNavLink& l : madeNavLinks(p.nav))
		os << "link\t" << l.a << "\t" << l.edgeA << "\t" << l.b << "\t" << l.edgeB << "\n";
	for (const std::string& u : p.unsure)
		os << "unsure\t" << u << "\n";
	return os.str();
}

} // namespace knav
