// The zone bake's door step (kenshi-ffmi.56, kenshi-ffmi.69): one face per door, cut last, from the door's collision slab.
// Entry: cutSlabDoors (zone_doors.hpp), called by bakeZone (zone_gen.cpp) on the finished zone mesh and the interiors.
// The door code before it (strips, fitted rectangles, door painting) is kept, not built, in cpp/deprecated/knav/door_strips.cpp.
#include "zone_doors.hpp"

#include "knav/ground.hpp"
#include "knav/native.hpp"
#include "kworld/coords.hpp"

#include <clipper2/clipper.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace knav
{

namespace
{
// A zone-side door face (data 4 / 5): its ring, height band and winding sign.
struct DoorRing
{
	std::int32_t data = 4;
	std::uint64_t key = 0;
	std::vector<std::array<double, 3>> ring;
	double lo = 1e30, hi = -1e30, sign = 1.0, mx = 0, mz = 0;
	bool merged = false; // the ring is the hull of several faces' rings (cutUnkeyedDoors)
};

// The convex hull in plan of a point set (counter-clockwise: Andrew's monotone chain), heights kept from the points.
std::vector<std::array<double, 3>> hullXZ(std::vector<std::array<double, 3>> pts)
{
	std::sort(pts.begin(), pts.end(), [](const auto& a, const auto& b) { return a[0] != b[0] ? a[0] < b[0] : a[2] < b[2]; });
	const auto cross = [](const auto& o, const auto& a, const auto& b) { return (a[0] - o[0]) * (b[2] - o[2]) - (a[2] - o[2]) * (b[0] - o[0]); };
	std::vector<std::array<double, 3>> hull(2 * pts.size());
	std::size_t k = 0;
	for (std::size_t i = 0; i < pts.size(); ++i)
	{
		while (k >= 2 && cross(hull[k - 2], hull[k - 1], pts[i]) <= 0)
			--k;
		hull[k++] = pts[i];
	}
	for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i)
	{
		while (k >= t && cross(hull[k - 2], hull[k - 1], pts[i - 1]) <= 0)
			--k;
		hull[k++] = pts[i - 1];
	}
	hull.resize(k > 1 ? k - 1 : k);
	return hull;
}

std::array<double, 3> faceCentre(const native::Mesh& mesh, const native::Face& face)
{
	std::array<double, 3> c{};
	for (std::uint32_t k = 0; k < face.numEdges; ++k)
		for (int i = 0; i < 3; ++i)
			c[i] += mesh.vertices[mesh.edges[face.startEdge + k].a][i] / face.numEdges;
	return c;
}

bool centreInside(const DoorRing& d, double cx, double cz)
{
	for (std::size_t k = 0; k < d.ring.size(); ++k)
	{
		const auto& a = d.ring[k];
		const auto& b = d.ring[(k + 1) % d.ring.size()];
		if (d.sign * ((b[0] - a[0]) * (cz - a[2]) - (b[2] - a[2]) * (cx - a[0])) < -1e-3)
			return false;
	}
	return true;
}

// Cuts the door's own strip out of every floor face its ring crosses (in the door's height band) and keys the strip; the rest of the face stays as
// hole-free pieces. A cut that would leave a slot hole splits the face across the strip first; one that still leaves a hole is left alone. Runs BEFORE weldMesh, so the weld shares the new vertices, splits the
// T-junctions and links the pieces; pieces keep the source face's winding, and an edge lying on one of its edges keeps that edge's flags and linked
// bit. Heights come from the face's plane. Returns strips keyed (kenshi-k16.7.218).
std::size_t cutDoorStrip(native::Mesh& world, const DoorRing& d, double widen = 0.3, bool hairs = false, double band = 2.0)
{
	using namespace Clipper2Lib;
	constexpr double S = 1024.0;
	const auto toPath = [&](const std::vector<std::array<double, 3>>& pts)
	{
		Path64 path;
		for (const auto& v : pts)
			path.push_back(Point64(std::llround(v[0] * S), std::llround(v[2] * S)));
		if (Clipper2Lib::Area(path) < 0)
			std::reverse(path.begin(), path.end());
		return path;
	};
	// a door ring can be a sliver (0.2 u wide, ~0.005 u2): widen it by 0.3 u so the cut has an area
	const Paths64 clip = widen > 0 ? InflatePaths({ toPath(d.ring) }, widen * S, JoinType::Miter, EndType::Polygon) : Paths64{ toPath(d.ring) };
	const Rect64 clipBox = GetBounds(clip);
	std::size_t keyed = 0;
	const std::size_t count = world.faces.size();
	// the points the cut makes, by lattice point: (height, vertex). One vertex for every piece that has the point, of this face or the next
	std::map<std::pair<long long, long long>, std::vector<std::pair<double, std::uint32_t>>> cutPoints;
	for (std::size_t f = 0; f < count; ++f)
	{
		const native::Face face = world.faces[f];
		if (face.data == 4 || face.data == 5 || face.numEdges < 3)
			continue;
		std::vector<std::array<double, 3>> pts;
		double ylo = 1e30, yhi = -1e30, twice = 0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			pts.push_back(world.vertices[world.edges[face.startEdge + k].a]);
			ylo = std::min(ylo, pts.back()[1]);
			yhi = std::max(yhi, pts.back()[1]);
		}
		if (yhi < d.lo - band || ylo > d.hi + band)
			continue;
		const Paths64 subject{ toPath(pts) };
		const Rect64 faceBox = GetBounds(subject);
		if (faceBox.right < clipBox.left || faceBox.left > clipBox.right || faceBox.bottom < clipBox.top || faceBox.top > clipBox.bottom)
			continue; // xz boxes apart: no overlap, skip the clipper call
		for (std::size_t k = 0; k < pts.size(); ++k)
			twice += pts[k][0] * pts[(k + 1) % pts.size()][2] - pts[(k + 1) % pts.size()][0] * pts[k][2];
		const Paths64 strip = Intersect(subject, clip, FillRule::NonZero);
		if (strip.empty())
			continue;
		// A face whose edge lies within a hair of the widened strip's edge (a ground face 0.28 u beside the door's painted top, the clip's 0.3 u
		// widening ending 0.02 u inside it) would leave a zero-width keyed sliver that holds the face's link to the door; the weld drops the sliver as
		// thin and the floor loses its link to the strip (Small Shack doors 55,31/9 and 52,31/231, kenshi-k16.7.472). Such a face stays as it is.
		bool thick = false;
		double overlap = 0, longest = 0;
		for (const Path64& piece : strip)
		{
			overlap += std::fabs(Clipper2Lib::Area(piece));
			double perimeter = 0;
			for (std::size_t k = 0; k < piece.size(); ++k)
				perimeter += std::hypot(static_cast<double>(piece[(k + 1) % piece.size()].x - piece[k].x), static_cast<double>(piece[(k + 1) % piece.size()].y - piece[k].y));
			longest = std::max(longest, perimeter);
			thick = thick || (perimeter > 0 && 2.0 * std::fabs(Clipper2Lib::Area(piece)) / perimeter > 0.1 * S);
		}
		// A hair-wide overlap stays uncut only on a face that is mostly outside the clip; a sliver face the clip covers a quarter of or more is cut
		// and keyed: left whole it bridged the interior's doorway edge to the ground past the shut door (zones 40,50 / 15,19 / 2,46 at recipe 142,
		// kenshi-k16.7.487).
		// A hair that only pokes a corner into the clip (perimeter under 2 u) is cut as well: the keyed sliver is what parts its neighbours.
		if (!thick && (overlap > 0.25 * std::fabs(twice) / 2 * S * S || longest < 2.0 * S))
			thick = true;
		// `hairs` (cutDoorRect): a hair is cut too; there the strips all go into one face, so no keyed sliver is left
		if (!thick && !hairs)
			continue;
		Paths64 rest = Difference(subject, clip, FillRule::NonZero);
		const auto hasHole = [](const Paths64& pieces)
		{
			for (const Path64& piece : pieces)
				if (Clipper2Lib::Area(piece) < 0)
					return true;
			return false;
		};
		if (hasHole(rest))
		{
			// The strip lies inside the face (a long gate slab between two post holes): the rest has a slot for a hole. Split the face in two across the
			// strip's middle, so each half's slot is a notch open to the cut line, and cut each half alone; the strip stays one piece (kenshi-k16.7.467).
			const bool alongX = clipBox.right - clipBox.left >= clipBox.bottom - clipBox.top;
			const std::int64_t mid = alongX ? (clipBox.left + clipBox.right) / 2 : (clipBox.top + clipBox.bottom) / 2;
			const std::int64_t far = 1LL << 40;
			Paths64 halves;
			for (const bool upper : { false, true })
			{
				const std::int64_t lo = upper ? mid : -far, hi = upper ? far : mid;
				halves.push_back(alongX ? Path64{ Point64(lo, -far), Point64(hi, -far), Point64(hi, far), Point64(lo, far) }
					: Path64{ Point64(-far, lo), Point64(far, lo), Point64(far, hi), Point64(-far, hi) });
			}
			rest.clear();
			for (const Path64& half : halves)
				for (const Path64& piece : Difference(Intersect(subject, { half }, FillRule::NonZero), clip, FillRule::NonZero))
					rest.push_back(piece);
			if (hasHole(rest))
				continue;
		}
		// the face's plane: y = y0 + gx * (x - x0) + gz * (z - z0) from the corner triple with the largest area
		const auto& p0 = pts[0];
		double gx = 0, gz = 0, best = 0;
		for (std::size_t i = 1; i + 1 < pts.size(); ++i)
		{
			const double ax = pts[i][0] - p0[0], az = pts[i][2] - p0[2], bx = pts[i + 1][0] - p0[0], bz = pts[i + 1][2] - p0[2];
			const double det = ax * bz - az * bx;
			if (std::fabs(det) > best)
			{
				best = std::fabs(det);
				gx = ((pts[i][1] - p0[1]) * bz - (pts[i + 1][1] - p0[1]) * az) / det;
				gz = ((pts[i + 1][1] - p0[1]) * ax - (pts[i][1] - p0[1]) * bx) / det;
			}
		}
		// The door's band is tested on the strip itself, at the heights the cut gives its corners (a source corner's own, else the plane's), not on the
		// whole face: a sloped ground face whose far corner reaches the band keyed a strip at the plane's height far below it (Crab Town 62,43/20,
		// kenshi-k16.7.534).
		{
			double sylo = 1e30, syhi = -1e30;
			for (const Path64& piece : strip)
				for (const Point64& q : piece)
				{
					const double x = q.x / S, z = q.y / S;
					double y = p0[1] + gx * (x - p0[0]) + gz * (z - p0[2]);
					for (const auto& c : pts)
						if (std::hypot(x - c[0], z - c[2]) < 2.0 / S)
							y = c[1];
					sylo = std::min(sylo, y);
					syhi = std::max(syhi, y);
				}
			if (syhi < d.lo - band || sylo > d.hi + band)
				continue;
		}
		const std::vector<native::Edge> source(world.edges.begin() + face.startEdge, world.edges.begin() + face.startEdge + face.numEdges);
		const std::vector<std::array<double, 3>> sourceCorners = pts;
		// the source edge a piece edge lies on (both ends within 2 / S of the segment), if any
		const auto onSource = [&](const std::array<double, 3>& p, const std::array<double, 3>& q) -> int
		{
			const auto near = [&](const std::array<double, 3>& r, const std::array<double, 3>& a, const std::array<double, 3>& b)
			{
				const double ex = b[0] - a[0], ez = b[2] - a[2], len2 = ex * ex + ez * ez;
				const double t = len2 > 0 ? std::clamp(((r[0] - a[0]) * ex + (r[2] - a[2]) * ez) / len2, 0.0, 1.0) : 0.0;
				return std::hypot(r[0] - (a[0] + t * ex), r[2] - (a[2] + t * ez)) < 3.0 / S;
			};
			for (std::size_t k = 0; k < sourceCorners.size(); ++k)
			{
				const auto& a = sourceCorners[k];
				const auto& b = sourceCorners[(k + 1) % sourceCorners.size()];
				if (near(p, a, b) && near(q, a, b))
					return static_cast<int>(k);
			}
			return -1;
		};
		std::vector<char> relinked(source.size(), 0);
		const std::size_t firstNew = world.edges.size();
		bool first = true;
		const auto emit = [&](Path64 path, std::int32_t data, std::uint64_t key)
		{
			// `hairs` (cutDoorRect): a zero-width spike goes first. A face's edge lying on the rectangle's end to within the lattice leaves a hair of
			// the face along it; its two base points are one source corner, and with them joined the spike's tip made the piece a triangle over the
			// door (46,16, door 3: a 9 u2 piece of ramp top left inside the rectangle, the face's outer side a wall, 28 routes lost).
			for (std::size_t i = 0; hairs && path.size() > 3 && i < path.size();)
			{
				const Point64& before = path[(i + path.size() - 1) % path.size()];
				const Point64& after = path[(i + 1) % path.size()];
				// two points within the lattice of each other are one first (a spike's tip can come out as two: 18,52 door 3)
				if (std::llabs(before.x - path[i].x) <= 2 && std::llabs(before.y - path[i].y) <= 2)
				{
					path.erase(path.begin() + static_cast<std::ptrdiff_t>(i));
					i = 0;
					continue;
				}
				if (std::llabs(before.x - after.x) > 2 || std::llabs(before.y - after.y) > 2) { ++i; continue; }
				const std::size_t next = (i + 1) % path.size();
				path.erase(path.begin() + static_cast<std::ptrdiff_t>(std::max(i, next)));
				path.erase(path.begin() + static_cast<std::ptrdiff_t>(std::min(i, next)));
				i = 0;
			}
			// A spike with a wider tip: the outline comes back to a point it has been at, and the loop between the two visits is a hair (twice its
			// area over its perimeter under 0.05 u). The loop goes and the point stays once. Left in, the corner list below took the second visit
			// for a repeat and dropped it, and the tip made the piece a triangle over the door (18,35/25: the rectangle's end 0.004 u off the
			// interior's wall over 0.97 u, an 8 u2 fold between the door's face and the interior; kenshi-ffmi.72).
			for (bool again = hairs; again && path.size() > 3;)
			{
				again = false;
				const std::size_t n = path.size();
				const auto thin = [&](std::size_t from, std::size_t count)
				{
					double area2 = 0, perimeter = 0;
					for (std::size_t k = 0; k < count; ++k)
					{
						const Point64& a = path[(from + k) % n];
						const Point64& b = path[(from + (k + 1) % count) % n];
						area2 += static_cast<double>(a.x) * static_cast<double>(b.y) - static_cast<double>(b.x) * static_cast<double>(a.y);
						perimeter += std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
					}
					return perimeter <= 0 || std::fabs(area2) / perimeter < 0.05 * S;
				};
				for (std::size_t i = 0; i + 2 < n && !again; ++i)
					for (std::size_t j = i + 2; j < n && !again; ++j)
					{
						if ((i == 0 && j == n - 1) || std::llabs(path[i].x - path[j].x) > 2 || std::llabs(path[i].y - path[j].y) > 2)
							continue;
						if (thin(i, j - i))
						{
							path.erase(path.begin() + static_cast<std::ptrdiff_t>(i) + 1, path.begin() + static_cast<std::ptrdiff_t>(j) + 1);
							again = true;
						}
						else if (thin(j, n - (j - i)))
						{
							path = Path64(path.begin() + static_cast<std::ptrdiff_t>(i), path.begin() + static_cast<std::ptrdiff_t>(j));
							again = true;
						}
					}
			}
			if (path.size() < 3)
				return;
			if (twice < 0)
				std::reverse(path.begin(), path.end()); // the face's own winding (clipper's is positive)
			// A corner of the source face keeps its own vertex (the lattice is the cut's, not the mesh's: a corner written back from it sat up to
			// 1 / 2S off its neighbours' and waited for a weld, kenshi-k16.7.291); a point the cut made is one vertex wherever it comes up again.
			std::vector<std::uint32_t> ids;
			for (const Point64& q : path)
			{
				const double x = q.x / S, z = q.y / S;
				std::uint32_t id = UINT32_MAX;
				for (std::size_t k = 0; k < sourceCorners.size() && id == UINT32_MAX; ++k)
					if (std::hypot(x - sourceCorners[k][0], z - sourceCorners[k][2]) < 2.0 / S)
						id = source[k].a;
				if (id == UINT32_MAX)
				{
					double y = p0[1] + gx * (x - p0[0]) + gz * (z - p0[2]);
					// the same crossing can come out one lattice step apart from the two booleans (the strip and the rest): one point
					for (long long dx = -1; dx <= 1 && id == UINT32_MAX; ++dx)
						for (long long dz = -1; dz <= 1 && id == UINT32_MAX; ++dz)
						{
							const auto known = cutPoints.find({ q.x + dx, q.y + dz });
							if (known == cutPoints.end())
								continue;
							for (const auto& [height, vertex] : known->second)
								if (std::fabs(height - y) < 1e-3)
									id = vertex;
						}
					if (id == UINT32_MAX)
					{
						id = static_cast<std::uint32_t>(world.vertices.size());
						world.vertices.push_back({ x, y, z });
						cutPoints[{ q.x, q.y }].push_back({ y, id });
					}
				}
				if (ids.empty() || (ids.back() != id && ids.front() != id))
					ids.push_back(id);
			}
			if (ids.size() < 3)
				return;
			native::Face made = face;
			made.startEdge = static_cast<std::uint32_t>(world.edges.size());
			made.numEdges = static_cast<std::uint16_t>(ids.size());
			made.data = data;
			made.door = key;
			std::vector<std::array<double, 3>> corners;
			for (const std::uint32_t id : ids)
				corners.push_back(world.vertices[id]);
			for (std::size_t k = 0; k < ids.size(); ++k)
			{
				native::Edge edge;
				edge.a = ids[k];
				edge.b = ids[(k + 1) % ids.size()];
				if (const int sk = onSource(corners[k], corners[(k + 1) % ids.size()]); sk >= 0)
				{
					const auto at = static_cast<std::size_t>(sk);
					edge.flags = source[at].flags;
					edge.linked = source[at].linked;
					// the whole source edge survives: it takes over the neighbour's link
					const auto& c0 = sourceCorners[at];
					const auto& c1 = sourceCorners[(at + 1) % sourceCorners.size()];
					if (source[at].oppositeEdge >= 0 && relinked[at] == 0 && std::hypot(corners[k][0] - c0[0], corners[k][2] - c0[2]) < 2.0 / S
						&& std::hypot(corners[(k + 1) % ids.size()][0] - c1[0], corners[(k + 1) % ids.size()][2] - c1[2]) < 2.0 / S)
					{
						relinked[at] = 1;
						edge.oppositeEdge = source[at].oppositeEdge;
						edge.oppositeFace = source[at].oppositeFace;
						native::Edge& neighbour = world.edges[static_cast<std::size_t>(source[at].oppositeEdge)];
						neighbour.oppositeEdge = static_cast<std::int32_t>(world.edges.size());
						neighbour.oppositeFace = first ? static_cast<std::int32_t>(f) : static_cast<std::int32_t>(world.faces.size());
					}
				}
				world.edges.push_back(edge);
			}
			if (first) { world.faces[f] = made; first = false; }
			else world.faces.push_back(made);
		};
		for (const Path64& path : strip)
			emit(path, d.data, d.key);
		for (const Path64& path : rest)
			emit(path, face.data, face.door);
		if (first)
			continue;	// no piece came out with an area: the face stays as it was
		// a neighbour whose edge met only part of a source edge now has an open edge there (the weld splits and links it)
		for (std::size_t k = 0; k < source.size(); ++k)
			if (source[k].oppositeEdge >= 0 && relinked[k] == 0)
			{
				// A source edge the cut broke into several (a door strip across a long top edge: the whole top has no terrain line cutting it first) is
				// no longer one edge for the neighbour's, which the lattice cannot pair with its parts. The longest part of it takes the link, so the
				// seam stays walkable (10,41 stair 520a4b reach, kenshi-k16.7.345).
				std::size_t longest = world.edges.size();
				double reach = 0;
				for (std::size_t e = firstNew; e < world.edges.size(); ++e)
				{
					const native::Edge& piece = world.edges[e];
					if (piece.oppositeEdge >= 0 || piece.linked || onSource(world.vertices[piece.a], world.vertices[piece.b]) != static_cast<int>(k))
						continue;
					const double len = std::hypot(world.vertices[piece.a][0] - world.vertices[piece.b][0], world.vertices[piece.a][2] - world.vertices[piece.b][2]);
					if (len > reach)
					{
						reach = len;
						longest = e;
					}
				}
				if (longest < world.edges.size())
				{
					native::Edge& neighbour = world.edges[static_cast<std::size_t>(source[k].oppositeEdge)];
					world.edges[longest].oppositeEdge = source[k].oppositeEdge;
					world.edges[longest].oppositeFace = source[k].oppositeFace;
					neighbour.oppositeEdge = static_cast<std::int32_t>(longest);
					for (std::size_t g = f; g < world.faces.size(); ++g)
						if (g == f || g >= count)
							if (longest >= world.faces[g].startEdge && longest < world.faces[g].startEdge + world.faces[g].numEdges)
								neighbour.oppositeFace = static_cast<std::int32_t>(g);
					continue;
				}
				native::Edge& neighbour = world.edges[static_cast<std::size_t>(source[k].oppositeEdge)];
				neighbour.oppositeEdge = -1;
				neighbour.oppositeFace = -1;
			}
		// the face's old edges belong to no face now; a neighbour that was linked to one points at its new edge, so the old edge must not point back (an
		// opposite that is not mutual, kenshi-k16.7.228)
		for (std::uint32_t k = face.startEdge; k < face.startEdge + face.numEdges; ++k)
		{
			world.edges[k].oppositeEdge = -1;
			world.edges[k].oppositeFace = -1;
		}
		++keyed;
	}
	return keyed;
}

