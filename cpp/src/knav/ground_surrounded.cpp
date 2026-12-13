#include <cstdlib>
#include "knav/ground.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

// ground::removeSurroundedVertices (kenshi-ffmi.31): see ground.hpp.

namespace knav::ground
{

namespace
{

using V3 = std::array<double, 3>;

// An edge of an editable face: from corner `a` to the next edge's `a`. The opposite is named by its face and the corner it starts at, so it
// survives the faces round it being replaced.
struct SEdge
{
	std::uint32_t a = 0;
	std::uint8_t flags = 0;
	bool linked = false;
	std::int32_t oppFace = -1;
	std::uint32_t oppA = 0;
};

struct SFace
{
	std::vector<SEdge> e;
	native::Face proto;	// data, top, door
	bool alive = true;
};

bool sameClass(const native::Face& a, const native::Face& b)
{
	return a.data == b.data && a.top == b.top && a.door == b.door && a.floor == b.floor && a.stairTop == b.stairTop;
}

double cross(const V3& a, const V3& b, const V3& c)
{
	return (b[0] - a[0]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[0] - a[0]);
}

double dist(const V3& a, const V3& b)
{
	return std::hypot(b[0] - a[0], b[2] - a[2]);
}

// A convex polygon's width: the least, over its edges, of the farthest corner from the edge's line.
double width(const std::vector<V3>& pts)
{
	double best = 1e300;
	for (std::size_t i = 0; i < pts.size(); ++i)
	{
		const V3& a = pts[i], & b = pts[(i + 1) % pts.size()];
		const double len = dist(a, b);
		if (len < 1e-12)
			continue;
		double far = 0;
		for (const V3& p : pts)
			far = std::max(far, std::fabs(cross(a, b, p)) / len);
		best = std::min(best, far);
	}
	return best;
}

// The tangent of a triangle's slope. A triangle under half a unit wide has none (0): its normal is the heights' rounding, and it covers nothing a
// walker's slope could be read from.
double slopeTan(const V3& a, const V3& b, const V3& c)
{
	const double longest = std::max({ dist(a, b), dist(b, c), dist(c, a) });
	if (longest < 1e-9 || std::fabs(cross(a, b, c)) / longest < 0.5)
		return 0;
	const double ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2], vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
	const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
	return std::fabs(ny) < 1e-12 ? 1e300 : std::hypot(nx, nz) / std::fabs(ny);
}

// Ear clipping of a simple loop wound `sign` (the sign of its plan area) into triangles with area, as indices into `pts`. An ear turns the loop's
// way and holds no other corner strictly inside or on its diagonal (a corner on the loop's own two edges is a straight corner: no block). The ear
// with the most area for its longest edge goes first. False when no ear is left.
bool earClip(const std::vector<V3>& pts, double sign, std::vector<std::array<int, 3>>& tris)
{
	std::vector<int> idx(pts.size());
	for (std::size_t i = 0; i < idx.size(); ++i)
		idx[i] = (int)i;
	while (idx.size() > 3)
	{
		int best = -1;
		double bestScore = 0;
		for (std::size_t q = 0; q < idx.size(); ++q)
		{
			const int i0 = idx[(q + idx.size() - 1) % idx.size()], i1 = idx[q], i2 = idx[(q + 1) % idx.size()];
			const V3& a = pts[i0], & b = pts[i1], & c = pts[i2];
			const double cr = sign * cross(a, b, c);
			if (cr <= 1e-9)
				continue;
			bool blocked = false;
			for (const int j : idx)
				if (j != i0 && j != i1 && j != i2 && sign * cross(a, b, pts[j]) > 1e-9 && sign * cross(b, c, pts[j]) > 1e-9 && sign * cross(c, a, pts[j]) > -1e-9)
				{
					blocked = true;
					break;
				}
			if (blocked)
				continue;
			const double longest = std::max({ dist(a, b), dist(b, c), dist(c, a) });
			const double score = cr / (longest * longest);
			if (best < 0 || score > bestScore)
			{
				best = (int)q;
				bestScore = score;
			}
		}
		if (best < 0)
			return false;
		tris.push_back({ idx[(best + idx.size() - 1) % idx.size()], idx[best], idx[(best + 1) % idx.size()] });
		idx.erase(idx.begin() + best);
	}
	if (sign * cross(pts[idx[0]], pts[idx[1]], pts[idx[2]]) <= 1e-9)
		return false;
	tris.push_back({ idx[0], idx[1], idx[2] });
	return true;
}

// The triangles merged pairwise across the longest shared edge while the union stays convex (a straight corner is allowed) with at most
// `maxCorners` corners.
std::vector<std::vector<int>> mergeConvex(const std::vector<V3>& pts, double sign, const std::vector<std::array<int, 3>>& tris, std::size_t maxCorners)
{
	std::vector<std::vector<int>> polys;
	for (const std::array<int, 3>& t : tris)
		polys.push_back({ t[0], t[1], t[2] });
	for (;;)
	{
		double bestLen = -1;
		std::size_t bi = 0, bj = 0;
		std::vector<int> bestPoly;
		for (std::size_t i = 0; i < polys.size(); ++i)
			for (std::size_t j = i + 1; j < polys.size(); ++j)
			{
				const std::vector<int>& a = polys[i], & b = polys[j];
				if (a.size() + b.size() - 2 > maxCorners)
					continue;
				for (std::size_t x = 0; x < a.size(); ++x)
					for (std::size_t y = 0; y < b.size(); ++y)
					{
						if (a[x] != b[(y + 1) % b.size()] || a[(x + 1) % a.size()] != b[y])
							continue;
						const double len = dist(pts[a[x]], pts[a[(x + 1) % a.size()]]);
						if (len <= bestLen)
							continue;
						// a from the shared edge's end round to its start, then b from there round to the end
						std::vector<int> m;
						for (std::size_t t = 1; t < a.size(); ++t)
							m.push_back(a[(x + t) % a.size()]);
						for (std::size_t t = 1; t < b.size(); ++t)
							m.push_back(b[(y + t) % b.size()]);
						bool ok = true;
						for (std::size_t t = 0; t < m.size() && ok; ++t)
						{
							ok = sign * cross(pts[m[(t + m.size() - 1) % m.size()]], pts[m[t]], pts[m[(t + 1) % m.size()]]) >= -1e-12;
							for (std::size_t u = t + 1; u < m.size() && ok; ++u)
								ok = m[t] != m[u];
						}
						if (!ok)
							continue;
						bestLen = len;
						bi = i;
						bj = j;
						bestPoly = std::move(m);
					}
			}
		if (bestLen < 0)
			return polys;
		polys[bi] = std::move(bestPoly);
		polys.erase(polys.begin() + (std::ptrdiff_t)bj);
	}
}

// The triangles' height at a plan point; false when it lies in none.
bool heightAt(const std::vector<V3>& pts, double sign, const std::vector<std::array<int, 3>>& tris, double x, double z, double& h)
{
	const V3 p = { x, 0, z };
	for (const std::array<int, 3>& t : tris)
	{
		const V3& a = pts[t[0]], & b = pts[t[1]], & c = pts[t[2]];
		const double den = sign * cross(a, b, c);
		const double wa = sign * cross(b, c, p), wb = sign * cross(c, a, p), wc = sign * cross(a, b, p);
		if (den <= 1e-12 || wa < -1e-9 || wb < -1e-9 || wc < -1e-9)
			continue;
		h = (wa * a[1] + wb * b[1] + wc * c[1]) / den;
		return true;
	}
	return false;
}

struct Ghost
{
	double x, y, z;
	native::Face proto;
};

// Whether the plan point is inside the loop (even-odd; the loop need not be convex).
bool inside(const std::vector<V3>& pts, double x, double z)
{
	bool in = false;
	for (std::size_t i = 0, j = pts.size() - 1; i < pts.size(); j = i++)
		if ((pts[i][2] > z) != (pts[j][2] > z) && x < pts[j][0] + (z - pts[j][2]) * (pts[i][0] - pts[j][0]) / (pts[i][2] - pts[j][2]))
			in = !in;
	return in;
}

// Whether the loop's two edges at corner `at` cross none of its other edges (the ones next to them aside).
bool cornerClear(const std::vector<V3>& pts, std::size_t at)
{
	const std::size_t n = pts.size();
	for (const std::size_t e : { (at + n - 1) % n, at })
	{
		const V3& a = pts[e], & b = pts[(e + 1) % n];
		for (std::size_t o = 0; o < n; ++o)
		{
			if (o == e || (o + 1) % n == e || (e + 1) % n == o)
				continue;
			const V3& c = pts[o], & d = pts[(o + 1) % n];
			const double o1 = cross(a, b, c), o2 = cross(a, b, d), o3 = cross(c, d, a), o4 = cross(c, d, b);
			if ((o1 > 0) != (o2 > 0) && (o3 > 0) != (o4 > 0))
				return false;
		}
	}
	return true;
}

} // namespace

