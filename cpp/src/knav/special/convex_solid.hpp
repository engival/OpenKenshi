#pragma once
// Convex solids as callable clips (kenshi-ffmi.141): a building's interior volume and its base are lists of convex solids, and every user of
// them (the ground cut, another building's navmesh or art pushed into this one, an "is indoors" point query) asks the same two things: is a point
// in, and which part of a convex polygon lies in or out. Header only, no sim types: the client's renderer can include it as it is.
//
// Two phases per solid: its box (a quick no), then its planes. A convex polygon (any plane: ground triangles, navmesh faces, art triangles) is
// cut plane by plane: the part beyond a plane is outside the solid and is set aside whole; what is left goes on to the next plane, and what is
// left after the last is the part inside. Every piece is convex and every cut edge lies on a solid's plane, so two callers cutting the same
// thing (the navmesh and the art of one wall) cut it on the same line.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace knav::solid
{

using P3 = std::array<double, 3>;
using Poly = std::vector<P3>;

struct Plane
{
	P3 n;	// unit, pointing out of the solid
	double d;	// inside: n . p <= d
};

struct Solid
{
	std::vector<Plane> planes;
	P3 min{}, max{};	// the box of its corners
};

inline double dot(const P3& a, const P3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// A ring's plane by Newell's method (any winding, tolerant of a corner in line), unit normal; zero if the ring is degenerate.
inline P3 ringNormal(const Poly& ring)
{
	P3 n{};
	for (std::size_t i = 0; i < ring.size(); ++i)
	{
		const P3& a = ring[i];
		const P3& b = ring[(i + 1) % ring.size()];
		n[0] += (a[1] - b[1]) * (a[2] + b[2]);
		n[1] += (a[2] - b[2]) * (a[0] + b[0]);
		n[2] += (a[0] - b[0]) * (a[1] + b[1]);
	}
	const double len = std::sqrt(dot(n, n));
	return len > 1e-12 ? P3{ n[0] / len, n[1] / len, n[2] / len } : P3{};
}

// The solid between two rings of the same count, a[i] joined to b[i]: the two rings are its caps, each a[i] a[i+1] b[i+1] b[i] a side. Each
// ring flat and convex; a side is flat when its two ring edges are parallel (a prism, a frustum of a box). Any orientation: a frustum standing on
// its floor, or a profile drawn at one x and again at another.
inline Solid between(const Poly& a, const Poly& b)
{
	Solid s;
	P3 mid{};
	s.min = a[0];
	s.max = a[0];
	for (const Poly* ring : { &a, &b })
		for (const P3& p : *ring)
			for (int k = 0; k < 3; ++k)
			{
				mid[k] += p[k] / (a.size() + b.size());
				s.min[k] = std::min(s.min[k], p[k]);
				s.max[k] = std::max(s.max[k], p[k]);
			}
	const auto add = [&](const Poly& face)
	{
		P3 n = ringNormal(face);
		if (dot(n, n) == 0)
			return;
		double d = 0;
		for (const P3& p : face)
			d += dot(n, p) / face.size();
		if (dot(n, mid) > d)
		{
			n = { -n[0], -n[1], -n[2] };
			d = -d;
		}
		s.planes.push_back({ n, d });
	};
	add(a);
	add(b);
	for (std::size_t i = 0; i < a.size(); ++i)
	{
		const std::size_t j = (i + 1) % a.size();
		add({ a[i], a[j], b[j], b[i] });
	}
	return s;
}

// Cut the solid flat at height y: nothing of it below.
inline void floorAt(Solid& s, double y)
{
	s.planes.push_back({ { 0, -1, 0 }, -y });
	s.min[1] = std::max(s.min[1], y);
}

// Phase one: could anything of the box (lo .. hi) be in the solid.
inline bool boxMeets(const Solid& s, const P3& lo, const P3& hi, double eps = 1e-9)
{
	for (int k = 0; k < 3; ++k)
		if (lo[k] > s.max[k] + eps || hi[k] < s.min[k] - eps)
			return false;
	return true;
}

// In the solid (on its surface counts as in when `eps` >= 0; a negative eps asks for strictly inside by that much).
inline bool inside(const Solid& s, const P3& p, double eps = 1e-9)
{
	if (!boxMeets(s, p, p, eps))
		return false;
	for (const Plane& pl : s.planes)
		if (dot(pl.n, p) > pl.d + eps)
			return false;
	return true;
}
inline bool inside(const std::vector<Solid>& solids, const P3& p, double eps = 1e-9)
{
	for (const Solid& s : solids)
		if (inside(s, p, eps))
			return true;
	return false;
}

// A polygon's area (any plane).
inline double area(const Poly& poly)
{
	P3 n{};
	for (std::size_t i = 0; i < poly.size(); ++i)
	{
		const P3& a = poly[i];
		const P3& b = poly[(i + 1) % poly.size()];
		n[0] += a[1] * b[2] - a[2] * b[1];
		n[1] += a[2] * b[0] - a[0] * b[2];
		n[2] += a[0] * b[1] - a[1] * b[0];
	}
	return 0.5 * std::sqrt(dot(n, n));
}

// Pieces under this area (or with under 3 corners) are float noise, not a part of anything.
inline constexpr double kSpeck = 1e-9;

// One solid against one convex polygon: the parts outside go to `out` (as many as the planes cut off), the part inside is returned (empty: none).
// The polygon's corners on a plane (within eps) go to both sides, so a cut edge is the same points on either piece.
inline Poly split(const Solid& s, Poly poly, std::vector<Poly>& out, double eps = 1e-9)
{
	P3 lo = poly[0], hi = poly[0];
	for (const P3& p : poly)
		for (int k = 0; k < 3; ++k)
		{
			lo[k] = std::min(lo[k], p[k]);
			hi[k] = std::max(hi[k], p[k]);
		}
	if (!boxMeets(s, lo, hi, eps))
	{
		out.push_back(std::move(poly));
		return {};
	}
	for (const Plane& pl : s.planes)
	{
		Poly in, beyond;
		for (std::size_t i = 0; i < poly.size(); ++i)
		{
			const P3& a = poly[i];
			const P3& b = poly[(i + 1) % poly.size()];
			const double da = dot(pl.n, a) - pl.d, db = dot(pl.n, b) - pl.d;
			if (da <= eps)
				in.push_back(a);
			if (da >= -eps)
				beyond.push_back(a);
			if ((da < -eps && db > eps) || (da > eps && db < -eps))
			{
				const double t = da / (da - db);
				const P3 x = { a[0] + t * (b[0] - a[0]), a[1] + t * (b[1] - a[1]), a[2] + t * (b[2] - a[2]) };
				in.push_back(x);
				beyond.push_back(x);
			}
		}
		if (beyond.size() >= 3 && area(beyond) > kSpeck)
			out.push_back(std::move(beyond));
		if (in.size() < 3 || area(in) <= kSpeck)
			return {};
		poly = std::move(in);
	}
	return poly;
}

// What of a convex polygon lies outside every solid (the ground a base leaves, the half wall a building's interior leaves of another's), and what
// lies inside one or more (with `in` given). No piece overlaps another.
inline std::vector<Poly> clip(const std::vector<Solid>& solids, const Poly& poly, std::vector<Poly>* in = nullptr, double eps = 1e-9)
{
	std::vector<Poly> left = { poly };
	for (const Solid& s : solids)
	{
		std::vector<Poly> next;
		for (Poly& p : left)
		{
			Poly kept = split(s, std::move(p), next, eps);
			if (!kept.empty() && in != nullptr)
				in->push_back(std::move(kept));
		}
		left = std::move(next);
	}
	return left;
}

} // namespace knav::solid
