#include "knav/contour.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <numeric>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// contour::walkable (kenshi-ffmi.144): see contour.hpp. The port of the helper's sector_quads.py (kenshi-lab navgen fffec7e), where every
// step was measured (helper docs CONTOUR_MESH.md "v2" sections).

namespace knav::contour
{

namespace
{

using Ring = std::vector<P2>;

// > 0: a, b, c turn counter-clockwise (x right, z up)
double turn(const P2& a, const P2& b, const P2& c)
{
	return (b[0] - a[0]) * (c[1] - b[1]) - (b[1] - a[1]) * (c[0] - b[0]);
}

double orient(const P2& a, const P2& b, const P2& c)
{
	return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
}

double signedArea(const Ring& r)
{
	double s = 0;
	for (std::size_t k = 0; k < r.size(); ++k)
		s += r[k][0] * r[(k + 1) % r.size()][1] - r[(k + 1) % r.size()][0] * r[k][1];
	return s / 2;
}

double dist(const P2& a, const P2& b)
{
	return std::hypot(a[0] - b[0], a[1] - b[1]);
}

// a point's identity: the cut points are made the same way on both sides of an edge, so equal points are equal doubles; the key only absorbs
// what printing would
using Key = std::uint64_t;
Key keyOf(const P2& p)
{
	return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(std::llround(p[0] * 4096.0))) << 32)
		| static_cast<std::uint32_t>(std::llround(p[1] * 4096.0));
}

// The mask: per sample the slope (central difference, one-sided at the samples' edge) minus the limit's tangent; > 0 steep.
struct Mask
{
	const Heights& h;
	std::vector<double> f;
	Mask(const Heights& heights, double slopeDeg) : h(heights), f(static_cast<std::size_t>(heights.nx) * heights.nz)
	{
		const double tanLim = std::tan(slopeDeg * 3.14159265358979323846 / 180.0);
		for (int j = 0; j < h.nz; ++j)
			for (int i = 0; i < h.nx; ++i)
			{
				const int i0 = std::max(0, i - 1), i1 = std::min(h.nx - 1, i + 1), j0 = std::max(0, j - 1), j1 = std::min(h.nz - 1, j + 1);
				const double gx = i1 > i0 ? (h.at(i1, j) - h.at(i0, j)) / ((i1 - i0) * h.step) : 0.0;
				const double gz = j1 > j0 ? (h.at(i, j1) - h.at(i, j0)) / ((j1 - j0) * h.step) : 0.0;
				f[static_cast<std::size_t>(j) * h.nx + i] = std::hypot(gx, gz) - tanLim;
			}
	}
	double at(int i, int j) const { return f[static_cast<std::size_t>(j) * h.nx + i]; }
	// at a point, linear inside the triangle (cell a (i,j), b (i+1,j), c (i,j+1), d (i+1,j+1): a b c, b d c, the exe's terrain split, the generator's
	// fineSplit); outside: steep
	bool steep(double x, double z) const
	{
		const double fx = (x - h.x0) / h.step, fz = (z - h.z0) / h.step;
		if (fx < 0 || fz < 0 || fx > h.nx - 1 || fz > h.nz - 1)
			return true;
		const int i = std::min(static_cast<int>(fx), h.nx - 2), j = std::min(static_cast<int>(fz), h.nz - 2);
		const double u = fx - i, v = fz - j;
		const double fa = at(i, j), fb = at(i + 1, j), fc = at(i, j + 1), fd = at(i + 1, j + 1);
		return (u + v <= 1 ? fa + u * (fb - fa) + v * (fc - fa) : fd + (1 - u) * (fc - fd) + (1 - v) * (fb - fd)) > 0;
	}
};

struct Tri
{
	std::array<P2, 3> p;
	std::array<double, 3> f;
};

// the heightmap triangles over the box
void trianglesOver(const Mask& m, double sx, double sz, double ex, double ez, std::vector<Tri>& out)
{
	out.clear();
	const Heights& h = m.h;
	const int i0 = std::max(0, static_cast<int>(std::floor((sx - h.x0) / h.step))), i1 = std::min(static_cast<int>(std::ceil((ex - h.x0) / h.step)), h.nx - 1);
	const int j0 = std::max(0, static_cast<int>(std::floor((sz - h.z0) / h.step))), j1 = std::min(static_cast<int>(std::ceil((ez - h.z0) / h.step)), h.nz - 1);
	for (int j = j0; j < j1; ++j)
		for (int i = i0; i < i1; ++i)
		{
			const double X = h.x0 + i * h.step, Z = h.z0 + j * h.step;
			const double fa = m.at(i, j), fb = m.at(i + 1, j), fc = m.at(i, j + 1), fd = m.at(i + 1, j + 1);
			out.push_back({ { { { X, Z }, { X + h.step, Z }, { X, Z + h.step } } }, { fa, fb, fc } });
			out.push_back({ { { { X + h.step, Z }, { X + h.step, Z + h.step }, { X, Z + h.step } } }, { fb, fd, fc } });
		}
}