// KSIM_NAV_DOOR_LOG (a log, no effect on the mesh): 1 prints each door on stderr, 2 its corners and its face's edges too.
int doorLog()
{
	static const int level = std::getenv("KSIM_NAV_DOOR_LOG") ? std::atoi(std::getenv("KSIM_NAV_DOOR_LOG")) : 0;
	return level;
}

// The smallest rectangle in plan around a point set (one side along an edge of the set's hull), drawn out by `pad` on every side and put on the cut's
// 1 / 1024 u lattice; counter-clockwise, every corner at height y. Empty: the points are one point.
std::vector<std::array<double, 3>> rectXZ(std::vector<std::array<double, 3>> pts, double pad, double y)
{
	const std::vector<std::array<double, 3>> hull = hullXZ(std::move(pts));
	std::vector<std::array<double, 3>> out;
	double best = 1e300;
	for (std::size_t k = 0; k < hull.size(); ++k)
	{
		const auto& a = hull[k];
		const auto& b = hull[(k + 1) % hull.size()];
		const double len = std::hypot(b[0] - a[0], b[2] - a[2]);
		if (len < 1e-6)
			continue;
		const double ux = (b[0] - a[0]) / len, uz = (b[2] - a[2]) / len;
		double s0 = 1e300, s1 = -1e300, t0 = 1e300, t1 = -1e300;
		for (const auto& p : hull)
		{
			const double s = p[0] * ux + p[2] * uz, t = -p[0] * uz + p[2] * ux;
			s0 = std::min(s0, s);
			s1 = std::max(s1, s);
			t0 = std::min(t0, t);
			t1 = std::max(t1, t);
		}
		if ((s1 - s0) * (t1 - t0) >= best)
			continue;
		best = (s1 - s0) * (t1 - t0);
		out.clear();
		for (const auto& [s, t] : { std::pair{ s0 - pad, t0 - pad }, std::pair{ s1 + pad, t0 - pad }, std::pair{ s1 + pad, t1 + pad }, std::pair{ s0 - pad, t1 + pad } })
			out.push_back({ std::round((s * ux - t * uz) * 1024.0) / 1024.0, y, std::round((s * uz + t * ux) * 1024.0) / 1024.0 });
	}
	return out;
}

