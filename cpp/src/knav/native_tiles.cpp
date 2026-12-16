#include "knav/native_tiles.hpp"
#include "knav/ground.hpp"

#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <clipper2/clipper.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <unordered_map>

namespace knav {

namespace {

// The xz quantum of the tile vertices: a power of two, so tile borders stay exact. 1/64 u is the finest a float holds over the whole world (its step
// above 131072 u) and puts a 256 u tile at 16384 steps of Detour's 16-bit corner. At 1/8 u the rounding folded thin faces over their neighbours and
// left one out (kenshi-k16.7.291: final fold area Heft 15.3 -> 3.5 u2, Hub 13.8 -> 2.4, zone 18,35 17.0 -> 6.8 and its left-out face 1 -> 0).
// A shipped mesh keeps 1/8 u (kShippedTileCell): its zones' seams and doorway corners are each mesh's own copies and meet only on that coarser grid
// (at 1/64 u the converted shipped world reached 22 % of what the original reaches from the Hub street). Set per call (nativeTiles runs on the
// caller's thread and starts none).
thread_local double kCell = kShippedTileCell;
struct CellScope
{
	double before;
	explicit CellScope(double cell) : before(kCell) { kCell = cell; }
	~CellScope() { kCell = before; }
};
constexpr double kCellY = 0.125; // the height quantum: 1/64 u would hold only 1024 u of height in a tile
constexpr double kCollapse = 0.25; // native edges shorter than this become one corner
constexpr double kLinkSnap = 1.0; // doorway corners of an interior and its outside closer than this become one
constexpr int kMaxCorners = 6; // Detour's DT_VERTS_PER_POLYGON
constexpr unsigned short kNoNeighbour = 0xffff; // RC_MESH_NULL_IDX

// What an edge of a piece was in the original face: it decides what an edge left without a partner becomes.
enum class EdgeKind : std::uint8_t
{
	Wall, // a native wall
	Shared, // a native edge with an opposite face
	Linked, // a native streaming link (zone seam, interior <-> world)
	Diagonal, // inside the face: the ear clipping's
	Border, // made by the clip to the tile square
};

// An edge's kind and, for a native edge, which one (its mesh and index): the original's opposite edges need not share
// corners (edge matching joins edges up to a 5 u step apart, the Hub bar's back stair top), so they are paired by identity.
struct EdgeTag
{
	EdgeKind kind = EdgeKind::Diagonal;
	std::uint32_t mesh = 0;
	std::int32_t edge = -1;