// the part of the triangle on one side of the mask's zero line (straight inside a triangle); a crossing is made from the lower end of its edge,
// so the triangle across the edge gets the very same point
Ring side(const Tri& t, bool steepSide)
{
	Ring out;
	for (int k = 0; k < 3; ++k)
	{
		const P2& p = t.p[k], & q = t.p[(k + 1) % 3];
		const double fp = t.f[k], fq = t.f[(k + 1) % 3];
		const bool inP = (fp > 0) == steepSide, inQ = (fq > 0) == steepSide;
		if (inP)
			out.push_back(p);
		if (inP != inQ)
		{
			const bool lower = std::tie(p[0], p[1], fp) < std::tie(q[0], q[1], fq);
			const P2& p0 = lower ? p : q, & p1 = lower ? q : p;
			const double f0 = lower ? fp : fq, f1 = lower ? fq : fp;
			const double s = f0 / (f0 - f1);
			out.push_back({ p0[0] + s * (p1[0] - p0[0]), p0[1] + s * (p1[1] - p0[1]) });
		}
	}
	if (out.size() < 3)
		out.clear();
	return out;
}

// the polygon cut to the box (its edges are not on the samples' grid); crossings from the lower end, as above
Ring clipBox(Ring poly, double sx, double sz, double ex, double ez)
{
	const std::array<std::tuple<int, double, int>, 4> sides = { { { 0, sx, 1 }, { 0, ex, -1 }, { 1, sz, 1 }, { 1, ez, -1 } } };
	for (const auto& [axis, val, keep] : sides)
	{
		Ring out;
		for (std::size_t k = 0; k < poly.size(); ++k)
		{
			const P2& p = poly[k], & q = poly[(k + 1) % poly.size()];
			const bool inP = (p[axis] - val) * keep >= 0, inQ = (q[axis] - val) * keep >= 0;
			if (inP)
				out.push_back(p);
			if (inP != inQ)
			{
				const bool lower = p < q;
				const P2& p0 = lower ? p : q, & p1 = lower ? q : p;
				const double s = (val - p0[axis]) / (p1[axis] - p0[axis]);
				out.push_back({ p0[0] + s * (p1[0] - p0[0]), p0[1] + s * (p1[1] - p0[1]) });
			}
		}
		poly = std::move(out);
		if (poly.empty())
			return poly;
	}
	return poly;
}

// the boundary loops of the union of the pieces: an edge whose reverse no other piece has. Walkable on the left (positive area: an outer loop;
// negative: a hole). Where two loops touch at a point, the sharpest left turn keeps them apart.
std::vector<Ring> outlines(const std::vector<Ring>& pieces, std::size_t& broken)
{
	std::unordered_map<Key, P2> at;
	std::vector<std::pair<Key, Key>> edges;
	std::set<std::pair<Key, Key>> seen;
	std::unordered_map<Key, std::unordered_set<Key>> out;
	for (const Ring& piece : pieces)
	{
		Ring r = piece;
		if (signedArea(r) < 0)
			std::reverse(r.begin(), r.end());
		std::vector<Key> ks;
		for (const P2& p : r)
		{
			const Key k = keyOf(p);
			at.emplace(k, p);
			if (ks.empty() || ks.back() != k)
				ks.push_back(k);
		}
		while (ks.size() > 1 && ks.back() == ks.front())
			ks.pop_back();
		if (ks.size() < 3)
			continue;
		for (std::size_t m = 0; m < ks.size(); ++m)
		{
			edges.push_back({ ks[m], ks[(m + 1) % ks.size()] });
			out[ks[m]].insert(ks[(m + 1) % ks.size()]);
		}
	}
	// the boundary edges, in the order they were made (a stable walk)
	std::map<Key, std::vector<Key>> nxt;
	std::vector<Key> order;
	for (const auto& [a, b] : edges)
	{
		const auto back = out.find(b);
		if (back != out.end() && back->second.count(a))
			continue;
		if (!seen.insert({ a, b }).second)
			continue;
		if (nxt.find(a) == nxt.end())
			order.push_back(a);
		nxt[a].push_back(b);
	}
	std::vector<Ring> loops;
	for (const Key start : order)
		while (nxt.count(start))
		{
			Ring ring = { at[start] };
			Key prev = start, a = start;
			bool first = true, ok = true;
			for (;;)
			{
				const auto it = nxt.find(a);
				if (it == nxt.end())
				{
					ok = false;
					break;
				}
				std::vector<Key>& outs = it->second;
				std::size_t pick = 0;
				if (!first && outs.size() > 1)
				{
					const P2& A = at[a], & Pv = at[prev];
					const double dx = A[0] - Pv[0], dz = A[1] - Pv[1];
					double best = -1e300;
					for (std::size_t o = 0; o < outs.size(); ++o)
					{
						const P2& O = at[outs[o]];
						const double ang = std::atan2(dx * (O[1] - A[1]) - dz * (O[0] - A[0]), dx * (O[0] - A[0]) + dz * (O[1] - A[1]));
						if (ang > best)
						{
							best = ang;
							pick = o;
						}
					}
				}
				const Key b = outs[pick];
				outs.erase(outs.begin() + static_cast<std::ptrdiff_t>(pick));
				if (outs.empty())
					nxt.erase(it);
				if (b == start)
					break;
				ring.push_back(at[b]);
				prev = a;
				a = b;
				first = false;
			}
			if (!ok)
				++broken;
			else if (ring.size() >= 3)
				loops.push_back(std::move(ring));
		}
	return loops;
}