// The point of triangle a b c nearest p (3D).
std::array<double, 3> nearestOnTriangle(const std::array<double, 3>& p, const std::array<double, 3>& a, const std::array<double, 3>& b, const std::array<double, 3>& c)
{
	const auto sub = [](const std::array<double, 3>& u, const std::array<double, 3>& v) { return std::array<double, 3>{ u[0] - v[0], u[1] - v[1], u[2] - v[2] }; };
	const auto dot = [](const std::array<double, 3>& u, const std::array<double, 3>& v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
	const auto at = [&](double v, double w) { return std::array<double, 3>{ a[0] + (b[0] - a[0]) * v + (c[0] - a[0]) * w, a[1] + (b[1] - a[1]) * v + (c[1] - a[1]) * w, a[2] + (b[2] - a[2]) * v + (c[2] - a[2]) * w }; };
	const auto ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
	const double d1 = dot(ab, ap), d2 = dot(ac, ap);
	if (d1 <= 0 && d2 <= 0)
		return a;
	const auto bp = sub(p, b);
	const double d3 = dot(ab, bp), d4 = dot(ac, bp);
	if (d3 >= 0 && d4 <= d3)
		return b;
	if (const double vc = d1 * d4 - d3 * d2; vc <= 0 && d1 >= 0 && d3 <= 0)
		return at(d1 - d3 != 0 ? d1 / (d1 - d3) : 0.0, 0);
	const auto cp = sub(p, c);
	const double d5 = dot(ab, cp), d6 = dot(ac, cp);
	if (d6 >= 0 && d5 <= d6)
		return c;
	if (const double vb = d5 * d2 - d1 * d6; vb <= 0 && d2 >= 0 && d6 <= 0)
		return at(0, d2 - d6 != 0 ? d2 / (d2 - d6) : 0.0);
	const double va = d3 * d6 - d5 * d4, vb = d5 * d2 - d1 * d6, vc = d1 * d4 - d3 * d2;
	if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0)
	{
		const double w = (d4 - d3) + (d5 - d6) != 0 ? (d4 - d3) / ((d4 - d3) + (d5 - d6)) : 0.0;
		return at(1 - w, w);
	}
	const double sum = va + vb + vc;
	return sum != 0 ? at(vb / sum, vc / sum) : a;
}