	EdgeTag(EdgeKind k = EdgeKind::Diagonal, std::uint32_t m = 0, std::int32_t e = -1) : kind(k), mesh(m), edge(e) {}
};

struct Point3
{
	double x = 0.0, y = 0.0, z = 0.0;
};

// Twice the signed xz area of a, b, c. Detour's polygons run with this negative (Recast's corner order).
double cross(const Point3& a, const Point3& b, const Point3& c)
{
	return (b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x);
}

// A polygon with the kind of the edge leaving each corner.
struct Outline
{
	std::vector<Point3> points;
	std::vector<EdgeTag> kinds;
};

// A corner that turns by more than kStraight (sine of the angle): one on a straight edge would make a zero-area ear, which
// quantizes away and leaves its corner a T-junction in the neighbour's edge.
bool convexCorner(const Point3& a, const Point3& b, const Point3& c, double straight = 1e-3)
{
	return cross(a, b, c) < -straight * std::hypot(b.x - a.x, b.z - a.z) * std::hypot(c.x - b.x, c.z - b.z);
}

// Inside or on the border of triangle a, b, c and not one of its corners: a corner on the diagonal c-a would be cut off.
bool blocksEar(const Point3& p, const Point3& a, const Point3& b, const Point3& c)
{
	const auto same = [&p](const Point3& v) { return p.x == v.x && p.z == v.z; };
	return !same(a) && !same(b) && !same(c) && cross(a, b, p) <= 0.0 && cross(b, c, p) <= 0.0 && cross(c, a, p) <= 0.0;
}

// Twice the signed xz area of an outline (negative for Detour's winding).
double outlineArea(const Outline& o)
{
	double area = 0.0;
	for (std::size_t i = 1; i + 1 < o.points.size(); ++i)
		area += cross(o.points[0], o.points[i], o.points[i + 1]);
	return area;
}

// An outline with no width: twice its area under a 32nd of its perimeter (the weld's thin-face rule). Collinear corners are never ears, so an ear clip
// of a big face leaves its collinear chain as a remainder whose rounding area is far over any fixed epsilon at world coordinates (Heft face 1413: a
// 19000 u2 quad left its 4-corner edge chain, area 0.07 over 288 u, and was left out of every tile it touches; kenshi-k16.7.207).
bool noWidth(const Outline& o)
{
	double perimeter = 0.0;
	for (std::size_t i = 0; i < o.points.size(); ++i)
	{
		const Point3& p = o.points[i];
		const Point3& q = o.points[(i + 1) % o.points.size()];
		perimeter += std::hypot(q.x - p.x, q.z - p.z);
	}
	return std::fabs(outlineArea(o)) <= perimeter / 32.0;
}

// Ear clipping of a negative-wound simple outline. False when no ear is left over a remainder that still has area (the outline is not simple):
// `out` is then empty and the face is left out of the tile, never fanned (a fan over a non-simple outline lays triangles over its neighbours,
// kenshi-k16.7.207). A remainder with no area (corners on one line) is cut down to zero-width triangles, the bridges they are.
bool earClip(Outline outline, std::vector<Outline>& out)
{
	while (outline.points.size() > 3)
	{
		const std::size_t n = outline.points.size();
		std::size_t ear = n;
		// A long needle (kenshi-k16.7.290: Heft's 300 u ramp edge, under 1 u wide, notched at every terrain cell) has area but no corner that turns
		// by kStraight and is free: before giving the face up, any corner that turns at all is an ear (its thin triangle is better than a hole).
		for (const double straight : { 1e-3, 0.0 })
		{
			if (ear != n || (straight == 0.0 && noWidth(outline)))
				break;
			for (std::size_t i = 0; i < n && ear == n; ++i)
			{
				const Point3& a = outline.points[(i + n - 1) % n];
				const Point3& b = outline.points[i];
				const Point3& c = outline.points[(i + 1) % n];
				if (!convexCorner(a, b, c, straight))
					continue;
				bool empty = true;
				for (std::size_t k = 0; k < n && empty; ++k)
					if (k != i && k != (i + n - 1) % n && k != (i + 1) % n)
						empty = !blocksEar(outline.points[k], a, b, c);
				if (empty)
					ear = i;
			}
		}
		if (ear == n)
		{
			if (!noWidth(outline))
			{
				out.clear();
				return false;
			}
			ear = 1; // a remainder with no area (corners on one line): cut down to triangles as before, they are zero-width bridges
		}
		const std::size_t prev = (ear + n - 1) % n;
		const std::size_t next = (ear + 1) % n;
		out.push_back({ { outline.points[prev], outline.points[ear], outline.points[next] },
			{ outline.kinds[prev], outline.kinds[ear], EdgeKind::Diagonal } });
		outline.kinds[prev] = EdgeKind::Diagonal;
		outline.points.erase(outline.points.begin() + static_cast<std::ptrdiff_t>(ear));
		outline.kinds.erase(outline.kinds.begin() + static_cast<std::ptrdiff_t>(ear));
	}
	out.push_back(std::move(outline));
	return true;
}

// An outline made simple (kenshi-k16.7.207): corners where the outline folds back onto itself (a spike: two edges on one line, running the same way
// out and back) are dropped, and an outline that touches itself at a repeated corner (a pinch) is split there into one outline per lobe. False when a
// lobe winds the other way (a hole) or two edges still cross: the face is not simple and is left out.
bool simplify(Outline outline, std::vector<Outline>& loops)
{
	std::vector<Outline> work;
	work.push_back(std::move(outline));
	while (!work.empty())
	{
		Outline o = std::move(work.back());
		work.pop_back();
		// spikes
		for (bool again = true; again && o.points.size() >= 3;)
		{
			again = false;
			const std::size_t n = o.points.size();
			for (std::size_t i = 0; i < n; ++i)
			{
				const Point3& a = o.points[(i + n - 1) % n];
				const Point3& b = o.points[i];
				const Point3& c = o.points[(i + 1) % n];
				const double la = std::hypot(a.x - b.x, a.z - b.z), lc = std::hypot(c.x - b.x, c.z - b.z);
				if (la <= 0.0 || lc <= 0.0)
					continue;
				if (std::fabs(cross(a, b, c)) <= 1e-3 * la * lc && (a.x - b.x) * (c.x - b.x) + (a.z - b.z) * (c.z - b.z) > 0.0)
				{
					o.points.erase(o.points.begin() + static_cast<std::ptrdiff_t>(i));
					o.kinds.erase(o.kinds.begin() + static_cast<std::ptrdiff_t>(i));
					again = true;
					break;
				}
			}
		}
		if (o.points.size() < 3)
			continue;
		// a pinch: a corner repeated
		const std::size_t n = o.points.size();
		bool split = false;
		for (std::size_t i = 0; i < n && !split; ++i)
			for (std::size_t j = i + 1; j < n && !split; ++j)
				if (o.points[i].x == o.points[j].x && o.points[i].z == o.points[j].z)
				{
					Outline inner, outer;
					for (std::size_t k = i; k < j; ++k)
					{
						inner.points.push_back(o.points[k]);
						inner.kinds.push_back(o.kinds[k]);
					}
					for (std::size_t k = 0; k < n; ++k)
						if (k < i || k >= j)
						{
							outer.points.push_back(o.points[k]);
							outer.kinds.push_back(o.kinds[k]);
						}
					work.push_back(std::move(inner));
					work.push_back(std::move(outer));
					split = true;
				}
		if (split)
			continue;
		if (outlineArea(o) > 0.0 && !noWidth(o))
			return false; // a lobe the other way round: a hole
		if (noWidth(o))
		{
			loops.push_back(std::move(o)); // no area: kept as it is (the zero-width bridge between its neighbours)
			continue;
		}
		// no two edges cross
		for (std::size_t i = 0; i < n; ++i)
			for (std::size_t j = i + 2; j < n; ++j)
			{
				if (i == 0 && j == n - 1)
					continue;
				const Point3& a = o.points[i]; const Point3& b = o.points[(i + 1) % n]; const Point3& c = o.points[j]; const Point3& d = o.points[(j + 1) % n];
				const double o1 = cross(a, b, c), o2 = cross(a, b, d), o3 = cross(c, d, a), o4 = cross(c, d, b);
				if (((o1 > 1e-6 && o2 < -1e-6) || (o1 < -1e-6 && o2 > 1e-6)) && ((o3 > 1e-6 && o4 < -1e-6) || (o3 < -1e-6 && o4 > 1e-6)))
					return false;
			}
		loops.push_back(std::move(o));
	}
	return true;
}

// A non-simple outline made simple by a NonZero union on a 1/64 u grid (kenshi-k16.7.207): the crossings and pinches resolve into outer loops, a
// corner takes the height and edge kind of the nearest original corner. False when the union leaves a hole (a real hole is a hole) or nothing.
bool repairByUnion(const Outline& in, std::vector<Outline>& loops, double& worstStep)
{
	constexpr double kScale = 64.0;
	Clipper2Lib::Path64 path;
	for (const Point3& p : in.points)
		path.push_back({ std::llround(p.x * kScale), std::llround(p.z * kScale) });
	if (Clipper2Lib::IsPositive(path))
		std::reverse(path.begin(), path.end());
	const Clipper2Lib::Paths64 solved = Clipper2Lib::Union({ path }, Clipper2Lib::FillRule::NonZero);
	std::vector<Outline> made;
	for (const Clipper2Lib::Path64& r : solved)
	{
		if (!Clipper2Lib::IsPositive(r))
			return false; // a hole
		Outline o;
		for (auto it = r.rbegin(); it != r.rend(); ++it) // Detour's winding is the negative one
		{
			const Clipper2Lib::Point64& q = *it;
			const double x = static_cast<double>(q.x) / kScale, z = static_cast<double>(q.y) / kScale;
			// height: interpolated along every original edge the corner lies on (a crossing lies on two: their mean);
			// the nearest original corner only for a corner on no edge
			double ySum = 0.0;
			int onEdges = 0;
			std::size_t best = 0;
			double d = std::numeric_limits<double>::max();
			for (std::size_t i = 0; i < in.points.size(); ++i)
			{
				const Point3& a = in.points[i];
				const Point3& b = in.points[(i + 1) % in.points.size()];
				const double e = std::hypot(a.x - x, a.z - z);
				if (e < d) { d = e; best = i; }
				const double dx = b.x - a.x, dz = b.z - a.z, len2 = dx * dx + dz * dz;
				const double t = len2 > 0.0 ? std::clamp(((x - a.x) * dx + (z - a.z) * dz) / len2, 0.0, 1.0) : 0.0;
				if (std::hypot(a.x + dx * t - x, a.z + dz * t - z) <= 1.5 / kScale)
				{
					ySum += a.y + (b.y - a.y) * t;
					++onEdges;
				}
			}
			const double y = onEdges ? ySum / onEdges : in.points[best].y;
			worstStep = std::max(worstStep, std::abs(y - in.points[best].y));
			o.points.push_back({ x, y, z });
			o.kinds.push_back(EdgeKind::Diagonal);
		}
		// an edge that is still an original edge keeps its kind: a corner at an original corner takes that corner's edge
		for (std::size_t i = 0; i < o.points.size(); ++i)
			for (std::size_t j = 0; j < in.points.size(); ++j)
				if (std::hypot(o.points[i].x - in.points[j].x, o.points[i].z - in.points[j].z) < 1.0 / kScale
					&& std::hypot(o.points[(i + 1) % o.points.size()].x - in.points[(j + 1) % in.points.size()].x,
						o.points[(i + 1) % o.points.size()].z - in.points[(j + 1) % in.points.size()].z) < 1.0 / kScale)
					o.kinds[i] = in.kinds[j];
		made.push_back(std::move(o));
	}
	if (made.empty())
		return false;
	for (Outline& o : made)
		loops.push_back(std::move(o));
	return true;
}

// The crossing of segment p-q with the line axis = value, interpolated from the lower endpoint, so the two faces that
// share the segment get the same point.
Point3 crossing(Point3 p, Point3 q, int axis, double value)
{
	const auto key = [](const Point3& v) { return std::array<double, 3>{ v.x, v.z, v.y }; };
	if (key(q) < key(p))
		std::swap(p, q);
	const double from = axis == 0 ? p.x : p.z;
	const double to = axis == 0 ? q.x : q.z;
	const double t = (value - from) / (to - from);
	Point3 r{ p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.z + (q.z - p.z) * t };
	(axis == 0 ? r.x : r.z) = value;
	return r;
}

// Sutherland-Hodgman against one side of the tile square: keeps axis >= value (keepAbove) or <= value.
Outline clipSide(const Outline& in, int axis, double value, bool keepAbove)
{
	Outline out;
	const std::size_t n = in.points.size();
	const auto inside = [&](const Point3& v)
	{
		const double c = axis == 0 ? v.x : v.z;
		return keepAbove ? c >= value : c <= value;
	};
	for (std::size_t i = 0; i < n; ++i)
	{
		const Point3& p = in.points[i];
		const Point3& q = in.points[(i + 1) % n];
		const bool pIn = inside(p);
		const bool qIn = inside(q);
		// out.kinds[k] is the edge leaving out.points[k]: set when the next corner is known.
		if (pIn)
		{
			out.points.push_back(p);
			out.kinds.push_back(in.kinds[i]);
			if (!qIn)
			{
				out.points.push_back(crossing(p, q, axis, value));
				out.kinds.push_back(EdgeKind::Border);
			}
		} else if (qIn) {
			out.points.push_back(crossing(p, q, axis, value));
			out.kinds.push_back(in.kinds[i]);
		}
	}
	return out;
}

// ---- A generated mesh (kenshi-k16.7.306). Its corners are on the kCell lattice (ground::latticeMesh), and so is every point where one of its
// edges crosses a tile line, so a face is cut to the tile at its own corners and triangulated there: nothing is rounded, no corner is joined
// to another, no triangle has no area. The lattice is a power of two and the world under 2^18 u, so the sums and products below are exact in
// doubles.

// Strictly inside segment a-b, or on one of its ends (xz).
bool onSegment(const Point3& a, const Point3& b, const Point3& p)
{
	return cross(a, b, p) == 0.0 && (p.x - a.x) * (p.x - b.x) + (p.z - a.z) * (p.z - b.z) <= 0.0;
}

// A loop the ear clip can take: Detour's winding, with area, no edge of no length, no spike, and no two edges that meet but at a shared corner.
bool properLoop(const Outline& o)
{
	const std::size_t n = o.points.size();
	if (n < 3 || outlineArea(o) >= 0.0)
		return false;
	for (std::size_t i = 0; i < n; ++i)
	{
		const Point3& a = o.points[i];
		const Point3& b = o.points[(i + 1) % n];
		const Point3& c = o.points[(i + 2) % n];
		if ((a.x == b.x && a.z == b.z) || (cross(a, b, c) == 0.0 && (a.x - b.x) * (c.x - b.x) + (a.z - b.z) * (c.z - b.z) > 0.0))
			return false;
		for (std::size_t j = i + 2; j < n; ++j)
		{
			if (i == 0 && j == n - 1)
				continue;
			const Point3& d = o.points[j];
			const Point3& e = o.points[(j + 1) % n];
			const double o1 = cross(a, b, d), o2 = cross(a, b, e), o3 = cross(d, e, a), o4 = cross(d, e, b);
			if (((o1 > 0.0 && o2 < 0.0) || (o1 < 0.0 && o2 > 0.0)) && ((o3 > 0.0 && o4 < 0.0) || (o3 < 0.0 && o4 > 0.0)))
				return false;
			if (onSegment(a, b, d) || onSegment(a, b, e) || onSegment(d, e, a) || onSegment(d, e, b))
				return false;
		}
	}
	return true;
}

// A loop that touches itself at a corner, as one loop per lobe; a lobe with no area goes.
void splitPinches(Outline outline, std::vector<Outline>& loops)
{
	std::vector<Outline> work;
	work.push_back(std::move(outline));
	while (!work.empty())
	{
		Outline o = std::move(work.back());
		work.pop_back();
		const std::size_t n = o.points.size();
		bool split = false;
		for (std::size_t i = 0; i < n && !split; ++i)
			for (std::size_t j = i + 1; j < n && !split; ++j)
				if (o.points[i].x == o.points[j].x && o.points[i].z == o.points[j].z)
				{
					Outline inner, outer;
					for (std::size_t k = 0; k < n; ++k)
					{
						Outline& to = k >= i && k < j ? inner : outer;
						to.points.push_back(o.points[k]);
						to.kinds.push_back(o.kinds[k]);
					}
					work.push_back(std::move(inner));
					work.push_back(std::move(outer));
					split = true;
				}
		if (!split && n >= 3 && outlineArea(o) != 0.0)
			loops.push_back(std::move(o));
	}
}

// Ear clipping of a proper loop into triangles with area: an ear turns the loop's way and holds no other corner, inside or on its border.
// Among the ears the one with the widest narrowest corner goes first (a fan of needles is no better mesh than it has to be). False when no ear
// is left (the loop was not proper).
bool earClipExact(Outline outline, std::vector<Outline>& out)
{
	const auto narrowest = [](const Point3& a, const Point3& b, const Point3& c)
	{
		// twice the area over the longest edge squared: the triangle's shape, 0 for a needle
		const double longest = std::max({ (b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z), (c.x - b.x) * (c.x - b.x) + (c.z - b.z) * (c.z - b.z),
			(a.x - c.x) * (a.x - c.x) + (a.z - c.z) * (a.z - c.z) });
		return -cross(a, b, c) / longest;
	};
	while (outline.points.size() > 3)
	{
		const std::size_t n = outline.points.size();
		std::size_t ear = n;
		double best = 0.0;
		for (std::size_t i = 0; i < n; ++i)
		{
			const Point3& a = outline.points[(i + n - 1) % n];
			const Point3& b = outline.points[i];
			const Point3& c = outline.points[(i + 1) % n];
			if (cross(a, b, c) >= 0.0)
				continue;
			const double shape = narrowest(a, b, c);
			if (ear != n && shape <= best)
				continue;
			bool empty = true;
			for (std::size_t k = 0; k < n && empty; ++k)
				if (k != i && k != (i + n - 1) % n && k != (i + 1) % n)
					empty = !blocksEar(outline.points[k], a, b, c);
			if (empty)
			{
				ear = i;
				best = shape;
			}
		}
		if (ear == n)
			return false;
		const std::size_t prev = (ear + n - 1) % n;
		const std::size_t next = (ear + 1) % n;
		out.push_back({ { outline.points[prev], outline.points[ear], outline.points[next] },
			{ outline.kinds[prev], outline.kinds[ear], EdgeKind::Diagonal } });
		outline.kinds[prev] = EdgeKind::Diagonal;
		outline.points.erase(outline.points.begin() + static_cast<std::ptrdiff_t>(ear));
		outline.kinds.erase(outline.kinds.begin() + static_cast<std::ptrdiff_t>(ear));
	}
	if (cross(outline.points[0], outline.points[1], outline.points[2]) >= 0.0)
		return false;
	out.push_back(std::move(outline));
	return true;
}

// A face's own ear clip, made once for the tiles it reaches (outlineHeight; a zone-wide face of a flat zone reaches hundreds).
struct FaceSurface
{
	bool made = false;
	std::vector<Outline> triangles;
};
using FaceSurfaces = std::map<std::pair<std::uint32_t, std::uint32_t>, FaceSurface>; // by mesh, face

// The face's height at a point of it (xz): along the outline edge it lies on, else in the triangle of the face's own ear clip that holds it.
double outlineHeight(const Outline& outline, double x, double z, FaceSurface& surface)
{
	const Point3 p{ x, 0.0, z };
	const std::size_t n = outline.points.size();
	for (std::size_t i = 0; i < n; ++i)
	{
		const Point3& a = outline.points[i];
		const Point3& b = outline.points[(i + 1) % n];
		if (!onSegment(a, b, p))
			continue;
		const double len2 = (b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z);
		return len2 > 0.0 ? a.y + (b.y - a.y) * ((x - a.x) * (b.x - a.x) + (z - a.z) * (b.z - a.z)) / len2 : a.y;
	}
	if (!surface.made)
	{
		std::vector<Outline> loops;
		splitPinches(outline, loops);
		for (const Outline& loop : loops)
			earClipExact(loop, surface.triangles);
		surface.made = true;
	}
	for (const Outline& t : surface.triangles)
	{
		const Point3& a = t.points[0];
		const Point3& b = t.points[1];
		const Point3& c = t.points[2];
		const double whole = cross(a, b, c), wa = cross(p, b, c), wb = cross(a, p, c), wc = cross(a, b, p);
		if (whole < 0.0 && wa <= 0.0 && wb <= 0.0 && wc <= 0.0)
			return (a.y * wa + b.y * wb + c.y * wc) / whole;
	}
	// not in the face (an outline that was not simple): the nearest corner's
	std::size_t nearest = 0;
	for (std::size_t i = 1; i < n; ++i)
		if (std::hypot(outline.points[i].x - x, outline.points[i].z - z) < std::hypot(outline.points[nearest].x - x, outline.points[nearest].z - z))
			nearest = i;
	return outline.points[nearest].y;
}

// The part of a face's outline inside the tile square, as proper loops. A face that lies inside the tile and is simple is its own loop; any
// other is cut by an integer intersection with the square (Clipper2, in lattice steps from the tile's corner: exact, since the lattice pass put a
// corner on every tile line the outline crosses). A corner of the result is a corner of the outline, or a corner of the square inside the face;
// an edge of the result along an outline edge keeps that edge's kind, any other is the square's (Border). `repaired`: the outline was not simple
// (the intersection resolved it). False: a hole, or a loop that is still not proper (the face is left out of the tile).
bool tileLoops(const Outline& outline, double x0, double z0, double x1, double z1, std::vector<Outline>& loops, bool& repaired, FaceSurface& surface)
{
	bool inside = true;
	for (const Point3& p : outline.points)
		inside = inside && p.x >= x0 && p.x <= x1 && p.z >= z0 && p.z <= z1;
	if (inside)
	{
		splitPinches(outline, loops);
		if (std::all_of(loops.begin(), loops.end(), properLoop))
			return true;
		loops.clear();
		repaired = true;
	}
	// in quarter steps: Clipper2 drops a triangle with two corners a unit apart (its IsVerySmallTriangle), and a face one lattice step wide is a face
	constexpr double kSub = 4.0;
	Clipper2Lib::Path64 path;
	for (const Point3& p : outline.points)
		path.push_back(Clipper2Lib::Point64(static_cast<std::int64_t>(std::llround((p.x - x0) / kCell * kSub)), static_cast<std::int64_t>(std::llround((p.z - z0) / kCell * kSub))));
	const std::int64_t side = std::llround((x1 - x0) / kCell * kSub);
	const std::int64_t none = 0;
	const Clipper2Lib::Path64 square{ Clipper2Lib::Point64(none, none), Clipper2Lib::Point64(side, none), Clipper2Lib::Point64(side, side), Clipper2Lib::Point64(none, side) };
	const Clipper2Lib::Paths64 solved = Clipper2Lib::Intersect({ path }, { square }, Clipper2Lib::FillRule::NonZero);
	const std::size_t n = outline.points.size();
	for (const Clipper2Lib::Path64& r : solved)
	{
		if (!Clipper2Lib::IsPositive(r))
			return false; // a hole
		Outline cut;
		for (auto it = r.rbegin(); it != r.rend(); ++it) // Detour's winding is the negative one
		{
			Point3 p{ x0 + std::round(static_cast<double>(it->x) / kSub) * kCell, 0.0, z0 + std::round(static_cast<double>(it->y) / kSub) * kCell };
			const auto own = std::find_if(outline.points.begin(), outline.points.end(), [&p](const Point3& q) { return q.x == p.x && q.z == p.z; });
			p.y = own != outline.points.end() ? own->y : outlineHeight(outline, p.x, p.z, surface);
			cut.points.push_back(p);
		}
		// the outline's corners that lie inside an edge of the cut (the intersection need not keep one on a straight run); then each edge's kind
		Outline loop;
		for (std::size_t i = 0; i < cut.points.size(); ++i)
		{
			const Point3& a = cut.points[i];
			const Point3& b = cut.points[(i + 1) % cut.points.size()];
			std::vector<std::pair<double, std::size_t>> between;
			for (std::size_t k = 0; k < n; ++k)
			{
				const Point3& q = outline.points[k];
				if (onSegment(a, b, q) && !(q.x == a.x && q.z == a.z) && !(q.x == b.x && q.z == b.z))
					between.push_back({ (q.x - a.x) * (b.x - a.x) + (q.z - a.z) * (b.z - a.z), k });
			}
			std::sort(between.begin(), between.end());
			loop.points.push_back(a);
			for (const auto& [along, k] : between)
				if (!(loop.points.back().x == outline.points[k].x && loop.points.back().z == outline.points[k].z))
					loop.points.push_back(outline.points[k]);
		}
		for (std::size_t i = 0; i < loop.points.size(); ++i)
		{
			const Point3& a = loop.points[i];
			const Point3& b = loop.points[(i + 1) % loop.points.size()];
			EdgeTag kind(EdgeKind::Border);
			for (std::size_t k = 0; k < n; ++k)
			{
				const Point3& u = outline.points[k];
				const Point3& w = outline.points[(k + 1) % n];
				if (onSegment(u, w, a) && onSegment(u, w, b) && (b.x - a.x) * (w.x - u.x) + (b.z - a.z) * (w.z - u.z) > 0.0)
					kind = outline.kinds[k];
			}
			loop.kinds.push_back(kind);
		}
		const std::size_t before = loops.size();
		splitPinches(std::move(loop), loops);
		if (!std::all_of(loops.begin() + static_cast<std::ptrdiff_t>(before), loops.end(), properLoop))
			return false;
	}
	return true;
}

struct Piece
{
	std::vector<int> corners; // tile vertex ids, negative winding
	std::vector<EdgeTag> kinds; // the edge leaving each corner
	std::vector<std::array<int, 3>> triangles; // vertex ids
	// No area left on the tile's vertices: kept as its own polygon (never merged), a zero-width bridge between the faces on
	// either side, which would otherwise meet only at a T-junction.
	bool sliver = false;
};

struct QuantVertex
{
	int x = 0, y = 0, z = 0;
};

struct TileBuilder
{
	double x0 = 0.0, z0 = 0.0, floor = 0.0;
	std::vector<QuantVertex> verts;
	std::unordered_map<std::uint64_t, int> ids;