// Douglas and Peucker: keep the ends, then the point farthest from the line while it is over tol
Ring straighten(const Ring& pts, double tol)
{
	std::vector<std::uint8_t> keep(pts.size(), 0);
	keep.front() = keep.back() = 1;
	std::vector<std::pair<std::size_t, std::size_t>> stack = { { 0, pts.size() - 1 } };
	while (!stack.empty())
	{
		const auto [i, j] = stack.back();
		stack.pop_back();
		if (j - i < 2)
			continue;
		const P2& a = pts[i], & b = pts[j];
		const double L = dist(a, b);
		std::size_t at = i + 1;
		double worst = -1;
		for (std::size_t m = i + 1; m < j; ++m)
		{
			const double d = L > 1e-9 ? std::fabs((pts[m][0] - a[0]) * (b[1] - a[1]) - (pts[m][1] - a[1]) * (b[0] - a[0])) / L : dist(pts[m], a);
			if (d > worst)
			{
				worst = d;
				at = m;
			}
		}
		if (worst > tol)
		{
			keep[at] = 1;
			stack.push_back({ i, at });
			stack.push_back({ at, j });
		}
	}
	Ring out;
	for (std::size_t m = 0; m < pts.size(); ++m)
		if (keep[m])
			out.push_back(pts[m]);
	return out;
}

struct Square
{
	double sx, sz, ex, ez;
	bool onEdge(const P2& p) const
	{
		return std::fabs(p[0] - sx) < 1e-6 || std::fabs(p[0] - ex) < 1e-6 || std::fabs(p[1] - sz) < 1e-6 || std::fabs(p[1] - ez) < 1e-6;
	}
};

// a point on the square's edge between two others on the same line is no corner
Ring dropEdgeStraight(const Ring& r, const Square& sq)
{
	Ring out;
	for (std::size_t m = 0; m < r.size(); ++m)
	{
		const P2& p = r[m], & a = r[(m + r.size() - 1) % r.size()], & b = r[(m + 1) % r.size()];
		if (!(sq.onEdge(p) && std::fabs((p[0] - a[0]) * (b[1] - p[1]) - (p[1] - a[1]) * (b[0] - p[0])) < 1e-9))
			out.push_back(p);
	}
	return out;
}

// One loop straightened between its pins (the points on the square's edge: the next square must agree), then put on the lattice.
Ring simplifyLoop(const Ring& ring, double tol, const Square& sq, double lattice)
{
	std::vector<std::size_t> pins;
	for (std::size_t m = 0; m < ring.size(); ++m)
		if (sq.onEdge(ring[m]))
			pins.push_back(m);
	if (pins.size() < 2)
	{
		std::size_t far = 0;
		for (std::size_t m = 0; m < ring.size(); ++m)
			if (dist(ring[0], ring[m]) > dist(ring[0], ring[far]))
				far = m;
		pins = { 0, far };
	}
	Ring out;
	const std::size_t n = ring.size();
	for (std::size_t q = 0; q < pins.size(); ++q)
	{
		const std::size_t i = pins[q], j = pins[(q + 1) % pins.size()];
		Ring run;
		for (std::size_t m = 0; m <= (j + n - i) % n; ++m)
			run.push_back(ring[(i + m) % n]);
		if (i == j)
		{
			run = ring;
			run.push_back(ring[0]);
		}
		const Ring s = tol > 0 ? straighten(run, tol) : run;
		out.insert(out.end(), s.begin(), s.end() - 1);
	}
	out = dropEdgeStraight(out, sq);
	// the lattice, once: a pin keeps its tile line (a multiple of the cell)
	Ring snapped;
	for (const P2& p : out)
	{
		const P2 s = { std::round(p[0] / lattice) * lattice, std::round(p[1] / lattice) * lattice };
		if (snapped.empty() || snapped.back() != s)
			snapped.push_back(s);
	}
	while (snapped.size() > 1 && snapped.back() == snapped.front())
		snapped.pop_back();
	// a corner the snap made straight, or a spike back on itself
	for (bool again = true; again && snapped.size() >= 3;)
	{
		again = false;
		for (std::size_t m = 0; m < snapped.size() && snapped.size() >= 3; ++m)
		{
			const P2& a = snapped[(m + snapped.size() - 1) % snapped.size()], & p = snapped[m], & b = snapped[(m + 1) % snapped.size()];
			const double d1x = p[0] - a[0], d1z = p[1] - a[1], d2x = b[0] - p[0], d2z = b[1] - p[1];
			if (d1x * d2z - d1z * d2x == 0 && (d1x * d2x + d1z * d2z < 0 || sq.onEdge(p)))
			{
				snapped.erase(snapped.begin() + static_cast<std::ptrdiff_t>(m));
				again = true;
			}
		}
	}
	return snapped;
}