// The door's four corners from its own collision slab (`shapes`: the door's collision shapes, world frame; user 2026-12-07: "a point search from
// the 4 bottom corners: Just pick the closest point over a 3d distance", "The original game collision is lowered by 5u, then the cut points are
// entirely within its volume"). The slab's foot is the smallest rectangle in plan round the lower half of its vertices (a box's four bottom corners;
// a slab leaning with its building has its top beside its foot in plan), each corner at the height of the slab's vertex there. The volume is the
// slab's hull with its bottom moved down (how far: below). A corner goes to the point nearest it, in 3D, on what the faces of `meshes` have
// inside the volume. Empty when no face reaches into the volume or the four points are not a convex ring in plan.
struct SlabDoor
{
	std::vector<std::array<double, 3>> ring;	// the door's four corners; empty: no door
	std::vector<std::array<double, 3>> region;	// the hull in plan of everything the meshes have inside the volume
	double lo = 1e30, hi = -1e30;	// the heights of that
	double drop = 0;	// how far the slab's bottom was moved down
	int sidesCrossed = 0;	// how many of its two long sides a face crosses within that
};
SlabDoor slabRing(const std::vector<kworld::WorldShape>& shapes, std::initializer_list<const native::Mesh*> meshes)
{
	SlabDoor door;
	std::vector<std::array<float, 4>> volume = kworld::interiorMaskHull(shapes);
	if (volume.empty())
		return door;
	double ymin = 1e30, ymax = -1e30;
	for (const kworld::WorldShape& shape : shapes)
		for (std::size_t v = 0; v + 2 < shape.vertices.size(); v += 3)
		{
			ymin = std::min(ymin, static_cast<double>(shape.vertices[v + 1]));
			ymax = std::max(ymax, static_cast<double>(shape.vertices[v + 1]));
		}
	std::vector<std::array<double, 3>> low;
	for (const kworld::WorldShape& shape : shapes)
		for (std::size_t v = 0; v + 2 < shape.vertices.size(); v += 3)
			if (shape.vertices[v + 1] <= (ymin + ymax) / 2)
				low.push_back({ shape.vertices[v], shape.vertices[v + 1], shape.vertices[v + 2] });
	std::vector<std::array<double, 3>> corner = rectXZ(low, 0.0, ymin);
	if (corner.size() != 4)
		return door;
	for (auto& c : corner)
	{
		double best = 1e300;
		for (const auto& p : low)
			if (const double d = std::hypot(p[0] - c[0], p[2] - c[2]); d < best)
			{
				best = d;
				c[1] = p[1];
			}
	}
	{
		// How far down the volume goes (user 2026-12-07: "The 5u thing needs to be adjusted to be more dynamic. Extend it down until there are faces
		// that cross the two outer long edges"): the slab's bottom is moved down by the least drop at which a face crosses (the face, not only an edge of it: an outpost's floor was one face along the whole side, 42,22/3) each of its two long
		// sides inside the volume, at most kDeepest; a side no face crosses within that does not count, and with neither crossed the drop is the
		// exe's 5 u (kenshi-rwh.401). The top and the sides stay.
		// A side is crossed at both its ends: the least drop is taken for each end quarter of it, and the deeper of the two counts (a gate 53.6 u
		// long on a slope, 14,41/14: the mesh was 0.18 u under one end and the volume ended over it at the other, so two corners slid 50 u along
		// the slab to the first end and the face was 4.5 u long). An end no face crosses within kDeepest does not count; with neither end crossed
		// the side's least drop anywhere along it does.
		constexpr double kDeepest = 10.0;
		const bool longFirst = std::hypot(corner[1][0] - corner[0][0], corner[1][2] - corner[0][2]) >= std::hypot(corner[2][0] - corner[1][0], corner[2][2] - corner[1][2]);
		const auto& a0 = corner[longFirst ? 0 : 1];
		const auto& a1 = corner[longFirst ? 1 : 2];
		const double len = std::hypot(a1[0] - a0[0], a1[2] - a0[2]);
		const double vx = -(a1[2] - a0[2]) / len, vz = (a1[0] - a0[0]) / len; // across the long sides
		std::array<std::size_t, 2> sides{ volume.size(), volume.size() };
		double most = -1e30, least = 1e30;
		for (std::size_t i = 0; i < volume.size(); ++i)
		{
			if (std::fabs(volume[i][1]) > 0.5f)
				continue;
			const double facing = volume[i][0] * vx + volume[i][2] * vz;
			if (facing > most) { most = facing; sides[0] = i; }
			if (facing < least) { least = facing; sides[1] = i; }
		}
		const auto off = [&](std::size_t i, const std::array<double, 3>& q) { return volume[i][0] * q[0] + volume[i][1] * q[1] + volume[i][2] * q[2] - volume[i][3]; };
		// the drop that takes q into the volume; 1e300 when q is outside a plane other than `skip` and the bottom's
		const auto dropFor = [&](const std::array<double, 3>& q, std::size_t skip)
		{
			double need = 0;
			for (std::size_t i = 0; i < volume.size(); ++i)
				if (volume[i][1] < -0.5f)
					need = std::max(need, off(i, q) / -volume[i][1]);
				else if (i != skip && off(i, q) > 0.01)
					return 1e300;
			return need;
		};
		std::array<double, 2> least2{ 1e300, 1e300 };
		std::array<std::array<double, 2>, 2> leastEnd{ { { 1e300, 1e300 }, { 1e300, 1e300 } } };
		for (const native::Mesh* mesh : meshes)
		{
			if (mesh == nullptr)
				continue;
			for (const native::Face& face : mesh->faces)
			{
				if (face.numEdges < 3)
					continue;
				std::vector<std::array<double, 3>> pts;
				double ylo = 1e30, yhi = -1e30;
				for (std::uint32_t k = 0; k < face.numEdges; ++k)
				{
					const auto& p = mesh->vertices[mesh->edges[face.startEdge + k].a];
					pts.push_back({ p[0], p[1], p[2] });
					ylo = std::min(ylo, static_cast<double>(p[1]));
					yhi = std::max(yhi, static_cast<double>(p[1]));
				}
				if (yhi < ymin - kDeepest - 1.0 || ylo > ymax)
					continue;
				for (std::size_t side = 0; side < 2; ++side)
				{
					if (sides[side] == volume.size())
						continue;
					// where the face's outline goes through the side's plane, in order along the side: the face crosses the side between the
					// first and second point, the third and fourth
					std::vector<std::pair<double, std::array<double, 3>>> through;
					for (std::size_t k = 0; k < pts.size(); ++k)
					{
						const auto& a = pts[k];
						const auto& b = pts[(k + 1) % pts.size()];
						const double da = off(sides[side], a), db = off(sides[side], b);
						if (!((da > 1e-3 && db < -1e-3) || (da < -1e-3 && db > 1e-3)))
							continue;
						const double f = da / (da - db);
						const std::array<double, 3> q{ a[0] + f * (b[0] - a[0]), a[1] + f * (b[1] - a[1]), a[2] + f * (b[2] - a[2]) };
						through.push_back({ ((q[0] - a0[0]) * (a1[0] - a0[0]) + (q[2] - a0[2]) * (a1[2] - a0[2])) / (len * len), q });
					}
					std::sort(through.begin(), through.end());
					for (std::size_t k = 0; k + 1 < through.size(); k += 2)
					{
						// the part of that stretch inside the volume's other planes (the bottom's aside)
						const auto& [ta, qa] = through[k];
						const auto& [tb, qb] = through[k + 1];
						double from = 0, to = 1;
						for (std::size_t i = 0; i < volume.size() && from <= to; ++i)
						{
							if (volume[i][1] < -0.5f || i == sides[side])
								continue;
							const double da = off(i, qa) - 0.01, db = off(i, qb) - 0.01;
							if (da > 0 && db > 0)
								from = 2;
							else if (da > 0)
								from = std::max(from, da / (da - db));
							else if (db > 0)
								to = std::min(to, da / (da - db));
						}
						if (from > to)
							continue;
						const auto at = [&](double f) { return std::array<double, 3>{ qa[0] + f * (qb[0] - qa[0]), qa[1] + f * (qb[1] - qa[1]), qa[2] + f * (qb[2] - qa[2]) }; };
						const auto along = [&](double f) { return ta + f * (tb - ta); };
						least2[side] = std::min({ least2[side], dropFor(at(from), sides[side]), dropFor(at(to), sides[side]) });
						// the stretch's parts in the side's two end quarters
						for (std::size_t end = 0; end < 2 && tb > ta; ++end)
						{
							const double f0 = std::max(from, end == 0 ? from : (0.75 - ta) / (tb - ta)), f1 = std::min(to, end == 0 ? (0.25 - ta) / (tb - ta) : to);
							if (f0 <= f1 && (end == 0 ? along(f0) < 0.25 : along(f1) > 0.75))
								leastEnd[side][end] = std::min({ leastEnd[side][end], dropFor(at(f0), sides[side]), dropFor(at(f1), sides[side]) });
						}
					}
				}
			}
		}
		double drop = -1;
		for (std::size_t side = 0; side < 2; ++side)
		{
			const bool ends = leastEnd[side][0] <= kDeepest || leastEnd[side][1] <= kDeepest;
			for (const double one : { ends ? leastEnd[side][0] : least2[side], ends ? leastEnd[side][1] : least2[side] })
				if (one <= kDeepest)
					drop = std::max(drop, one);
		}
		door.drop = drop < 0 ? 5.0 : drop + 0.01;
		door.sidesCrossed = (least2[0] <= kDeepest) + (least2[1] <= kDeepest);
		for (std::array<float, 4>& plane : volume)
			if (plane[1] < -0.5f)
				plane[3] -= static_cast<float>(door.drop) * plane[1];
	}
	// The door's direction is its two longest sides; a corner stays on its long side when it can (user 2026-12-07: "We prefer points that are as
	// close as possible to the long segments"): the distance across the long sides counts `across` times the distance along them and in height, so
	// a corner over nothing slides along its side to the mesh before it leaves the side.
	constexpr double across = 100.0;
	const bool firstLong = std::hypot(corner[1][0] - corner[0][0], corner[1][2] - corner[0][2]) >= std::hypot(corner[2][0] - corner[1][0], corner[2][2] - corner[1][2]);
	const auto& from = corner[firstLong ? 0 : 1];
	const auto& to = corner[firstLong ? 1 : 2];
	const double ux = (to[0] - from[0]) / std::hypot(to[0] - from[0], to[2] - from[2]), uz = (to[2] - from[2]) / std::hypot(to[0] - from[0], to[2] - from[2]);
	// a point in the door's frame: along its long sides, height, across them (weighted); and back
	const auto toFrame = [&](const std::array<double, 3>& p) { return std::array<double, 3>{ p[0] * ux + p[2] * uz, p[1], (-p[0] * uz + p[2] * ux) * across }; };
	const auto fromFrame = [&](const std::array<double, 3>& q) { return std::array<double, 3>{ q[0] * ux - q[2] / across * uz, q[1], q[0] * uz + q[2] / across * ux }; };
	std::array<std::array<double, 3>, 4> nearest{};
	std::array<double, 4> dist{ 1e300, 1e300, 1e300, 1e300 };
	for (const native::Mesh* mesh : meshes)
	{
		if (mesh == nullptr)
			continue;
		for (const native::Face& face : mesh->faces)
		{
			if (face.numEdges < 3)
				continue;
			std::vector<std::array<double, 3>> poly;
			double ylo = 1e30, yhi = -1e30;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				const auto& p = mesh->vertices[mesh->edges[face.startEdge + k].a];
				poly.push_back({ p[0], p[1], p[2] });
				ylo = std::min(ylo, static_cast<double>(p[1]));
				yhi = std::max(yhi, static_cast<double>(p[1]));
			}
			if (yhi < ymin - door.drop - 1.0 || ylo > ymax)
				continue;
			// the face clipped to the volume, one plane at a time (inside: n . p <= d)
			for (const std::array<float, 4>& plane : volume)
			{
				if (poly.size() < 3)
					break;
				const auto side = [&](const std::array<double, 3>& q) { return plane[0] * q[0] + plane[1] * q[1] + plane[2] * q[2] - plane[3]; };
				std::vector<std::array<double, 3>> out;
				for (std::size_t k = 0; k < poly.size(); ++k)
				{
					const auto& a = poly[k];
					const auto& b = poly[(k + 1) % poly.size()];
					const double da = side(a), db = side(b);
					if (da <= 0)
						out.push_back(a);
					if ((da <= 0) != (db <= 0))
					{
						const double f = da / (da - db);
						out.push_back({ a[0] + f * (b[0] - a[0]), a[1] + f * (b[1] - a[1]), a[2] + f * (b[2] - a[2]) });
					}
				}
				poly = std::move(out);
			}
			double twice = 0;
			for (std::size_t k = 0; k < poly.size(); ++k)
				twice += poly[k][0] * poly[(k + 1) % poly.size()][2] - poly[(k + 1) % poly.size()][0] * poly[k][2];
			if (poly.size() < 3 || std::fabs(twice) < 2e-3)
				continue;
			for (const auto& q : poly)
			{
				door.region.push_back(q);
				door.lo = std::min(door.lo, q[1]);
				door.hi = std::max(door.hi, q[1]);
			}
			for (std::size_t c = 0; c < 4; ++c)
				for (std::size_t k = 1; k + 1 < poly.size(); ++k)
				{
					const std::array<double, 3> q = fromFrame(nearestOnTriangle(toFrame(corner[c]), toFrame(poly[0]), toFrame(poly[k]), toFrame(poly[k + 1])));
					const std::array<double, 3> qf = toFrame(q), cf = toFrame(corner[c]);
					if (const double d = std::hypot(qf[0] - cf[0], qf[1] - cf[1], qf[2] - cf[2]); d < dist[c])
					{
						dist[c] = d;
						nearest[c] = q;
					}
				}
		}
	}
	if (doorLog() >= 2 && dist[0] != 1e300)
		for (std::size_t c = 0; c < 4; ++c)
			std::fprintf(stderr, "door slab corner %zu: %.3f %.3f %.3f -> %.3f %.3f %.3f (%.3f)\n", c, corner[c][0], corner[c][1], corner[c][2], nearest[c][0], nearest[c][1], nearest[c][2], dist[c] == 1e300 ? -1.0 : dist[c]);
	if (dist[0] == 1e300)
		return door;
	// a ring the cutter can take: four corners turning one way in plan, none on another
	int turns = 0;
	for (std::size_t c = 0; c < 4; ++c)
	{
		const auto& a = nearest[c];
		const auto& b = nearest[(c + 1) % 4];
		const auto& n = nearest[(c + 2) % 4];
		const double cross = (b[0] - a[0]) * (n[2] - b[2]) - (n[0] - b[0]) * (b[2] - a[2]);
		turns += cross > 1e-3 ? 1 : cross < -1e-3 ? -1 : 0;
	}
	if (std::abs(turns) != 4)
		return door;
	door.region = hullXZ(std::move(door.region));
	for (const auto& q : nearest)
		door.ring.push_back({ std::round(q[0] * 1024.0) / 1024.0, q[1], std::round(q[2] * 1024.0) / 1024.0 });
	return door;
}

// The mesh without the faces marked in `gone`; edges of no face go too, and a link to an edge that went is cleared.
void dropFaces(native::Mesh& world, const std::vector<char>& gone)
{
	std::vector<native::Face> faces;
	std::vector<native::Edge> edges;
	std::vector<std::int32_t> newEdge(world.edges.size(), -1), newFace(world.faces.size(), -1);
	for (std::size_t f = 0; f < world.faces.size(); ++f)
	{
		if (gone[f])
			continue;
		native::Face face = world.faces[f];
		newFace[f] = static_cast<std::int32_t>(faces.size());
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			newEdge[face.startEdge + k] = static_cast<std::int32_t>(edges.size());
			edges.push_back(world.edges[face.startEdge + k]);
		}
		face.startEdge = static_cast<std::uint32_t>(edges.size() - face.numEdges);
		faces.push_back(face);
	}
	for (native::Edge& e : edges)
	{
		const std::int32_t to = e.oppositeEdge >= 0 ? newEdge[static_cast<std::size_t>(e.oppositeEdge)] : -1;
		e.oppositeFace = to >= 0 && e.oppositeFace >= 0 ? newFace[static_cast<std::size_t>(e.oppositeFace)] : -1;
		e.oppositeEdge = e.oppositeFace >= 0 ? to : -1;
	}
	world.faces = std::move(faces);
	world.edges = std::move(edges);
}