	int vertex(const Point3& p)
	{
		const QuantVertex q{ static_cast<int>(std::lround((p.x - x0) / kCell)), static_cast<int>(std::lround((p.y - floor) / kCellY)),
			static_cast<int>(std::lround((p.z - z0) / kCell)) };
		const std::uint64_t key = static_cast<std::uint64_t>(q.x) << 42 | static_cast<std::uint64_t>(q.y) << 21 | static_cast<std::uint64_t>(q.z);
		const auto [it, added] = ids.try_emplace(key, static_cast<int>(verts.size()));
		if (added)
			verts.push_back(q);
		return it->second;
	}
	long long cross(int a, int b, int c) const
	{
		const QuantVertex& va = verts[static_cast<std::size_t>(a)];
		const QuantVertex& vb = verts[static_cast<std::size_t>(b)];
		const QuantVertex& vc = verts[static_cast<std::size_t>(c)];
		return static_cast<long long>(vb.x - va.x) * (vc.z - va.z) - static_cast<long long>(vb.z - va.z) * (vc.x - va.x);
	}
};

// The piece of a clipped convex outline on the tile's vertices, its zero-length edges gone; empty when nothing with area
// is left. Seven corners (a triangle cut by all four sides) are split in two.
void addPieces(TileBuilder& tile, const Outline& outline, std::vector<Piece>& out)
{
	Piece piece;
	for (std::size_t i = 0; i < outline.points.size(); ++i)
	{
		const int id = tile.vertex(outline.points[i]);
		if (!piece.corners.empty() && piece.corners.back() == id)
		{
			piece.kinds.back() = outline.kinds[i];
			continue;
		}
		piece.corners.push_back(id);
		piece.kinds.push_back(outline.kinds[i]);
	}
	while (piece.corners.size() > 1 && piece.corners.back() == piece.corners.front())
	{
		piece.corners.pop_back();
		piece.kinds.pop_back();
	}
	const std::size_t n = piece.corners.size();
	if (n < 3)
		return;
	long long area = 0;
	for (std::size_t i = 1; i + 1 < n; ++i)
		area += tile.cross(piece.corners[0], piece.corners[i], piece.corners[i + 1]);
	piece.sliver = area >= 0;
	const auto fan = [&tile](Piece& convex)
	{
		for (std::size_t i = 1; i + 1 < convex.corners.size(); ++i)
			if (convex.sliver || tile.cross(convex.corners[0], convex.corners[i], convex.corners[i + 1]) < 0)
				convex.triangles.push_back({ convex.corners[0], convex.corners[i], convex.corners[i + 1] });
	};
	if (n <= kMaxCorners)
	{
		fan(piece);
		out.push_back(std::move(piece));
		return;
	}
	// Corners 0..3 and 3..n-1, 0: the diagonal 3-0 between them.
	Piece first;
	Piece second;
	first.sliver = second.sliver = piece.sliver;
	first.corners.assign(piece.corners.begin(), piece.corners.begin() + 4);
	first.kinds.assign(piece.kinds.begin(), piece.kinds.begin() + 4);
	first.kinds[3] = EdgeKind::Diagonal;
	second.corners.assign(piece.corners.begin() + 3, piece.corners.end());
	second.corners.push_back(piece.corners[0]);
	second.kinds.assign(piece.kinds.begin() + 3, piece.kinds.end());
	second.kinds.push_back(EdgeKind::Diagonal);
	fan(first);
	fan(second);
	out.push_back(std::move(first));
	out.push_back(std::move(second));
}

// A corner that turns the wrong way for a convex polygon. Strict, with no tolerance: Detour assumes convex polygons, and a 0.01 u dent broke
// dtNavMeshQuery::raycast and straightWalk on route hub_720815 (kenshi-k16.7.389). A corner exactly on its neighbours' chord is straight.
bool reflexCorner(const TileBuilder& tile, int before, int at, int after)
{
	return tile.cross(before, at, after) > 0;
}

// Merges pieces of one face pairwise across a shared edge while the result stays convex with at most six corners, longest
// shared edge first (Recast's merge rule).
void mergePieces(const TileBuilder& tile, std::vector<Piece>& pieces)
{
	for (;;)
	{
		long long best = -1;
		std::size_t bestA = 0, bestB = 0, edgeA = 0, edgeB = 0;
		for (std::size_t a = 0; a < pieces.size(); ++a)
			for (std::size_t b = a + 1; b < pieces.size(); ++b)
			{
				const Piece& pa = pieces[a];
				const Piece& pb = pieces[b];
				const std::size_t na = pa.corners.size();
				const std::size_t nb = pb.corners.size();
				if (na + nb - 2 > static_cast<std::size_t>(kMaxCorners) || pa.sliver || pb.sliver)
					continue;
				for (std::size_t i = 0; i < na; ++i)
					for (std::size_t j = 0; j < nb; ++j)
					{
						if (pa.corners[i] != pb.corners[(j + 1) % nb] || pa.corners[(i + 1) % na] != pb.corners[j])
							continue;
						// Convex at the two ends of the shared edge (the other corners are the pieces' own).
						const int va = pa.corners[i];
						const int vb = pa.corners[(i + 1) % na];
						const auto reflex = [&tile](int before, int at, int after) { return reflexCorner(tile, before, at, after); };
						if (reflex(pa.corners[(i + na - 1) % na], va, pb.corners[(j + 2) % nb]) || reflex(pb.corners[(j + nb - 1) % nb], vb, pa.corners[(i + 2) % na]))
							continue;
						const QuantVertex& p = tile.verts[static_cast<std::size_t>(va)];
						const QuantVertex& q = tile.verts[static_cast<std::size_t>(vb)];
						const long long length = static_cast<long long>(p.x - q.x) * (p.x - q.x) + static_cast<long long>(p.z - q.z) * (p.z - q.z);
						if (length > best)
						{
							best = length;
							bestA = a;
							bestB = b;
							edgeA = i;
							edgeB = j;
						}
					}
			}
		if (best < 0)
			return;
		Piece& pa = pieces[bestA];
		Piece& pb = pieces[bestB];
		const std::size_t na = pa.corners.size();
		const std::size_t nb = pb.corners.size();
		Piece merged;
		for (std::size_t k = 0; k + 1 < na; ++k)
		{
			merged.corners.push_back(pa.corners[(edgeA + 1 + k) % na]);
			merged.kinds.push_back(pa.kinds[(edgeA + 1 + k) % na]);
		}
		for (std::size_t k = 0; k + 1 < nb; ++k)
		{
			merged.corners.push_back(pb.corners[(edgeB + 1 + k) % nb]);
			merged.kinds.push_back(pb.kinds[(edgeB + 1 + k) % nb]);
		}
		merged.triangles = pa.triangles;
		merged.triangles.insert(merged.triangles.end(), pb.triangles.begin(), pb.triangles.end());
		pa = std::move(merged);
		pieces.erase(pieces.begin() + static_cast<std::ptrdiff_t>(bestB));
	}
}

struct TilePoly
{
	Piece piece;
	Area area = Area::Land;
	DoorKey door = 0;
	bool top = false; // from the source face (census only)
	std::int8_t floor = -1; // from the source face: the floor label and the stair-top hotspot (flags); polygons that differ never merge
	bool stairTop = false;
	std::uint32_t srcFace = 0; // ... and its index in its mesh (census only)
	std::uint32_t srcMesh = 0;
};

// A mesh's vertex positions with the two ends of every opposite-edge pair moved onto one vertex (the original's opposite
// edges hold their own copies of a corner, which can sit across a 1/8 u quantum from each other), and the ends of every edge
// shorter than kCollapse too: a sliver face would quantize to nothing and leave its two neighbours a crack apart. The result
// is rounded to the kCell grid here, so the outlines, ear clipping and clipping all work on the coordinates the tile keeps (a
// corner rounded after triangulating moved up to 1/16 u and flipped thin ears over their neighbours). Only
// corners closer than kCollapse join: some opposite edges run the same way as their partner (a folded pair of faces).
// `offGrid` counts the edge ends whose xz the rounding moves (a generated mesh: 0, it is made on the grid).
std::vector<std::array<double, 3>> weldedVertices(const native::Mesh& mesh, std::vector<std::array<double, 3>>* own = nullptr, std::size_t* offGrid = nullptr)
{
	std::vector<std::uint32_t> parent(mesh.vertices.size());
	for (std::size_t v = 0; v < parent.size(); ++v)
		parent[v] = static_cast<std::uint32_t>(v);
	const auto root = [&parent](std::uint32_t v)
	{
		while (parent[v] != v)
			v = parent[v] = parent[parent[v]];
		return v;
	};
	const auto near = [&mesh](std::uint32_t a, std::uint32_t b)
	{
		const auto& p = mesh.vertices[a];
		const auto& q = mesh.vertices[b];
		return std::hypot(p[0] - q[0], p[1] - q[1], p[2] - q[2]) < kCollapse;
	};
	const auto join = [&](std::uint32_t a, std::uint32_t b)
	{
		if (!near(a, b))
			return;
		a = root(a);
		b = root(b);
		if (a != b)
			parent[std::max(a, b)] = std::min(a, b);
	};
	// Both joins are for a shipped mesh only. A generated mesh comes on the tile grid already (ground::latticeMesh, kenshi-k16.7.300): its short
	// edges are real, two lattice points apart or more, and joining their ends folded the faces round them (zone 52,52: 37 of 42 u2); its
	// opposite edges share their corners or are a real step apart (kenshi-k16.7.306), and no corner of it is moved here.
	if (kCell >= kShippedTileCell)
	{
		for (const native::Edge& edge : mesh.edges)
		{
			if (edge.oppositeEdge < 0 || static_cast<std::size_t>(edge.oppositeEdge) >= mesh.edges.size())
				continue;
			const native::Edge& opposite = mesh.edges[static_cast<std::size_t>(edge.oppositeEdge)];
			join(edge.a, opposite.b);
			join(edge.b, opposite.a);
		}
		for (const native::Edge& edge : mesh.edges)
			join(edge.a, edge.b);
	}
	if (offGrid != nullptr)
		for (const native::Edge& edge : mesh.edges)
		{
			const std::array<double, 3>& v = mesh.vertices[edge.a];
			*offGrid += std::fabs(std::round(v[0] / kCell) * kCell - v[0]) > 1e-9 || std::fabs(std::round(v[2] / kCell) * kCell - v[2]) > 1e-9;
		}
	std::vector<std::array<double, 3>> out(mesh.vertices.size());
	for (std::size_t v = 0; v < out.size(); ++v)
	{
		out[v] = mesh.vertices[root(static_cast<std::uint32_t>(v))];
		out[v][0] = std::round(out[v][0] / kCell) * kCell;
		out[v][1] = std::round(out[v][1] / kCellY) * kCellY;
		out[v][2] = std::round(out[v][2] / kCell) * kCell;
	}
	if (own != nullptr)
	{
		// every vertex where it is, on the grid: what a face falls back to when the joins above make its outline cross itself (buildTile)
		*own = mesh.vertices;
		for (std::array<double, 3>& v : *own)
			v = { std::round(v[0] / kCell) * kCell, std::round(v[1] / kCellY) * kCellY, std::round(v[2] / kCell) * kCell };
	}
	return out;
}

// The corners of an interior's streaming-link edges and the matching corners of the mesh it opens onto moved onto one point
// (the first seen within kLinkSnap): each mesh holds its own copy of the doorway's corners, up to 0.3 u apart (the Hub bar's
// front door), and only corners on one tile vertex join. Zone seams are left alone: they lie on tile borders, where
// Detour's portals join them.
void snapLinks(const std::vector<native::Mesh>& meshes, std::vector<std::vector<std::array<double, 3>>>& vertices, std::pair<std::size_t, double>* moved = nullptr)
{
	const auto cellOf = [](double v) { return static_cast<long long>(std::floor(v / kLinkSnap)); };
	const auto cellKey = [](long long x, long long y, long long z)
	{
		return static_cast<std::uint64_t>(x & 0x1fffff) << 42 | static_cast<std::uint64_t>(y & 0x1fffff) << 21 | static_cast<std::uint64_t>(z & 0x1fffff);
	};
	struct Corner
	{
		std::size_t mesh;
		std::array<double, 3> at;
	};
	std::unordered_map<std::uint64_t, std::vector<Corner>> grid;
	for (std::size_t m = 0; m < meshes.size(); ++m)
	{
		// A corner moved takes the other copies of it with it (the same point in xz, within kCollapse in height): the faces on the other side of a
		// non-linked edge hold their own vertex there, and left behind they would lie across the moved face (18,35: a link edge's corner moved 0.48 u
		// over a 0.4 u wide, 70 u long sliver; kenshi-k16.7.305).
		std::map<std::pair<long long, long long>, std::vector<std::uint32_t>> copies;
		for (std::size_t v = 0; v < vertices[m].size(); ++v)
			copies[{ std::llround(vertices[m][v][0] / kCell), std::llround(vertices[m][v][2] / kCell) }].push_back(static_cast<std::uint32_t>(v));
		// One corner each (kenshi-k16.7.422, as ground::latticeMesh's doorway snap): a corner of the other mesh takes the nearest of this mesh's link
		// corners only. The second nearest stays where it is: sent there too it crossed its own face (23,18: the end of a link edge 0.47 u from the
		// zone's seam corner, which the interior's own copy of that corner already lay on, 0.55 u2 folded).
		struct Claim
		{
			std::uint32_t vertex;
			const Corner* match;
			double apart;
			bool only;	// no other corner of the other mesh within reach
		};
		std::vector<Claim> claims;
		std::map<const Corner*, double> taken;
		for (const native::Edge& edge : meshes[m].edges)
		{
			if (!edge.linked)
				continue;
			for (const std::uint32_t v : { edge.a, edge.b })
			{
				const std::array<double, 3>& at = vertices[m][v];
				const long long cx = cellOf(at[0]), cy = cellOf(at[1]), cz = cellOf(at[2]);
				// the nearest (kenshi-k16.7.306; it was the first seen: a doorway corner lying exactly on its twin went 0.45 u onto the corner beside it,
				// and the interior lay over its zone side along a 60 u edge, 12.9 u2 at the Hub)
				const Corner* match = nullptr;
				double nearest = kLinkSnap;
				std::vector<const Corner*> within;
				for (long long dx = -1; dx <= 1; ++dx)
					for (long long dy = -1; dy <= 1; ++dy)
						for (long long dz = -1; dz <= 1; ++dz)
							if (const auto it = grid.find(cellKey(cx + dx, cy + dy, cz + dz)); it != grid.end())
								for (const Corner& corner : it->second)
									if (const double apart = std::hypot(corner.at[0] - at[0], corner.at[1] - at[1], corner.at[2] - at[2]);
										corner.mesh != m && (meshes[m].interior() || meshes[corner.mesh].interior()) && apart < kLinkSnap)
									{
										within.push_back(&corner);
										if (apart < nearest)
										{
											match = &corner;
											nearest = apart;
										}
									}
				claims.push_back({ v, match, nearest, std::all_of(within.begin(), within.end(), [&](const Corner* corner) { return corner->at == match->at; }) });
				if (match != nullptr)
					if (const auto [it, fresh] = taken.try_emplace(match, nearest); !fresh)
						it->second = std::min(it->second, nearest);
			}
		}
		// the moves first: the grid's corners stay where `match` points until every one is made
		for (const Claim& claim : claims)
		{
			if (claim.match == nullptr || claim.apart > taken[claim.match])
				continue;
			const std::array<double, 3> from = vertices[m][claim.vertex];
			if (moved != nullptr && (claim.match->at[0] != from[0] || claim.match->at[2] != from[2]))
			{
				++moved->first;
				moved->second = std::max(moved->second, std::hypot(claim.match->at[0] - from[0], claim.match->at[2] - from[2]));
			}
			for (const std::uint32_t copy : copies[{ std::llround(from[0] / kCell), std::llround(from[2] / kCell) }])
				if (std::fabs(vertices[m][copy][1] - from[1]) < kCollapse)
					vertices[m][copy] = claim.match->at;
		}
		// ... and the other end of an edge of this mesh that ends on the corner taken, at its height, where the other mesh has no second corner for it:
		// the two are one corner of the doorway on two lattice points (37,52: 0.05 u apart; the one left behind held its 37 u edge 0.17 u2 over the
		// zone's face). With a second corner in reach (12,5) or across a step (52,41: a floor 0.87 u over the ramp top outside) each stays its own.
		for (const Claim& claim : claims)
		{
			const std::array<double, 3> from = vertices[m][claim.vertex];
			if (claim.match == nullptr || from == claim.match->at || !claim.only || std::fabs(from[1] - claim.match->at[1]) >= kCollapse)
				continue;
			const auto joins = [&](std::uint32_t a, std::uint32_t b)
			{
				return vertices[m][a][0] == from[0] && vertices[m][a][2] == from[2] && vertices[m][b] == claim.match->at;
			};
			if (std::any_of(meshes[m].edges.begin(), meshes[m].edges.end(), [&](const native::Edge& edge) { return joins(edge.a, edge.b) || joins(edge.b, edge.a); }))
				for (const std::uint32_t copy : copies[{ std::llround(from[0] / kCell), std::llround(from[2] / kCell) }])
					if (std::fabs(vertices[m][copy][1] - from[1]) < kCollapse)
						vertices[m][copy] = claim.match->at;
		}
		for (const Claim& claim : claims)
			if (const std::array<double, 3>& at = vertices[m][claim.vertex]; claim.match == nullptr || at != claim.match->at)
				grid[cellKey(cellOf(at[0]), cellOf(at[1]), cellOf(at[2]))].push_back({ m, at });
	}
}

// Streaming-link edges of an interior and of the mesh it opens onto run along the same line but not always over the same span
// (the Hub-side Bars' doorways: the interior's door edge is 2 u shorter at one end), so snapLinks' corner match leaves the
// shorter edge's end on the middle of the longer one and the two never join (the interior is an island). Each such end is a
// point the longer edge is split at, so the overlapping stretches share their corners. Key: mesh << 32 | edge index.
using LinkSplits = std::unordered_map<std::uint64_t, std::vector<std::array<double, 3>>>;

LinkSplits splitLinkedEdges(const std::vector<native::Mesh>& meshes, const std::vector<std::vector<std::array<double, 3>>>& vertices)
{
	const double kLine = 0.4; // an end this close to the other edge's line (xz) is on it
	constexpr double kEnd = 0.05; // ... and this far from that edge's own ends is a split, not a corner
	constexpr double kLevel = 3.0; // the edges must be at one height there
	struct Link
	{
		std::size_t mesh = 0;
		std::size_t edge = 0;
		std::array<double, 3> a{}, b{};
	};
	std::vector<Link> links;
	std::vector<std::size_t> interiorLinks;
	for (std::size_t m = 0; m < meshes.size(); ++m)
		for (std::size_t e = 0; e < meshes[m].edges.size(); ++e)
		{
			const native::Edge& edge = meshes[m].edges[e];
			if (!edge.linked || edge.oppositeFace >= 0)
				continue;
			if (meshes[m].interior())
				interiorLinks.push_back(links.size());
			links.push_back({ m, e, vertices[m][edge.a], vertices[m][edge.b] });
		}
	LinkSplits splits;
	const auto lengthOf = [](const Link& l) { return std::hypot(l.b[0] - l.a[0], l.b[2] - l.a[2]); };
	// The end `p` of `from` as a split of `onto`, when it lies on onto's line strictly inside it.
	// (and only when `from` runs along `onto`: the end of an edge that turns off the line, within kLine of it, is no point of it, and split there the
	// edge bent over the other mesh's faces, kenshi-k16.7.422)
	const auto offer = [&](const Link& onto, const Link& from, const std::array<double, 3>& p)
	{
		const double length = lengthOf(onto);
		if (length < 1e-6)
			return;
		const double dx = (onto.b[0] - onto.a[0]) / length, dz = (onto.b[2] - onto.a[2]) / length;
		if (!ground::runsAlong(from.a, from.b, dx, dz))
			return;
		const double along = (p[0] - onto.a[0]) * dx + (p[2] - onto.a[2]) * dz;
		const double off = std::fabs((p[0] - onto.a[0]) * dz - (p[2] - onto.a[2]) * dx);
		if (off > kLine || along < kEnd || along > length - kEnd)
			return;
		const double y = onto.a[1] + (onto.b[1] - onto.a[1]) * along / length;
		if (std::fabs(y - p[1]) > kLevel)
			return;
		std::vector<std::array<double, 3>>& list = splits[static_cast<std::uint64_t>(onto.mesh) << 32 | onto.edge];
		for (const std::array<double, 3>& q : list)
			if (std::hypot(q[0] - p[0], q[2] - p[2]) < kEnd)
				return;
		list.push_back(p);
	};
	for (const std::size_t i : interiorLinks)
		for (const Link& other : links)
		{
			const Link& mine = links[i];
			if (other.mesh == mine.mesh || meshes[other.mesh].interior())
				continue;
			// Cheap box test before the line tests.
			if (std::max(mine.a[0], mine.b[0]) < std::min(other.a[0], other.b[0]) - kLine || std::min(mine.a[0], mine.b[0]) > std::max(other.a[0], other.b[0]) + kLine
				|| std::max(mine.a[2], mine.b[2]) < std::min(other.a[2], other.b[2]) - kLine || std::min(mine.a[2], mine.b[2]) > std::max(other.a[2], other.b[2]) + kLine)
				continue;
			offer(other, mine, mine.a);
			offer(other, mine, mine.b);
			offer(mine, other, other.a);
			offer(mine, other, other.b);
		}
	for (auto& [key, list] : splits)
	{
		const Link* link = nullptr;
		for (const Link& l : links)
			if ((static_cast<std::uint64_t>(l.mesh) << 32 | l.edge) == key)
				link = &l;
		std::sort(list.begin(), list.end(), [&](const auto& l, const auto& r)
		{
			return (l[0] - link->a[0]) * (link->b[0] - link->a[0]) + (l[2] - link->a[2]) * (link->b[2] - link->a[2])
				< (r[0] - link->a[0]) * (link->b[0] - link->a[0]) + (r[2] - link->a[2]) * (link->b[2] - link->a[2]);
		});
	}
	return splits;
}

// One face, as the outline of its corners with Detour's winding.
Outline faceOutline(const native::Mesh& mesh, std::uint32_t meshIndex, const std::vector<std::array<double, 3>>& vertices,
	const native::Face& face, const LinkSplits& splits)
{
	Outline outline;
	for (std::uint32_t k = 0; k < face.numEdges; ++k)
	{
		const std::size_t e = face.startEdge + k;
		const auto& v = vertices[mesh.edges[e].a];
		const EdgeTag kind(mesh.wall(e) ? EdgeKind::Wall : mesh.edges[e].linked ? EdgeKind::Linked : EdgeKind::Shared, meshIndex,
			static_cast<std::int32_t>(e));
		// A collapsed edge: one corner, leaving by the next edge.
		if (!outline.points.empty() && outline.points.back().x == v[0] && outline.points.back().y == v[1] && outline.points.back().z == v[2])
		{
			outline.kinds.back() = kind;
			continue;
		}
		outline.points.push_back({ v[0], v[1], v[2] });
		outline.kinds.push_back(kind);
		// The points a streaming link is split at (splitLinkedEdges), along the edge, each leaving by the same edge.
		if (const auto split = splits.find(static_cast<std::uint64_t>(meshIndex) << 32 | e); split != splits.end())
			for (const std::array<double, 3>& p : split->second)
			{
				outline.points.push_back({ p[0], p[1], p[2] });
				outline.kinds.push_back(kind);
			}
	}
	if (outline.points.size() > 1 && outline.points.back().x == outline.points.front().x && outline.points.back().y == outline.points.front().y
		&& outline.points.back().z == outline.points.front().z)
	{
		outline.points.pop_back();
		outline.kinds.pop_back();
	}
	double area = 0.0;
	const std::size_t n = outline.points.size();
	for (std::size_t i = 1; i + 1 < n; ++i)
		area += cross(outline.points[0], outline.points[i], outline.points[i + 1]);
	if (area > 0.0)
	{
		// Reversed: corner i is old n-1-i, and the edge leaving it the old edge into that corner.
		Outline reversed;
		for (std::size_t i = 0; i < n; ++i)
		{
			reversed.points.push_back(outline.points[n - 1 - i]);
			reversed.kinds.push_back(outline.kinds[(2 * n - 2 - i) % n]);
		}
		return reversed;
	}
	return outline;
}

struct FaceRef
{
	std::uint32_t mesh = 0;
	std::uint32_t face = 0;
};

std::optional<BakedTile> buildTile(const NavConfig& c, const std::vector<native::Mesh>& meshes,
	const std::vector<std::vector<std::array<double, 3>>>& vertices, const std::vector<std::vector<std::array<double, 3>>>& own, const LinkSplits& splits, const std::vector<FaceRef>& faces, int tx, int tz, const NativeDoorKeys& doorKeys, NativeTileStats& stats, FaceSurfaces& surfaces, const WaterFloor& floorAt)
{
	const double x0 = c.originX + tx * static_cast<double>(c.tileSize);
	const double z0 = c.originZ + tz * static_cast<double>(c.tileSize);
	const double x1 = x0 + c.tileSize;
	const double z1 = z0 + c.tileSize;

	// Clipped triangles per face, in world coordinates; the tile floor is their lowest point.
	struct Clipped
	{
		std::size_t face = 0;
		std::vector<Outline> outlines;
	};
	std::vector<Clipped> clipped;
	double floor = std::numeric_limits<double>::max();
	double top = std::numeric_limits<double>::lowest();
	for (std::size_t f = 0; f < faces.size(); ++f)
	{
		const native::Mesh& mesh = meshes[faces[f].mesh];
		const native::Face& face = mesh.faces[faces[f].face];
		if (face.numEdges < 3)
			continue;
		std::vector<Outline> triangles;
		std::vector<Outline> loops;
		const Outline outline = faceOutline(mesh, faces[f].mesh, vertices[faces[f].mesh], face, splits);
		if (kCell < kShippedTileCell)
		{
			// a generated mesh: cut to the tile at its own corners, then triangulated (nothing to clip or round after)
			bool repaired = false;
			bool placed = tileLoops(outline, x0, z0, x1, z1, loops, repaired, surfaces[{ faces[f].mesh, faces[f].face }]);
			for (const Outline& loop : loops)
				placed = placed && earClipExact(loop, triangles);
			stats.repaired += repaired;
			if (!placed)
			{
				triangles.clear();
				++stats.fanned;
				if (faces[f].mesh == 0)
					stats.fannedFaces.push_back(faces[f].face);
			}
			Clipped entry{ f, std::move(triangles) };
			for (const Outline& triangle : entry.outlines)
				for (const Point3& p : triangle.points)
				{
					floor = std::min(floor, p.y);
					top = std::max(top, p.y);
				}
			if (!entry.outlines.empty())
				clipped.push_back(std::move(entry));
			continue;
		}
		bool placed = simplify(outline, loops);
		for (const Outline& loop : loops)
			placed = placed && earClip(loop, triangles);
		if (!placed)
		{
			// The joins of weldedVertices pulled a corner across the face (a needle 26 u long and 0.6 u wide at the Hub, its tip moved 0.05 u onto a
			// neighbour's corner: kenshi-k16.7.297): the face keeps its own corners, rounded to the grid, when its outline is simple on those.
			triangles.clear();
			loops.clear();
			placed = simplify(faceOutline(mesh, faces[f].mesh, own[faces[f].mesh], face, splits), loops);
			for (const Outline& loop : loops)
				placed = placed && earClip(loop, triangles);
			stats.ownCorners += placed;
		}
		if (!placed)
		{
			// a union of the outline on a 1/64 u grid resolves crossings and pinches; a hole it cannot
			triangles.clear();
			loops.clear();
			placed = repairByUnion(outline, loops, stats.repairStep);
			++stats.repaired;
			std::vector<Outline> again;
			for (const Outline& loop : loops)
				placed = placed && simplify(loop, again);
			for (const Outline& loop : again)
				placed = placed && earClip(loop, triangles);
		}
		if (!placed)
		{
			// not a simple outline: left out of the tile (a hole is better than a fold), counted and listed
			triangles.clear();
			++stats.fanned;
			if (faces[f].mesh == 0)
				stats.fannedFaces.push_back(faces[f].face);
		}
		Clipped entry{ f, {} };
		for (const Outline& triangle : triangles)
		{
			Outline piece = clipSide(clipSide(clipSide(clipSide(triangle, 0, x0, true), 0, x1, false), 1, z0, true), 1, z1, false);
			if (piece.points.size() < 3)
				continue;
			for (const Point3& p : piece.points)
			{
				floor = std::min(floor, p.y);
				top = std::max(top, p.y);
			}
			entry.outlines.push_back(std::move(piece));
		}
		if (!entry.outlines.empty())
			clipped.push_back(std::move(entry));
	}
	if (clipped.empty())
		return std::nullopt;

	TileBuilder tile;
	tile.x0 = x0;
	tile.z0 = z0;
	tile.floor = std::floor(floor / kCellY) * kCellY;
	std::vector<TilePoly> polys;
	for (const Clipped& entry : clipped)
	{
		std::vector<Piece> pieces;
		for (const Outline& outline : entry.outlines)
			addPieces(tile, outline, pieces);
		mergePieces(tile, pieces);
		if (!pieces.empty())
			++stats.faces;
		const native::Face& face = meshes[faces[entry.face].mesh].faces[faces[entry.face].face];
		for (Piece& piece : pieces)
		{
			stats.slivers += piece.sliver ? 1 : 0;
			TilePoly poly;
			poly.top = face.top;
			poly.floor = face.floor;
			poly.stairTop = face.stairTop;
			poly.srcFace = faces[entry.face].face;
			poly.srcMesh = faces[entry.face].mesh;
			std::array<double, 3> centre{};
			bool allWet = floorAt && faces[entry.face].mesh == 0 && !face.top;
			for (const int id : piece.corners)
			{
				const QuantVertex& v = tile.verts[static_cast<std::size_t>(id)];
				if (allWet && floorAt(x0 + v.x * kCell, z0 + v.z * kCell) >= c.waterLevel)
					allWet = false;
				centre[0] += x0 + v.x * kCell;
				centre[1] += tile.floor + v.y * kCellY;
				centre[2] += z0 + v.z * kCell;
			}
			for (double& axis : centre)
				axis /= static_cast<double>(piece.corners.size());
			if (face.data == 4 || face.data == 5)
			{
				poly.area = Area::DoorOpen;
				poly.door = face.door != 0 ? face.door : doorKeys ? doorKeys(centre) : 0; // the generator keys its door faces itself
				++stats.doorPolys;
				if (poly.door == 0)
					++stats.unkeyedDoors;
			} else {
				// The bake's water rule, on the polygon's mean height.
				// On the sea plane the depth is that of the ground under it (the original's water faces are one flat plane, faceData 3).
				// A ground polygon with every corner over water is the plane whatever its stored height (the ground is max(plane, terrain) by construction;
				// a lifted cell stays Swim, kenshi-k16.7.526); any other polygon is on it when its mean height is (kenshi-k16.7.313).
				const bool onPlane = floorAt && (allWet || std::fabs(centre[1] - c.waterLevel) < 0.25);
				const double depth = c.waterLevel - (onPlane ? floorAt(centre[0], centre[2]) : centre[1]);
				poly.area = depth >= c.swimDepth ? Area::Swim : depth >= c.wadeDepth ? Area::Shallow : Area::Land;
			}
			poly.piece = std::move(piece);
			polys.push_back(std::move(poly));
		}
	}
	// Coincident polygons (the same corners, any winding: a door piece the interior and the zone side both hold, a zone-side face over its twin)
	// are one: two or four copies neighbour each other over every edge and Detour's raycast, which has no iteration cap, bounces between them for
	// ever when its ray ends outside the pair (ksim_newgame_starts_0 ran 25 min in a door route; kenshi-k16.7.145). The door copy keeps its key.
	{
		std::map<std::vector<int>, std::size_t> seen;
		std::vector<TilePoly> unique;
		for (TilePoly& poly : polys)
		{
			std::vector<int> key = poly.piece.corners;
			std::sort(key.begin(), key.end());
			const auto [at, inserted] = seen.try_emplace(std::move(key), unique.size());
			if (inserted)
			{
				unique.push_back(std::move(poly));
				continue;
			}
			TilePoly& kept = unique[at->second];
			// The copy's edge that the kept one holds as a wall is the one its neighbour's link names (a top's sliver over the ground triangle with the
			// same corners: the ground's edge there is a border, the top's the shared edge of the link); the kept polygon takes it, so that neighbour
			// keeps a partner (52,52 tile 940,945 face 9197, kenshi-k16.7.345).
			for (std::size_t i = 0; i < poly.piece.corners.size(); ++i)
			{
				const int from = poly.piece.corners[i], to = poly.piece.corners[(i + 1) % poly.piece.corners.size()];
				for (std::size_t j = 0; j < kept.piece.corners.size(); ++j)
					if (kept.piece.corners[j] == from && kept.piece.corners[(j + 1) % kept.piece.corners.size()] == to && kept.piece.kinds[j].kind == EdgeKind::Wall
						&& poly.piece.kinds[i].kind == EdgeKind::Shared)
						kept.piece.kinds[j] = poly.piece.kinds[i];
			}
			for (std::size_t i = 1; i + 1 < poly.piece.corners.size(); ++i)
				stats.areaDuplicate += -0.5 * kCell * kCell * static_cast<double>(tile.cross(poly.piece.corners[0], poly.piece.corners[i], poly.piece.corners[i + 1]));
			if (poly.area == Area::DoorOpen && kept.area != Area::DoorOpen)
			{
				kept.area = poly.area;
				kept.door = poly.door;
			}
			++stats.duplicates;
		}
		polys = std::move(unique);
	}
	// Generated meshes: polygons of different faces join across an edge they share corner for corner, while the result stays convex with at most
	// six corners, longest edge first (mergePieces' rule, which only sees one face). The tile cut makes these: a face that crosses a tile line
	// leaves a part on each side, and the part can join a neighbour that the whole face could not (kenshi-ffmi.31; Squin, the two triangles at
	// 768, 167). Both must be of one mesh, one area, one door and one kind (top or ground); the edge is a neighbour edge on both, never a link.
	// The detail triangles carry the heights, so the two need not lie in one plane.
	if (kCell < kShippedTileCell)
	{
		for (;;)
		{
			std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> at; // edge -> (poly, corner)
			for (std::size_t p = 0; p < polys.size(); ++p)
				for (std::size_t k = 0; k < polys[p].piece.corners.size(); ++k)
					at[static_cast<std::uint64_t>(static_cast<std::uint32_t>(polys[p].piece.corners[k])) << 32
						| static_cast<std::uint32_t>(polys[p].piece.corners[(k + 1) % polys[p].piece.corners.size()])] = { static_cast<std::uint32_t>(p), static_cast<std::uint32_t>(k) };
			long long best = -1;
			std::size_t bestA = 0, bestB = 0, edgeA = 0, edgeB = 0;
			for (std::size_t a = 0; a < polys.size(); ++a)
			{
				const TilePoly& A = polys[a];
				const Piece& pa = A.piece;
				const std::size_t na = pa.corners.size();
				if (pa.sliver)
					continue;
				for (std::size_t i = 0; i < na; ++i)
				{
					if (pa.kinds[i].kind != EdgeKind::Shared)
						continue;
					const auto twin = at.find(static_cast<std::uint64_t>(static_cast<std::uint32_t>(pa.corners[(i + 1) % na])) << 32 | static_cast<std::uint32_t>(pa.corners[i]));
					if (twin == at.end() || twin->second.first <= a)
						continue;
					const std::size_t b = twin->second.first, j = twin->second.second;
					const TilePoly& B = polys[b];
					const Piece& pb = B.piece;
					const std::size_t nb = pb.corners.size();
					if (pb.sliver || pb.kinds[j].kind != EdgeKind::Shared || na + nb - 2 > static_cast<std::size_t>(kMaxCorners) || A.srcMesh != B.srcMesh
						|| A.area != B.area || A.door != B.door || A.top != B.top || A.floor != B.floor || A.stairTop != B.stairTop || (A.srcMesh == B.srcMesh && A.srcFace == B.srcFace))
						continue;
					if (reflexCorner(tile, pa.corners[(i + na - 1) % na], pa.corners[i], pb.corners[(j + 2) % nb])
						|| reflexCorner(tile, pb.corners[(j + nb - 1) % nb], pb.corners[j], pa.corners[(i + 2) % na]))
						continue;
					// the two edges are each other's by name: an edge whose opposite is a third polygon's (a sliver folded onto this one, with the same
					// corners) would leave that one without its partner (knav_cutover, zone 52,52)
					if (pa.kinds[i].edge < 0 || pa.kinds[i].mesh != pb.kinds[j].mesh
						|| meshes[pa.kinds[i].mesh].edges[static_cast<std::size_t>(pa.kinds[i].edge)].oppositeEdge != pb.kinds[j].edge)
						continue;
					// the two meet over this one edge only: a second shared edge would leave a doubled corner
					std::size_t common = 0;
					for (const int c : pa.corners)
						common += std::count(pb.corners.begin(), pb.corners.end(), c);
					if (common != 2)
						continue;
					// nor may another edge of one have its opposite on the other (two needles lying over each other: the generator links them by
					// name, not by corners): joined, that edge would face its own polygon and be left open (knav_cutover, Heft)
					bool facing = false;
					for (std::size_t k = 0; k < na && !facing; ++k)
					{
						const EdgeTag& tag = pa.kinds[k];
						if (k == i || tag.kind != EdgeKind::Shared || tag.edge < 0)
							continue;
						const std::int32_t opposite = meshes[tag.mesh].edges[static_cast<std::size_t>(tag.edge)].oppositeEdge;
						for (std::size_t m = 0; m < nb && !facing; ++m)
							facing = m != j && pb.kinds[m].edge == opposite && pb.kinds[m].mesh == tag.mesh && opposite >= 0;
					}
					if (facing)
						continue;
					const QuantVertex& p = tile.verts[static_cast<std::size_t>(pa.corners[i])];
					const QuantVertex& q = tile.verts[static_cast<std::size_t>(pa.corners[(i + 1) % na])];
					const long long length = static_cast<long long>(p.x - q.x) * (p.x - q.x) + static_cast<long long>(p.z - q.z) * (p.z - q.z);
					if (length > best)
					{
						best = length;
						bestA = a;
						bestB = b;
						edgeA = i;
						edgeB = j;
					}
				}
			}
			if (best < 0)
				break;
			Piece& pa = polys[bestA].piece;
			const Piece& pb = polys[bestB].piece;
			const std::size_t na = pa.corners.size(), nb = pb.corners.size();
			Piece merged;
			for (std::size_t k = 0; k + 1 < na; ++k)
			{
				merged.corners.push_back(pa.corners[(edgeA + 1 + k) % na]);
				merged.kinds.push_back(pa.kinds[(edgeA + 1 + k) % na]);
			}
			for (std::size_t k = 0; k + 1 < nb; ++k)
			{
				merged.corners.push_back(pb.corners[(edgeB + 1 + k) % nb]);
				merged.kinds.push_back(pb.kinds[(edgeB + 1 + k) % nb]);
			}
			merged.triangles = pa.triangles;
			merged.triangles.insert(merged.triangles.end(), pb.triangles.begin(), pb.triangles.end());
			pa = std::move(merged);
			polys.erase(polys.begin() + static_cast<std::ptrdiff_t>(bestB));
			++stats.joined;
		}
		// Two polygons that meet over two edges in a row, split by a corner only they hold, are linked twice by Detour, and the funnel and
		// getPortalPoints take the first link, which can be the short piece: the route is pulled to its end (ksim_storm_door on the contour
		// ground, kenshi-ffmi.144: 155 u for 61, a corner 60 u off the way at -50652,-1067, where a 61 u edge was split 7 u from its end).
		// Both polygons are convex, so the corner lies on the line between its neighbours in both; it leaves both and the two edges are one.
		// The detail triangles at it fold onto the corner before it (it lies on their chord), so it goes only when its height is the
		// chord's within kUnsplitRise: on the zone's ground 1 u (the contour ground keeps a slope break there: 0.54 u at that corner, and its
		// inner vertices already go at Params::heightError), on a top or an interior a quarter (a stair's edge keeps its steps).
		constexpr double kUnsplitRise = 0.25;
		constexpr double kUnsplitRiseGround = 1.0;
		std::map<int, std::vector<std::uint32_t>> users;
		for (std::size_t p = 0; p < polys.size(); ++p)
			for (const int corner : polys[p].piece.corners)
				users[corner].push_back(static_cast<std::uint32_t>(p));
		for (const auto& [v, at] : users)
		{
			if (at.size() != 2 || at[0] == at[1])
				continue;
			Piece& pa = polys[at[0]].piece;
			Piece& pb = polys[at[1]].piece;
			const std::size_t na = pa.corners.size(), nb = pb.corners.size();
			if (pa.sliver || pb.sliver || na <= 3 || nb <= 3)
				continue;
			const std::size_t i = static_cast<std::size_t>(std::find(pa.corners.begin(), pa.corners.end(), v) - pa.corners.begin());
			const std::size_t j = static_cast<std::size_t>(std::find(pb.corners.begin(), pb.corners.end(), v) - pb.corners.begin());
			const int u = pa.corners[(i + na - 1) % na], w = pa.corners[(i + 1) % na];
			if (pb.corners[(j + nb - 1) % nb] != w || pb.corners[(j + 1) % nb] != u || tile.cross(u, v, w) != 0
				|| pa.kinds[(i + na - 1) % na].kind != pa.kinds[i].kind || pb.kinds[(j + nb - 1) % nb].kind != pb.kinds[j].kind)
				continue;
			const QuantVertex& qu = tile.verts[static_cast<std::size_t>(u)];
			const QuantVertex& qv = tile.verts[static_cast<std::size_t>(v)];
			const QuantVertex& qw = tile.verts[static_cast<std::size_t>(w)];
			const double span = std::hypot(static_cast<double>(qw.x - qu.x), static_cast<double>(qw.z - qu.z));
			const double t = span > 0.0 ? std::hypot(static_cast<double>(qv.x - qu.x), static_cast<double>(qv.z - qu.z)) / span : 0.0;
			const bool ground = polys[at[0]].srcMesh == 0 && !polys[at[0]].top && polys[at[1]].srcMesh == 0 && !polys[at[1]].top;
			if (std::fabs(qv.y - (qu.y + t * (qw.y - qu.y))) * kCellY > (ground ? kUnsplitRiseGround : kUnsplitRise))
				continue;
			// the edge leaving the corner before it now runs to the one after; the triangles at it fold onto the one before
			const auto drop = [](Piece& piece, std::size_t at, int into)
			{
				const int gone = piece.corners[at];
				piece.corners.erase(piece.corners.begin() + static_cast<std::ptrdiff_t>(at));
				piece.kinds.erase(piece.kinds.begin() + static_cast<std::ptrdiff_t>(at));
				for (auto& triangle : piece.triangles)
					std::replace(triangle.begin(), triangle.end(), gone, into);
				std::erase_if(piece.triangles, [](const std::array<int, 3>& tri) { return tri[0] == tri[1] || tri[1] == tri[2] || tri[2] == tri[0]; });
			};
			drop(pa, i, u);
			drop(pb, j, w);
			++stats.unsplit;
		}
	}
	// Neighbours: the reversed edge; else, for a native edge with an opposite, the polygon edge cut from that opposite which
	// overlaps this one most along it; else (not a wall) another polygon with the same edge the same way round (a folded
	// pair of faces, opposite in the original); else a portal on the tile side both ends lie on; else a wall.
	std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> edgeOwners;
	std::unordered_map<std::uint64_t, std::vector<std::pair<std::uint32_t, std::uint32_t>>> nativeOwners; // (poly, edge)
	const auto edgeKey = [](std::uint32_t a, std::uint32_t b) { return static_cast<std::uint64_t>(a) << 32 | b; };
	const auto fillOwners = [&]()
	{
		edgeOwners.clear();
		nativeOwners.clear();
		for (std::size_t p = 0; p < polys.size(); ++p)
		{
			const auto& corners = polys[p].piece.corners;
			for (std::size_t k = 0; k < corners.size(); ++k)
			{
				edgeOwners[edgeKey(static_cast<std::uint32_t>(corners[k]), static_cast<std::uint32_t>(corners[(k + 1) % corners.size()]))].push_back(
					static_cast<std::uint32_t>(p));
				const EdgeTag& tag = polys[p].piece.kinds[k];
				if (tag.edge >= 0)
					nativeOwners[edgeKey(tag.mesh, static_cast<std::uint32_t>(tag.edge))].push_back(
						{ static_cast<std::uint32_t>(p), static_cast<std::uint32_t>(k) });
			}
		}
	};
	fillOwners();
	const bool generated = kCell < kShippedTileCell;
	const auto overlap = [&](int a, int b, int c, int d, double reach = 2.0)
	{
		// Length of c-d's projection onto a-b within a-b, in quanta; none when c-d runs more than `reach` (2 u) off the line.
		const QuantVertex& va = tile.verts[static_cast<std::size_t>(a)];
		const QuantVertex& vb = tile.verts[static_cast<std::size_t>(b)];
		const double ux = vb.x - va.x, uz = vb.z - va.z;
		const double length = std::hypot(ux, uz);
		if (length == 0.0)
			return 0.0;
		double t0 = 0.0, t1 = 0.0;
		for (const int v : { c, d })
		{
			const QuantVertex& q = tile.verts[static_cast<std::size_t>(v)];
			const double along = ((q.x - va.x) * ux + (q.z - va.z) * uz) / length;
			const double off = std::abs((q.z - va.z) * ux - (q.x - va.x) * uz) / length;
			if (off * kCell > reach)
				return 0.0;
			(v == c ? t0 : t1) = along;
		}
		return std::max(0.0, std::min(length, std::max(t0, t1)) - std::max(0.0, std::min(t0, t1)));
	};
	// `rule` (optional): which of the rules found the partner (1 the reversed edge, 2 the opposite's own piece, 3 through a missing face, 4 the same
	// edge the same way round, 5 the last resort)
	const auto partnerOf = [&](std::size_t p, int a, int b, const EdgeTag& tag, int* rule = nullptr) -> int
	{
		const auto by = [rule](int which, int partner)
		{
			if (rule != nullptr)
				*rule = partner >= 0 ? which : 0;
			return partner;
		};
		if (tag.kind == EdgeKind::Wall)
			return -1;
		if (const auto it = edgeOwners.find(edgeKey(static_cast<std::uint32_t>(b), static_cast<std::uint32_t>(a))); it != edgeOwners.end())
		{
			// A wall on the other face's reversed edge does not partner; a Shared edge may still find its opposite below.
			const auto& other = polys[it->second.front()].piece;
			bool wallThere = false;
			for (std::size_t k = 0; k < other.corners.size(); ++k)
				wallThere |= other.corners[k] == b && other.corners[(k + 1) % other.corners.size()] == a && other.kinds[k].kind == EdgeKind::Wall;
			if (!wallThere)
				return by(1, static_cast<int>(it->second.front()));
		}
		if (tag.kind == EdgeKind::Shared)
		{
			const native::Edge& edge = meshes[tag.mesh].edges[static_cast<std::size_t>(tag.edge)];
			if (edge.oppositeEdge >= 0)
			{
				int best = -1;
				double most = 0.0;
				if (const auto it = nativeOwners.find(edgeKey(tag.mesh, static_cast<std::uint32_t>(edge.oppositeEdge))); it != nativeOwners.end())
					for (const auto& [other, k] : it->second)
					{
						// a generated mesh's opposite is the generator's own link (the edge matcher's, up to its 2 u apart before the lattice): no reach to
						// test, the two edges are each other's by name (kenshi-k16.7.306: a pair 2.0003 u apart on the lattice found no partner)
						const auto& corners = polys[other].piece.corners;
						const double shared = overlap(a, b, corners[k], corners[(k + 1) % corners.size()], generated ? 1e9 : 2.0);
						// (by name also where the two do not run along each other at all: the generator links two edges a few hundredths long a unit
						// apart, each a whole edge, and neither projects onto the other; kenshi-k16.7.307)
						if (other != p && (shared > most || (generated && best < 0)))
						{
							most = shared;
							best = static_cast<int>(other);
						}
					}
				if (best >= 0)
					return by(2, best);
				// A generated mesh has no face that leaves no polygon, no folded pair and no edge to guess a partner for (kenshi-k16.7.306): a shared
				// edge with no piece of its opposite in the tile is open, and counted.
				if (generated)
					return by(0, -1);
				if (best < 0)
				{
					// The opposite face is not in this tile: it collapsed on the 1/8 u grid (a sliver thinner than a quantum). Look through it:
					// the faces across its other edges are this edge's neighbours, the one overlapping most along it first (breadth first, a few faces deep).
					const native::Mesh& source = meshes[tag.mesh];
					std::vector<std::int32_t> queue{ edge.oppositeFace };
					std::vector<std::int32_t> visited;
					for (std::size_t head = 0; head < queue.size() && head < 8 && best < 0; ++head)
					{
						const std::int32_t face = queue[head];
						if (face < 0 || std::find(visited.begin(), visited.end(), face) != visited.end())
							continue;
						visited.push_back(face);
						const native::Face& far = source.faces[static_cast<std::size_t>(face)];
						for (std::uint32_t e2 = far.startEdge; e2 < far.startEdge + far.numEdges; ++e2)
						{
							const native::Edge& edge2 = source.edges[e2];
							if (edge2.oppositeEdge < 0 || static_cast<std::int32_t>(e2) == edge.oppositeEdge)
								continue;
							const auto owners = nativeOwners.find(edgeKey(tag.mesh, static_cast<std::uint32_t>(edge2.oppositeEdge)));
							if (owners == nativeOwners.end())
							{
								queue.push_back(edge2.oppositeFace);
								continue;
							}
							for (const auto& [other, k2] : owners->second)
							{
								const auto& corners = polys[other].piece.corners;
								const double shared = overlap(a, b, corners[k2], corners[(k2 + 1) % corners.size()]);
								if (other != p && shared > most)
								{
									most = shared;
									best = static_cast<int>(other);
								}
							}
						}
					}
				}
				if (best >= 0)
					return by(3, best);
			}
		}
		// only a streaming link (an interior's doorway against the mesh it opens onto: two meshes, no opposite by name) is matched by its run
		if (generated && tag.kind != EdgeKind::Linked)
			return by(0, -1);
		if (tag.kind != EdgeKind::Wall && !generated)
			for (const std::uint32_t other : edgeOwners[edgeKey(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b))])
				if (other != p)
					return by(4, static_cast<int>(other));
		if (tag.kind != EdgeKind::Wall)
		{
			// Last: whatever polygon of the tile has an edge running the other way along this one (the face across was collapsed or
			// clipped away on the grid): the one overlapping most, within the climb in height.
			const QuantVertex& va = tile.verts[static_cast<std::size_t>(a)];
			const QuantVertex& vb = tile.verts[static_cast<std::size_t>(b)];
			int best = -1;
			double most = 0.0;
			for (std::size_t q = 0; q < polys.size(); ++q)
			{
				const auto& corners = polys[q].piece.corners;
				for (std::size_t k = 0; q != p && k < corners.size(); ++k)
				{
					const QuantVertex& vc = tile.verts[static_cast<std::size_t>(corners[k])];
					const QuantVertex& vd = tile.verts[static_cast<std::size_t>(corners[(k + 1) % corners.size()])];
					if ((vb.x - va.x) * (vd.x - vc.x) + (vb.z - va.z) * (vd.z - vc.z) >= 0)
						continue;
					if (std::abs((vc.y + vd.y) - (va.y + vb.y)) * 0.5 * kCellY > 5.0)
						continue;
					const double shared = overlap(a, b, corners[k], corners[(k + 1) % corners.size()]);
					if (shared > most)
					{
						most = shared;
						best = static_cast<int>(q);
					}
				}
			}
			return by(5, best);
		}
		return by(0, -1);
	};
	const int side = static_cast<int>(std::lround(c.tileSize / kCell));
	const auto portal = [&](const QuantVertex& a, const QuantVertex& b) -> int
	{
		if (a.x == 0 && b.x == 0)
			return 0;
		if (a.z == side && b.z == side)
			return 1;
		if (a.x == side && b.x == side)
			return 2;
		if (a.z == 0 && b.z == 0)
			return 3;
		return -1;
	};
	// A sliver (no area on the 1/8 u grid) is a bridge only where a neighbour edge has no partner without it; every other one is left out, as it
	// is a zero-width polygon the clearance search refuses and a fold of its neighbours (the Hub bar's door strip met its floor through one:
	// ksim_storm_door 'door shut: no route', kenshi-k16.7.236). The neighbours are found twice, with and without them.
	if (std::any_of(polys.begin(), polys.end(), [](const TilePoly& poly) { return poly.piece.sliver; }))
	{
		std::vector<TilePoly> all = polys;
		std::vector<std::size_t> origin;
		polys.clear();
		for (std::size_t p = 0; p < all.size(); ++p)
			if (!all[p].piece.sliver)
			{
				origin.push_back(p);
				polys.push_back(all[p]);
			}
		fillOwners();
		struct Open
		{
			std::size_t poly;
			int a, b;
			EdgeTag tag;
		};
		std::vector<Open> open;
		for (std::size_t p = 0; p < polys.size(); ++p)
		{
			const auto& corners = polys[p].piece.corners;
			for (std::size_t k = 0; k < corners.size(); ++k)
			{
				const int a = corners[k];
				const int b = corners[(k + 1) % corners.size()];
				const EdgeTag& tag = polys[p].piece.kinds[k];
				if (tag.kind != EdgeKind::Wall && partnerOf(p, a, b, tag) < 0 && portal(tile.verts[static_cast<std::size_t>(a)], tile.verts[static_cast<std::size_t>(b)]) < 0)
					open.push_back({ origin[p], a, b, tag });
			}
		}
		polys = all;
		fillOwners();
		std::vector<char> needed(all.size(), 0);
		std::vector<Open> queue = std::move(open);
		for (std::size_t head = 0; head < queue.size(); ++head)
		{
			const Open edge = queue[head];
			const int partner = partnerOf(edge.poly, edge.a, edge.b, edge.tag);
			if (partner < 0 || !all[static_cast<std::size_t>(partner)].piece.sliver || needed[static_cast<std::size_t>(partner)])
				continue;
			needed[static_cast<std::size_t>(partner)] = 1;
			// the bridge's own edges are partnered through the polygons it joins, whichever are slivers too
			const auto& corners = all[static_cast<std::size_t>(partner)].piece.corners;
			for (std::size_t k = 0; k < corners.size(); ++k)
				queue.push_back({ static_cast<std::size_t>(partner), corners[k], corners[(k + 1) % corners.size()], all[static_cast<std::size_t>(partner)].piece.kinds[k] });
		}
		polys.clear();
		for (std::size_t p = 0; p < all.size(); ++p)
			if (!all[p].piece.sliver || needed[p])
				polys.push_back(std::move(all[p]));
		fillOwners();
	}
	if (polys.empty())
		return std::nullopt;
	stats.maxPolys = std::max(stats.maxPolys, static_cast<int>(polys.size()));
	stats.tilePolys.push_back({ tx, tz, static_cast<int>(polys.size()) });
	{
		std::vector<std::uint8_t>& marks = stats.topPolys[{ tx, tz }];
		std::vector<std::uint32_t>& src = stats.polyFace[{ tx, tz }];
		for (const TilePoly& poly : polys)
		{
			marks.push_back(poly.top);
			src.push_back(poly.srcMesh == 0 ? poly.srcFace : 0xffffffffu); // the world mesh is mesh 0
			stats.polySource[{ tx, tz }].push_back({ poly.srcMesh, poly.srcFace });
		}
	}
	if (polys.size() > static_cast<std::size_t>(kMaxPolysPerTile) || tile.verts.size() >= 0xffff)
	{
		++stats.overfull;
		return std::nullopt;
	}
	stats.polys += polys.size();
	for (const TilePoly& poly : polys)
		for (std::size_t i = 1; i + 1 < poly.piece.corners.size(); ++i)
			stats.areaOut += -0.5 * kCell * kCell * static_cast<double>(tile.cross(poly.piece.corners[0], poly.piece.corners[i], poly.piece.corners[i + 1]));