// An outer ring that visits a corner twice where it is two lobes touching at a point (the lattice snap can join two corners a hair apart
// where a steep band narrows to a point) split there, each lobe its own ring: earclip on the pinched ring laid triangles across the band
// (zone 23,11). A hole touching its ring at a corner stays in it, as the zero-length bridge earclip already takes (split off and bridged
// again elsewhere it folded: zone 8,33). Holes are left as they are.
void splitPinches(const Ring& ring, std::vector<Ring>& out, std::size_t& pinches)
{
	if (signedArea(ring) > 0)
	{
		std::unordered_map<Key, std::size_t> first;
		for (std::size_t j = 0; j < ring.size(); ++j)
		{
			const auto [it, fresh] = first.try_emplace(keyOf(ring[j]), j);
			if (fresh)
				continue;
			const std::size_t i = it->second;
			Ring sub(ring.begin() + static_cast<std::ptrdiff_t>(i), ring.begin() + static_cast<std::ptrdiff_t>(j));
			Ring rest(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(i));
			rest.insert(rest.end(), ring.begin() + static_cast<std::ptrdiff_t>(j), ring.end());
			if (sub.size() >= 3 && rest.size() >= 3 && signedArea(sub) > 0 && signedArea(rest) > 0)
			{
				++pinches;
				splitPinches(sub, out, pinches);
				splitPinches(rest, out, pinches);
				return;
			}
		}
	}
	out.push_back(ring);
}

// any two segments of the loops that cross (not merely share an end)
bool crossings(const std::vector<Ring>& loops)
{
	struct Seg { P2 a, b; double x0, z0, x1, z1; };
	std::vector<Seg> segs;
	for (const Ring& r : loops)
		for (std::size_t m = 0; m < r.size(); ++m)
		{
			const P2& a = r[m], & b = r[(m + 1) % r.size()];
			segs.push_back({ a, b, std::min(a[0], b[0]), std::min(a[1], b[1]), std::max(a[0], b[0]), std::max(a[1], b[1]) });
		}
	std::vector<std::size_t> order(segs.size());
	std::iota(order.begin(), order.end(), 0);
	std::sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) { return segs[x].x0 < segs[y].x0; });
	for (std::size_t n = 0; n < order.size(); ++n)
	{
		const Seg& s = segs[order[n]];
		for (std::size_t q = n + 1; q < order.size(); ++q)
		{
			const Seg& t = segs[order[q]];
			if (t.x0 > s.x1)
				break;
			if (t.z0 > s.z1 || t.z1 < s.z0)
				continue;
			if (s.a == t.a || s.a == t.b || s.b == t.a || s.b == t.b)
				continue;
			const double d1 = orient(s.a, s.b, t.a), d2 = orient(s.a, s.b, t.b), d3 = orient(t.a, t.b, s.a), d4 = orient(t.a, t.b, s.b);
			if (((d1 > 0) != (d2 > 0) || d1 == 0 || d2 == 0) && ((d3 > 0) != (d4 > 0) || d3 == 0 || d4 == 0)
				&& std::fabs(d1) + std::fabs(d2) > 0 && std::fabs(d3) + std::fabs(d4) > 0)
				return true;
		}
	}
	return false;
}

bool inside(const P2& p, const Ring& ring)
{
	bool c = false;
	for (std::size_t m = 0; m < ring.size(); ++m)
	{
		const P2& a = ring[m], & b = ring[(m + 1) % ring.size()];
		if ((a[1] > p[1]) != (b[1] > p[1]) && p[0] < a[0] + (p[1] - a[1]) / (b[1] - a[1]) * (b[0] - a[0]))
			c = !c;
	}
	return c;
}