SurroundedStats removeSurroundedVertices(native::Mesh& m, const SurroundedParams& prm)
{
	SurroundedStats st;
	st.facesBefore = st.facesAfter = m.faces.size();
	std::vector<SFace> faces(m.faces.size());
	std::vector<std::vector<std::uint32_t>> held(m.vertices.size());	// the faces that hold a vertex (dead ones stay listed)
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		faces[f].proto = m.faces[f];
		for (std::uint32_t k = 0; k < m.faces[f].numEdges; ++k)
		{
			const native::Edge& e = m.edges[m.faces[f].startEdge + k];
			const bool paired = e.oppositeFace >= 0 && e.oppositeEdge >= 0;
			faces[f].e.push_back({ e.a, e.flags, e.linked, paired ? e.oppositeFace : -1, paired ? m.edges[(std::size_t)e.oppositeEdge].a : 0 });
			held[e.a].push_back((std::uint32_t)f);
		}
	}
	const auto cornerOf = [&](const SFace& face, std::uint32_t v)
	{
		int at = -1;
		for (std::size_t k = 0; k < face.e.size(); ++k)
			if (face.e[k].a == v)
			{
				if (at >= 0)
					return -1;	// a pinch: the face holds the vertex twice
				at = (int)k;
			}
		return at;
	};
	const auto tauOf = [&](const native::Face& proto) { return proto.top || proto.door != 0 || proto.data == 4 || proto.data == 5 ? prm.topHeight : prm.groundHeight; };
	const double slopeLimit = std::tan(prm.slopeDeg * 3.14159265358979323846 / 180.0);
	std::unordered_map<std::uint64_t, std::vector<Ghost>> ghosts;	// the vertices removed, by 32 u cell
	const auto cellKey = [](double x, double z)
	{
		return ((std::uint64_t)(std::uint32_t)(std::int32_t)std::floor(x / 32.0) << 32) | (std::uint32_t)(std::int32_t)std::floor(z / 32.0);
	};

	struct Spoke
	{
		std::uint32_t face;
		int corner;
	};
	struct Group
	{
		native::Face proto;
		std::vector<std::uint32_t> ring;	// vertices, in the faces' winding; an open chain when there are two groups (closed by the new seam edge)
		std::vector<SEdge> ringEdge;	// the edge leaving ring[i] (none for the last of an open chain)
		std::vector<std::uint32_t> ringFace;	// the face that held it
		std::vector<V3> pts;
		double sign = 1;
		std::vector<std::array<int, 3>> tris;
		std::vector<std::vector<int>> polys;
	};

	std::vector<std::uint8_t> straightened(m.vertices.size(), 0);	// wall corners a nudge put on the line of their two wall neighbours

	const auto tryRemove = [&](std::uint32_t v) -> bool
	{
		// the faces round v, in order; every spoke an ordinary shared edge on the same two vertices
		std::vector<std::uint32_t> ids;
		for (const std::uint32_t f : held[v])
			if (faces[f].alive && std::find(ids.begin(), ids.end(), f) == ids.end())
				ids.push_back(f);
		const bool wall = straightened[v] != 0;	// then: a fan from its wall edge out to its wall edge in, closed by one wall edge
		if (ids.empty() || (ids.size() < 2 && !wall))
			return false;
		if (wall && ids.size() == 1)
		{
			// one face holds it: the corner goes, the wall edge into it runs on
			SFace& f = faces[ids[0]];
			const int i = cornerOf(f, v);
			if (i < 0 || f.e.size() <= 3)
				return false;
			f.e.erase(f.e.begin() + i);
			++st.wallCorners;
			return true;
		}
		if (ids.size() == 2 && !wall)
		{
			// a straight corner two faces share along one line (where the lattice pass led an edge over a tile line): it leaves both faces and
			// the edge is whole again; the lattice pass after this one puts back what the tiles need
			SFace& f = faces[ids[0]], & g = faces[ids[1]];
			const int i = cornerOf(f, v), j = cornerOf(g, v);
			if (i >= 0 && j >= 0 && f.e.size() > 3 && g.e.size() > 3)
			{
				const int fn = (int)f.e.size(), gn = (int)g.e.size();
				SEdge& fin = f.e[(std::size_t)((i + fn - 1) % fn)], & fout = f.e[(std::size_t)i], & gin = g.e[(std::size_t)((j + gn - 1) % gn)], & gout = g.e[(std::size_t)j];
				const std::uint32_t fnext = f.e[(std::size_t)((i + 1) % fn)].a, gnext = g.e[(std::size_t)((j + 1) % gn)].a;
				const V3& a = m.vertices[fin.a], & b = m.vertices[fnext], & at = m.vertices[v];
				const double len = dist(a, b);
				if (fnext == gin.a && gnext == fin.a && !fin.linked && !fout.linked && !gin.linked && !gout.linked
					&& fin.oppFace == (std::int32_t)ids[1] && fout.oppFace == (std::int32_t)ids[1] && gin.oppFace == (std::int32_t)ids[0] && gout.oppFace == (std::int32_t)ids[0]
					&& len > 1e-9 && std::fabs(cross(a, b, at)) / len <= prm.straight)
				{
					const double t = ((at[0] - a[0]) * (b[0] - a[0]) + (at[2] - a[2]) * (b[2] - a[2])) / (len * len);
					if (t > 0 && t < 1 && std::fabs(a[1] + t * (b[1] - a[1]) - at[1]) <= std::min(tauOf(f.proto), tauOf(g.proto)))
					{
						fin.oppA = gin.a;
						gin.oppA = fin.a;
						f.e.erase(f.e.begin() + i);
						g.e.erase(g.e.begin() + j);
						++st.straight;
						return true;
					}
				}
			}
		}
		std::vector<Spoke> order;
		std::uint32_t first = ids[0];
		for (const std::uint32_t f : ids)
		{
			const int i = cornerOf(faces[f], v);
			if (wall && i >= 0 && faces[f].e[(std::size_t)i].oppFace < 0)
				first = f;	// the face of the wall edge out
		}
		std::uint8_t wallFlags = 0;
		for (std::uint32_t cur = first;;)
		{
			const SFace& face = faces[cur];
			const int i = cornerOf(face, v);
			if (i < 0 || order.size() >= ids.size())
				return false;
			const int n = (int)face.e.size();
			const SEdge& out = face.e[(std::size_t)i], & in = face.e[(std::size_t)((i + n - 1) % n)];
			if (out.linked || in.linked || ((out.oppFace < 0) != (wall && order.empty())))
				return false;
			if (wall && order.empty())
				wallFlags = out.flags;
			if (in.oppFace < 0)
			{
				if (!wall || in.flags != wallFlags)
					return false;
				order.push_back({ cur, i });
				break;	// the wall edge in: the fan's end
			}
			const SFace& across = faces[(std::size_t)in.oppFace];
			const int j = across.alive ? cornerOf(across, v) : -1;
			if (j < 0 || across.e[(std::size_t)j].oppFace != (std::int32_t)cur || across.e[(std::size_t)((j + 1) % (int)across.e.size())].a != in.a)
				return false;
			order.push_back({ cur, i });
			cur = (std::uint32_t)in.oppFace;
			if (cur == first)
				break;
		}
		if (order.size() != ids.size())
			return false;
		const int n = (int)order.size();
		std::vector<int> breaks;
		for (int i = wall ? 1 : 0; i < n; ++i)
			if (!sameClass(faces[order[(std::size_t)i].face].proto, faces[order[(std::size_t)((i + n - 1) % n)].face].proto))
				breaks.push_back(i);
		if ((breaks.size() != 0 && breaks.size() != 2) || (wall && !breaks.empty()))
			return false;
		std::vector<Group> groups(breaks.empty() ? 1 : 2);
		for (std::size_t g = 0; g < groups.size(); ++g)
		{
			Group& grp = groups[g];
			const int from = breaks.empty() ? 0 : breaks[g], count = breaks.empty() ? n : (g == 0 ? breaks[1] - breaks[0] : n - (breaks[1] - breaks[0]));
			grp.proto = faces[order[(std::size_t)from].face].proto;
			for (int t = 0; t < count; ++t)
			{
				const Spoke& s = order[(std::size_t)((from + t) % n)];
				const SFace& face = faces[s.face];
				const int fn = (int)face.e.size();
				// the face's corners from the one after v to the one before it; the last is the next face's first
				for (int k = 1; k < fn; ++k)
				{
					const SEdge& e = face.e[(std::size_t)((s.corner + k) % fn)];
					if (k == 1 && !grp.ring.empty())
					{
						if (grp.ring.back() != e.a)
							return false;
						grp.ringEdge.back() = e;
						grp.ringFace.back() = s.face;
						continue;
					}
					grp.ring.push_back(e.a);
					grp.ringEdge.push_back(e);
					grp.ringFace.push_back(s.face);
				}
			}
			if (breaks.empty() && !wall)
			{
				if (grp.ring.size() < 2 || grp.ring.back() != grp.ring.front())
					return false;
				grp.ring.pop_back();
				grp.ringEdge.pop_back();
				grp.ringFace.pop_back();
			}
			if (grp.ring.size() < 3 || grp.ring.size() > prm.maxRing)
				return false;
			for (std::size_t a = 0; a < grp.ring.size(); ++a)
				for (std::size_t b = a + 1; b < grp.ring.size(); ++b)
					if (grp.ring[a] == grp.ring[b])
						return false;
			// an edge of the hole's outline that pairs with a face of the hole (a step between two of them): left alone
			const std::size_t outline = breaks.empty() && !wall ? grp.ring.size() : grp.ring.size() - 1;
			for (std::size_t a = 0; a < outline; ++a)
				for (const Spoke& s : order)
					if (grp.ringEdge[a].oppFace == (std::int32_t)s.face)
						return false;
			for (const std::uint32_t r : grp.ring)
				grp.pts.push_back(m.vertices[r]);
		}
		const V3 at = m.vertices[v];
		if (wall)
		{
			// still on the chord of its two wall neighbours (the nudge put it there), at the chord's height
			const V3& a = groups[0].pts.back(), & b = groups[0].pts.front();
			const double len = dist(a, b);
			if (len < 1e-9 || std::fabs(cross(a, b, at)) / len > prm.straight)
				return false;
			const double t = ((at[0] - a[0]) * (b[0] - a[0]) + (at[2] - a[2]) * (b[2] - a[2])) / (len * len);
			if (t <= 0 || t >= 1 || std::fabs(a[1] + t * (b[1] - a[1]) - at[1]) > tauOf(groups[0].proto))
				return false;
		}
		if (groups.size() == 2)
		{
			// a seam vertex: on the chord of its two seam neighbours within the seam tolerance, at the chord's height within the tighter class's
			const V3& a = groups[0].pts.front(), & b = groups[0].pts.back();
			const double len = dist(a, b);
			if (len < 1e-9 || std::fabs(cross(a, b, at)) / len > prm.seam)
				return false;
			const double t = ((at[0] - a[0]) * (b[0] - a[0]) + (at[2] - a[2]) * (b[2] - a[2])) / (len * len);
			if (t <= 0 || t >= 1 || std::fabs(a[1] + t * (b[1] - a[1]) - at[1]) > std::min(tauOf(groups[0].proto), tauOf(groups[1].proto)))
				return false;
			if (groups[1].ring.front() != groups[0].ring.back() || groups[1].ring.back() != groups[0].ring.front())
				return false;
		}
		// what is there now: the faces' count, least width and steepest fan triangle
		double oldWidth = 1e300;
		std::vector<double> oldSlope(groups.size(), 0.0);	// per class: a top's ramp is no licence for the ground beside it
		for (const Spoke& s : order)
		{
			std::vector<V3> pts;
			for (const SEdge& e : faces[s.face].e)
				pts.push_back(m.vertices[e.a]);
			oldWidth = std::min(oldWidth, width(pts));
			const std::size_t g = sameClass(faces[s.face].proto, groups[0].proto) ? 0 : 1;
			for (std::size_t k = 1; k + 1 < pts.size(); ++k)
				oldSlope[g] = std::max(oldSlope[g], slopeTan(pts[0], pts[k], pts[k + 1]));
		}
		std::size_t newCount = 0;
		double newWidth = 1e300;
		for (Group& grp : groups)
		{
			double twice = 0;
			for (std::size_t i = 0; i < grp.pts.size(); ++i)
				twice += grp.pts[i][0] * grp.pts[(i + 1) % grp.pts.size()][2] - grp.pts[(i + 1) % grp.pts.size()][0] * grp.pts[i][2];
			grp.sign = twice < 0 ? -1.0 : 1.0;
			if (!earClip(grp.pts, grp.sign, grp.tris))
				return false;
			const double tau = tauOf(grp.proto);
			double h = 0;
			if (groups.size() == 1 && !wall && (!heightAt(grp.pts, grp.sign, grp.tris, at[0], at[2], h) || std::fabs(h - at[1]) > tau))
				return false;
			// the vertices removed before from this class that lie in the hole stay within the tolerance too
			double x0 = 1e300, x1 = -1e300, z0 = 1e300, z1 = -1e300;
			for (const V3& p : grp.pts)
			{
				x0 = std::min(x0, p[0]);
				x1 = std::max(x1, p[0]);
				z0 = std::min(z0, p[2]);
				z1 = std::max(z1, p[2]);
			}
			for (double cx = std::floor(x0 / 32.0); cx <= std::floor(x1 / 32.0); ++cx)
				for (double cz = std::floor(z0 / 32.0); cz <= std::floor(z1 / 32.0); ++cz)
				{
					const auto found = ghosts.find(cellKey(cx * 32.0, cz * 32.0));
					if (found == ghosts.end())
						continue;
					for (const Ghost& gh : found->second)
						if (sameClass(gh.proto, grp.proto) && heightAt(grp.pts, grp.sign, grp.tris, gh.x, gh.z, h) && std::fabs(h - gh.y) > tau)
							return false;
				}
			grp.polys = mergeConvex(grp.pts, grp.sign, grp.tris, prm.maxCorners);
			newCount += grp.polys.size();
			for (const std::vector<int>& poly : grp.polys)
			{
				std::vector<V3> pts;
				for (const int i : poly)
					pts.push_back(grp.pts[(std::size_t)i]);
				newWidth = std::min(newWidth, width(pts));
				// the fan the tile's polygon is read by: no steeper than the walkable slope, or than what it replaces (by 1 %: a seam corner
				// moved onto its chord tilts a ramp that much)
				for (std::size_t k = 1; k + 1 < pts.size(); ++k)
					if (slopeTan(pts[0], pts[k], pts[k + 1]) > std::max(oldSlope[&grp - groups.data()] * 1.01, slopeLimit))
						return false;
			}
		}
		// no more faces than before (the vertex is one corner less for each face that held it) and no new needle, or as many faces with the
		// thinnest needle wider
		const std::size_t oldCount = order.size();
		if (!(newCount <= oldCount && newWidth >= std::min(oldWidth, prm.needle)) && !(newCount == oldCount && oldWidth < prm.needle && newWidth > oldWidth + 1e-9))
			return false;

		// commit: the new faces, their outline edges as they were, the inner edges and the new seam edge paired among themselves
		// an inner edge takes a spoke's flags (the first face's edge into v; its edge out is the wall's when v is a wall corner)
		const SFace& lead = faces[order[0].face];
		const std::uint8_t innerFlags = wall ? lead.e[(std::size_t)((order[0].corner + (int)lead.e.size() - 1) % (int)lead.e.size())].flags : lead.e[(std::size_t)order[0].corner].flags;
		struct Made
		{
			std::uint32_t face;
			std::size_t edge;
		};
		std::unordered_map<std::uint64_t, Made> inner;	// a << 32 | b -> the new edge
		const std::size_t firstNew = faces.size();
		for (const Spoke& sp : order)
			faces[sp.face].alive = false;
		for (const Group& grp : groups)
			ghosts[cellKey(at[0], at[2])].push_back({ at[0], at[1], at[2], grp.proto });
		for (const Group& grp : groups)
		{
			const int rn = (int)grp.ring.size();
			for (const std::vector<int>& poly : grp.polys)
			{
				SFace made;
				made.proto = grp.proto;
				const std::uint32_t id = (std::uint32_t)faces.size();
				for (std::size_t k = 0; k < poly.size(); ++k)
				{
					const int i = poly[k], j = poly[(k + 1) % poly.size()];
					// along the outline (the ring runs in the faces' winding, as the polygon does), but the open chain's closing edge
					const bool onOutline = j == (i + 1) % rn && ((groups.size() == 1 && !wall) || i != rn - 1);
					if (onOutline)
					{
						made.e.push_back(grp.ringEdge[(std::size_t)i]);
						continue;
					}
					if (wall && i == rn - 1 && j == 0)
					{
						made.e.push_back({ grp.ring[(std::size_t)i], wallFlags, false, -1, 0 });	// the one wall edge where there were two
						continue;
					}
					made.e.push_back({ grp.ring[(std::size_t)i], innerFlags, false, -1, 0 });
					inner[((std::uint64_t)grp.ring[(std::size_t)i] << 32) | grp.ring[(std::size_t)j]] = { id, k };
				}
				faces.push_back(std::move(made));
			}
		}
		for (const auto& [key, made] : inner)
		{
			const std::uint32_t a = (std::uint32_t)(key >> 32), b = (std::uint32_t)key;
			const auto twin = inner.find(((std::uint64_t)b << 32) | a);
			if (twin == inner.end())
				continue;	// cannot happen: every inner edge has two sides
			faces[made.face].e[made.edge].oppFace = (std::int32_t)twin->second.face;
			faces[made.face].e[made.edge].oppA = b;
		}
		// the faces across the outline now pair with the new faces
		for (std::size_t f = firstNew; f < faces.size(); ++f)
			for (const SEdge& e : faces[f].e)
			{
				held[e.a].push_back((std::uint32_t)f);
				if (e.oppFace < 0 || (std::size_t)e.oppFace >= firstNew)
					continue;
				for (SEdge& o : faces[(std::size_t)e.oppFace].e)
					if (o.a == e.oppA && o.oppFace >= 0 && o.oppA == e.a && !faces[(std::size_t)o.oppFace].alive)
						o.oppFace = (std::int32_t)f;
			}
		st.wallCorners += wall;
		return true;
	};

	// Two faces of one class with one ordinary shared edge become one face when the union is convex with at most maxCorners corners: the edge
	// between them is no corner's business (and where it crossed a tile line, neither is the corner the lattice pass put there). The height
	// and slope conditions are below, per fan.
	const auto tryMerge = [&](std::uint32_t f, std::size_t i) -> bool
	{
		const SFace& a = faces[f];
		const SEdge& shared = a.e[i];
		if (shared.linked || shared.oppFace < 0 || (std::uint32_t)shared.oppFace == f)
			return false;
		const std::uint32_t g = (std::uint32_t)shared.oppFace;
		const SFace& b = faces[g];
		if (!b.alive || !sameClass(a.proto, b.proto) || a.e.size() + b.e.size() - 2 > prm.maxCorners)
			return false;
		const std::size_t an = a.e.size(), bn = b.e.size();
		std::size_t j = bn, pairs = 0;
		for (std::size_t k = 0; k < bn; ++k)
		{
			pairs += b.e[k].oppFace == (std::int32_t)f;
			if (b.e[k].oppFace == (std::int32_t)f && b.e[k].a == a.e[(i + 1) % an].a && b.e[(k + 1) % bn].a == shared.a && !b.e[k].linked)
				j = k;
		}
		for (std::size_t k = 0; k < an; ++k)
			pairs += a.e[k].oppFace == (std::int32_t)g;
		if (j == bn || pairs != 2)
			return false;	// more than the one edge between them (a chain, or a step pair elsewhere): left to the vertex removal
		SFace made;
		made.proto = a.proto;
		for (std::size_t t = 1; t < an; ++t)
			made.e.push_back(a.e[(i + t) % an]);
		for (std::size_t t = 1; t < bn; ++t)
			made.e.push_back(b.e[(j + t) % bn]);
		std::vector<V3> pts, apts, bpts;
		for (const SEdge& e : made.e)
			pts.push_back(m.vertices[e.a]);
		for (const SEdge& e : a.e)
			apts.push_back(m.vertices[e.a]);
		for (const SEdge& e : b.e)
			bpts.push_back(m.vertices[e.a]);
		const auto signOf = [](const std::vector<V3>& p)
		{
			double twice = 0;
			for (std::size_t k = 0; k < p.size(); ++k)
				twice += p[k][0] * p[(k + 1) % p.size()][2] - p[(k + 1) % p.size()][0] * p[k][2];
			return twice < 0 ? -1.0 : 1.0;
		};
		const double sign = signOf(pts);
		for (std::size_t k = 0; k < pts.size(); ++k)
		{
			// The union must be strictly convex: Detour assumes convex polygons, and a 0.01 u dent broke dtNavMeshQuery::raycast and straightWalk
			// on route hub_720815 (kenshi-k16.7.389). Only a corner exactly on the chord of its neighbours is straight (lattice coordinates).
			const V3& before = pts[(k + pts.size() - 1) % pts.size()], & after = pts[(k + 1) % pts.size()];
			if (sign * cross(before, pts[k], after) < -1e-12)
				return false;
			for (std::size_t u = k + 1; u < pts.size(); ++u)
				if (made.e[k].a == made.e[u].a)
					return false;
		}
		// The tile reads the union by a fan from one of its corners, which one is not ours to say: for every fan, the surface along the edge
		// that goes (its middle and quarter points; the edge was a line of both faces) stays within the class's tolerance, and so does every
		// vertex removed there before. No fan is steeper than the walkable slope or than the two faces were.
		const double tau = tauOf(a.proto);
		const V3& p = m.vertices[shared.a], & q = m.vertices[a.e[(i + 1) % an].a];
		double oldSlope = 0;
		for (const std::vector<V3>* old : { &apts, &bpts })
			for (std::size_t k = 1; k + 1 < old->size(); ++k)
				oldSlope = std::max(oldSlope, slopeTan((*old)[0], (*old)[k], (*old)[k + 1]));
		double x0 = 1e300, x1 = -1e300, z0 = 1e300, z1 = -1e300;
		for (const V3& c : pts)
		{
			x0 = std::min(x0, c[0]);
			x1 = std::max(x1, c[0]);
			z0 = std::min(z0, c[2]);
			z1 = std::max(z1, c[2]);
		}
		const int pn = (int)pts.size();
		for (int from = 0; from < pn; ++from)
		{
			std::vector<std::array<int, 3>> fan;
			for (int k = 1; k + 1 < pn; ++k)
			{
				fan.push_back({ from, (from + k) % pn, (from + k + 1) % pn });
				if (slopeTan(pts[(std::size_t)from], pts[(std::size_t)((from + k) % pn)], pts[(std::size_t)((from + k + 1) % pn)]) > std::max(oldSlope * 1.01, slopeLimit))
					return false;
			}
			double h = 0;
			for (const double t : { 0.25, 0.5, 0.75 })
				if (heightAt(pts, sign, fan, p[0] + t * (q[0] - p[0]), p[2] + t * (q[2] - p[2]), h) && std::fabs(h - (p[1] + t * (q[1] - p[1]))) > tau)
					return false;
			for (double cx = std::floor(x0 / 32.0); cx <= std::floor(x1 / 32.0); ++cx)
				for (double cz = std::floor(z0 / 32.0); cz <= std::floor(z1 / 32.0); ++cz)
				{
					const auto found = ghosts.find(cellKey(cx * 32.0, cz * 32.0));
					if (found == ghosts.end())
						continue;
					for (const Ghost& gh : found->second)
						if (sameClass(gh.proto, made.proto) && heightAt(pts, sign, fan, gh.x, gh.z, h) && std::fabs(h - gh.y) > tau)
							return false;
				}
		}
		// commit: the two faces go, the faces across their other edges pair with the new one
		faces[f].alive = false;
		faces[g].alive = false;
		const std::uint32_t id = (std::uint32_t)faces.size();
		faces.push_back(std::move(made));
		for (const SEdge& e : faces[id].e)
		{
			held[e.a].push_back(id);
			if (e.oppFace < 0)
				continue;
			for (SEdge& o : faces[(std::size_t)e.oppFace].e)
				if (o.a == e.oppA && o.oppFace >= 0 && o.oppA == e.a && !faces[(std::size_t)o.oppFace].alive)
					o.oppFace = (std::int32_t)id;
		}
		return true;
	};

	// The nudge (user 2026-12-01): a wall point that is on a tile line is where the line happens to cross the wall, no corner of anything. When the
	// wall segment next to it, run on past its far corner S, meets the tile line within prm.nudge of the point (along the tile line) and S is
	// within prm.nudgeReach of the tile line, the point slides along the tile line to there: S is then a straight wall corner and goes (tryRemove),
	// and the tile cut leaves no shard between S and the line. Ground is only given up, never gained (the new point lies in a face that held the old
	// one); a point with a link on any of its edges stays, and so does one on two tile lines.
	if (prm.tiles.size > 0 && prm.nudge > 0)
	{
		const auto onLine = [&](double v, double origin) { return std::fabs((v - origin) / prm.tiles.size - std::round((v - origin) / prm.tiles.size)) * prm.tiles.size < 1e-6; };
		struct Walls
		{
			bool ok = false;
			std::uint32_t before = 0, after = 0;	// the wall runs before -> v -> after
			std::uint8_t flagsIn = 0, flagsOut = 0;
		};
		// the two wall edges at a vertex: one in, one out, and no link on any edge there
		const auto wallsAt = [&](std::uint32_t v)
		{
			Walls w;
			int ins = 0, outs = 0;
			std::vector<std::uint32_t> seen;
			for (const std::uint32_t f : held[v])
			{
				if (!faces[f].alive || std::find(seen.begin(), seen.end(), f) != seen.end())
					continue;
				seen.push_back(f);
				const SFace& face = faces[f];
				const int i = cornerOf(face, v), n = (int)face.e.size();
				if (i < 0)
					return Walls{};
				const SEdge& out = face.e[(std::size_t)i], & in = face.e[(std::size_t)((i + n - 1) % n)];
				if (out.linked || in.linked)
					return Walls{};
				if (out.oppFace < 0)
				{
					++outs;
					w.after = face.e[(std::size_t)((i + 1) % n)].a;
					w.flagsOut = out.flags;
				}
				if (in.oppFace < 0)
				{
					++ins;
					w.before = in.a;
					w.flagsIn = in.flags;
				}
			}
			w.ok = ins == 1 && outs == 1 && w.flagsIn == w.flagsOut && w.before != w.after;
			return w;
		};
		for (std::uint32_t b = 0; b < m.vertices.size(); ++b)
		{
			const V3 at = m.vertices[b];
			const bool onX = onLine(at[0], prm.tiles.x0), onZ = onLine(at[2], prm.tiles.z0);
			if (onX == onZ || held[b].empty() || straightened[b])
				continue;
			const Walls wb = wallsAt(b);
			if (!wb.ok)
				continue;
			const int axis = onX ? 0 : 2, along = onX ? 2 : 0;	// the tile line holds `axis`; the point slides in `along`
			double bestShift = 1e300;
			V3 bestTo = at;
			std::uint32_t bestS = 0;
			for (const bool back : { true, false })
			{
				const std::uint32_t sv = back ? wb.before : wb.after;
				const V3& S = m.vertices[sv];
				if (straightened[sv] || onLine(S[0], prm.tiles.x0) || onLine(S[2], prm.tiles.z0) || std::fabs(S[axis] - at[axis]) > prm.nudgeReach)
					continue;
				const Walls ws = wallsAt(sv);
				if (!ws.ok || ws.flagsIn != wb.flagsIn || (back ? ws.after : ws.before) != b)
					continue;
				const V3& far = m.vertices[back ? ws.before : ws.after];
				const double run = S[axis] - far[axis], len = dist(far, S);
				if (std::fabs(run) < 1e-9 || len < 1e-9)
					continue;
				const double t = (at[axis] - far[axis]) / run;
				if (t <= 1)
					continue;	// the tile line is not past S on that segment's line
				V3 to = at;
				to[along] = std::round((far[along] + t * (S[along] - far[along])) / prm.lattice) * prm.lattice;
				to[1] = far[1] + t * (S[1] - far[1]);
				const double shift = std::fabs(to[along] - at[along]);
				if (shift < 1e-9 || shift > prm.nudge || shift >= bestShift || std::fabs(cross(far, to, S)) / dist(far, to) > prm.straight)
					continue;
				bestShift = shift;
				bestTo = to;
				bestS = sv;
			}
			if (bestShift > 1e299)
				continue;
			// the faces that hold the point: one of them holds the new place (ground is given up), each stays a simple loop wound as it was, and
			// the height moves within the class's tolerance
			bool gives = false, sound = true;
			for (const std::uint32_t f : held[b])
			{
				if (!faces[f].alive)
					continue;
				const int i = cornerOf(faces[f], b);
				std::vector<V3> pts;
				for (const SEdge& e : faces[f].e)
					pts.push_back(m.vertices[e.a]);
				const auto twice = [&]()
				{
					double sum = 0;
					for (std::size_t k = 0; k < pts.size(); ++k)
						sum += pts[k][0] * pts[(k + 1) % pts.size()][2] - pts[(k + 1) % pts.size()][0] * pts[k][2];
					return sum;
				};
				gives = gives || inside(pts, bestTo[0], bestTo[2]);
				const double was = twice();
				pts[(std::size_t)i] = bestTo;
				const double now = twice();
				sound = sound && i >= 0 && (was > 0) == (now > 0) && std::fabs(now) > 1e-6 && cornerClear(pts, (std::size_t)i) && std::fabs(bestTo[1] - at[1]) <= tauOf(faces[f].proto);
			}
			if (!gives || !sound)
				continue;
			st.nudgeArea += 0.5 * (std::fabs(cross(m.vertices[wb.before], at, bestTo)) + std::fabs(cross(m.vertices[wb.after], at, bestTo)));
			m.vertices[b] = bestTo;
			straightened[bestS] = 1;
			++st.nudged;
		}
	}

	for (;;)
	{
		std::size_t got = 0;
		for (std::uint32_t v = 0; v < m.vertices.size(); ++v)
			if (!held[v].empty() && tryRemove(v))
			{
				held[v].clear();
				++got;
			}
		st.removed += got;
		// the merges, longest shared edge first
		struct Shared
		{
			double len;
			std::uint32_t face;
			std::uint32_t a, b;
		};
		std::vector<Shared> shared;
		for (std::uint32_t f = 0; f < faces.size(); ++f)
			for (std::size_t k = 0; faces[f].alive && k < faces[f].e.size(); ++k)
			{
				const SEdge& e = faces[f].e[k];
				if (e.oppFace > (std::int32_t)f && !e.linked)
					shared.push_back({ dist(m.vertices[e.a], m.vertices[faces[f].e[(k + 1) % faces[f].e.size()].a]), f, e.a, faces[f].e[(k + 1) % faces[f].e.size()].a });
			}
		std::stable_sort(shared.begin(), shared.end(), [](const Shared& x, const Shared& y) { return x.len > y.len; });
		std::size_t merged = 0;
		for (const Shared& s : shared)
		{
			if (!faces[s.face].alive)
				continue;
			for (std::size_t k = 0; k < faces[s.face].e.size(); ++k)
				if (faces[s.face].e[k].a == s.a && faces[s.face].e[(k + 1) % faces[s.face].e.size()].a == s.b)
				{
					merged += tryMerge(s.face, k);
					break;
				}
		}
		st.merged += merged;
		++st.rounds;
		if (got == 0 && merged == 0)
			break;
	}
	if (st.removed == 0 && st.merged == 0 && st.nudged == 0)
		return st;

	// the mesh again: the faces left in their order, then the new ones; the vertices no face holds any more go
	std::vector<std::int32_t> faceAt(faces.size(), -1), vertexAt(m.vertices.size(), -1);
	std::vector<std::uint32_t> start(faces.size(), 0);
	native::Mesh out = m;
	out.faces.clear();
	out.edges.clear();
	out.vertices.clear();
	for (std::size_t f = 0; f < faces.size(); ++f)
	{
		if (!faces[f].alive)
			continue;
		faceAt[f] = (std::int32_t)out.faces.size();
		start[f] = (std::uint32_t)out.edges.size();
		native::Face face = faces[f].proto;
		face.startEdge = start[f];
		face.numEdges = (std::uint16_t)faces[f].e.size();
		out.faces.push_back(face);
		for (const SEdge& e : faces[f].e)
		{
			if (vertexAt[e.a] < 0)
			{
				vertexAt[e.a] = (std::int32_t)out.vertices.size();
				out.vertices.push_back(m.vertices[e.a]);
			}
			native::Edge made;
			made.a = (std::uint32_t)vertexAt[e.a];
			made.flags = e.flags;
			made.linked = e.linked;
			out.edges.push_back(made);
		}
	}
	for (std::size_t f = 0; f < faces.size(); ++f)
	{
		if (!faces[f].alive)
			continue;
		const std::size_t n = faces[f].e.size();
		for (std::size_t k = 0; k < n; ++k)
		{
			const SEdge& e = faces[f].e[k];
			native::Edge& made = out.edges[start[f] + k];
			made.b = (std::uint32_t)vertexAt[faces[f].e[(k + 1) % n].a];
			if (e.oppFace < 0 || !faces[(std::size_t)e.oppFace].alive)
				continue;
			// the opposite: the edge of that face that starts at oppA and pairs back with this face (a face may hold a corner twice)
			const SFace& across = faces[(std::size_t)e.oppFace];
			for (std::size_t j = 0; j < across.e.size(); ++j)
				if (across.e[j].a == e.oppA && across.e[j].oppFace == (std::int32_t)f && across.e[j].oppA == e.a)
				{
					made.oppositeFace = faceAt[(std::size_t)e.oppFace];
					made.oppositeEdge = (std::int32_t)(start[(std::size_t)e.oppFace] + j);
					break;
				}
		}
	}
	st.facesAfter = out.faces.size();
	m = std::move(out);
	return st;
}

} // namespace knav::ground