	std::vector<unsigned short> verts;
	for (const QuantVertex& v : tile.verts)
		verts.insert(verts.end(), { static_cast<unsigned short>(v.x), static_cast<unsigned short>(v.y), static_cast<unsigned short>(v.z) });
	std::vector<unsigned short> polyData(polys.size() * 2 * kMaxCorners, kNoNeighbour);
	std::vector<unsigned char> areas;
	std::vector<unsigned short> flags;
	std::vector<unsigned int> detailMeshes;
	std::vector<float> detailVerts;
	std::vector<unsigned char> detailTris;
	BakedTile out{ tx, tz, {}, {} };
	for (std::size_t p = 0; p < polys.size(); ++p)
	{
		const TilePoly& poly = polys[p];
		const auto& corners = poly.piece.corners;
		const std::size_t n = corners.size();
		unsigned short* row = &polyData[p * 2 * kMaxCorners];
		for (std::size_t k = 0; k < n; ++k)
		{
			const int a = corners[k];
			const int b = corners[(k + 1) % n];
			row[k] = static_cast<unsigned short>(a);
			const EdgeKind kind = poly.piece.kinds[k].kind;
			int rule = 0;
			const int dir = portal(tile.verts[static_cast<std::size_t>(a)], tile.verts[static_cast<std::size_t>(b)]);
			// A generated mesh (kenshi-k16.7.306): an edge on the tile's side is a portal, whatever lies near it inside the tile. Its polygons lie on one
			// side of that line, so none of them is its neighbour across it; the partner search found one all the same for a strip under 2 u wide (the
			// far edge of the strip's other triangle runs back along it), and the strip lost its way into the next tile.
			const bool onSide = dir >= 0 && kCell < kShippedTileCell && kind != EdgeKind::Wall;
			if (const int partner = onSide ? -1 : partnerOf(p, a, b, poly.piece.kinds[k], &rule); partner >= 0)
			{
				++stats.partnered;
				++stats.partnerRule[rule];
				row[kMaxCorners + k] = static_cast<unsigned short>(partner);
				continue;
			}
			if (kind == EdgeKind::Wall)
				continue;
			if (dir >= 0)
				row[kMaxCorners + k] = static_cast<unsigned short>(0x8000 | dir);
			else if (kind == EdgeKind::Linked)
				++stats.openLinks;
			else if (kind == EdgeKind::Shared)
			{
				const EdgeTag& tag = poly.piece.kinds[k];
				const native::Edge& edge = meshes[tag.mesh].edges[static_cast<std::size_t>(tag.edge)];
				if (generated && edge.oppositeEdge >= 0)
				{
					// A step link whose far edge lies in another tile (kenshi-k16.7.313): the original's edge matcher links two edges up to 2 u apart
					// and its mesh has no tile lines; here the line can run between the two, each tile holding one end. A tile joins polygons of its
					// own and across a side only by a portal at the same place, so this edge stays what it is in the tile, a border (a wall to a path),
					// and is counted apart from the shared edges that lost their partner inside the tile.
					const native::Edge& far = meshes[tag.mesh].edges[static_cast<std::size_t>(edge.oppositeEdge)];
					const auto& vs = vertices[tag.mesh];
					// the far edge's tile is its face's side of the line: an edge ON the line (a ground face cut at it) belongs to the tile its face lies in
					const native::Face& farFace = meshes[tag.mesh].faces[static_cast<std::size_t>(edge.oppositeFace)];
					double midX = (vs[far.a][0] + vs[far.b][0]) * 0.5, midZ = (vs[far.a][2] + vs[far.b][2]) * 0.5, cenX = 0, cenZ = 0;
					for (std::uint32_t k = farFace.startEdge; k < farFace.startEdge + farFace.numEdges; ++k)
					{
						cenX += vs[meshes[tag.mesh].edges[k].a][0] / farFace.numEdges;
						cenZ += vs[meshes[tag.mesh].edges[k].a][2] / farFace.numEdges;
					}
					if (const double len = std::hypot(cenX - midX, cenZ - midZ); len > 0)
					{
						midX += 1e-3 * (cenX - midX) / len;
						midZ += 1e-3 * (cenZ - midZ) / len;
					}
					const int fx = static_cast<int>(std::floor((midX - c.originX) / c.tileSize));
					const int fz = static_cast<int>(std::floor((midZ - c.originZ) / c.tileSize));
					if (fx != tx || fz != tz)
					{
						if (std::getenv("KNAV_STEP_LOG") != nullptr)
						{
							// dev: one line per step link across a tile line: tile, the two faces' kinds, the heights at the two edges' midpoints, the tile the far edge lies in
							const auto& ms = meshes[tag.mesh];
							const auto& nearFace = ms.faces[static_cast<std::size_t>(poly.srcFace)];
							std::fprintf(stderr, "STEP tile %d,%d far-tile %d,%d near %s far %s dy %.3f near-mid %.2f,%.2f len %.2f\n", tx, tz, fx, fz, nearFace.top ? "top" : "ground",
								farFace.top ? "top" : "ground", (vs[far.a][1] + vs[far.b][1]) * 0.5 - (vs[edge.a][1] + vs[edge.b][1]) * 0.5,
								(vs[edge.a][0] + vs[edge.b][0]) * 0.5, (vs[edge.a][2] + vs[edge.b][2]) * 0.5, std::hypot(vs[edge.a][0] - vs[edge.b][0], vs[edge.a][2] - vs[edge.b][2]));
						}
						++stats.stepsAcrossLine;
						continue;
					}
				}
				++stats.openShared;
				const auto world = [&](int id)
				{
					const QuantVertex& v = tile.verts[static_cast<std::size_t>(id)];
					return std::array<double, 3>{ x0 + v.x * kCell, tile.floor + v.y * kCellY, z0 + v.z * kCell };
				};
				stats.openSharedEdges.push_back({ tx, tz, world(a), world(b), tag.mesh, poly.srcFace, edge.oppositeFace,
					edge.oppositeEdge < 0 ? 0 : nativeOwners.count(edgeKey(tag.mesh, static_cast<std::uint32_t>(edge.oppositeEdge))) ? 2 : 1 });
			}
		}
		areas.push_back(static_cast<unsigned char>(poly.area));
		const bool doorArea = poly.area == Area::DoorOpen || poly.area == Area::DoorClosed;
		flags.push_back(static_cast<unsigned short>(areaFlag(poly.area) | (doorArea ? 0u : poly.srcMesh != 0 ? kInteriorFlag : poly.top ? kTopFlag : 0u)
			| (doorArea || !poly.stairTop ? 0u : kStairTopFlag) | floorFlags(poly.floor)));
		if (poly.area == Area::DoorOpen && poly.door != 0)
			out.doors.push_back({ static_cast<std::uint16_t>(p), poly.door });

		// Detail mesh: the corners (Detour sizes the polygon's tree node from them), the triangles on them.
		detailMeshes.insert(detailMeshes.end(), { static_cast<unsigned int>(detailVerts.size() / 3), static_cast<unsigned int>(n),
			static_cast<unsigned int>(detailTris.size() / 4), static_cast<unsigned int>(poly.piece.triangles.size()) });
		for (const int id : corners)
		{
			const QuantVertex& v = tile.verts[static_cast<std::size_t>(id)];
			detailVerts.insert(detailVerts.end(), { static_cast<float>(x0 + v.x * kCell), static_cast<float>(tile.floor + v.y * kCellY),
				static_cast<float>(z0 + v.z * kCell) });
		}
		for (const auto& triangle : poly.piece.triangles)
		{
			std::array<std::size_t, 3> local{};
			for (int k = 0; k < 3; ++k)
				local[static_cast<std::size_t>(k)] = static_cast<std::size_t>(std::find(corners.begin(), corners.end(), triangle[static_cast<std::size_t>(k)]) - corners.begin());
			unsigned char edgeFlags = 0;
			for (int k = 0; k < 3; ++k)
			{
				const std::size_t a = local[static_cast<std::size_t>(k)];
				const std::size_t b = local[static_cast<std::size_t>((k + 1) % 3)];
				if ((a + 1) % n == b || (b + 1) % n == a)
					edgeFlags |= static_cast<unsigned char>(DT_DETAIL_EDGE_BOUNDARY << (k * 2));
			}
			detailTris.insert(detailTris.end(), { static_cast<unsigned char>(local[0]), static_cast<unsigned char>(local[1]),
				static_cast<unsigned char>(local[2]), edgeFlags });
		}
	}