// segments a b and c d meet anywhere but at a shared end
bool segHit(const P2& a, const P2& b, const P2& c, const P2& d)
{
	if (std::max(a[0], b[0]) < std::min(c[0], d[0]) || std::max(c[0], d[0]) < std::min(a[0], b[0]) || std::max(a[1], b[1]) < std::min(c[1], d[1])
		|| std::max(c[1], d[1]) < std::min(a[1], b[1]))
		return false;
	const double d1 = orient(a, b, c), d2 = orient(a, b, d), d3 = orient(c, d, a), d4 = orient(c, d, b);
	if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0)))
		return true;
	const auto on = [](const P2& p, const P2& q, const P2& r)
	{
		return orient(p, q, r) == 0 && std::min(p[0], q[0]) <= r[0] && r[0] <= std::max(p[0], q[0]) && std::min(p[1], q[1]) <= r[1] && r[1] <= std::max(p[1], q[1]);
	};
	return (c != a && c != b && on(a, b, c)) || (d != a && d != b && on(a, b, d)) || (a != c && a != d && on(c, d, a)) || (b != c && b != d && on(c, d, b));
}

// A hole (clockwise) joined into the outer ring (counter-clockwise) by a two-way cut: from a hole corner (rightmost first) to the nearest ring
// corner it can see (the cut crosses no edge of the ring, this hole or the holes still to come, and enters that corner on its inside; the ring
// holds each earlier cut's ends twice, so which copy matters). Empty: none found.
Ring bridge(const Ring& ring, const Ring& hole, const std::vector<Ring>& others)
{
	std::vector<std::pair<P2, P2>> segs;
	const auto add = [&](const Ring& r)
	{
		for (std::size_t m = 0; m < r.size(); ++m)
			segs.push_back({ r[m], r[(m + 1) % r.size()] });
	};
	add(ring);
	add(hole);
	for (const Ring& o : others)
		add(o);
	const auto wedge = [&](std::size_t k, const P2& M)
	{
		const P2& pr = ring[(k + ring.size() - 1) % ring.size()], & q = ring[k], & nx = ring[(k + 1) % ring.size()];
		const bool l1 = turn(pr, q, M) > 0, l2 = turn(q, nx, M) > 0;
		return turn(pr, q, nx) > 0 ? (l1 && l2) : (l1 || l2);
	};
	// a hole touching the ring at a corner joins there, a zero-length cut, on the copy of that corner whose inside holds the hole's neighbours
	// (cut from another hole corner to it, the cut ran through the hole and laid one triangle twice: zone 24,28, 677 u2)
	for (std::size_t mi = 0; mi < hole.size(); ++mi)
		for (std::size_t k = 0; k < ring.size(); ++k)
			if (ring[k] == hole[mi] && wedge(k, hole[(mi + 1) % hole.size()]) && wedge(k, hole[(mi + hole.size() - 1) % hole.size()]))
			{
				Ring out(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(k) + 1);
				out.insert(out.end(), hole.begin() + static_cast<std::ptrdiff_t>(mi) + 1, hole.end());
				out.insert(out.end(), hole.begin(), hole.begin() + static_cast<std::ptrdiff_t>(mi) + 1);
				out.insert(out.end(), ring.begin() + static_cast<std::ptrdiff_t>(k) + 1, ring.end());
				return out;
			}
	std::vector<std::size_t> hs(hole.size()), rs(ring.size());
	std::iota(hs.begin(), hs.end(), 0);
	std::sort(hs.begin(), hs.end(), [&](std::size_t a, std::size_t b) { return hole[a] > hole[b]; });
	for (const std::size_t mi : hs)
	{
		const P2& M = hole[mi];
		std::iota(rs.begin(), rs.end(), 0);
		std::stable_sort(rs.begin(), rs.end(), [&](std::size_t a, std::size_t b) { return dist(M, ring[a]) < dist(M, ring[b]); });
		for (const std::size_t k : rs)
		{
			const P2& Pt = ring[k];
			if (Pt == M || !wedge(k, M) || inside({ (M[0] + Pt[0]) / 2, (M[1] + Pt[1]) / 2 }, hole))
				continue;
			bool hit = false;
			for (const auto& [a, b] : segs)
				if (a != M && a != Pt && b != M && b != Pt && segHit(M, Pt, a, b))
				{
					hit = true;
					break;
				}
			if (hit)
				continue;
			Ring out(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(k) + 1);
			out.insert(out.end(), hole.begin() + static_cast<std::ptrdiff_t>(mi), hole.end());
			out.insert(out.end(), hole.begin(), hole.begin() + static_cast<std::ptrdiff_t>(mi) + 1);
			out.insert(out.end(), ring.begin() + static_cast<std::ptrdiff_t>(k), ring.end());
			return out;
		}
	}
	return {};
}