// One face per door (kenshi-ffmi.56; user 2026-12-06: "This is clearly a 4 point rectangle, even with the gap. I'd delete it all and turn it
// into a single 4 point"): the door is one face. d.ring is the door's rectangle (rectXZ). The rectangle is cut out of the mesh as a strip is, then
// every piece inside it goes and one face takes their place: the rectangle's corners, and between them the corners the faces left outside have on
// its sides (the lowest where two layers meet it at one point), so the weld links it to them. A new corner takes the height of the nearest piece
// that went, so the face slopes from the floor on one side to the ground on the other. Returns 1 when the door was cut, 0 when it met no face, 2 when the face was made of the interior's pieces alone.
//
// `interior`: the building's interior mesh (a separate mesh, joined to the zone's per tile on `linked` edges, corner for corner). The rectangle is
// cut out of it too and what it covers there goes (its own door faces as well), so the one face spans both meshes (user 2026-12-06: "whatever that
// door cutter hits, it merges everything into a single rectangle. No matter the height differences. No matter if it fills in gaps"). The edges the
// interior is left with along the rectangle and the face's edges over them are marked `linked`, with the interior's corners.
std::size_t cutDoorRect(native::Mesh& world, DoorRing& d, std::array<std::size_t, 4>& made, native::Mesh* interior = nullptr)
{
	if (d.ring.size() != 4)
		return 0;
	const double sizeA = std::hypot(d.ring[1][0] - d.ring[0][0], d.ring[1][2] - d.ring[0][2]), sizeB = std::hypot(d.ring[2][0] - d.ring[1][0], d.ring[2][2] - d.ring[1][2]);
	const double midX = (d.ring[0][0] + d.ring[2][0]) / 2, midZ = (d.ring[0][2] + d.ring[2][2]) / 2;
	// The band grows to the heights of the pieces it keys, until it stops growing: the door's painted faces need not span the ground under the
	// rectangle (34,13, an 86 u gateway along a slope: faces 725.4 .. 731.7, the ground under it up to 735.2), and a piece over the band is cut
	// but not keyed, stays under the new face and folds with it (2.5 u2 there; kenshi-ffmi.67). Found on a copy, so the mesh is cut once.
	for (int round = 0; round < 8; ++round)
	{
		native::Mesh trial = world;
		if (cutDoorStrip(trial, d, 0.0, true) == 0)
			break;
		double lo = d.lo, hi = d.hi;
		for (const native::Face& face : trial.faces)
		{
			if (face.numEdges < 3 || face.door != d.key || face.data != d.data)
				continue;
			const auto c = faceCentre(trial, face);
			if (!centreInside(d, c[0], c[2]))
				continue;
			double ylo = 1e30, yhi = -1e30;
			for (std::uint32_t k = 0; k < face.numEdges; ++k)
			{
				ylo = std::min(ylo, trial.vertices[trial.edges[face.startEdge + k].a][1]);
				yhi = std::max(yhi, trial.vertices[trial.edges[face.startEdge + k].a][1]);
			}
			if (yhi < d.lo - 2.0 || ylo > d.hi + 2.0)
				continue;
			lo = std::min(lo, ylo);
			hi = std::max(hi, yhi);
		}
		if (lo >= d.lo - 1e-6 && hi <= d.hi + 1e-6)
			break;
		d.lo = lo;
		d.hi = hi;
	}
	// A corner within 0.06 u of an interior outline corner at the door's height takes its place, so the cut leaves no hair of the interior beside it.
	// With no corner that near, a corner within 0.06 u of the interior's outline goes onto the outline: a side leaving the corner then crosses the
	// outline at the corner itself, not a hair along (Heft 46,16/7: the short side crossed it 0.054 u from the corner, the face and the interior
	// both got that edge, and the tile converter's short edge collapse made a 0.35 u2 fold of it; kenshi-ffmi.72).
	if (interior != nullptr)
		for (auto& p : d.ring)
		{
			double bestCorner = 0.06, bestEdge = 0.06;
			std::array<double, 3> corner = p, onEdge = p;
			for (const native::Edge& e : interior->edges)
			{
				const auto& a = interior->vertices[e.a];
				const auto& b = interior->vertices[e.b];
				if (e.oppositeFace >= 0 || std::min(a[1], b[1]) > d.hi + 2.5 || std::max(a[1], b[1]) < d.lo - 2.5)
					continue;
				if (const double dist = std::hypot(p[0] - a[0], p[2] - a[2]); dist < bestCorner && a[1] > d.lo - 2.5 && a[1] < d.hi + 2.5)
				{
					bestCorner = dist;
					corner = a;
				}
				const double ex = b[0] - a[0], ez = b[2] - a[2], len2 = ex * ex + ez * ez;
				const double t = len2 > 0 ? std::clamp(((p[0] - a[0]) * ex + (p[2] - a[2]) * ez) / len2, 0.0, 1.0) : 0.0;
				if (const double dist = std::hypot(p[0] - (a[0] + t * ex), p[2] - (a[2] + t * ez)); dist < bestEdge)
				{
					bestEdge = dist;
					onEdge = { a[0] + t * ex, a[1] + t * (b[1] - a[1]), a[2] + t * ez };
				}
			}
			// a corner on the outline already (a mesh point of the interior, picked as the nearest point) stays where it is: the lattice step it
			// would move is enough to leave the face's long side unpaired with the interior's (18,35/25: an 8 u2 fold)
			if (bestCorner >= 0.06 && (bestEdge >= 0.06 || bestEdge < 3.0 / 1024.0))
				continue;
			const auto& to = bestCorner < 0.06 ? corner : onEdge;
			p[0] = std::round(to[0] * 1024.0) / 1024.0;
			p[2] = std::round(to[2] * 1024.0) / 1024.0;
			if (doorLog() >= 2)
				std::fprintf(stderr, "door rect %llu corner to the interior's %s %.4f %.4f %.4f\n", static_cast<unsigned long long>(d.key), bestCorner < 0.06 ? "corner" : "outline", to[0], to[1], to[2]);
		}
	// A crumb: what the cut left of a face outside the rectangle, under 0.5 u2 in plan. It goes: no later step drops a
	// face for its size (45,33, user 2026-12-06: a 0.11 u2 triangle of a floor's corner past a door's end, "why this tile wasn't just culled").
	// The cut leaves one piece in the cut face's own slot, so a crumb is a new face or an old one that shrank (Heft: a 0.38 u2 piece of a floor
	// with a 0.15 u edge stayed in slot 0, and the tile converter's short edge collapse took 0.057 u2 off it: knav_cutover's area in = out).
	constexpr double crumb = 0.5;
	const auto planArea = [](const native::Mesh& mesh, const native::Face& face)
	{
		double twice = 0;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const auto& a = mesh.vertices[mesh.edges[face.startEdge + k].a];
			const auto& b = mesh.vertices[mesh.edges[face.startEdge + k].b];
			twice += a[0] * b[2] - b[0] * a[2];
		}
		return std::fabs(twice) / 2;
	};
	const std::size_t facesBefore = world.faces.size();
	std::vector<double> worldBefore(facesBefore);
	for (std::size_t f = 0; f < facesBefore; ++f)
		worldBefore[f] = planArea(world, world.faces[f]);
	// The zone's mesh has nothing under the rectangle while the interior has (a door wholly over its building's floor, the stair outside ending on
	// the slab's long side: L-House 14,41/12, where the door was not cut at all): the interior's pieces under it are moved to the zone's mesh, keyed
	// as the cut keys a strip, and the face is made of them as of any others. The interior is left with its edge along the rectangle, linked below.
	bool moved = false;
	if (interior != nullptr)
	{
		native::Mesh trial = world;
		if (cutDoorStrip(trial, d, 0.0, true) == 0)
		{
			const std::size_t before = interior->faces.size();
			std::vector<double> areaBefore(before);
			for (std::size_t f = 0; f < before; ++f)
				areaBefore[f] = planArea(*interior, interior->faces[f]);
			if (cutDoorStrip(*interior, d, 0.0, true) > 0)
			{
				std::vector<char> goneIn(interior->faces.size(), 0);
				for (std::size_t f = 0; f < interior->faces.size(); ++f)
				{
					native::Face face = interior->faces[f];
					if (face.numEdges < 3)
						continue;
					const auto c = faceCentre(*interior, face);
					if (face.door == d.key && face.data == d.data && centreInside(d, c[0], c[2]))
					{
						const std::uint32_t start = static_cast<std::uint32_t>(world.edges.size());
						for (std::uint32_t k = 0; k < face.numEdges; ++k)
						{
							native::Edge edge = interior->edges[face.startEdge + k];
							world.vertices.push_back(interior->vertices[edge.a]);
							edge.a = static_cast<std::uint32_t>(world.vertices.size() - 1);
							edge.b = edge.a + (k + 1 < face.numEdges ? 1 : 1 - face.numEdges);
							edge.oppositeEdge = -1;
							edge.oppositeFace = -1; // `linked` stays: the interior's doorway edge is the face's now, and its other side still is the zone's
							world.edges.push_back(edge);
						}
						face.startEdge = start;
						world.faces.push_back(face);
						goneIn[f] = 1;
						moved = true;
					}
					else if (const double area = planArea(*interior, face); area < crumb && (f >= before || area < areaBefore[f] - 1e-9))
						goneIn[f] = 1;
				}
				dropFaces(*interior, goneIn);
			}
			if (doorLog() >= 1)
				std::fprintf(stderr, "door rect %llu: nothing of the zone's mesh under it, interior pieces moved: %d\n", static_cast<unsigned long long>(d.key), moved ? 1 : 0);
		}
	}
	if (cutDoorStrip(world, d, 0.0, true) == 0 && !moved)
		return 0;
	const auto& R = d.ring;
	const int sides = static_cast<int>(R.size());
	// where a point lies on the rectangle's outline: side + fraction along it (a corner: the corner's index), -1 when off it
	const auto along = [&](const std::array<double, 3>& p, double tol = 3.0 / 1024.0)
	{
		// the corner itself first; a point merely near one is placed on its side, and takes the corner's place only when it is on neither side
		// (18,8: two interior corners 0.028 u apart at a rectangle corner both sat at the corner, the ring took them in the wrong order and the
		// interior's long doorway edge had no twin on the face: the tile converter moved a corner 0.5 u, a 4.9 u2 fold; kenshi-ffmi.67)
		for (int s = 0; s < sides; ++s)
			if (std::hypot(p[0] - R[s][0], p[2] - R[s][2]) < 2 * std::min(tol, 3.0 / 1024.0))
				return static_cast<double>(s);
		// on a side: the side it is nearest to, not the first within the tolerance (a corner 0.05 u from the rectangle's was within a lattice step
		// of both sides there and took the first: Heft 68501,-70760, the face's long edge ended on the wrong one of two interior corners)
		const auto onSide = [&](double within)
		{
			double best = within, at = -1.0;
			for (int s = 0; s < sides; ++s)
			{
				const auto& a = R[s];
				const auto& b = R[(s + 1) % sides];
				const double ex = b[0] - a[0], ez = b[2] - a[2], len = std::hypot(ex, ez);
				if (len <= 0)
					continue;
				const double t = ((p[0] - a[0]) * ex + (p[2] - a[2]) * ez) / (len * len);
				if (const double off = std::fabs((p[0] - a[0]) * ez - (p[2] - a[2]) * ex) / len; t > 0 && t < 1 && off < best)
				{
					best = off;
					at = s + t;
				}
			}
			return at;
		};
		if (tol > 3.0 / 1024.0)
			if (const double at = onSide(3.0 / 1024.0); at >= 0)
				return at;
		for (int s = 0; s < sides; ++s)
			if (std::hypot(p[0] - R[s][0], p[2] - R[s][2]) < 2 * tol)
				return static_cast<double>(s);
		return onSide(tol);
	};
	std::vector<char> gone(world.faces.size(), 0);
	std::vector<std::size_t> strips;
	for (std::size_t f = 0; f < world.faces.size(); ++f)
	{
		const native::Face& face = world.faces[f];
		if (face.numEdges < 3 || face.door != d.key || face.data != d.data)
			continue;
		const auto c = faceCentre(world, face);
		// in the band by its centre, or by its own corner heights as cutDoorStrip keys a piece (34,13, an 86 u gateway on a slope: a piece keyed by
		// its low corner had its centre 0.02 u over the band, stayed under the new face and folded with it, 28 u2; kenshi-ffmi.67)
		double ylo = 1e30, yhi = -1e30;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			ylo = std::min(ylo, world.vertices[world.edges[face.startEdge + k].a][1]);
			yhi = std::max(yhi, world.vertices[world.edges[face.startEdge + k].a][1]);
		}
		if (((c[1] < d.lo - 2.5 || c[1] > d.hi + 2.5) && (yhi < d.lo - 2.0 || ylo > d.hi + 2.0)) || !centreInside(d, c[0], c[2]))
			continue;
		gone[f] = 1;
		strips.push_back(f);
	}
	if (strips.empty())
		return 1;
	// the interior: cut by the same rectangle, and what lies inside it goes (the cut's strips and the interior's own faces of this door)
	std::vector<char> goneIn;
	bool cutIn = false;
	if (interior != nullptr)
	{
		const std::size_t before = interior->faces.size();
		std::vector<double> areaBefore(before);
		for (std::size_t f = 0; f < before; ++f)
			areaBefore[f] = planArea(*interior, interior->faces[f]);
		cutDoorStrip(*interior, d, 0.0, true);
		goneIn.assign(interior->faces.size(), 0);
		bool any = false;
		for (std::size_t f = 0; f < interior->faces.size(); ++f)
		{
			const native::Face& face = interior->faces[f];
			if (face.numEdges < 3)
				continue;
			const double area = planArea(*interior, face);
			const auto c = faceCentre(*interior, face);
			const bool inBand = c[1] >= d.lo - 2.5 && c[1] <= d.hi + 2.5;
			if ((face.door == d.key && (face.data == 4 || face.data == 5) && inBand && centreInside(d, c[0], c[2])) || (area < crumb && (f >= before || area < areaBefore[f] - 1e-9)))
			{
				goneIn[f] = 1;
				any = true;
			}
		}
		// nothing of it cut: it may still lie along the rectangle's side (a ruin's floor ending at its doorway, 32,12: the edge went unlinked and
		// the floor was an island, kenshi-ffmi.67), so its outline edges are looked for below all the same; only the drop and weld are skipped
		cutIn = any || interior->faces.size() != before;
	}
	for (std::size_t f = 0; f < world.faces.size(); ++f)
	{
		const native::Face& face = world.faces[f];
		if (gone[f] || face.numEdges < 3)
			continue;
		const double area = planArea(world, face);
		// ... unless it holds a link: it is a doorway's other side, and without it the building's edge there has no partner (zone 35,42: a
		// 0.4 u2 triangle past a door's end went, and the tile converter moved the building's corner 1 u along its edge, 11.6 u2)
		bool link = false;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
			link = link || world.edges[face.startEdge + k].linked;
		if (!link && area < crumb && (f >= facesBefore || area < worldBefore[f] - 1e-9))
		{
			gone[f] = 1;
			++made[3];
		}
	}
	// the outline's vertices by plan point: (position along the outline, vertex), the lowest of several
	std::map<std::pair<long long, long long>, std::pair<double, std::uint32_t>> on;
	const auto offer = [&](std::uint32_t v, double within = 3.0 / 1024.0)
	{
		const auto& p = world.vertices[v];
		const double at = along(p, within);
		if (at < 0 || p[1] < d.lo - 2.5 || p[1] > d.hi + 2.5)
			return;
		const auto [it, fresh] = on.try_emplace({ std::llround(p[0] * 1024.0), std::llround(p[2] * 1024.0) }, at, v);
		if (!fresh && p[1] < world.vertices[it->second.second][1])
			it->second.second = v;
	};
	// The face keeps an outline point only where something left has an edge along the outline ending there (or at the rectangle's own corners):
	// a point a neighbour merely touches, or one no edge runs to, is a bend the face does not need (45,25: a fifth point 0.3 u from a corner).
	std::set<std::pair<long long, long long>> needed;
	const auto planKey = [](const std::array<double, 3>& p) { return std::pair<long long, long long>{ std::llround(p[0] * 1024.0), std::llround(p[2] * 1024.0) }; };
	const auto inBand = [&](const std::array<double, 3>& p) { return p[1] >= d.lo - 2.5 && p[1] <= d.hi + 2.5; };
	for (std::size_t f = 0; f < world.faces.size(); ++f)
		for (std::uint32_t k = 0; k < world.faces[f].numEdges && !gone[f] && world.faces[f].numEdges >= 3; ++k)
		{
			const native::Edge& e = world.edges[world.faces[f].startEdge + k];
			offer(e.a);
			const auto& a = world.vertices[e.a];
			const auto& b = world.vertices[e.b];
			if (inBand(a) && inBand(b) && along(a) >= 0 && along(b) >= 0 && along({ (a[0] + b[0]) / 2, 0.0, (a[2] + b[2]) / 2 }) >= 0)
			{
				needed.insert(planKey(a));
				needed.insert(planKey(b));
			}
		}
	// the interior's edges along the outline: boundary edges of what is left of it. They become its link to the face, and their corners the face's.
	// Its corners are on the 1/64 u lattice already and the rectangle is not, so an edge of it along a side lies up to a lattice step off the line
	// (Heft: a floor piece's edge 0.003 u off the rectangle's end was no edge of the face, and the tile converter's doorway snap moved its far corner
	// 0.78 u onto the rectangle's: 0.057 u2 of knav_cutover's area in = out).
	constexpr double lattice = 1.0 / 64.0;
	std::vector<std::array<std::uint32_t, 2>> inner;
	if (interior != nullptr)
		for (std::size_t f = 0; f < interior->faces.size(); ++f)
			for (std::uint32_t k = 0; k < interior->faces[f].numEdges && !goneIn[f] && interior->faces[f].numEdges >= 3; ++k)
			{
				native::Edge& e = interior->edges[interior->faces[f].startEdge + k];
				const auto& a = interior->vertices[e.a];
				const auto& b = interior->vertices[e.b];
				if ((e.oppositeFace >= 0 && !goneIn[static_cast<std::size_t>(e.oppositeFace)]) || std::min(a[1], b[1]) < d.lo - 2.5 || std::max(a[1], b[1]) > d.hi + 2.5
					|| along(a, lattice) < 0 || along(b, lattice) < 0 || along({ (a[0] + b[0]) / 2, 0.0, (a[2] + b[2]) / 2 }, lattice) < 0)
					continue;
				e.linked = true;
				e.oppositeFace = -1;
				e.oppositeEdge = -1;
				inner.push_back({ e.a, e.b });
				needed.insert(planKey(a));
				needed.insert(planKey(b));
				for (const auto& p : { a, b })
				{
					world.vertices.push_back(p);
					offer(static_cast<std::uint32_t>(world.vertices.size() - 1), lattice);
				}
			}
	// One vertex per outline point, whatever the heights (user 2026-12-06: "No matter the height differences ... It just creates area and a new
	// slope"): every face left that has a corner on the outline in the door's band takes the face's vertex there, and the interior's corners its
	// height. A second layer a quarter unit over the first met the face at a wall (24,27 door 13480: the top outside the door, 16 routes lost).
	const auto chosen = [&](const std::array<double, 3>& p) -> const std::uint32_t*
	{
		const auto it = on.find({ std::llround(p[0] * 1024.0), std::llround(p[2] * 1024.0) });
		return it == on.end() || p[1] < d.lo - 2.5 || p[1] > d.hi + 2.5 ? nullptr : &it->second.second;
	};
	for (std::size_t f = 0; f < world.faces.size(); ++f)
		for (std::uint32_t k = 0; k < world.faces[f].numEdges && !gone[f] && world.faces[f].numEdges >= 3; ++k)
		{
			native::Edge& e = world.edges[world.faces[f].startEdge + k];
			if (const std::uint32_t* v = chosen(world.vertices[e.a]))
				e.a = *v;
			if (const std::uint32_t* v = chosen(world.vertices[e.b]))
				e.b = *v;
		}
	if (interior != nullptr)
		for (std::array<double, 3>& p : interior->vertices)
			if (const std::uint32_t* v = chosen(p))
				p[1] = world.vertices[*v][1];
	std::vector<std::pair<double, std::uint32_t>> ring;
	for (const auto& [point, entry] : on)
		if (needed.count(point) != 0 || entry.first == std::floor(entry.first))
			ring.push_back(entry);
	for (int s = 0; s < sides; ++s)
	{
		bool have = false;
		for (const auto& entry : ring)
			have = have || entry.first == s;
		if (have)
			continue;
		double y = d.lo, best = 1e300;
		for (const std::size_t f : strips)
			for (std::uint32_t k = 0; k < world.faces[f].numEdges; ++k)
			{
				const auto& p = world.vertices[world.edges[world.faces[f].startEdge + k].a];
				const double dist = std::hypot(p[0] - R[s][0], p[2] - R[s][2]);
				if (dist < best - 0.05 || (dist < best + 0.05 && p[1] < y))
				{
					best = std::min(best, dist);
					y = p[1];
				}
			}
		ring.push_back({ static_cast<double>(s), static_cast<std::uint32_t>(world.vertices.size()) });
		world.vertices.push_back({ R[s][0], y, R[s][2] });
	}
	std::sort(ring.begin(), ring.end());
	double twice = 0;
	// all the pieces together: the first alone can be a hair with no area to take a sign from (52,31 door 231: the face came out wound the other
	// way, its edges no twin of its neighbours')
	for (const std::size_t f : strips)
	{
		const native::Face& piece = world.faces[f];
		for (std::uint32_t k = 0; k < piece.numEdges; ++k)
		{
			const auto& a = world.vertices[world.edges[piece.startEdge + k].a];
			const auto& b = world.vertices[world.edges[piece.startEdge + k].b];
			twice += a[0] * b[2] - b[0] * a[2];
		}
	}
	if (twice < 0)
		std::reverse(ring.begin(), ring.end()); // the pieces' own winding (the rectangle's is positive)
	const auto onSegment = [&](const std::array<double, 3>& p, const std::array<double, 3>& a, const std::array<double, 3>& b, double tol = 3.0 / 1024.0)
	{
		const double ex = b[0] - a[0], ez = b[2] - a[2], len2 = ex * ex + ez * ez;
		const double t = len2 > 0 ? std::clamp(((p[0] - a[0]) * ex + (p[2] - a[2]) * ez) / len2, 0.0, 1.0) : 0.0;
		return std::hypot(p[0] - (a[0] + t * ex), p[2] - (a[2] + t * ez)) < tol && std::fabs(p[1] - (a[1] + t * (b[1] - a[1]))) < 0.05;
	};
	std::size_t linkedIn = 0;
	native::Face face = world.faces[strips.front()];
	face.startEdge = static_cast<std::uint32_t>(world.edges.size());
	face.numEdges = static_cast<std::uint16_t>(ring.size());
	std::vector<native::Edge> edges;
	for (std::size_t k = 0; k < ring.size(); ++k)
	{
		native::Edge edge;
		edge.a = ring[k].second;
		edge.b = ring[(k + 1) % ring.size()].second;
		// The pieces' linked or flagged edges this edge runs over: its ends each on one, and its middle on the one it takes after. They need not
		// be one edge: the cut splits a piece's edge where another piece ends (Hub east: 0.004 u from the end, and the face's edge over both was
		// left a wall beside a building's linked edge).
		const auto& ea = world.vertices[edge.a];
		const auto& eb = world.vertices[edge.b];
		const std::array<double, 3> middle{ (ea[0] + eb[0]) / 2, (ea[1] + eb[1]) / 2, (ea[2] + eb[2]) / 2 };
		bool endA = false, endB = false;
		const native::Edge* over = nullptr;
		for (const std::size_t f : strips)
			for (std::uint32_t j = 0; j < world.faces[f].numEdges; ++j)
			{
				const native::Edge& e = world.edges[world.faces[f].startEdge + j];
				if (!e.linked && e.flags == 0)
					continue;
				endA = endA || onSegment(ea, world.vertices[e.a], world.vertices[e.b]);
				endB = endB || onSegment(eb, world.vertices[e.a], world.vertices[e.b]);
				if (onSegment(middle, world.vertices[e.a], world.vertices[e.b]))
					over = &e;
			}
		if (endA && endB && over != nullptr)
		{
			edge.flags = over->flags;
			edge.linked = over->linked;
		}
		// within a lattice step: the rectangle's own corner and the interior's corner there can both be on the outline, a few thousandths apart, and
		// the edge from the one to the interior's next corner is still the interior's edge (Hub east: left a wall, with the interior's side linked,
		// the tile converter took the interior's next corner for a doorway corner without a twin and moved it 0.28 u)
		for (const auto& in : inner)
			if (onSegment(world.vertices[edge.a], interior->vertices[in[0]], interior->vertices[in[1]], lattice)
				&& onSegment(world.vertices[edge.b], interior->vertices[in[0]], interior->vertices[in[1]], lattice))
			{
				edge.linked = true;
				++linkedIn;
			}
		edges.push_back(edge);
	}
	if (doorLog() >= 2)
		for (const native::Edge& e : edges)
			std::fprintf(stderr, "door rect %llu edge %.3f %.3f %.3f -> %.3f %.3f %.3f flags %u linked %d\n", static_cast<unsigned long long>(d.key), world.vertices[e.a][0],
				world.vertices[e.a][1], world.vertices[e.a][2], world.vertices[e.b][0], world.vertices[e.b][1], world.vertices[e.b][2], static_cast<unsigned>(e.flags), e.linked ? 1 : 0);
	world.edges.insert(world.edges.end(), edges.begin(), edges.end());
	world.faces.push_back(face);
	gone.push_back(0);
	made[0] += 1;
	made[1] += strips.size();
	made[2] += ring.size();
	if (doorLog() >= 1)
		std::fprintf(stderr, "door rect %llu: %.2f x %.2f u at %.1f %.1f %.1f, %zu pieces -> %zu corners, outline %d, interior edges %zu (face's %zu)\n", static_cast<unsigned long long>(d.key),
			sizeA, sizeB, midX, d.lo, midZ, strips.size(), ring.size(), sides, inner.size(), linkedIn);
	dropFaces(world, gone);
	if (interior != nullptr && (cutIn || moved))
	{
		dropFaces(*interior, goneIn);
		ground::weldMesh(*interior); // the cut's pieces pair up with each other and their neighbours
	}
	return moved ? 2 : 1;
}

} // namespace