	// Every shared edge is linked both ways or neither (kenshi-k16.7.393): the partner search runs per edge, so a polygon may name a neighbour whose
	// matching edge named another polygon or none (the far side is then a wall to the clearance search, wallDistance 0 along the edge). A far edge
	// without a neighbour takes the link of the edge that runs longest along it (a 2 u sliver does not take the slot of the 16 u edge beside it),
	// whatever it was in the source: the one-way edge is a neighbour of the original's, and its far side a wall only because the partner search
	// missed it. An edge that finds no free far edge drops its link.
	struct OneWay
	{
		std::size_t poly, edge, far;
		int farEdge;
		double along;
	};
	std::vector<OneWay> oneWays;
	for (std::size_t p = 0; p < polys.size(); ++p)
	{
		const auto& corners = polys[p].piece.corners;
		for (std::size_t k = 0; k < corners.size(); ++k)
		{
			const unsigned short nei = polyData[p * 2 * kMaxCorners + kMaxCorners + k];
			if (nei == kNoNeighbour || (nei & 0x8000) != 0)
				continue;
			const auto& far = polys[nei].piece.corners;
			const unsigned short* back = &polyData[static_cast<std::size_t>(nei) * 2 * kMaxCorners + kMaxCorners];
			if (std::find(back, back + far.size(), static_cast<unsigned short>(p)) != back + far.size())
				continue;
			OneWay best{ p, k, nei, -1, 0.0 };
			for (std::size_t f = 0; f < far.size(); ++f)
				if (back[f] == kNoNeighbour)
					if (const double along = overlap(corners[k], corners[(k + 1) % corners.size()], far[f], far[(f + 1) % far.size()]); along > best.along)
						best = { p, k, nei, static_cast<int>(f), along };
			oneWays.push_back(best);
		}
	}
	std::stable_sort(oneWays.begin(), oneWays.end(), [](const OneWay& a, const OneWay& b) { return a.along > b.along; });
	for (const OneWay& one : oneWays)
	{
		unsigned short& nei = polyData[one.poly * 2 * kMaxCorners + kMaxCorners + one.edge];
		unsigned short* back = &polyData[one.far * 2 * kMaxCorners + kMaxCorners];
		const std::size_t farCount = polys[one.far].piece.corners.size();
		if (std::find(back, back + farCount, static_cast<unsigned short>(one.poly)) != back + farCount)
			continue;
		if (one.farEdge >= 0 && back[one.farEdge] == kNoNeighbour)
		{
			back[one.farEdge] = static_cast<unsigned short>(one.poly);
			++stats.oneWayLinked;
		} else {
			nei = kNoNeighbour;
			++stats.oneWayDropped;
		}
	}