// a counter-clockwise ring (it may hold the two copies of each bridge's ends) into triangles
std::vector<Ring> earclip(const Ring& ring, std::size_t& forced)
{
	std::vector<std::size_t> idx(ring.size());
	std::iota(idx.begin(), idx.end(), 0);
	std::vector<Ring> tris;
	while (idx.size() > 3)
	{
		const std::size_t n = idx.size();
		std::size_t cut = n;
		for (std::size_t k = 0; k < n && cut == n; ++k)
		{
			const P2& p = ring[idx[(k + n - 1) % n]], & q = ring[idx[k]], & r = ring[idx[(k + 1) % n]];
			if (turn(p, q, r) <= 1e-12)
				continue;
			bool clear = true;
			for (const std::size_t i : idx)
			{
				const P2& s = ring[i];
				if (s == p || s == q || s == r)
					continue;
				if (turn(p, q, s) >= 0 && turn(q, r, s) >= 0 && turn(r, p, s) >= 0)
				{
					clear = false;
					break;
				}
			}
			if (clear)
				cut = k;
		}
		if (cut == n)
		{
			// nothing clean (a degenerate spot): the flattest corner anyway, counted
			double best = -1e300;
			for (std::size_t k = 0; k < n; ++k)
			{
				const double t = turn(ring[idx[(k + n - 1) % n]], ring[idx[k]], ring[idx[(k + 1) % n]]);
				if (t > best)
				{
					best = t;
					cut = k;
				}
			}
			++forced;
		}
		tris.push_back({ ring[idx[(cut + n - 1) % n]], ring[idx[cut]], ring[idx[(cut + 1) % n]] });
		idx.erase(idx.begin() + static_cast<std::ptrdiff_t>(cut));
	}
	tris.push_back({ ring[idx[0]], ring[idx[1]], ring[idx[2]] });
	std::erase_if(tris, [](const Ring& t) { return std::fabs(signedArea(t)) <= 1e-9; });
	return tris;
}

// Hertel and Mehlhorn's greedy rule: two polygons joined over a shared edge, longest first, while the union stays convex (no corner cap: the tile
// writer splits to its six at the very end). Counter-clockwise in and out.
std::vector<Ring> convexJoin(const std::vector<Ring>& pieces)
{
	std::vector<Ring> polys;
	std::vector<int> top;
	std::map<std::pair<Key, Key>, std::vector<int>> edges;	// the unordered pair
	std::vector<std::pair<Key, Key>> edgeOrder;
	std::unordered_map<Key, P2> at;
	for (const Ring& piece : pieces)
	{
		Ring r;
		for (const P2& p : piece)
			if (r.empty() || keyOf(r.back()) != keyOf(p))
				r.push_back(p);
		while (r.size() > 1 && keyOf(r.back()) == keyOf(r.front()))
			r.pop_back();
		if (r.size() < 3)
			continue;
		if (signedArea(r) < 0)
			std::reverse(r.begin(), r.end());
		const int id = static_cast<int>(polys.size());
		for (std::size_t m = 0; m < r.size(); ++m)
		{
			const Key a = keyOf(r[m]), b = keyOf(r[(m + 1) % r.size()]);
			at.emplace(a, r[m]);
			const std::pair<Key, Key> e = { std::min(a, b), std::max(a, b) };
			auto& ids = edges[e];
			if (ids.empty())
				edgeOrder.push_back(e);
			ids.push_back(id);
		}
		polys.push_back(std::move(r));
		top.push_back(id);
	}
	const auto root = [&](int n)
	{
		while (top[n] != n)
		{
			top[n] = top[top[n]];
			n = top[n];
		}
		return n;
	};
	std::stable_sort(edgeOrder.begin(), edgeOrder.end(), [&](const auto& x, const auto& y) { return dist(at[x.first], at[x.second]) > dist(at[y.first], at[y.second]); });
	std::vector<std::uint8_t> dead(polys.size(), 0);
	for (const auto& e : edgeOrder)
	{
		const std::vector<int>& ids = edges[e];
		if (ids.size() != 2)
			continue;
		const int p = root(ids[0]), q = root(ids[1]);
		if (p == q)
			continue;
		const Ring& kp = polys[p], & kq = polys[q];
		// kp runs u -> v over the edge, kq v -> u
		std::size_t ip = kp.size(), iq = kq.size();
		for (std::size_t m = 0; m < kp.size() && ip == kp.size(); ++m)
		{
			const Key a = keyOf(kp[m]), b = keyOf(kp[(m + 1) % kp.size()]);
			if ((a == e.first && b == e.second) || (a == e.second && b == e.first))
				ip = m;
		}
		if (ip == kp.size())
			continue;
		const Key u = keyOf(kp[ip]), v = keyOf(kp[(ip + 1) % kp.size()]);
		for (std::size_t m = 0; m < kq.size() && iq == kq.size(); ++m)
			if (keyOf(kq[m]) == v && keyOf(kq[(m + 1) % kq.size()]) == u)
				iq = m;
		if (iq == kq.size())
			continue;
		Ring ring;
		for (std::size_t m = 0; m + 1 < kp.size(); ++m)
			ring.push_back(kp[(ip + 1 + m) % kp.size()]);
		for (std::size_t m = 0; m + 1 < kq.size(); ++m)
			ring.push_back(kq[(iq + 1 + m) % kq.size()]);
		std::unordered_set<Key> distinct;
		bool ok = true;
		for (const P2& c : ring)
			ok = ok && distinct.insert(keyOf(c)).second;
		for (std::size_t m = 0; m < ring.size() && ok; ++m)
			ok = turn(ring[(m + ring.size() - 1) % ring.size()], ring[m], ring[(m + 1) % ring.size()]) >= -1e-6;
		if (!ok)
			continue;
		Ring kept;
		for (std::size_t m = 0; m < ring.size(); ++m)
			if (std::fabs(turn(ring[(m + ring.size() - 1) % ring.size()], ring[m], ring[(m + 1) % ring.size()])) > 1e-6)
				kept.push_back(ring[m]);
		polys[p] = std::move(kept);
		top[q] = p;
		dead[q] = 1;
	}
	std::vector<Ring> out;
	for (std::size_t n = 0; n < polys.size(); ++n)
		if (!dead[n] && polys[n].size() >= 3)
			out.push_back(std::move(polys[n]));
	return out;
}