// The doors, once, from their collision slabs (user 2026-12-07: "You keep track of all the door collision meshes, and do the
// "painting" just once, after everything has already been merged"). No face is painted before this: a door is the four points slabRing finds for
// its slab on the zone's mesh and its building's interior, cut out of both and made one face with the door's key (cutDoorRect). The shapes of one
// door key are one slab; a doorway with no door (key 0) is its own. Returns the keys cut.
std::set<std::uint64_t> cutSlabDoors(native::Mesh& world, std::vector<GeneratedBuilding>& generated, const kworld::AreaGeometry& area, std::size_t& noRing)
{
	std::set<std::uint64_t> cut;
	std::array<std::size_t, 4> made{};
	constexpr std::int32_t kSlabRest = -77; // the face data of a piece on its way out (never leaves this function)
	std::size_t dropped = 0, relinked = 0, eaten = 0;
	for (const kworld::AreaBuilding& building : area.buildings)
	{
		if (!building.shapes)
			continue;
		std::vector<std::pair<std::uint64_t, std::vector<kworld::WorldShape>>> slabs;
		for (const kworld::WorldShape& shape : *building.shapes)
		{
			if (shape.use != kworld::NavUse::Door)
				continue;
			auto at = slabs.end();
			if (shape.door != 0)
				at = std::find_if(slabs.begin(), slabs.end(), [&](const auto& slab) { return slab.first == shape.door; });
			if (at == slabs.end())
				at = slabs.insert(slabs.end(), { shape.door, {} });
			at->second.push_back(shape);
		}
		if (slabs.empty())
			continue;
		native::Mesh* interior = nullptr;
		for (GeneratedBuilding& one : generated)
			if (one.id == building.id && !one.interior.faces.empty())
				interior = &one.interior;
		for (const auto& [key, shapes] : slabs)
		{
			DoorRing d;
			d.key = key;
			const SlabDoor slab = slabRing(shapes, { &world, interior });
			d.ring = slab.ring;
			// A special-case ring wall (specialRingWall): the door is the piece the ring cut left across the wall, corner for corner. Each corner is
			// the mesh's own point there; one not found: the slab's ring stands.
			if (const std::optional<RingWall> wall = specialRingWall(building))
			{
				const auto& p = building.placed;
				std::vector<std::array<double, 3>> ring;
				for (const auto& c : wall->door)
				{
					// world = origin + rotation * local (the quaternion applied to a point at the floor's height)
					const double v[3] = { c[0], 0.5 * (wall->yLo + wall->yHi), c[1] };
					const double tx = 2.0 * (p.qy * v[2] - p.qz * v[1]), ty = 2.0 * (p.qz * v[0] - p.qx * v[2]), tz = 2.0 * (p.qx * v[1] - p.qy * v[0]);
					const double wx = p.x + v[0] + p.qw * tx + (p.qy * tz - p.qz * ty), wy = p.y + v[1] + p.qw * ty + (p.qz * tx - p.qx * tz), wz = p.z + v[2] + p.qw * tz + (p.qx * ty - p.qy * tx);
					double best = 0.1;
					std::optional<std::array<double, 3>> found;
					for (const native::Mesh* mesh : { static_cast<const native::Mesh*>(&world), static_cast<const native::Mesh*>(interior) })
					{
						if (mesh == nullptr)
							continue;
						for (const auto& q : mesh->vertices)
							if (std::fabs(q[1] - wy) < 8.0 && std::hypot(q[0] - wx, q[2] - wz) < best)
							{
								best = std::hypot(q[0] - wx, q[2] - wz);
								found = { q[0], q[1], q[2] };
							}
					}
					if (doorLog() >= 1)
						std::fprintf(stderr, "door slab %llu of %s: special corner %.3f %.3f %.3f %s\n", static_cast<unsigned long long>(key), building.id.c_str(), wx, wy, wz, found ? "found" : "NOT on the mesh");
					if (found)
						ring.push_back(*found);
				}
				if (ring.size() == 4)
				{
					// wound as centreInside reads a ring (sign 1)
					double twice = 0;
					for (std::size_t k = 0; k < 4; ++k)
						twice += ring[k][0] * ring[(k + 1) % 4][2] - ring[(k + 1) % 4][0] * ring[k][2];
					if (twice < 0)
						std::reverse(ring.begin(), ring.end());
					d.ring = ring;
				}
			}
			if (d.ring.size() != 4)
			{
				++noRing;
				if (doorLog() >= 1)
					std::fprintf(stderr, "door slab %llu of %s: NO RING (%zu shapes), drop %.2f, long sides crossed %d\n", static_cast<unsigned long long>(key), building.id.c_str(), shapes.size(), slab.drop, slab.sidesCrossed);
				continue;
			}
			d.lo = std::min({ d.ring[0][1], d.ring[1][1], d.ring[2][1], d.ring[3][1] });
			d.hi = std::max({ d.ring[0][1], d.ring[1][1], d.ring[2][1], d.ring[3][1] });
			if (doorLog() >= 1)
				std::fprintf(stderr, "door slab %llu of %s: drop %.2f, long sides crossed %d\n", static_cast<unsigned long long>(key), building.id.c_str(), slab.drop, slab.sidesCrossed);
			if (doorLog() >= 1)
				std::fprintf(stderr, "door slab %llu of %s: %.3f %.3f %.3f, %.3f %.3f %.3f, %.3f %.3f %.3f, %.3f %.3f %.3f\n", static_cast<unsigned long long>(key), building.id.c_str(), d.ring[0][0], d.ring[0][1],
					d.ring[0][2], d.ring[1][0], d.ring[1][1], d.ring[1][2], d.ring[2][0], d.ring[2][1], d.ring[2][2], d.ring[3][0], d.ring[3][1], d.ring[3][2]);
			// the linked edges round the door (log 2): what joins the interior to the zone there, before and after
			const auto linksNear = [&](const char* when)
			{
				if (doorLog() < 2)
					return;
				for (const native::Mesh* mesh : { static_cast<const native::Mesh*>(&world), static_cast<const native::Mesh*>(interior) })
				{
					if (mesh == nullptr)
						continue;
					for (const native::Edge& e : mesh->edges)
					{
						if (!e.linked && !(doorLog() >= 3 && mesh != &world && e.oppositeFace < 0))
							continue;
						const auto& a = mesh->vertices[e.a];
						const auto& b = mesh->vertices[e.b];
						bool near = false;
						for (const auto& c : slab.ring)
							near = near || std::hypot(a[0] - c[0], a[2] - c[2]) < 8.0 || std::hypot(b[0] - c[0], b[2] - c[2]) < 8.0;
						if (near && std::min(a[1], b[1]) > d.lo - 3.0 && std::max(a[1], b[1]) < d.hi + 3.0)
							std::fprintf(stderr, "door links %s %s %s: %.3f %.3f %.3f -> %.3f %.3f %.3f opposite %d\n", when, building.id.c_str(), mesh == &world ? "zone" : e.linked ? "interior" : "interior-open", a[0], a[1], a[2], b[0], b[1], b[2], e.oppositeFace);
					}
				}
			};
			linksNear("before");
			if (cutDoorRect(world, d, made, interior) > 0)
			{
				cut.insert(key);
				// The rest of what the slab holds goes (user 2026-12-07: "If you cut around the collision mesh right away, create your new single slab,
				// you probably can safely DELETE everything else inside"): the meshes are cut along the hull of what they have inside the volume
				// (the door's own face is left alone), and the pieces inside it are dropped. No floor is left under the door beside its face.
				DoorRing rest;
				rest.ring = slab.region;
				// The hull is kept between the lines of the face's two long sides: nothing past a long side goes, as that is what the face is joined to
				// there (user 2026-12-07: "You MUST be touching a tile that navigates out of the region"). The hull is the slab's foot at the mesh's
				// height and the face's corners are the mesh points nearest the slab's corners, so the hull lies a little past the long sides, and a
				// cut there takes a strip off the floor outside and the two no longer share the edge (26,13/736 and /742: 0.01 u and 0.14 u of the ramp
				// gone, the building cut off; Hub 20,32/2: the interior's linked edge a lattice step off the face's, 0.11 u2 fold; kenshi-ffmi.72).
				// What is left of the hull lies past the face's short ends: the floor under the slab beside its jambs.
				if (d.ring.size() >= 3)
				{
					std::array<std::size_t, 2> longSide = { 0, 0 };
					std::array<double, 2> longest = { -1.0, -1.0 };
					for (std::size_t k = 0; k < d.ring.size(); ++k)
					{
						const auto& a = d.ring[k];
						const auto& b = d.ring[(k + 1) % d.ring.size()];
						const double len = std::hypot(b[0] - a[0], b[2] - a[2]);
						if (len > longest[0])
						{
							longest[1] = longest[0];
							longSide[1] = longSide[0];
							longest[0] = len;
							longSide[0] = k;
						}
						else if (len > longest[1])
						{
							longest[1] = len;
							longSide[1] = k;
						}
					}
					double cx = 0, cz = 0;
					for (const auto& p : d.ring)
					{
						cx += p[0] / static_cast<double>(d.ring.size());
						cz += p[2] / static_cast<double>(d.ring.size());
					}
					for (const std::size_t k : longSide)
					{
						const auto& a = d.ring[k];
						const auto& b = d.ring[(k + 1) % d.ring.size()];
						const double nx = b[2] - a[2], nz = a[0] - b[0];
						const double inside = (cx - a[0]) * nx + (cz - a[2]) * nz >= 0 ? 1.0 : -1.0;
						const auto side = [&](const std::array<double, 3>& p) { return inside * ((p[0] - a[0]) * nx + (p[2] - a[2]) * nz); };
						std::vector<std::array<double, 3>> kept;
						for (std::size_t i = 0; i < rest.ring.size(); ++i)
						{
							const auto& p = rest.ring[i];
							const auto& q = rest.ring[(i + 1) % rest.ring.size()];
							const double sp = side(p), sq = side(q);
							if (sp >= 0)
								kept.push_back(p);
							if ((sp >= 0) != (sq >= 0))
							{
								const double t = sp / (sp - sq);
								kept.push_back({ p[0] + t * (q[0] - p[0]), p[1] + t * (q[1] - p[1]), p[2] + t * (q[2] - p[2]) });
							}
						}
						rest.ring = std::move(kept);
					}
					// with every point left within a hair of the face's outline nothing is beside the face, and there is no cut (a cut along the
					// face's own outline shaves what lies against it: Hub 20,32/2)
					bool beside = false;
					for (const auto& p : rest.ring)
					{
						double best = 1e300;
						for (std::size_t k = 0; k < d.ring.size(); ++k)
						{
							const auto& a = d.ring[k];
							const auto& b = d.ring[(k + 1) % d.ring.size()];
							const double ex = b[0] - a[0], ez = b[2] - a[2], len2 = ex * ex + ez * ez;
							const double t = len2 > 0 ? std::clamp(((p[0] - a[0]) * ex + (p[2] - a[2]) * ez) / len2, 0.0, 1.0) : 0.0;
							best = std::min(best, std::hypot(p[0] - (a[0] + t * ex), p[2] - (a[2] + t * ez)));
						}
						beside = beside || best > 0.06;
					}
					if (!beside)
						rest.ring.clear();
				}
				rest.lo = slab.lo;
				rest.hi = slab.hi;
				rest.key = key;
				rest.data = kSlabRest;
				for (native::Mesh* mesh : { &world, interior })
				{
					if (mesh == nullptr || rest.ring.size() < 3 || cutDoorStrip(*mesh, rest, 0.0, true, 0.05) == 0)
						continue;
					std::vector<char> gone(mesh->faces.size(), 0);
					for (std::size_t f = 0; f < mesh->faces.size(); ++f)
						if (mesh->faces[f].data == kSlabRest)
						{
							gone[f] = 1;
							++dropped;
						}
					dropFaces(*mesh, gone);
				}
				// The eater (user 2026-12-07, kenshi-ffmi.75: "when you cut out a door, auto-extend the small edges of the cutout by a very small amount
				// (1 u?), and use that as an "eater", it destroys navmesh in that extension"): past each short end of the face, between the lines of its
				// long sides, the floor goes for 1 u. What it removes is the sliver that hooks round a
				// jamb and joins the two sides of the wall beside the door (35,10/6: a 0.14 u edge round the face's end).
				constexpr double eat = 1.0;
				if (d.ring.size() == 4)
				{
					double cx = 0, cz = 0;
					for (const auto& p : d.ring)
					{
						cx += p[0] / 4.0;
						cz += p[2] / 4.0;
					}
					const auto length = [&](std::size_t k) { return std::hypot(d.ring[(k + 1) % 4][0] - d.ring[k][0], d.ring[(k + 1) % 4][2] - d.ring[k][2]); };
					// the short ends are an opposite pair: the pair with the smaller total length
					for (std::size_t k = length(0) + length(2) <= length(1) + length(3) ? 0 : 1; k < 4; k += 2)
					{
						const auto& a = d.ring[k];
						const auto& b = d.ring[(k + 1) % 4];
						const double len = length(k);
						if (len <= 0.0)
							continue;
						double nx = (b[2] - a[2]) / len, nz = (a[0] - b[0]) / len;
						if ((cx - a[0]) * nx + (cz - a[2]) * nz > 0)
						{
							nx = -nx;
							nz = -nz;
						}
						DoorRing bite;
						bite.ring = { a, b, { b[0] + eat * nx, b[1], b[2] + eat * nz }, { a[0] + eat * nx, a[1], a[2] + eat * nz } };
						bite.lo = d.lo;
						bite.hi = d.hi;
						bite.key = key;
						bite.data = kSlabRest;
						for (native::Mesh* mesh : { &world, interior })
						{
							if (mesh == nullptr || cutDoorStrip(*mesh, bite, 0.0, true, 1.0) == 0)
								continue;
							std::vector<char> gone(mesh->faces.size(), 0);
							for (std::size_t f = 0; f < mesh->faces.size(); ++f)
								if (mesh->faces[f].data == kSlabRest)
								{
									gone[f] = 1;
									++eaten;
								}
							dropFaces(*mesh, gone);
						}
					}
				}
			}
			else if (doorLog() >= 1)
				std::fprintf(stderr, "door slab %llu of %s: NOT CUT, band %.1f .. %.1f\n", static_cast<unsigned long long>(key), building.id.c_str(), d.lo, d.hi);
			linksNear("after");
		}
		// A link has two sides. The two sides of a building are generated apart, and a doorway's edge can come out linked on the zone's side
		// alone (35,10/6: the door's face ends 1.4 u before the doorway, so nothing above gave the interior's edge its link, and the building was
		// cut off; kenshi-ffmi.73). With the doors made, an open edge of the interior that lies end for end on a linked open edge of the zone
		// is linked too.
		if (interior != nullptr)
		{
			constexpr double lattice = 1.0 / 64.0;
			for (native::Edge& in : interior->edges)
			{
				if (in.linked || in.oppositeFace >= 0)
					continue;
				const auto& a = interior->vertices[in.a];
				const auto& b = interior->vertices[in.b];
				for (const native::Edge& out : world.edges)
				{
					if (!out.linked || out.oppositeFace >= 0)
						continue;
					const auto& p = world.vertices[out.b];
					const auto& q = world.vertices[out.a];
					if (std::hypot(a[0] - p[0], a[2] - p[2]) > lattice || std::hypot(b[0] - q[0], b[2] - q[2]) > lattice || std::abs(a[1] - p[1]) > 0.1 || std::abs(b[1] - q[1]) > 0.1)
						continue;
					in.linked = true;
					++relinked;
					if (doorLog() >= 1)
						std::fprintf(stderr, "door link of %s: interior edge %.3f %.3f %.3f -> %.3f %.3f %.3f takes the zone's link\n", building.id.c_str(), a[0], a[1], a[2], b[0], b[1], b[2]);
					break;
				}
			}
		}
	}
	if (doorLog() >= 1)
		std::fprintf(stderr, "door slab: %zu doors, %zu pieces replaced, %zu corners, %zu crumbs dropped, %zu with no ring, %zu pieces beside a door's face dropped, %zu interior edges took the zone's link, %zu pieces eaten past a face's short ends\n", made[0], made[1], made[2], made[3], noRing, dropped, relinked, eaten);
	return cut;
}

} // namespace knav