	dtNavMeshCreateParams params{};
	params.verts = verts.data();
	params.vertCount = static_cast<int>(tile.verts.size());
	params.polys = polyData.data();
	params.polyAreas = areas.data();
	params.polyFlags = flags.data();
	params.polyCount = static_cast<int>(polys.size());
	params.nvp = kMaxCorners;
	params.detailMeshes = detailMeshes.data();
	params.detailVerts = detailVerts.data();
	params.detailVertsCount = static_cast<int>(detailVerts.size() / 3);
	params.detailTris = detailTris.data();
	params.detailTriCount = static_cast<int>(detailTris.size() / 4);
	params.tileX = tx;
	params.tileY = tz;
	params.bmin[0] = static_cast<float>(x0);
	params.bmin[1] = static_cast<float>(tile.floor);
	params.bmin[2] = static_cast<float>(z0);
	params.bmax[0] = static_cast<float>(x1);
	params.bmax[1] = static_cast<float>(top + c.agentHeight);
	params.bmax[2] = static_cast<float>(z1);
	params.walkableHeight = c.agentHeight;
	params.walkableRadius = c.agentRadius;
	params.walkableClimb = c.agentClimb;
	params.cs = static_cast<float>(kCell);
	params.ch = static_cast<float>(kCellY);
	params.buildBvTree = true;
	unsigned char* data = nullptr;
	int size = 0;
	if (!dtCreateNavMeshData(&params, &data, &size))
		return std::nullopt;
	out.data.assign(data, data + size);
	dtFree(data);
	return out;
}

} // namespace