// a square with steep ground: the convex polygons covering its walkable part, its holes' outlines straightened
void squareWalkable(const Mask& mask, const Square& sq, const Params& prm, Stats& st, std::vector<Tri>& tris, std::vector<Ring>& out)
{
	trianglesOver(mask, sq.sx, sq.sz, sq.ex, sq.ez, tris);
	std::vector<Ring> pieces;
	for (const Tri& t : tris)
	{
		Ring p = clipBox(side(t, false), sq.sx, sq.sz, sq.ex, sq.ez);
		if (p.size() >= 3 && std::fabs(signedArea(p)) > 1e-6)
			pieces.push_back(std::move(p));
	}
	const std::vector<Ring> loops = outlines(pieces, st.brokenLoops);
	std::vector<Ring> simple;
	std::size_t pinches = 0;
	for (const double tol : { prm.tol, prm.tol / 2, prm.tol / 4, prm.tol / 8, 0.0 })
	{
		simple.clear();
		pinches = 0;
		std::vector<Ring> split;
		for (const Ring& r : loops)
			splitPinches(simplifyLoop(r, tol, sq, prm.lattice), split, pinches);
		for (Ring& s : split)
			if (s.size() >= 3 && std::fabs(signedArea(s)) > 1.0)
				simple.push_back(std::move(s));
		if (tol == 0 || !crossings(simple))
			break;
		++st.tolReduced;
	}
	st.pinches += pinches;
	for (const Ring& r : loops)
		st.eaten += signedArea(r);
	for (const Ring& s : simple)
		st.eaten -= signedArea(s);
	std::vector<Ring> outer, holes;
	for (Ring& s : simple)
		(signedArea(s) > 0 ? outer : holes).push_back(std::move(s));
	std::vector<std::vector<Ring>> groups(outer.size());
	for (Ring& h : holes)
	{
		// a hole corner off the ring (a hole split from a pinch touches its ring at one corner)
		const auto within = [&](const Ring& o)
		{
			std::unordered_set<Key> on;
			for (const P2& p : o)
				on.insert(keyOf(p));
			for (const P2& p : h)
				if (!on.count(keyOf(p)))
					return inside(p, o);
			return false;
		};
		int owner = -1;
		for (std::size_t n = 0; n < outer.size(); ++n)
			if (within(outer[n]) &&(owner < 0 || signedArea(outer[n]) < signedArea(outer[static_cast<std::size_t>(owner)])))
				owner = static_cast<int>(n);
		if (owner >= 0)
			groups[static_cast<std::size_t>(owner)].push_back(std::move(h));
	}
	for (std::size_t n = 0; n < outer.size(); ++n)
	{
		Ring ring = outer[n];
		std::vector<Ring>& todo = groups[n];
		const auto right = [](const Ring& h) { double m = -1e300; for (const P2& p : h) m = std::max(m, p[0]); return m; };
		std::stable_sort(todo.begin(), todo.end(), [&](const Ring& a, const Ring& b) { return right(a) > right(b); });
		for (std::size_t i = 0; i < todo.size(); ++i)
		{
			const std::vector<Ring> rest(todo.begin() + static_cast<std::ptrdiff_t>(i) + 1, todo.end());
			Ring r = bridge(ring, todo[i], rest);
			if (r.empty())
			{
				++st.bridgeFailed;
				continue;
			}
			ring = std::move(r);
		}
		const std::vector<Ring> joined = convexJoin(earclip(ring, st.forcedEars));
		out.insert(out.end(), joined.begin(), joined.end());
	}
}

// where c lies strictly inside the segment a b (more than 1e-3 u from either end, within 1e-3 u of the line): its place 0..1, else -1
double onEdge(const P2& c, const P2& a, const P2& b)
{
	const double dx = b[0] - a[0], dz = b[1] - a[1], L2 = dx * dx + dz * dz;
	if (L2 < 1e-12)
		return -1;
	const double t = ((c[0] - a[0]) * dx + (c[1] - a[1]) * dz) / L2;
	if (t <= 0 || t >= 1 || t * t * L2 < 1e-6 || (1 - t) * (1 - t) * L2 < 1e-6)
		return -1;
	return std::fabs((c[0] - a[0]) * dz - (c[1] - a[1]) * dx) <= 1e-3 * std::sqrt(L2) ? t : -1;
}

}	// namespace

bool steepAt(const Heights& h, const Params& params, double x, double z)
{
	return Mask(h, params.slopeDeg).steep(x, z);
}

std::vector<std::vector<P2>> walkable(const Heights& h, double x0, double z0, double x1, double z1, const Params& prm, Stats* stats)
{
	Stats local;
	Stats& st = stats ? *stats : local;
	const Mask mask(h, prm.slopeDeg);
	std::vector<Ring> polys;
	std::vector<Tri> tris;
	// the tile squares over the box, each clipped to it (a box off the tile lines, a test's window, has part squares at its rim)
	const double first = prm.tileX0 + std::floor((x0 - prm.tileX0) / prm.tile + 1e-9) * prm.tile;
	const double firstZ = prm.tileZ0 + std::floor((z0 - prm.tileZ0) / prm.tile + 1e-9) * prm.tile;
	for (double sz = firstZ; sz < z1 - 1e-6; sz += prm.tile)
		for (double sx = first; sx < x1 - 1e-6; sx += prm.tile)
		{
			const Square sq = { std::max(sx, x0), std::max(sz, z0), std::min(sx + prm.tile, x1), std::min(sz + prm.tile, z1) };
			if (sq.ex - sq.sx < 1e-6 || sq.ez - sq.sz < 1e-6)
				continue;
			++st.squares;
			trianglesOver(mask, sq.sx, sq.sz, sq.ex, sq.ez, tris);
			bool steep = false;
			for (const Tri& t : tris)
			{
				if (std::max({ t.f[0], t.f[1], t.f[2] }) <= 0)
					continue;
				const Ring s = clipBox(side(t, true), sq.sx, sq.sz, sq.ex, sq.ez);
				if (s.size() >= 3 && std::fabs(signedArea(s)) > 1e-6)
				{
					steep = true;
					break;
				}
			}
			if (!steep)
			{
				polys.push_back({ { sq.sx, sq.sz }, { sq.ex, sq.sz }, { sq.ex, sq.ez }, { sq.sx, sq.ez } });
				++st.clean;
				continue;
			}
			++st.mixed;
			squareWalkable(mask, sq, prm, st, tris, polys);
		}

	// The conforming pass: every corner that lies inside another polygon's edge becomes a corner of it (the ground then joins on shared edges, in a tile
	// and across a tile line alike; the tile writer links across a tile line by overlap as well).
	constexpr double bucket = 32;
	const auto cellOf = [](double v) { return static_cast<std::int64_t>(std::floor(v / bucket)); };
	const auto cellKey = [](std::int64_t cx, std::int64_t cz) { return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) | static_cast<std::uint32_t>(cz); };
	std::unordered_map<std::uint64_t, std::vector<P2>> corners;
	std::unordered_set<Key> seen;
	for (const Ring& r : polys)
		for (const P2& p : r)
			if (seen.insert(keyOf(p)).second)
				corners[cellKey(cellOf(p[0]), cellOf(p[1]))].push_back(p);
	std::vector<std::vector<P2>> out;
	std::vector<std::pair<double, P2>> on;
	for (const Ring& r : polys)
	{
		Ring grown;
		for (std::size_t m = 0; m < r.size(); ++m)
		{
			const P2& a = r[m], & b = r[(m + 1) % r.size()];
			grown.push_back(a);
			on.clear();
			for (std::int64_t cx = cellOf(std::min(a[0], b[0]) - 0.01); cx <= cellOf(std::max(a[0], b[0]) + 0.01); ++cx)
				for (std::int64_t cz = cellOf(std::min(a[1], b[1]) - 0.01); cz <= cellOf(std::max(a[1], b[1]) + 0.01); ++cz)
				{
					const auto it = corners.find(cellKey(cx, cz));
					if (it == corners.end())
						continue;
					for (const P2& c : it->second)
						if (const double t = onEdge(c, a, b); t >= 0)
							on.push_back({ t, c });
				}
			std::sort(on.begin(), on.end());
			for (const auto& [t, c] : on)
				grown.push_back(c);
			st.cornersAdded += on.size();
		}
		out.push_back(std::move(grown));
	}
	st.polygons = out.size();
	return out;
}

}	// namespace knav::contour