NativeDoorKeys nativeDoorKeys(const std::vector<kworld::AreaBuilding>& buildings, double reach, double below)
{
	struct Door
	{
		DoorKey key;
		std::vector<std::array<double, 2>> hull; // xz, counter-clockwise
		double bottom;
		double top;
	};
	std::vector<Door> doors;
	for (const kworld::AreaBuilding& building : buildings)
	{
		for (std::size_t i = 0; building.shapes && i < building.shapes->size(); ++i)
		{
			const kworld::WorldShape& shape = (*building.shapes)[i];
			if (shape.use != kworld::NavUse::Door || shape.door == 0)
				continue;
			std::vector<std::array<double, 2>> points;
			for (std::size_t v = 0; v + 2 < shape.vertices.size(); v += 3)
				points.push_back({ shape.vertices[v], shape.vertices[v + 2] });
			std::sort(points.begin(), points.end());
			points.erase(std::unique(points.begin(), points.end()), points.end());
			// Monotone chain.
			std::vector<std::array<double, 2>> hull(2 * points.size());
			std::size_t k = 0;
			auto turn = [](const auto& o, const auto& a, const auto& b)
			{
				return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]);
			};
			for (std::size_t p = 0; p < points.size(); ++p)
			{
				while (k >= 2 && turn(hull[k - 2], hull[k - 1], points[p]) <= 0.0)
					--k;
				hull[k++] = points[p];
			}
			for (std::size_t p = points.size() - 1, lower = k + 1; p-- > 0;)
			{
				while (k >= lower && turn(hull[k - 2], hull[k - 1], points[p]) <= 0.0)
					--k;
				hull[k++] = points[p];
			}
			hull.resize(k > 1 ? k - 1 : k);
			if (!hull.empty())
				doors.push_back({ shape.door, std::move(hull), shape.min[1], shape.max[1] });
		}
	}
	return [doors = std::move(doors), reach, below](const std::array<double, 3>& centre)
	{
		DoorKey best = 0;
		double bestDistance = reach;
		for (const Door& door : doors)
		{
			if (centre[1] < door.bottom - below || centre[1] > door.top)
				continue;
			// Distance to a convex polygon: 0 inside, else the nearest edge's.
			bool inside = door.hull.size() >= 3;
			double nearest = std::numeric_limits<double>::infinity();
			for (std::size_t i = 0; i < door.hull.size(); ++i)
			{
				const auto& a = door.hull[i];
				const auto& b = door.hull[(i + 1) % door.hull.size()];
				const double ex = b[0] - a[0];
				const double ez = b[1] - a[1];
				if (ex * (centre[2] - a[1]) - ez * (centre[0] - a[0]) < 0.0)
					inside = false;
				const double length2 = ex * ex + ez * ez;
				const double t = length2 > 0.0
					? std::clamp(((centre[0] - a[0]) * ex + (centre[2] - a[1]) * ez) / length2, 0.0, 1.0) : 0.0;
				nearest = std::min(nearest, std::hypot(centre[0] - a[0] - t * ex, centre[2] - a[1] - t * ez));
			}
			const double distance = inside ? 0.0 : nearest;
			if (distance <= bestDistance)
			{
				bestDistance = distance;
				best = door.key;
			}
		}
		return best;
	};
}

std::vector<BakedTile> nativeTiles(const NavConfig& config, const std::vector<native::Mesh>& meshes,
	const std::vector<TileCoord>& coords, const NativeDoorKeys& doorKeys, NativeTileStats* stats, double cell, const WaterFloor& floorAt)
{
	const CellScope scope(cell);
	std::map<TileCoord, std::vector<FaceRef>> buckets;
	for (const TileCoord& coord : coords)
		buckets[coord];
	const double size = config.tileSize;
	double areaIn = 0.0;
	for (std::size_t m = 0; m < meshes.size(); ++m)
	{
		const native::Mesh& mesh = meshes[m];
		for (std::size_t f = 0; f < mesh.faces.size(); ++f)
		{
			const native::Face& face = mesh.faces[f];
			double minX = std::numeric_limits<double>::max(), maxX = std::numeric_limits<double>::lowest();
			double minZ = minX, maxZ = maxX;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& v = mesh.vertices[mesh.edges[face.startEdge + k].a];
				minX = std::min(minX, v[0]);
				maxX = std::max(maxX, v[0]);
				minZ = std::min(minZ, v[2]);
				maxZ = std::max(maxZ, v[2]);
			}
			const int tx0 = static_cast<int>(std::floor((minX - config.originX) / size));
			const int tx1 = static_cast<int>(std::floor((maxX - config.originX) / size));
			const int tz0 = static_cast<int>(std::floor((minZ - config.originZ) / size));
			const int tz1 = static_cast<int>(std::floor((maxZ - config.originZ) / size));
			for (int tz = tz0; tz <= tz1; ++tz)
				for (int tx = tx0; tx <= tx1; ++tx)
					if (const auto it = buckets.find({ tx, tz }); it != buckets.end())
					{
						it->second.push_back({ static_cast<std::uint32_t>(m), static_cast<std::uint32_t>(f) });
						// the face's area inside the tile, on the corners it came with (taken from the tile's corner: no cancellation at world coordinates)
						const double x0 = config.originX + tx * size, z0 = config.originZ + tz * size;
						Outline given;
						for (std::uint32_t k = 0; k < face.numEdges; ++k)
						{
							const auto& v = mesh.vertices[mesh.edges[face.startEdge + k].a];
							given.points.push_back({ v[0] - x0, v[1], v[2] - z0 });
							given.kinds.push_back(EdgeKind::Wall);
						}
						areaIn += std::fabs(outlineArea(clipSide(clipSide(clipSide(clipSide(given, 0, 0.0, true), 0, size, false), 1, 0.0, true), 1, size, false))) / 2.0;
					}
		}
	}

	std::vector<std::vector<std::array<double, 3>>> vertices, own;
	std::size_t offGrid = 0;
	for (const native::Mesh& mesh : meshes)
	{
		vertices.push_back(weldedVertices(mesh, &own.emplace_back(), &offGrid));
	}
	std::pair<std::size_t, double> linkMoved{ 0, 0.0 };
	snapLinks(meshes, vertices, &linkMoved);
	const LinkSplits splits = splitLinkedEdges(meshes, vertices);
	NativeTileStats local;
	local.offGrid = offGrid;
	local.areaIn = areaIn;
	local.linkSnapped = linkMoved.first;
	local.linkSnapReach = linkMoved.second;
	for (const auto& [key, list] : splits)
		local.linkSplits += list.size();
	std::vector<BakedTile> tiles;
	FaceSurfaces surfaces;
	for (const TileCoord& coord : coords)
		if (auto tile = buildTile(config, meshes, vertices, own, splits, buckets[coord], coord.x, coord.z, doorKeys, local, surfaces, floorAt))
			tiles.push_back(std::move(*tile));
	if (stats)
		*stats = local;
	return tiles;
}

} // namespace knav
