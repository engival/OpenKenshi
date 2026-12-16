#include "knav/ground.hpp"

#include "knav/contour.hpp"
#include "knav/surfgen.hpp"
#include "special/convex_solid.hpp"
#include "zone_doors.hpp"

#include "kworld/collision_area.hpp"
#include "kworld/coords.hpp"

#include <algorithm>
#include <deque>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <map>
#include <numbers>
#include <queue>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace knav::ground
{

namespace
{

using P3 = std::array<double, 3>;

// One corner: two points of the cut this near each other in xz are the same vertex, on the ground and on the tops alike. Each side takes a corner
// within 1e-4 u of a cut line as lying on it (splitBy), so the same crossing computed from the two sides can differ by that over the sine of the
// lines' angle; under this they are one point by construction, never by a later move.
constexpr double kSeamOn = 1e-3;
constexpr double kHalfSqrt2 = std::numbers::sqrt2 / 2;	// M_SQRT1_2, which strict C++ on MinGW does not define (kenshi-80j.61); the same double
constexpr double kTopRayStart = 0.01;	// the original's ray start offset over a top piece (kenshi-rwh.339 / rwh.349): a surface 0.01 u or more over it is over it
// Two walkable tops within this height of each other are one walkway (kenshi-ffmi.64; the skewed wall segments beside the Farming Village gate,
// 48,30): neither's solid cuts the other's top there (a solid with no walkable top cuts as before), and surfgen's merge gives each connected
// overlap whole to the higher one (no split along the planes' crossing line).
constexpr double kTopMergeHeight = 2.0;

// The signed loop area a corner removal takes away: the loop runs b -> v -> a (the boundary edge v -> a leaves v; a = the ring's first vertex)
double loopCut(const P3& a, const P3& v, const P3& b)
{
	return 0.5 * ((b[0] * v[2] - v[0] * b[2]) + (v[0] * a[2] - a[0] * v[2]) - (b[0] * a[2] - a[0] * b[2]));
}

double segDist(const P3& a, const P3& b, const P3& c)	// xz distance of point c to segment a-b
{
	const double dx = b[0] - a[0], dz = b[2] - a[2], len2 = dx * dx + dz * dz;
	const double u = len2 < 1e-12 ? 0 : std::clamp(((c[0] - a[0]) * dx + (c[2] - a[2]) * dz) / len2, 0.0, 1.0);
	return std::hypot(c[0] - (a[0] + u * dx), c[2] - (a[2] + u * dz));
}

double segY(const P3& a, const P3& b, const P3& c)	// the height of segment a-b over the xz of c's nearest point
{
	const double dx = b[0] - a[0], dz = b[2] - a[2], len2 = dx * dx + dz * dz;
	const double u = len2 < 1e-12 ? 0 : std::clamp(((c[0] - a[0]) * dx + (c[2] - a[2]) * dz) / len2, 0.0, 1.0);
	return a[1] + u * (b[1] - a[1]);
}

// Orientation in xz: > 0 when a, b, c turn counter-clockwise (x right, z up on the page).
double cross2(const P3& a, const P3& b, const P3& c)
{
	return (b[0] - a[0]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[0] - a[0]);
}

// The triangle's normal, length = twice its area, y > 0 for a counter-clockwise triangle.
P3 normal(const P3& a, const P3& b, const P3& c)
{
	const P3 u = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, w = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
	return { w[1] * u[2] - w[2] * u[1], w[2] * u[0] - w[0] * u[2], w[0] * u[1] - w[1] * u[0] };
}

double length(const P3& v)
{
	return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

// The height of the triangle's plane at q (xz), and whether q lies in the triangle (with a small tolerance).
bool heightAt(const P3& a, const P3& b, const P3& c, const P3& q, double& y)
{
	const double d = cross2(a, b, c);
	if (d <= 0)
		return false;
	const double la = cross2(q, b, c) / d, lb = cross2(a, q, c) / d, lc = cross2(a, b, q) / d;
	constexpr double eps = -1e-7;
	if (la < eps || lb < eps || lc < eps)
		return false;
	y = la * a[1] + lb * b[1] + lc * c[1];
	return true;
}

// Segments p0-p1 and q0-q1 cross in xz at a point inside both (touching ends do not count).
bool properCross(const P3& p0, const P3& p1, const P3& q0, const P3& q1)
{
	const double d1 = cross2(p0, p1, q0), d2 = cross2(p0, p1, q1), d3 = cross2(q0, q1, p0), d4 = cross2(q0, q1, p1);
	return ((d1 > 1e-9 && d2 < -1e-9) || (d1 < -1e-9 && d2 > 1e-9)) && ((d3 > 1e-9 && d4 < -1e-9) || (d3 < -1e-9 && d4 > 1e-9));
}

// The two triangles of a terrain cell a (i,j), b (i+1,j), c (i,j+1), d (i+1,j+1): always split on a-d, as the original does (every shipped
// vertex that tells the diagonals apart lies on it; kenshi-ffmi.24.1). Every place that splits a cell goes through here.
template <class T>
std::array<std::array<T, 3>, 2> cellSplit(const T& a, const T& b, const T& c, const T& d)
{
	return { { { a, b, d }, { a, d, c } } };
}

// The two triangles of a Grid::fine cell (the 18 u terrain samples, Params::contour): split on b-c, the exe's terrain triangles
// (kworld::Heightmap::groundHeight, docs/reference/TERRAIN_HEIGHT.md), so a ground polygon's corners sit on the height the sim stands it at.
// cellSplit's a-d is the original navmesh's 36 u lattice, not the terrain (kenshi-ffmi.144).
template <class T>
std::array<std::array<T, 3>, 2> fineSplit(const T& a, const T& b, const T& c, const T& d)
{
	return { { { a, b, c }, { b, d, c } } };
}

struct Tri
{
	std::array<int, 3> v;
	bool alive = true;
	std::vector<int> pts;	// removed samples (vertex ids) that lie over this triangle
	int label = -1;	// the top pass (simplifyTops): the top polygon's label, -1 for the ground
	int piece = -1;	// Params::contour: the contour polygon it came from (finish merges the ground within one only)
};

using P2 = std::array<double, 2>;

// f(x, z) = a x + b z + c, |(a, b)| = 1: a signed distance in xz
struct Line
{
	double a, b, c;
	double at(const P2& p) const { return a * p[0] + b * p[1] + c; }
};

double area2(const std::vector<P2>& p)
{
	double s = 0;
	for (size_t i = 0; i < p.size(); ++i)
	{
		const P2& u = p[i], & w = p[(i + 1) % p.size()];
		s += u[0] * w[1] - u[1] * w[0];
	}
	return s;
}

// Splits a convex polygon by a line. False when the line does not cross it (out untouched). The crossing point is computed from the
// lexicographically smaller end, so both sides of a shared edge get the same bits. `eps`: a point that close to the line is on it (the vertex merge
// tolerance; the ground's cut passes the seam tolerance for a shape whose top faces have already cut along their own lines).
bool splitBy(const std::vector<P2>& p, const Line& L, std::vector<P2>& neg, std::vector<P2>& pos, double eps = 1e-4)
{
	std::vector<double> f(p.size());
	bool below = false, above = false;
	for (size_t i = 0; i < p.size(); ++i)
	{
		f[i] = L.at(p[i]);
		below = below || f[i] < -eps;
		above = above || f[i] > eps;
	}
	if (!below || !above)
		return false;
	neg.clear();
	pos.clear();
	for (size_t i = 0; i < p.size(); ++i)
	{
		const size_t j = (i + 1) % p.size();
		if (f[i] <= eps)
			neg.push_back(p[i]);
		if (f[i] >= -eps)
			pos.push_back(p[i]);
		if ((f[i] < -eps && f[j] > eps) || (f[i] > eps && f[j] < -eps))
		{
			const bool flip = p[j] < p[i];
			const P2& u = flip ? p[j] : p[i], & w = flip ? p[i] : p[j];
			const double fu = flip ? f[j] : f[i], fw = flip ? f[i] : f[j];
			const double t = fu / (fu - fw);
			const P2 x = { u[0] + t * (w[0] - u[0]), u[1] + t * (w[1] - u[1]) };
			neg.push_back(x);
			pos.push_back(x);
		}
	}
	return true;
}

struct Box2
{
	double x0 = 1e300, z0 = 1e300, x1 = -1e300, z1 = -1e300;
	void add(double x, double z) { x0 = std::min(x0, x); z0 = std::min(z0, z); x1 = std::max(x1, x); z1 = std::max(z1, z); }
	bool overlaps(const Box2& o, double tol = 1e-6) const { return x0 <= o.x1 + tol && o.x0 <= x1 + tol && z0 <= o.z1 + tol && o.z0 <= z1 + tol; }
	bool contains(const P2& p) const { return p[0] >= x0 - 1e-9 && p[0] <= x1 + 1e-9 && p[1] >= z0 - 1e-9 && p[1] <= z1 + 1e-9; }
};

Box2 boxOf(const std::vector<P2>& p)
{
	Box2 b;
	for (const P2& q : p)
		b.add(q[0], q[1]);
	return b;
}

// The mean of the corners (inside a convex polygon).
P2 centreOf(const std::vector<P2>& p)
{
	P2 m = { 0, 0 };
	for (const P2& q : p)
	{
		m[0] += q[0] / p.size();
		m[1] += q[1] / p.size();
	}
	return m;
}

// A cutter triangle prepared for the cut: xz box, edge lines, its plane y = A x + B z + C (flat: false when it stands vertical in xz).
struct CutTri
{
	P3 v[3];
	Box2 box;
	bool flat = false;
	double A = 0, B = 0, C = 0;
	Line edge[3];
	double sign = 1;	// orientation of v in xz
};

// A Projected cutter's wall seen from above: the xz segment of a vertical triangle (deduplicated), the outline of its footprint.
struct Wall
{
	P2 a, b;
	Box2 box;
	Line L;
};

struct PreparedCutter
{
	const Cutter* src = nullptr;
	Box2 box;
	std::vector<CutTri> tris;
	std::vector<Wall> walls;	// Projected only
	bool band = false;	// cuts only where a surface lies in the rwh293 band (ground + cutBase .. + characterHeight): no solid inferred from hit parity or pairs
	bool top = false;	// the kept pieces of the tops (kenshi-k16.7.291): the ground goes wherever one lies within characterHeight of it, over or under
	// xz cells of 32 u -> triangles whose box touches the cell, built on first use (the deck test's vertical queries)
	mutable std::unordered_map<uint64_t, std::vector<int>> cells;
	mutable bool indexed = false;
};

constexpr double kIndexCell = 32;
uint64_t cellKeyOf(int64_t cx, int64_t cz)
{
	return ((uint64_t)(uint32_t)cx << 32) | (uint32_t)cz;
}

// The cell index of a cutter's flat triangles, built on first use.
void buildIndex(const PreparedCutter& pc)
{
	if (pc.indexed)
		return;
	pc.indexed = true;
	for (size_t k = 0; k < pc.tris.size(); ++k)
	{
		const CutTri& t = pc.tris[k];
		if (!t.flat)
			continue;
		for (int64_t cx = (int64_t)std::floor(t.box.x0 / kIndexCell); cx <= (int64_t)std::floor(t.box.x1 / kIndexCell); ++cx)
			for (int64_t cz = (int64_t)std::floor(t.box.z0 / kIndexCell); cz <= (int64_t)std::floor(t.box.z1 / kIndexCell); ++cz)
				pc.cells[cellKeyOf(cx, cz)].push_back((int)k);
	}
}

// The flat triangles whose box may touch `box` grown by `tol`, in the cutter's own order: the cells under the box, or every triangle when the
// cutter is small or the box covers more cells than it has triangles. The caller still tests each box (kenshi-k16.7.212: the cut and its drop
// test walked every triangle of a cutter for every piece).
void trisNear(const PreparedCutter& pc, const Box2& box, double tol, std::vector<int>& out)
{
	out.clear();
	const int64_t cx0 = (int64_t)std::floor((box.x0 - tol) / kIndexCell), cx1 = (int64_t)std::floor((box.x1 + tol) / kIndexCell);
	const int64_t cz0 = (int64_t)std::floor((box.z0 - tol) / kIndexCell), cz1 = (int64_t)std::floor((box.z1 + tol) / kIndexCell);
	if (pc.tris.size() <= 16 || (double)(cx1 - cx0 + 1) * (double)(cz1 - cz0 + 1) >= (double)pc.tris.size())
	{
		for (size_t k = 0; k < pc.tris.size(); ++k)
			if (pc.tris[k].flat)
				out.push_back((int)k);
		return;
	}
	buildIndex(pc);
	for (int64_t cx = cx0; cx <= cx1; ++cx)
		for (int64_t cz = cz0; cz <= cz1; ++cz)
		{
			const auto it = pc.cells.find(cellKeyOf(cx, cz));
			if (it != pc.cells.end())
				out.insert(out.end(), it->second.begin(), it->second.end());
		}
	if (cx0 != cx1 || cz0 != cz1)
	{
		std::sort(out.begin(), out.end());
		out.erase(std::unique(out.begin(), out.end()), out.end());
	}
}

PreparedCutter prepare(const Cutter& c)
{
	PreparedCutter pc;
	pc.src = &c;
	pc.band = !c.projected && (c.label == "foliage" || c.label.rfind("feature @", 0) == 0);
	pc.box.add(c.min[0], c.min[2]);
	pc.box.add(c.max[0], c.max[2]);
	for (size_t k = 0; k + 2 < c.tris.size(); k += 3)
	{
		CutTri t;
		for (int i = 0; i < 3; ++i)
		{
			t.v[i] = c.tris[k + i];
			t.box.add(t.v[i][0], t.v[i][2]);
		}
		const double d = cross2(t.v[0], t.v[1], t.v[2]);
		if (std::fabs(d) < 1e-6)
		{
			pc.tris.push_back(t);	// vertical: no hits, no edges (its neighbours' edges outline it)
			if (c.projected)
			{
				// the xz segment: the two vertices farthest apart
				int bi = 0, bj = 1;
				double best = -1;
				for (int i = 0; i < 3; ++i)
					for (int j = i + 1; j < 3; ++j)
					{
						const double l = std::hypot(t.v[i][0] - t.v[j][0], t.v[i][2] - t.v[j][2]);
						if (l > best) { best = l; bi = i; bj = j; }
					}
				Wall w;
				w.a = { t.v[bi][0], t.v[bi][2] };
				w.b = { t.v[bj][0], t.v[bj][2] };
				if (best < 1e-6)
					continue;
				if (w.b < w.a)
					std::swap(w.a, w.b);
				bool dup = false;
				for (const Wall& o : pc.walls)
					dup = dup || (std::fabs(o.a[0] - w.a[0]) < 1e-6 && std::fabs(o.a[1] - w.a[1]) < 1e-6 && std::fabs(o.b[0] - w.b[0]) < 1e-6 && std::fabs(o.b[1] - w.b[1]) < 1e-6);
				if (dup)
					continue;
				const double dx = w.b[0] - w.a[0], dz = w.b[1] - w.a[1];
				w.box.add(w.a[0], w.a[1]);
				w.box.add(w.b[0], w.b[1]);
				w.L = Line{ -dz / best, dx / best, (dz * w.a[0] - dx * w.a[1]) / best };
				pc.walls.push_back(w);
			}
			continue;
		}
		t.flat = true;
		t.sign = d > 0 ? 1 : -1;
		const P3 n = normal(t.v[0], t.v[1], t.v[2]);	// n . (p - v0) = 0  ->  y = v0.y - (n.x (x - v0.x) + n.z (z - v0.z)) / n.y
		t.A = -n[0] / n[1];
		t.B = -n[2] / n[1];
		t.C = t.v[0][1] - t.A * t.v[0][0] - t.B * t.v[0][2];
		for (int i = 0; i < 3; ++i)
		{
			const P3& p = t.v[i], & q = t.v[(i + 1) % 3];
			const double dx = q[0] - p[0], dz = q[2] - p[2], len = std::hypot(dx, dz);
			// cross2(p, q, x) / len: > 0 left of p -> q
			t.edge[i] = len > 0 ? Line{ -dz / len, dx / len, (dz * p[0] - dx * p[2]) / len } : Line{ 0, 0, 1 };
		}
		pc.tris.push_back(t);
	}
	return pc;
}

// The cutter's surface heights straight over / under q (xz).
void hitsAt(const PreparedCutter& pc, const P2& q, std::vector<double>& hits, std::vector<int>& near)
{
	hits.clear();
	Box2 at;
	at.add(q[0], q[1]);
	trisNear(pc, at, 1e-9, near);
	for (const int k : near)
	{
		const CutTri& t = pc.tris[k];
		if (!t.box.contains(q))
			continue;
		bool inside = true;
		for (int i = 0; i < 3 && inside; ++i)
			inside = t.sign * t.edge[i].at(q) >= -1e-9;
		if (inside)
			hits.push_back(t.A * q[0] + t.B * q[1] + t.C);
	}
	std::sort(hits.begin(), hits.end());
}

// A top face's edge linked to another face's edge: the sub-edge a0 -> a1 of face fa against b0 -> b1 of face fb (vertex ids, after the splits).
struct Link
{
	int fa, fb, a0, a1, b0, b1;
};

class Gen
{
public:
	Gen(const Grid& grid, const Params& params) : g_(grid), prm_(params), cosSlope_(std::cos(params.slopeDeg * 3.14159265358979 / 180.0)) {}

	// debug (Params::onStage, kenshi-ffmi.24): hands the live ground triangles ("tops": the top polygons) to the hook as `stage`
	void snapshot(const char* stage) const
	{
		if (!prm_.onStage)
			return;
		std::vector<Params::Poly> out;
		if (std::string(stage) == "tops")
		{
			for (const std::vector<int>& p : topPolys_)
			{
				Params::Poly q;
				for (const int v : p)
					q.push_back(P_[v]);
				out.push_back(std::move(q));
			}
		} else {
			for (const Tri& t : T_)
				if (t.alive)
					out.push_back({ P_[t.v[0]], P_[t.v[1]], P_[t.v[2]] });
		}
		prm_.onStage(stage, out);
		if (prm_.stageTops && std::string(stage) != "tops" && !topPolys_.empty())
		{
			out.clear();
			for (const std::vector<int>& p : topPolys_)
			{
				Params::Poly q;
				for (const int v : p)
					q.push_back(P_[v]);
				out.push_back(std::move(q));
			}
			prm_.onStage("+tops", out);
		}
	}
	std::vector<Params::Poly> gridAll_, slopeDropped_;	// debug (onStage): build's every grid triangle and the ones the slope test dropped

	void build(Stats& st);
	// Params::contour with Grid::fine: the ground is the contour polygons (knav/contour.hpp), ear clipped, every corner on the terrain
	bool contour() const { return prm_.contour && !g_.fine.empty(); }
	void buildContour(Stats& st);
	void cut(const std::vector<Cutter>& cutters, Stats& st);
	void trim(Stats& st);
	void simplify(Stats& st);
	void simplifyTops(Stats& st);
	void drain(Stats& st);
	void prepareCutters(const std::vector<Cutter>& cutters)
	{
		pcs_.clear();
		static const Cutter none;	// a prebuilt top is no solid: an empty cutter keeps the indexes
		for (const Cutter& c : cutters)
			{
			pcs_.push_back(prepare(c.prebuilt ? none : c));
			if (c.prebuilt)
				pcs_.back().box = Box2{};
		}
	}
	void topFaces(const std::vector<Cutter>& cutters, const Params& prm, Stats& st);
	void topPieces(const Params& prm, Stats& st);
	void trimThinOverlaps(const Params& prm, Stats& st);
	void tops(const Params& prm, Stats& st);
	native::Mesh finish(const std::vector<std::array<double, 2>>& seeds, Stats& st);

private:
	struct Plan
	{
		double cost = 0;
		std::vector<int> ring;
		std::vector<std::array<int, 3>> tris;
		double key = 0;		// the queue order: an inner vertex by its height error, a border vertex after those by its cap area (smallest first, the original's order)
		double cut = 0;		// a border removal: the signed loop area it takes away
		bool border = false;
	};
	static int64_t cellKey(int cx, int cz) { return ((int64_t)cx << 32) ^ (uint32_t)cz; }
	bool loopGuard(int v, int a, int b, double cut) const;
	void indexLoops();
	void classifyBorder(Stats& st);
	std::vector<uint8_t> nearRim_;	// materialRule: per vertex, on a terrain loop within rimBand of the window rim
	void addLoopSeg(int s, int e, int loop);
	std::vector<int> loopOf_;	// vertex -> its border loop (-1: none, or a pinched one: no guard)
	std::vector<double> loopArea_;	// the loops' signed xz area, carried through the removals
	struct LoopSeg { int s, e, loop; };
	std::vector<LoopSeg> loopSegs_;	// the loops' edges, the removed ones skipped; a chord is added when a corner goes
	std::unordered_map<int64_t, std::vector<int>> loopCells_;	// 8 u cells -> loopSegs_ indexes
public:
	std::size_t refusedLoop_ = 0, refusedCorridor_ = 0, refusedDepth_ = 0, refusedGround_ = 0;	// evaluations a guard refused (a vertex is evaluated more than once)
private:
	bool walkable(const P3& a, const P3& b, const P3& c) const
	{
		const P3 n = normal(a, b, c);
		const double len = length(n);
		return len > 1e-12 && n[1] / len >= (topPass_ ? cosTop_ : cosSlope_);
	}
	bool earClip(const std::vector<int>& poly, std::vector<std::array<int, 3>>& out) const;
	bool evaluate(int v, Plan& plan);
	void apply(int v, const Plan& plan);
	void retriangulate(Stats& st);
	void lawson(Stats& st, double heightTol);
	bool unpinSeam(int v);
	void addTri(const std::array<int, 3>& v, std::vector<int> pts, int label = -1, int piece = -1)
	{
		T_.push_back({ v, true, std::move(pts), label, piece });
		for (const int k : v)
			vt_[k].push_back((int)T_.size() - 1);
	}
	int addVertex(const P3& p)
	{
		P_.push_back(p);
		vt_.emplace_back();
		const double tol = 1e-6 * std::max(1.0, g_.step);
		const double x1 = g_.x0 + (g_.nx - 1) * g_.step, z1 = g_.z0 + (g_.nz - 1) * g_.step;
		const uint8_t rim = (std::fabs(p[0] - g_.x0) < tol ? 1 : 0) | (std::fabs(p[0] - x1) < tol ? 2 : 0) | (std::fabs(p[2] - g_.z0) < tol ? 4 : 0)
			| (std::fabs(p[2] - z1) < tol ? 8 : 0);
		rim_.push_back(rim);
		fixed_.push_back(rim != 0);	// a cut point on the rim: the neighbouring window makes the same one
		removed_.push_back(0);
		rimFree_.push_back(0);
		stamp_.push_back(0);
		return (int)P_.size() - 1;
	}

	const Grid& g_;
	const Params& prm_;
	const double cosSlope_;
	bool flatten_ = false;	// retriangulate: evaluate offers an inner vertex for removal by its ring alone
	double flatTol_ = -1;	// delaunayGround: the height bound of an inner vertex's removal (and its ring must be one contour piece); < 0: heightError
	bool topPass_ = false;	// simplifyTops: only a vertex whose faces are all one feature's / foliage's top is evaluated
	double cosTop_ = 0;
	std::vector<uint8_t> topStuck_;	// simplifyTops: a vertex the pass leaves alone (a step to the ground, a T-junction, a face that stays out)
	std::vector<P3> P_;
	std::vector<Tri> T_;
	std::vector<std::vector<int>> vt_;	// vertex -> triangles (dead ones dropped lazily)
	std::vector<uint8_t> fixed_, removed_, rimFree_, rim_;	// rim_: bit per window side
	std::vector<uint8_t> seamLine_;	// fixSeams: a border vertex of the seam with no top corner on it (it goes only when it is straight on the border)
	std::vector<uint32_t> stamp_;
	std::vector<PreparedCutter> pcs_;
	std::vector<std::vector<int>> topPolys_;	// the walkable tops: convex polygons over P_, counter-clockwise
	std::vector<int> topLabel_;	// per top polygon: index into topLabels_
	std::vector<std::string> topLabels_;
	std::vector<const Cutter*> topCutter_;	// per label: the cutter it came from (its seam)
	std::deque<Cutter> madeTops_;	// tops(): an object's walkable faces as surfgen made them (stable addresses)
	std::unordered_map<uint64_t, std::vector<int>> topPos_;	// vertex hash for the tops (xz at 1e-3, searched 3 x 3, y within 1e-3)
	// The insertion (kenshi-k16.7.291). The tops' faces as step 1 made them (topFaces): per source its owner (label, seam) and its up-facing
	// triangles. topPieces cuts them against the terrain itself and what else decides a top; the pieces left are the tops, and their fans are the
	// cutters of the ground (facePcs_, one per source), so the ground's border under a top is the top's own outline.
	struct Source
	{
		const Cutter* owner;
		const Cutter* faces;
	};
	std::vector<Source> sources_;
	struct TopPiece
	{
		std::vector<P2> poly;	// convex, counter-clockwise
		double A, B, C;	// its plane
		int source;
	};
	std::vector<TopPiece> pieces_;
	std::deque<Cutter> pieceCutters_;
	std::vector<PreparedCutter> facePcs_;
	double terrainAt(const P2& q) const;
	std::vector<uint8_t> hasTop_;	// per pcs_: a shape of an owner with top faces (its lines give way to the faces' within seamTol)
	std::unordered_map<uint64_t, std::vector<int>> groundPos_;	// the ground's vertices by xz (1e-3 cells), for the tops' seam vertices
	// The simplifier runs on the joined mesh (kenshi-k16.7.297): the seam's vertices are fixed (fixSeams), so an edge with ground on one side and a top
	// on the other is never a border it may move; a concave border vertex never goes where the ground would grow under or over a top (capOverTop).
	std::unordered_map<uint64_t, std::vector<std::array<int, 2>>> topEdgeCells_;	// 8 u cells -> the top pieces' edges
	std::unordered_map<uint64_t, std::vector<int>> topVertCells_;	// 8 u cells -> the top pieces' corners
	bool capOverTop(const P3& A, const P3& V, const P3& B) const;
	// every ground border edge, pinched loops too (kenshi-k16.7.307), in 8 u cells; a chord is added when a border corner goes, removed ones are skipped
	std::vector<std::array<int, 2>> borderSegs_;
	std::unordered_map<int64_t, std::vector<int>> borderCells_;
	void addBorderSeg(int s, int e);
	bool capOverGround(int v, const P3& A, const P3& V, const P3& B) const;
	bool linkCandidate(int a, int b) const;
public:
	void fixSeams(const std::vector<Cutter>& cutters);
	void delaunayGround(Stats& st);
	void simplifyContour(Stats& st);
private:
	void conform(std::vector<std::vector<int>>& poly, const std::vector<uint8_t>& dead, std::unordered_map<uint64_t, int>& owner, Stats& st);

	struct TerrTri
	{
		P3 v[3];
		double A, B, C;
		Line edge[3];
	};
	int terrTris(int i, int j, TerrTri out[8]) const;
	static TerrTri terrTri(const std::array<P3, 3>& v);
	struct SteepKept { std::array<P3, 3> tri; std::vector<std::array<P3, 3>> parts; };
	std::unordered_map<int, std::vector<SteepKept>> steepKept_;	// slopeRefine: per cell, the triangles over the limit that kept parts, with those parts (the prune's "refined ground")
	std::unordered_map<int, std::vector<std::array<P3, 3>>> refinedCells_;	// slopeRefine: per grid cell (j * (nx - 1) + i) that build() cut finer, its terrain triangles, the dropped ones too
	int topVertex(double x, double y, double z);
	void linkTops(std::vector<std::vector<int>>& poly, std::vector<uint8_t>& dead, std::vector<uint8_t>& isTop, std::unordered_map<uint64_t, int>& owner,
		std::vector<Link>& links, std::vector<std::pair<int, int>>& touching, Stats& st);
};

void Gen::buildContour(Stats& st)
{
	const contour::Heights h{ g_.fineNx, g_.fineNz, g_.fineX0, g_.fineZ0, g_.step / 2, g_.fine.data() };
	contour::Params cp;
	cp.slopeDeg = prm_.contourSlopeDeg;
	cp.tol = prm_.contourTol;
	cp.tile = prm_.contourTile;
	cp.tileX0 = cp.tileZ0 = kworld::kWorldMin;
	contour::Stats cs;
	const std::vector<std::vector<contour::P2>> polys = contour::walkable(h, g_.x0, g_.z0, g_.x0 + (g_.nx - 1) * g_.step, g_.z0 + (g_.nz - 1) * g_.step, cp, &cs);
	st.contourSquares = cs.squares;
	st.contourMixed = cs.mixed;
	st.contourPolygons = cs.polygons;
	st.contourTolReduced = cs.tolReduced;
	st.contourBroken = cs.bridgeFailed + cs.forcedEars + cs.brokenLoops;
	st.contourEaten = cs.eaten;
	// the corners are on the lattice and shared exactly between polygons: one vertex per point
	std::map<std::pair<int64_t, int64_t>, int> at;
	std::vector<std::array<int, 3>> tris;
	for (size_t k = 0; k < polys.size(); ++k)
	{
		std::vector<int> ids;
		for (const contour::P2& p : polys[k])
		{
			const auto [it, made] = at.try_emplace({ std::llround(p[0] * 4096), std::llround(p[1] * 4096) }, -1);
			if (made)
				it->second = addVertex({ p[0], terrainAt(p), p[1] });
			if (ids.empty() || (ids.back() != it->second && ids.front() != it->second))
				ids.push_back(it->second);
		}
		tris.clear();
		if (ids.size() < 3 || !earClip(ids, tris))
		{
			++st.clipFailed;
			continue;
		}
		for (const auto& t : tris)
			addTri(t, {}, -1, (int)k);
		st.walkableTris += tris.size();
	}
}

void Gen::build(Stats& st)
{
	const int nx = g_.nx, nz = g_.nz;
	P_.resize((size_t)nx * nz);
	vt_.resize(P_.size());
	fixed_.assign(P_.size(), 0);
	removed_.assign(P_.size(), 0);
	rimFree_.assign(P_.size(), 0);
	rim_.assign(P_.size(), 0);
	stamp_.assign(P_.size(), 0);
	for (int j = 0; j < nz; ++j)
		for (int i = 0; i < nx; ++i)
		{
			P_[(size_t)j * nx + i] = { g_.x0 + i * g_.step, g_.at(i, j), g_.z0 + j * g_.step };
			rim_[(size_t)j * nx + i] = (i == 0 ? 1 : 0) | (i == nx - 1 ? 2 : 0) | (j == 0 ? 4 : 0) | (j == nz - 1 ? 8 : 0);
		}
	// The grid's triangles: 2 per cell, numbered 2 * cell + t; the walkable ones stay.
	const int cx = nx - 1, cz = nz - 1;
	const auto cornersOf = [&](int tri)
	{
		const int a = (tri / 2 / cx) * nx + tri / 2 % cx;	// a (i,j)  b (i+1,j)  c (i,j+1)  d (i+1,j+1)
		return cellSplit(a, a + 1, a + nx, a + nx + 1)[tri & 1];
	};
	std::vector<uint8_t> walk((size_t)2 * cx * cz);
	for (int t = 0; t < (int)walk.size(); ++t)
	{
		const std::array<int, 3> v = cornersOf(t);
		walk[t] = walkable(P_[v[0]], P_[v[1]], P_[v[2]]);
	}
	// slopeRefine: a dropped triangle beside a walkable one is cut in four on its edges' middle samples and the walkable parts stay.
	// The triangle across edge k (v[k] -> v[k + 1]) of triangle t, -1 at the rim.
	const auto across = [&](int t, int k)
	{
		const int i = t / 2 % cx, j = t / 2 / cx;
		// t0 (a, b, d): the cell before in z, the next in x, its own; t1 (a, d, c): its own, the next in z, the one before in x
		const int ni = i + ((t & 1) ? (k == 2 ? -1 : 0) : (k == 1 ? 1 : 0)), nj = j + ((t & 1) ? (k == 1 ? 1 : 0) : (k == 0 ? -1 : 0));
		if (ni < 0 || nj < 0 || ni >= cx || nj >= cz)
			return -1;
		return 2 * (nj * cx + ni) + ((t & 1) ? 0 : 1);
	};
	const auto edgeKey = [](int u, int w) { return ((uint64_t)(uint32_t)std::min(u, w) << 32) | (uint32_t)std::max(u, w); };
	std::vector<uint8_t> refine(walk.size(), 0);
	std::unordered_set<uint64_t> pinned;	// middle points that sit on the edge itself (the walkable neighbour's plane), not on the sample
	// a middle point's place: the half-step sample, or the edge's own middle when pinned
	const auto middle = [&](int u, int w)
	{
		const int iu = u % nx, ju = u / nx, iw = w % nx, jw = w / nx;
		return P3{ (P_[u][0] + P_[w][0]) / 2, pinned.count(edgeKey(u, w)) ? (P_[u][1] + P_[w][1]) / 2 : g_.halfAt(iu + iw, ju + jw), (P_[u][2] + P_[w][2]) / 2 };
	};
	// the four parts of a triangle: one at each corner, then the middle one
	const auto parts = [&](const std::array<int, 3>& v)
	{
		const P3 m0 = middle(v[0], v[1]), m1 = middle(v[1], v[2]), m2 = middle(v[2], v[0]);
		return std::array<std::array<P3, 3>, 4>{ { { P_[v[0]], m0, m2 }, { m0, P_[v[1]], m1 }, { m2, m1, P_[v[2]] }, { m0, m1, m2 } } };
	};
	// a walkable triangle some of whose edges carry a middle point (split[k]): 2, 3 or 4 triangles
	const auto splitWalkable = [&](const std::array<int, 3>& v, const std::array<bool, 3>& split)
	{
		std::vector<std::array<P3, 3>> out;
		const int count = split[0] + split[1] + split[2];
		if (count == 3)
		{
			const auto four = parts(v);
			out.assign(four.begin(), four.end());
		} else if (count == 2) {
			const int k = !split[0] ? 1 : !split[1] ? 2 : 0;	// edges k and k + 1 are split, k + 2 is whole
			const int p = v[k], q = v[(k + 1) % 3], r = v[(k + 2) % 3];
			const P3 m0 = middle(p, q), m1 = middle(q, r);
			out = { { m0, P_[q], m1 }, { P_[p], m0, m1 }, { P_[p], m1, P_[r] } };
		} else if (count == 1) {
			const int k = split[0] ? 0 : split[1] ? 1 : 2;
			const int p = v[k], q = v[(k + 1) % 3], r = v[(k + 2) % 3];
			const P3 m = middle(p, q);
			out = { { P_[p], m, P_[r] }, { m, P_[q], P_[r] } };
		}
		return out;
	};
	std::vector<std::array<bool, 4>> kept(walk.size(), std::array<bool, 4>{});	// per cut triangle: which parts stay
	std::unordered_set<uint64_t> needed;	// the middle points a kept part stands on
	std::vector<int> alsoCut;
	if (prm_.slopeRefine && !g_.half.empty())
	{
		for (int t = 0; t < (int)walk.size(); ++t)
		{
			if (walk[t])
				continue;
			const std::array<int, 3> v = cornersOf(t);
			bool beside = false, rim = false;
			for (int k = 0; k < 3; ++k)
			{
				const int n = across(t, k);
				beside = beside || (n >= 0 && walk[n]);
				rim = rim || (rim_[v[k]] & rim_[v[(k + 1) % 3]]) != 0;
			}
			refine[t] = beside && !rim;
		}
		// The parts that stay, and the middle points they need. A middle point on a walkable triangle's edge splits that triangle. Where the sample
		// would tip a part of that triangle over the limit, the triangle is no better than its neighbour (walkable on the grid's samples, too steep
		// between them): it is cut in four as well and keeps what is within the limit (round 0, once: this does not spread further). After that, a
		// walkable triangle a sample would tip keeps its plane: its middle points go on its edges (pinned), and the parts are decided again. Pins
		// only grow, so this ends.
		for (int round = 0;; ++round)
		{
			bool again = false;
			needed.clear();
			for (int t = 0; t < (int)walk.size(); ++t)
			{
				if (!refine[t])
					continue;
				const std::array<int, 3> v = cornersOf(t);
				const auto four = parts(v);
				for (int k = 0; k < 4; ++k)
					kept[t][k] = walkable(four[k][0], four[k][1], four[k][2]);
				// edge k's middle point is a corner of parts k, k + 1 and the middle one
				for (int k = 0; k < 3; ++k)
					if (kept[t][k] || kept[t][(k + 1) % 3] || kept[t][3])
						needed.insert(edgeKey(v[k], v[(k + 1) % 3]));
			}
			for (int t = 0; t < (int)walk.size(); ++t)
			{
				if (!walk[t] || refine[t])
					continue;
				const std::array<int, 3> v = cornersOf(t);
				std::array<bool, 3> split{};
				bool unpinned = false, rim = false;
				for (int k = 0; k < 3; ++k)
					rim = rim || (rim_[v[k]] & rim_[v[(k + 1) % 3]]) != 0;
				for (int k = 0; k < 3; ++k)
				{
					const uint64_t key = edgeKey(v[k], v[(k + 1) % 3]);
					split[k] = needed.count(key) != 0;
					unpinned = unpinned || (split[k] && !pinned.count(key));
				}
				if (!unpinned)
					continue;
				bool steep = false;
				for (const std::array<P3, 3>& part : splitWalkable(v, split))
					steep = steep || !walkable(part[0], part[1], part[2]);
				if (!steep)
					continue;
				again = true;
				if (round == 0 && !rim)
				{
					alsoCut.push_back(t);
					continue;
				}
				for (int k = 0; k < 3; ++k)
					if (split[k])
						pinned.insert(edgeKey(v[k], v[(k + 1) % 3]));
			}
			for (const int t : alsoCut)
				refine[t] = 1;
			alsoCut.clear();
			// a dropped triangle beside a kept part is beside walkable ground too: it is cut the same way, so the kept ground ends where the terrain
			// turns steep and not on the first triangle's edge (part k sits at corner k: edge e is touched by parts e and e + 1)
			for (int t = 0; t < (int)walk.size(); ++t)
			{
				if (walk[t] || refine[t])
					continue;
				const std::array<int, 3> v = cornersOf(t);
				bool beside = false, rim = false;
				for (int k = 0; k < 3; ++k)
				{
					rim = rim || (rim_[v[k]] & rim_[v[(k + 1) % 3]]) != 0;
					const int n = across(t, k);
					if (n < 0 || !refine[n])
						continue;
					for (int e = 0; e < 3; ++e)
						beside = beside || (across(n, e) == t && (kept[n][e] || kept[n][(e + 1) % 3]));
				}
				if (beside && !rim)
					alsoCut.push_back(t);
			}
			for (const int t : alsoCut)
				refine[t] = 1;
			again = again || !alsoCut.empty();
			alsoCut.clear();
			if (!again && round > 0)
				break;
		}
	}
	std::unordered_map<uint64_t, int> middleId;	// by xz: a middle point's vertex
	const auto vertexOf = [&](const P3& p)
	{
		const int i2 = (int)std::lround((p[0] - g_.x0) / (g_.step / 2)), j2 = (int)std::lround((p[2] - g_.z0) / (g_.step / 2));
		if (i2 % 2 == 0 && j2 % 2 == 0)
			return (j2 / 2) * nx + i2 / 2;
		const auto [at, fresh] = middleId.try_emplace(((uint64_t)(uint32_t)i2 << 32) | (uint32_t)j2, -1);
		if (fresh)
			at->second = addVertex(p);
		return at->second;
	};
	// one grid triangle into the mesh; `terrain` gets what it became (itself, or its parts, the dropped ones too). Whether it was cut.
	const auto emit = [&](int t, std::vector<std::array<P3, 3>>& terrain)
	{
		const std::array<int, 3> v = cornersOf(t);
		if (prm_.onStage)
			gridAll_.push_back({ P_[v[0]], P_[v[1]], P_[v[2]] });
		std::vector<std::array<P3, 3>> made;
		if (refine[t])
		{
			const auto four = parts(v);
			made.assign(four.begin(), four.end());
			st.slopeRefined += !walk[t] && (kept[t][0] || kept[t][1] || kept[t][2] || kept[t][3]);
			if (!walk[t] && (kept[t][0] || kept[t][1] || kept[t][2] || kept[t][3]))
			{
				SteepKept sk = { { P_[v[0]], P_[v[1]], P_[v[2]] }, {} };
				for (size_t k = 0; k < made.size(); ++k)
					if (kept[t][k])
						sk.parts.push_back(made[k]);
				steepKept_[t / 2].push_back(std::move(sk));
			}
			st.slopeRefinedWalkable += walk[t];
		} else if (walk[t]) {
			made = splitWalkable(v, { needed.count(edgeKey(v[0], v[1])) != 0, needed.count(edgeKey(v[1], v[2])) != 0, needed.count(edgeKey(v[2], v[0])) != 0 });
		}
		if (made.empty())
		{
			terrain.push_back({ P_[v[0]], P_[v[1]], P_[v[2]] });
			if (walk[t])
			{
				addTri(v, {});
				++st.walkableTris;
			} else if (prm_.onStage) {
				slopeDropped_.push_back({ P_[v[0]], P_[v[1]], P_[v[2]] });
			}
			return false;
		}
		for (size_t k = 0; k < made.size(); ++k)
		{
			terrain.push_back(made[k]);
			if (!refine[t] || kept[t][k])
			{
				addTri({ vertexOf(made[k][0]), vertexOf(made[k][1]), vertexOf(made[k][2]) }, {});
				++st.walkableTris;
				st.slopeRefinedArea += refine[t] && !walk[t] ? g_.step * g_.step / 8 : 0;
			} else {
				st.slopeRefinedLost += walk[t] ? g_.step * g_.step / 8 : 0;
				if (prm_.onStage)
					slopeDropped_.push_back({ made[k][0], made[k][1], made[k][2] });
			}
		}
		return true;
	};
	for (int cell = 0; cell < cx * cz; ++cell)
	{
		++st.cells;
		std::vector<std::array<P3, 3>> terrain;
		const bool first = emit(2 * cell, terrain), second = emit(2 * cell + 1, terrain);
		if (first || second)
			refinedCells_[cell] = std::move(terrain);	// what reads the terrain after (terrTris) gets these, not the cell's two triangles
	}

	// The rim: Douglas-Peucker on each side's own samples, so a neighbouring window keeps the same vertices. Kept ones are fixed, the rest
	// may go by the inner rule (a straight rim has no cap area).
	const auto side = [&](int count, const std::function<int(int)>& id)
	{
		std::vector<uint8_t> keep(count, 0);
		keep[0] = keep[count - 1] = 1;
		std::vector<std::pair<int, int>> stack = { { 0, count - 1 } };
		while (!stack.empty())
		{
			const auto [lo, hi] = stack.back();
			stack.pop_back();
			double worst = -1;
			int at = -1;
			for (int k = lo + 1; k < hi; ++k)
			{
				const double t = double(k - lo) / (hi - lo);
				const double e = std::fabs(P_[id(k)][1] - (P_[id(lo)][1] + t * (P_[id(hi)][1] - P_[id(lo)][1])));
				if (e > worst)
				{
					worst = e;
					at = k;
				}
			}
			if (at >= 0 && worst > prm_.heightError)
			{
				keep[at] = 1;
				stack.push_back({ lo, at });
				stack.push_back({ at, hi });
			}
		}
		for (int k = 0; k < count; ++k)
		{
			fixed_[id(k)] = fixed_[id(k)] | keep[k] | (prm_.fixWholeRim ? 1 : 0);
			rimFree_[id(k)] = !fixed_[id(k)];
		}
	};
	side(nx, [&](int k) { return k; });
	side(nx, [&](int k) { return (nz - 1) * nx + k; });
	side(nz, [&](int k) { return k * nx; });
	side(nz, [&](int k) { return k * nx + nx - 1; });
	for (size_t v = 0; v < P_.size(); ++v)
		st.rimKept += rim_[v] && fixed_[v];
}

// Whether a horizontal ray from m (xz) at some height in y0..y1, along axis (0 = x, 1 = z) in direction dir (+1 / -1), meets a triangle of the cutter
// (any hit, not parity; kenshi-k16.7.498).
bool sideRayHits(const PreparedCutter& pc, const P2& m, double y0, double y1, int axis, int dir)
{
	const int perp = 1 - axis;	// the coordinate of the ray's vertical plane
	const double at = m[perp], from = m[axis];
	for (const CutTri& t : pc.tris)
	{
		const double plo = perp ? t.box.z0 : t.box.x0, phi = perp ? t.box.z1 : t.box.x1;
		if (at < plo - 1e-9 || at > phi + 1e-9)
			continue;
		// the triangle cut by the plane perp = at: points (c along axis, y)
		std::array<double, 2> pts[6];
		int n = 0;
		for (int e = 0; e < 3; ++e)
		{
			const P3& a = t.v[e];
			const P3& b = t.v[(e + 1) % 3];
			const double da = (perp ? a[2] : a[0]) - at, db = (perp ? b[2] : b[0]) - at;
			const double ca = axis ? a[2] : a[0], cb = axis ? b[2] : b[0];
			if (std::fabs(da) <= 1e-9)
				pts[n++] = { ca, a[1] };
			if ((da < -1e-9 && db > 1e-9) || (da > 1e-9 && db < -1e-9))
			{
				const double f = da / (da - db);
				pts[n++] = { ca + f * (cb - ca), a[1] + f * (b[1] - a[1]) };
			}
		}
		if (n == 0)
			continue;
		// the segment spanned (a triangle cut by a plane is one segment; coplanar edges span the same hull) against c on the ray's side, y in the band
		double cMin = 1e300, cMax = -1e300;
		for (int k = 0; k < n; ++k)
		{
			cMin = std::min(cMin, pts[k][0]);
			cMax = std::max(cMax, pts[k][0]);
		}
		if (n == 1)
		{
			if (dir * (pts[0][0] - from) >= 0 && pts[0][1] >= y0 && pts[0][1] <= y1)
				return true;
			continue;
		}
		// the hull of the points is a segment: take its two extremes
		int lo = 0, hi = 0;
		for (int k = 1; k < n; ++k)
		{
			lo = pts[k][0] < pts[lo][0] ? k : lo;
			hi = pts[k][0] > pts[hi][0] ? k : hi;
		}
		double ax = pts[lo][0], ay = pts[lo][1], bx = pts[hi][0], by = pts[hi][1];
		if (cMax - cMin < 1e-12)	// stands vertical in the plane: ends by y
		{
			ay = std::min(pts[0][1], pts[1][1]);
			by = std::max(pts[0][1], pts[1][1]);
			for (int k = 0; k < n; ++k)
			{
				ay = std::min(ay, pts[k][1]);
				by = std::max(by, pts[k][1]);
			}
			if (dir * (ax - from) >= 0 && by >= y0 && ay <= y1)
				return true;
			continue;
		}
		// clip the segment to the half-plane dir * (c - from) >= 0 then test its y range against the band
		const double sa = dir * (ax - from), sb = dir * (bx - from);
		if (sa < 0 && sb < 0)
			continue;
		if (sa < 0)
		{
			const double f = sa / (sa - sb);
			ax += f * (bx - ax);
			ay += f * (by - ay);
		} else if (sb < 0) {
			const double f = sb / (sb - sa);
			bx += f * (ax - bx);
			by += f * (ay - by);
		}
		if (std::max(ay, by) >= y0 && std::min(ay, by) <= y1)
			return true;
	}
	return false;
}

// Whether the cutter takes the ground out at m (xz) over ground height g: the span rule of cutByCutter on the hits at m (sorted heights, a copy is
// edited).
// `buried`: only a point with the whole band inside one span of the solid (more than `hi` of its body over the point): what the tops' shadow cut,
// which sees the surfaces within `hi` above a face, leaves standing inside a solid.
bool cutterDrops(const PreparedCutter& pc, const P2& m, double g, double lo, double hi, std::vector<double>& hits, bool useBand = true, bool buried = false)
{
	bool drop = false;
	if (pc.top)
	{
		for (const double h : hits)
			drop = drop || (h > g - hi && h < g + hi);
		return drop;
	}
	if (buried)
	{
		if (pc.src->projected)
			return false;
		if (hits.size() % 2)
			hits.insert(hits.begin(), -1e300);
		for (size_t k = 0; k + 1 < hits.size() && !drop; k += 2)
			drop = hits[k] <= g + lo && hits[k + 1] >= g + hi;
		return drop;
	}
	if (pc.src->projected)
	{
		// any surface over it, or inside the walls' outline (an open shell, no caps): even-odd crossings of a ray towards +x
		bool in = false;
		for (const Wall& wall : pc.walls)
			if ((wall.a[1] > m[1]) != (wall.b[1] > m[1]) && m[0] < wall.a[0] + (m[1] - wall.a[1]) * (wall.b[0] - wall.a[0]) / (wall.b[1] - wall.a[1]))
				in = !in;
		drop = in || !hits.empty();
	} else {
		const double y0 = g + lo, y1 = g + hi;
		for (const double h : hits)
			drop = drop || (h > y0 && h < y1);
		if (pc.band && useBand)
			return drop;
		// The odd-hit closure stays (kenshi-k16.7.358): rwh366's text says the original has no inside test, but against the reference pack removing it leaves
		// 426k u2 of 10,41's ground that the original does not have (inside the rebirth compound's bodies, boxes from -50 u to +130 u over the ground;
		// 133k u2 with it). Those bodies have no `interior mask` record (the carver, rwh381, is not what removes that ground); the stage that does is not found.
		// Only where the shell also encloses m sideways (kenshi-k16.7.498, helper rule kenshi-ffmi.49): a horizontal ray in each axis direction at the
		// ground band's height meets the cutter (any hit). A lone open sheet (a wall lid over Trader's Edge) closes nothing under it.
		if (hits.size() % 2 && sideRayHits(pc, m, y0, y1, 0, 1) && sideRayHits(pc, m, y0, y1, 0, -1) && sideRayHits(pc, m, y0, y1, 1, 1) && sideRayHits(pc, m, y0, y1, 1, -1))
			hits.insert(hits.begin(), -1e300);	// a shell open at the bottom (a rock sunk in the ground)
		for (size_t k = 0; k + 1 < hits.size() && !drop; k += 2)
			drop = hits[k] < y1 && hits[k + 1] > y0;
	}
	return drop;
}

// Cuts `pieces` (convex xz polygons lying on the plane y = gA x + gB z + gC) by one cutter: split along its triangles' xz edges and the lines where
// its planes cross the plane + lo / + hi, each piece dropped by its centre (the span rule; `projected`: any hit). `skipSelf` >= 0: hits within it of
// the plane do not count (a top face does not cut itself). Returns the number of pieces dropped.
// A part of a piece that loses nothing comes back whole, not as the fragments the cut lines made of it.
// `eps`: splitBy's tolerance. `adjust` (optional): edits the hits at a piece's centre before the rule reads them.
// The contour ground's terrain (Params::contour): Grid::fine, each half-step cell split on its b - c diagonal (fineSplit). The plane y = A x + B z + C
// of the triangle under q.
std::array<double, 3> finePlaneAt(const Grid& g, const P2& q)
{
	const double hs = g.step / 2, fx = (q[0] - g.fineX0) / hs, fz = (q[1] - g.fineZ0) / hs;
	const int fi = std::clamp((int)std::floor(fx), 0, g.fineNx - 2), fj = std::clamp((int)std::floor(fz), 0, g.fineNz - 2);
	const auto at = [&](int di, int dj) { return g.fine[(size_t)(fj + dj) * g.fineNx + fi + di]; };
	const double a = at(0, 0), b = at(1, 0), c = at(0, 1), d = at(1, 1);
	// y = a + u (b - a) + w (c - a) below the diagonal (u + w <= 1), d + (1 - u) (c - d) + (1 - w) (b - d) above; u = (x - X) / hs, w = (z - Z) / hs
	const double X = g.fineX0 + fi * hs, Z = g.fineZ0 + fj * hs;
	if (fx - fi + fz - fj <= 1)
	{
		const double A = (b - a) / hs, B = (c - a) / hs;
		return { A, B, a - A * X - B * Z };
	}
	const double A = (d - c) / hs, B = (d - b) / hs;
	return { A, B, d - A * (X + hs) - B * (Z + hs) };
}

// Calls f(corners, A, B, C) for every triangle of Grid::fine whose cell meets the box.
template <typename F>
void fineTrisIn(const Grid& g, const Box2& box, F&& f)
{
	const double hs = g.step / 2;
	const int i0 = std::max(0, (int)std::floor((box.x0 - g.fineX0) / hs)), i1 = std::min(g.fineNx - 2, (int)std::floor((box.x1 - g.fineX0) / hs));
	const int j0 = std::max(0, (int)std::floor((box.z0 - g.fineZ0) / hs)), j1 = std::min(g.fineNz - 2, (int)std::floor((box.z1 - g.fineZ0) / hs));
	for (int j = j0; j <= j1; ++j)
		for (int i = i0; i <= i1; ++i)
		{
			const double X = g.fineX0 + i * hs, Z = g.fineZ0 + j * hs;
			const auto at = [&](int di, int dj) { return g.fine[(size_t)(j + dj) * g.fineNx + i + di]; };
			const double a = at(0, 0), b = at(1, 0), c = at(0, 1), d = at(1, 1);
			const std::array<P2, 3> below = { { { X, Z }, { X + hs, Z }, { X, Z + hs } } }, above = { { { X + hs, Z }, { X + hs, Z + hs }, { X, Z + hs } } };
			double A = (b - a) / hs, B = (c - a) / hs;
			f(below, A, B, a - A * X - B * Z);	// fineSplit's two
			A = (d - c) / hs;
			B = (d - b) / hs;
			f(above, A, B, d - A * (X + hs) - B * (Z + hs));
		}
}

// `fine` (optional, Params::contour): the ground is not the plane gA gB gC but the terrain of Grid::fine. A cutter triangle's lo / hi lines then
// come from each terrain triangle under it (only where the line crosses that triangle), and a piece is decided over the terrain's height at its centre.
std::size_t cutByCutter(const PreparedCutter& pc, std::vector<std::vector<P2>>& pieces, double gA, double gB, double gC, double lo, double hi,
	double skipSelf, double eps = 1e-4, const std::function<void(const P2&, std::vector<double>&)>* adjust = nullptr, const Grid* fine = nullptr)
{
	// One piece under the cuts: a binary tree, each split line making two children of every leaf it crosses. A node all of whose leaves stay comes
	// out whole (kenshi-k16.7.212): the cut lines of a part that loses nothing leave no fragments (zone 52,52's tops were 4.4 M pieces, two thirds
	// of its faces under 1 u2, 31 tiles over the polygon cap).
	struct Node
	{
		std::vector<P2> poly;
		Box2 box;	// of poly: splitAll tests every leaf against each line's box (kenshi-ffmi.164: recomputed, it was half the contour bake)
		int kid[2] = { -1, -1 };
		bool split = false, kept = false;
	};
	std::size_t dropped = 0;
	std::vector<double> hits;
	std::vector<P2> neg, pos;
	std::vector<std::vector<P2>> next;
	std::vector<Node> nodes;
	std::vector<int> leaves, grown, near;
	std::unordered_set<int64_t> sidesDone;	// fine cells whose sides and diagonal already split this piece's leaves
	for (std::vector<P2>& piece : pieces)
	{
		const Box2 pbox = boxOf(piece);
		if (!pc.box.overlaps(pbox))
		{
			next.push_back(std::move(piece));
			continue;
		}
		nodes.clear();
		nodes.push_back({ std::move(piece), pbox });
		leaves = { 0 };
		sidesDone.clear();
		// `inside` (optional): only the leaves whose centre it holds
		const auto splitAll = [&](const Line& L, const Box2& within, const std::function<bool(const P2&)>& inside = nullptr)
		{
			grown.clear();
			for (const int at : leaves)
			{
				if (!nodes[at].box.overlaps(within) || (inside && !inside(centreOf(nodes[at].poly))) || !splitBy(nodes[at].poly, L, neg, pos, eps))
				{
					grown.push_back(at);
					continue;
				}
				nodes[at].split = true;
				int side = 0;
				for (const std::vector<P2>* half : { &neg, &pos })
				{
					if (std::fabs(area2(*half)) > 1e-8)
					{
						nodes[at].kid[side] = (int)nodes.size();
						grown.push_back((int)nodes.size());
						nodes.push_back({ *half, boxOf(*half) });
					}
					++side;
				}
			}
			leaves.swap(grown);
		};
		for (const Wall& w : pc.walls)
			if (w.box.overlaps(pbox))
				splitAll(w.L, w.box);
		trisNear(pc, pbox, 1e-6, near);
		for (const int k : near)
		{
			const CutTri& t = pc.tris[k];
			if (!t.box.overlaps(pbox))
				continue;
			for (const Line& L : t.edge)
				splitAll(L, t.box);
			if (pc.src->projected)
				continue;
			// where the cutter plane is at ground + lo / + hi
			if (fine)
			{
				Box2 within;
				within.add(std::max(t.box.x0, pbox.x0), std::max(t.box.z0, pbox.z0));
				within.add(std::min(t.box.x1, pbox.x1), std::min(t.box.z1, pbox.z1));
				fineTrisIn(*fine, within, [&](const std::array<P2, 3>& v, double A, double B, double C)
				{
					const double da = t.A - A, db = t.B - B, len = std::hypot(da, db);
					if (len < 1e-9)
						return;
					for (const double h : { pc.top ? -hi : lo, hi })
					{
						const Line L{ da / len, db / len, (t.C - C - h) / len };
						const double s0 = L.at(v[0]), s1 = L.at(v[1]), s2 = L.at(v[2]);
						if ((s0 > 1e-9 && s1 > 1e-9 && s2 > 1e-9) || (s0 < -1e-9 && s1 < -1e-9 && s2 < -1e-9))
							continue;	// the planes are not lo / hi apart over this terrain triangle
						// Cut only into the leaves inside this terrain triangle, the leaves split on its cell's sides and diagonal first: a line run past
						// its triangle lies a hair beside the neighbour's own line (the terrain bends there) and left corners 1e-4 u apart (zone 52,52 patch).
						// fineTrisIn's cell split is b - c (W, kworld::Heightmap::groundHeight): v is (X, Z), (X + hs, Z), (X, Z + hs) below the
						// diagonal x + z = X + Z + hs, or (X + hs, Z), (X + hs, Z + hs), (X, Z + hs) above it. (Until this was read on b - c the cell
						// came out zero wide and no lo / hi line ever split a leaf: knav_ground zone 46.16, ground under plinths, kenshi-ffmi.144.)
						const double hs = fine->step / 2;
						const P2 c0 = { std::min({ v[0][0], v[1][0], v[2][0] }), std::min({ v[0][1], v[1][1], v[2][1] }) }, c1 = { c0[0] + hs, c0[1] + hs };
						const bool below = v[0][0] == c0[0] && v[0][1] == c0[1];
						Box2 cell;
						cell.add(c0[0], c0[1]);
						cell.add(c1[0], c1[1]);
						// Once per cell and piece: every leaf a later pass could meet descends from one this pass already split, so lies on one side of
						// each line (within eps) and would not split again.
						const int64_t ci = std::llround((c0[0] - fine->fineX0) / hs), cj = std::llround((c0[1] - fine->fineZ0) / hs);
						if (sidesDone.insert((cj << 32) | (ci & 0xffffffff)).second)
							for (const Line& side : { Line{ 1, 0, -c0[0] }, Line{ 1, 0, -c1[0] }, Line{ 0, 1, -c0[1] }, Line{ 0, 1, -c1[1] },
								Line{ kHalfSqrt2, kHalfSqrt2, -(c0[0] + c0[1] + hs) * kHalfSqrt2 } })
								splitAll(side, cell);
						splitAll(L, cell, [&](const P2& m)
						{
							return m[0] > c0[0] && m[0] < c1[0] && m[1] > c0[1] && m[1] < c1[1] && ((m[0] - c0[0]) + (m[1] - c0[1]) < hs) == below;
						});
					}
				});
				continue;
			}
			const double da = t.A - gA, db = t.B - gB, len = std::hypot(da, db);
			if (len < 1e-9)
				continue;
			for (const double h : { pc.top ? -hi : lo, hi })
				splitAll(Line{ da / len, db / len, (t.C - gC - h) / len }, t.box);
		}
		for (const int at : leaves)
		{
			const std::vector<P2>& w = nodes[at].poly;
			P2 m = { 0, 0 };
			for (const P2& p : w)
			{
				m[0] += p[0] / w.size();
				m[1] += p[1] / w.size();
			}
			hitsAt(pc, m, hits, near);
			double g = gA * m[0] + gB * m[1] + gC;
			if (fine)
			{
				const std::array<double, 3> gp = finePlaneAt(*fine, m);
				g = gp[0] * m[0] + gp[1] * m[1] + gp[2];
			}
			if (skipSelf >= 0)
				hits.erase(std::remove_if(hits.begin(), hits.end(), [&](double h) { return std::fabs(h - g) <= skipSelf; }), hits.end());
			if (adjust)
				(*adjust)(m, hits);
			const bool drop = cutterDrops(pc, m, g, lo, hi, hits, skipSelf < 0);	// a top (skipSelf) keeps the span rule: a top inside a rock is no walkable face
			nodes[at].kept = !drop;
			dropped += drop;
		}
		// children come after their parent: bottom-up, a split node is kept when both halves are (a half with no area counts as lost)
		for (int at = (int)nodes.size() - 1; at >= 0; --at)
			if (nodes[at].split)
				nodes[at].kept = nodes[at].kid[0] >= 0 && nodes[at].kid[1] >= 0 && nodes[nodes[at].kid[0]].kept && nodes[nodes[at].kid[1]].kept;
		grown = { 0 };
		while (!grown.empty())
		{
			const int at = grown.back();
			grown.pop_back();
			if (nodes[at].kept)
				next.push_back(std::move(nodes[at].poly));
			else
				for (const int kid : { nodes[at].kid[1], nodes[at].kid[0] })
					if (kid >= 0)
						grown.push_back(kid);
		}
	}
	pieces = std::move(next);
	return dropped;
}

void Gen::cut(const std::vector<Cutter>& cutters, Stats& st)
{
	if (cutters.empty())
		return;
	hasTop_.assign(pcs_.size(), 0);
	{
		std::unordered_set<std::string> owners;
		for (const Source& source : sources_)
			owners.insert(source.owner->label);
		for (size_t i = 0; i < pcs_.size(); ++i)
			hasTop_[i] = owners.count(cutters[i].label) != 0;
	}
	const std::vector<PreparedCutter>& pcs = pcs_;
	st.cutters = pcs.size();
	const double lo = prm_.cutBase, hi = prm_.characterHeight;	// not the original's 0.01 u ray start (rwh366): it adds ~5 % ground slivers in dense zones for nothing the carver does not do (kenshi-k16.7.358)

	// vertices by xz (one level): a hash of 1e-3 cells, searched 3 x 3 with the kSeamOn tolerance
	const size_t gridCount = P_.size();
	std::unordered_map<uint64_t, std::vector<int>> byPos;
	const auto cellKey = [](int64_t cx, int64_t cz) { return ((uint64_t)(uint32_t)cx << 32) | (uint32_t)cz; };
	const auto find = [&](double x, double z) -> int
	{
		const int64_t cx = (int64_t)std::floor(x * 1e3), cz = (int64_t)std::floor(z * 1e3);
		for (int64_t dx = -1; dx <= 1; ++dx)
			for (int64_t dz = -1; dz <= 1; ++dz)
			{
				const auto it = byPos.find(cellKey(cx + dx, cz + dz));
				if (it == byPos.end())
					continue;
				for (const int v : it->second)
					if (std::fabs(P_[v][0] - x) < kSeamOn && std::fabs(P_[v][2] - z) < kSeamOn)
						return v;
			}
		return -1;
	};
	const auto insert = [&](int v) { byPos[cellKey((int64_t)std::floor(P_[v][0] * 1e3), (int64_t)std::floor(P_[v][2] * 1e3))].push_back(v); };

	std::vector<std::vector<int>> polys;	// the kept pieces as vertex ids, counter-clockwise
	std::vector<int> polyPiece;	// per polygon: its triangle's Tri::piece
	const bool onTerrain = contour();
	const Grid* fine = onTerrain ? &g_ : nullptr;
	const size_t triCount = T_.size();
	for (size_t ti = 0; ti < triCount; ++ti)
	{
		if (!T_[ti].alive)
			continue;
		const std::array<int, 3> tv = T_[ti].v;
		const P3& a = P_[tv[0]], & b = P_[tv[1]], & c = P_[tv[2]];
		Box2 box;
		double ymin = 1e300, ymax = -1e300;
		for (const P3* p : { &a, &b, &c })
		{
			box.add((*p)[0], (*p)[2]);
			ymin = std::min(ymin, (*p)[1]);
			ymax = std::max(ymax, (*p)[1]);
		}
		if (onTerrain)
		{
			// the contour ground's triangle is long: the terrain under it reaches past its corners' heights
			const double hs = g_.step / 2;
			const int fi0 = std::max(0, (int)std::floor((box.x0 - g_.fineX0) / hs)), fi1 = std::min(g_.fineNx - 1, (int)std::ceil((box.x1 - g_.fineX0) / hs));
			const int fj0 = std::max(0, (int)std::floor((box.z0 - g_.fineZ0) / hs)), fj1 = std::min(g_.fineNz - 1, (int)std::ceil((box.z1 - g_.fineZ0) / hs));
			for (int fj = fj0; fj <= fj1; ++fj)
				for (int fi = fi0; fi <= fi1; ++fi)
				{
					ymin = std::min(ymin, g_.fine[(size_t)fj * g_.fineNx + fi]);
					ymax = std::max(ymax, g_.fine[(size_t)fj * g_.fineNx + fi]);
				}
		}
		std::vector<const PreparedCutter*> near, nearFaces;
		for (const PreparedCutter& pc : pcs)
			if (pc.box.overlaps(box) && (pc.src->projected || (pc.src->min[1] < ymax + hi && pc.src->max[1] > ymin + lo)))
				near.push_back(&pc);
		for (const PreparedCutter& pc : facePcs_)
			if (pc.box.overlaps(box) && pc.src->min[1] < ymax + hi && pc.src->max[1] > ymin - hi)
				nearFaces.push_back(&pc);
		std::vector<const Cutter*> carvers;
		for (const Cutter& c : cutters)
			if (c.carve && c.min[0] <= box.x1 && c.max[0] >= box.x0 && c.min[2] <= box.z1 && c.max[2] >= box.z0 && c.min[1] < ymax + 0.1 && c.max[1] > ymin - 0.1)
				carvers.push_back(&c);
		if (near.empty() && nearFaces.empty() && carvers.empty())
			continue;
		// the ground plane y = gA x + gB z + gC
		const P3 n = normal(a, b, c);
		const double gA = -n[0] / n[1], gB = -n[2] / n[1], gC = a[1] - gA * a[0] - gB * a[2];
		std::vector<std::vector<P2>> pieces = { { { a[0], a[2] }, { b[0], b[2] }, { c[0], c[2] } } };
		bool changed = false;
		// The tops first (kenshi-k16.7.291): the ground goes under (or over) every kept top piece within characterHeight of it, cut along the piece's own
		// edges. The pieces were decided against the terrain itself (topPieces), so the ground's border there is the top's outline: the same xz
		// points, the same height where the two meet and a step where the top hovers.
		for (const PreparedCutter* pc : nearFaces)
		{
			if (pieces.empty())
				break;
			const std::size_t dropped = cutByCutter(*pc, pieces, gA, gB, gC, lo, hi, -1, 1e-4, nullptr, fine);
			st.piecesDropped += dropped;
			changed = changed || dropped > 0;
		}
		// Then the shapes. A shape whose owner has tops has already cut along them: its own lines within seamTol of a corner the pieces made give way to
		// it (no sliver between a piece's edge and the shape's edge it was made from). Its surfaces at or under the terrain itself (within cutBase +
		// seamPlane over it: where its top was the ground's and no piece stands) do not cut the ground lying under them.
		const std::function<void(const P2&, std::vector<double>&)> adjust = [&](const P2& m, std::vector<double>& hits)
		{
			const double floor = terrainAt(m) + prm_.cutBase + prm_.seamPlane;
			std::erase_if(hits, [&](double h) { return h <= floor; });
		};
		for (const PreparedCutter* pc : near)
		{
			if (pieces.empty())
				break;
			const bool seam = hasTop_[pc - pcs.data()];
			const std::size_t dropped = cutByCutter(*pc, pieces, gA, gB, gC, lo, hi, -1, seam && !nearFaces.empty() ? prm_.seamTol : 1e-4, seam ? &adjust : nullptr, fine);
			st.piecesDropped += dropped;
			changed = changed || dropped > 0;
		}
		// The interior-mask carver, last (rwh381; the original's generator runs it after the shadow-prism split): each piece, lifted onto the ground,
		// is cut along the mask solids' planes and what lies inside one goes (kenshi-ffmi.161). The cut points keep only their x, z.
		for (const Cutter* c : carvers)
		{
			std::vector<std::vector<P2>> kept;
			bool cut = false;
			for (const std::vector<P2>& piece : pieces)
			{
				solid::Poly lifted;
				for (const P2& p : piece)
					lifted.push_back({ p[0], onTerrain ? terrainAt(p) : gA * p[0] + gB * p[1] + gC, p[1] });
				std::vector<solid::Poly> in;
				const std::vector<solid::Poly> out = solid::clip(*c->carve, lifted, &in);
				if (in.empty())
				{
					kept.push_back(piece);
					continue;
				}
				cut = true;
				++st.piecesDropped;
				for (const solid::Poly& o : out)
				{
					std::vector<P2> flat;
					for (const solid::P3& p : o)
						flat.push_back({ p[0], p[2] });
					kept.push_back(std::move(flat));
				}
			}
			pieces = std::move(kept);
			changed = changed || cut;
		}
		changed = changed || pieces.size() != 1;
		if (!changed)
			continue;
		++st.cutGroundTris;
		T_[ti].alive = false;
		for (const int v : tv)
			if (find(P_[v][0], P_[v][2]) < 0)
				insert(v);
		for (const std::vector<P2>& piece : pieces)
		{
			std::vector<int> ids;
			for (const P2& p : piece)
			{
				int v = find(p[0], p[1]);
				if (v < 0)
				{
					v = addVertex({ p[0], onTerrain ? terrainAt(p) : gA * p[0] + gB * p[1] + gC, p[1] });
					insert(v);
				}
				if (ids.empty() || (ids.back() != v && ids.front() != v))
					ids.push_back(v);
			}
			if (ids.size() >= 3)
			{
				polys.push_back(std::move(ids));
				polyPiece.push_back(T_[ti].piece);
			}
			++st.piecesKept;
		}
	}
	st.cutVertices = P_.size() - gridCount;

	// T-junctions: a cut point on another polygon's edge (a neighbour's, or an untouched grid triangle's) goes into that edge
	constexpr double cell = 16;
	std::unordered_map<uint64_t, std::vector<int>> byCell;
	for (size_t v = gridCount; v < P_.size(); ++v)
		byCell[cellKey((int64_t)std::floor(P_[v][0] / cell), (int64_t)std::floor(P_[v][2] / cell))].push_back((int)v);
	const auto repair = [&](std::vector<int>& poly)
	{
		bool any = false;
		std::vector<int> out;
		for (size_t k = 0; k < poly.size(); ++k)
		{
			const int u = poly[k], w = poly[(k + 1) % poly.size()];
			out.push_back(u);
			const P3& U = P_[u], & W = P_[w];
			const double dx = W[0] - U[0], dz = W[2] - U[2], len2 = dx * dx + dz * dz;
			if (len2 < 1e-12)
				continue;
			std::vector<std::pair<double, int>> on;
			const int64_t cx0 = (int64_t)std::floor(std::min(U[0], W[0]) / cell), cx1 = (int64_t)std::floor(std::max(U[0], W[0]) / cell);
			const int64_t cz0 = (int64_t)std::floor(std::min(U[2], W[2]) / cell), cz1 = (int64_t)std::floor(std::max(U[2], W[2]) / cell);
			for (int64_t cx = cx0; cx <= cx1; ++cx)
				for (int64_t cz = cz0; cz <= cz1; ++cz)
				{
					const auto it = byCell.find(cellKey(cx, cz));
					if (it == byCell.end())
						continue;
					for (const int q : it->second)
					{
						if (q == u || q == w)
							continue;
						const double t = ((P_[q][0] - U[0]) * dx + (P_[q][2] - U[2]) * dz) / len2;
						if (t <= 1e-9 || t >= 1 - 1e-9)
							continue;
						if (std::fabs(cross2(U, W, P_[q])) / std::sqrt(len2) < kSeamOn)
							on.push_back({ t, q });
					}
				}
			std::sort(on.begin(), on.end());
			for (const auto& [t, q] : on)
			{
				(void)t;
				out.push_back(q);
				++st.tjunctions;
				any = true;
			}
		}
		if (any)
			poly = std::move(out);
		return any;
	};
	for (std::vector<int>& poly : polys)
		repair(poly);
	for (size_t ti = 0; ti < triCount; ++ti)
	{
		if (!T_[ti].alive)
			continue;
		std::vector<int> poly = { T_[ti].v[0], T_[ti].v[1], T_[ti].v[2] };
		if (repair(poly))
		{
			T_[ti].alive = false;
			polys.push_back(std::move(poly));
			polyPiece.push_back(T_[ti].piece);
		}
	}
	// a polygon that visits a vertex twice (a needle the merge pinched off) splits there into loops
	std::vector<std::vector<int>> loops;
	std::vector<int> loopPiece;
	for (size_t pi = 0; pi < polys.size(); ++pi)
	{
		std::vector<std::vector<int>> stack = { std::move(polys[pi]) };
		while (!stack.empty())
		{
			std::vector<int> p = std::move(stack.back());
			stack.pop_back();
			bool split = false;
			for (size_t i = 0; i < p.size() && !split; ++i)
				for (size_t j = i + 1; j < p.size() && !split; ++j)
					if (p[i] == p[j])
					{
						stack.push_back(std::vector<int>(p.begin() + i, p.begin() + j));
						std::vector<int> rest(p.begin() + j, p.end());
						rest.insert(rest.end(), p.begin(), p.begin() + i);
						stack.push_back(std::move(rest));
						split = true;
					}
			if (!split && p.size() >= 3)
			{
				loops.push_back(std::move(p));
				loopPiece.push_back(polyPiece[pi]);
			} else if (!split) {
				++st.slivers;
			}
		}
	}
	std::vector<std::array<int, 3>> tris;
	for (size_t li = 0; li < loops.size(); ++li)
	{
		const std::vector<int>& poly = loops[li];
		tris.clear();
		double a2 = 0;
		for (size_t k = 0; k < poly.size(); ++k)
			a2 += P_[poly[k]][0] * P_[poly[(k + 1) % poly.size()]][2] - P_[poly[(k + 1) % poly.size()]][0] * P_[poly[k]][2];
		if (std::fabs(a2) < 1e-3)
		{
			++st.slivers;	// collapsed by the 1e-4 vertex merge: its neighbours share its points, no gap
			continue;
		}
		if (!earClip(poly, tris))
		{
			++st.clipFailed;
			continue;
		}
		for (const auto& t : tris)
			addTri(t, {}, -1, loopPiece[li]);
	}
}

// Spike trim: an outline corner (a vertex with one boundary edge in, one out) that is convex and sharper than trimAngleDeg is cut across
// where it is trimWidth wide: the line perpendicular to its bisector at d = W / (2 tan(angle / 2)) from the tip (at most trimMaxDepth).
// The triangles reached from the tip on the near side of that line are split by it and their tip side dropped (kept in st.culled). A tip
// whose near side reaches more than 1.5x the ideal tip triangle (the outline turns away before the cut line: not a spike) is left alone.
void Gen::trim(Stats& st)
{
	if (prm_.trimWidth <= 0 || prm_.trimAngleDeg <= 0)
		return;
	const auto key = [](int a, int b) { return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b; };
	const double maxCos = std::cos(prm_.trimAngleDeg * 3.14159265358979 / 180.0);
	for (int pass = 0; pass < 4; ++pass)
	{
		std::unordered_map<uint64_t, int> edgeTri;
		for (size_t t = 0; t < T_.size(); ++t)
			if (T_[t].alive)
				for (int k = 0; k < 3; ++k)
					edgeTri[key(T_[t].v[k], T_[t].v[(k + 1) % 3])] = (int)t;
		std::unordered_map<int, std::vector<int>> outB, inB;	// boundary edges by vertex
		for (const auto& [k, t] : edgeTri)
		{
			(void)t;
			const int a = (int)(k >> 32), b = (int)(k & 0xffffffffu);
			if (!edgeTri.count(key(b, a)))
			{
				outB[a].push_back(b);
				inB[b].push_back(a);
			}
		}
		struct Tip { double angle; int v, a, b; };
		std::vector<Tip> tips;
		for (const auto& [v, outs] : outB)
		{
			if (outs.size() != 1 || rim_[v])
				continue;
			const auto in = inB.find(v);
			if (in == inB.end() || in->second.size() != 1)
				continue;
			const int a = in->second[0], b = outs[0];
			const P3& V = P_[v], & A = P_[a], & B = P_[b];
			const double ux = A[0] - V[0], uz = A[2] - V[2], wx = B[0] - V[0], wz = B[2] - V[2];
			const double lu = std::hypot(ux, uz), lw = std::hypot(wx, wz);
			if (lu < 1e-9 || lw < 1e-9)
				continue;
			const double c = (ux * wx + uz * wz) / (lu * lw);
			if (c < maxCos || cross2(A, V, B) < -1e-9 * lu * lw)	// wider than the limit, or a reflex corner (a crack into the ground)
				continue;
			tips.push_back({ std::acos(std::clamp(c, -1.0, 1.0)), v, a, b });
		}
		if (tips.empty())
			break;
		std::sort(tips.begin(), tips.end(), [](const Tip& x, const Tip& y) { return x.angle < y.angle; });
		std::vector<uint8_t> touched(T_.size(), 0);
		std::unordered_map<uint64_t, int> cutPoint;
		size_t trimmedThisPass = 0;
		for (const Tip& tip : tips)
		{
			const P3 V = P_[tip.v];
			double ux = P_[tip.a][0] - V[0], uz = P_[tip.a][2] - V[2], wx = P_[tip.b][0] - V[0], wz = P_[tip.b][2] - V[2];
			const double lu = std::hypot(ux, uz), lw = std::hypot(wx, wz);
			double bx = ux / lu + wx / lw, bz = uz / lu + wz / lw;
			const double lb = std::hypot(bx, bz);
			if (lb < 1e-12)
				continue;
			bx /= lb;
			bz /= lb;
			const double half = tip.angle / 2;
			const double d = half > 1e-9 ? std::min(prm_.trimMaxDepth, prm_.trimWidth / (2 * std::tan(half))) : prm_.trimMaxDepth;
			const auto f = [&](int q) { return (P_[q][0] - V[0]) * bx + (P_[q][2] - V[2]) * bz - d; };

			// the triangles on the tip's side of the cut line, reached from the tip
			std::vector<int> set, stack;
			bool ok = true;
			for (const int t : vt_[tip.v])
				if (T_[t].alive)
					stack.push_back(t);
			while (!stack.empty() && ok)
			{
				const int t = stack.back();
				stack.pop_back();
				if (std::find(set.begin(), set.end(), t) != set.end())
					continue;
				if ((size_t)t >= touched.size() || touched[t] || set.size() >= 64)
				{
					ok = false;
					break;
				}
				set.push_back(t);
				for (int k = 0; k < 3; ++k)
				{
					const int a = T_[t].v[k], b = T_[t].v[(k + 1) % 3];
					if (f(a) < 0 || f(b) < 0)
					{
						const auto o = edgeTri.find(key(b, a));
						if (o != edgeTri.end() && T_[o->second].alive)
							stack.push_back(o->second);
					}
				}
			}
			if (!ok || set.empty())
			{
				++st.trimSkipped;
				continue;
			}
			const Line L = { bx, bz, -(V[0] * bx + V[2] * bz) - d };
			double area = 0;
			std::vector<P2> neg, pos;
			for (const int t : set)
			{
				const std::vector<P2> p = { { P_[T_[t].v[0]][0], P_[T_[t].v[0]][2] }, { P_[T_[t].v[1]][0], P_[T_[t].v[1]][2] },
					{ P_[T_[t].v[2]][0], P_[T_[t].v[2]][2] } };
				if (splitBy(p, L, neg, pos))
					area += std::fabs(area2(neg)) * 0.5;
				else if (L.at({ (p[0][0] + p[1][0] + p[2][0]) / 3, (p[0][1] + p[1][1] + p[2][1]) / 3 }) < 0)
					area += std::fabs(area2(p)) * 0.5;
			}
			if (area > 1.5 * 0.5 * d * prm_.trimWidth + 1e-6)
			{
				++st.trimSkipped;
				continue;
			}

			for (const int t : set)
			{
				touched[t] = 1;
				const std::array<int, 3> tv = T_[t].v;
				std::vector<int> keep;
				std::vector<P3> drop;
				for (int k = 0; k < 3; ++k)
				{
					const int i = tv[k], j = tv[(k + 1) % 3];
					const double fi = f(i), fj = f(j);
					if (fi <= 0)
						drop.push_back(P_[i]);
					if (fi >= 0)
						keep.push_back(i);
					if ((fi < 0 && fj > 0) || (fi > 0 && fj < 0))
					{
						const int lo = std::min(i, j), hi = std::max(i, j);
						int nv;
						const auto c = cutPoint.find(key(lo, hi));
						if (c != cutPoint.end())
						{
							nv = c->second;
						} else {
							const double flo = f(lo), fhi = f(hi), s = flo / (flo - fhi);
							P3 q = { P_[lo][0] + s * (P_[hi][0] - P_[lo][0]), P_[lo][1] + s * (P_[hi][1] - P_[lo][1]), P_[lo][2] + s * (P_[hi][2] - P_[lo][2]) };
							if (contour())
								q[1] = terrainAt({ q[0], q[2] });
							nv = addVertex(q);
							cutPoint[key(lo, hi)] = nv;
						}
						keep.push_back(nv);
						drop.push_back(P_[nv]);
					}
				}
				T_[t].alive = false;
				for (size_t k = 1; k + 1 < keep.size(); ++k)
					if (cross2(P_[keep[0]], P_[keep[k]], P_[keep[k + 1]]) > 1e-12)
						addTri({ keep[0], keep[k], keep[k + 1] }, {}, -1, T_[t].piece);
				for (size_t k = 1; k + 1 < drop.size(); ++k)
					st.culled.push_back({ drop[0], drop[k], drop[k + 1] });
			}
			st.trimmedArea += area;
			++st.trimmedTips;
			++trimmedThisPass;
		}
		if (!trimmedThisPass)
			break;
	}
}

// Ear clipping in xz, counter-clockwise input; picks the ear with the best smallest angle each step. False when it gets stuck.
bool Gen::earClip(const std::vector<int>& poly, std::vector<std::array<int, 3>>& out) const
{
	std::vector<int> p = poly;
	const auto quality = [&](int a, int b, int c)
	{
		const P3& A = P_[a], & B = P_[b], & C = P_[c];
		const double ab = std::hypot(B[0] - A[0], B[2] - A[2]), bc = std::hypot(C[0] - B[0], C[2] - B[2]), ca = std::hypot(A[0] - C[0], A[2] - C[2]);
		const double longest = std::max({ ab, bc, ca });
		return longest > 0 ? cross2(A, B, C) / (longest * longest) : 0.0;
	};
	while (p.size() > 3)
	{
		const size_t n = p.size();
		int best = -1;
		double bestQ = 0;
		for (size_t i = 0; i < n; ++i)
		{
			const int a = p[(i + n - 1) % n], b = p[i], c = p[(i + 1) % n];
			if (cross2(P_[a], P_[b], P_[c]) <= 1e-9)
				continue;
			bool clear = true;
			for (size_t k = 0; k < n && clear; ++k)
			{
				const int q = p[k];
				if (q == a || q == b || q == c)
					continue;
				clear = !(cross2(P_[a], P_[b], P_[q]) >= -1e-9 && cross2(P_[b], P_[c], P_[q]) >= -1e-9 && cross2(P_[c], P_[a], P_[q]) >= -1e-9);
			}
			if (!clear)
				continue;
			const double q = quality(a, b, c);
			if (best < 0 || q > bestQ)
			{
				best = (int)i;
				bestQ = q;
			}
		}
		if (best < 0)
			return false;
		out.push_back({ p[(best + n - 1) % n], p[best], p[(best + 1) % n] });
		p.erase(p.begin() + best);
	}
	if (p.size() == 3)
	{
		if (cross2(P_[p[0]], P_[p[1]], P_[p[2]]) <= 1e-9)
			return false;
		out.push_back({ p[0], p[1], p[2] });
	}
	return true;
}

bool Gen::evaluate(int v, Plan& plan)
{
	if (fixed_[v] || removed_[v])
		return false;
	std::vector<int>& inc = vt_[v];
	inc.erase(std::remove_if(inc.begin(), inc.end(), [&](int t) { return !T_[t].alive; }), inc.end());
	if (inc.empty())
		return false;
	if (topPass_)
	{
		if (topStuck_[v])
			return false;
		for (const int t : inc)
			if (T_[t].label != T_[inc[0]].label || T_[t].label < 0)
				return false;
	}
	if (flatTol_ >= 0)
		for (const int t : inc)
			if (T_[t].label >= 0 || T_[t].piece != T_[inc[0]].piece)
				return false;

	// the ring: each triangle (v, a, b) counter-clockwise gives the edge a -> b
	std::vector<std::pair<int, int>> edges;
	for (const int t : inc)
	{
		const auto& tv = T_[t].v;
		const int k = tv[0] == v ? 0 : tv[1] == v ? 1 : 2;
		edges.push_back({ tv[(k + 1) % 3], tv[(k + 2) % 3] });
	}
	const auto nextOf = [&](int a)
	{
		int found = -1;
		for (const auto& [x, y] : edges)
			if (x == a)
			{
				if (found >= 0)
					return -2;
				found = y;
			}
		return found;
	};
	int start = -1, starts = 0;
	for (const auto& [a, b] : edges)
	{
		(void)b;
		bool hasPrev = false;
		for (const auto& [x, y] : edges)
			hasPrev = hasPrev || y == a;
		if (!hasPrev)
		{
			start = a;
			++starts;
		}
	}
	if (starts > 1)
		return false;
	plan.ring.clear();
	plan.tris.clear();
	const bool boundary = starts == 1;
	if (!boundary && prm_.loopOnly && !topPass_ && !flatten_)
		return false;	// the original keeps no interior vertex (rwh.375): they go in retriangulate(), after the loops are simplified
	int cur = boundary ? start : edges[0].first;
	for (size_t guard = 0; guard <= edges.size() + 1; ++guard)
	{
		plan.ring.push_back(cur);
		const int nx = nextOf(cur);
		if (nx == -2)
			return false;
		if (nx < 0 || (!boundary && nx == plan.ring.front()))
			break;
		cur = nx;
	}
	if (plan.ring.size() != (boundary ? edges.size() + 1 : edges.size()))
		return false;

	const P3& V = P_[v];
	double capArea = 0;
	plan.border = boundary;
	plan.cut = 0;
	if (!boundary && v < (int)seamLine_.size() && seamLine_[v])
		return false;
	if (boundary && flatten_)
		return false;
	if (boundary && topPass_ && (linkCandidate(plan.ring.front(), v) || linkCandidate(v, plan.ring.back())))
		return false;
	if (boundary)
	{
		const int p = plan.ring.front(), n = plan.ring.back();
		const P3& A = P_[p], & B = P_[n];
		const double turn = cross2(V, A, B);	// > 0: the walkable wedge at v is under 180 deg, a convex corner
		const double area = std::fabs(turn) * 0.5;
		capArea = area;
		const double dx = B[0] - A[0], dz = B[2] - A[2], len2 = dx * dx + dz * dz;
		if (len2 < 1e-6)
			return false;
		double t = ((V[0] - A[0]) * dx + (V[2] - A[2]) * dz) / len2;
		t = std::clamp(t, 0.0, 1.0);
		const double chord = std::fabs(V[1] - (A[1] + t * (B[1] - A[1])));
		// the contour ground's border is where the walls are: a point goes only within contourBorderDepth of its neighbours' line, either way
		// (kenshi-ffmi.144: the 100 u2 corner rule cut a building's corner and shut a 5 u passage to a body of 2.6 at the Hub)
		if (flatTol_ >= 0 && std::fabs(turn) / std::sqrt(len2) > prm_.contourBorderDepth)
			return false;
		if (rimFree_[v])
		{
			if (area > 1e-6 || chord > prm_.heightError)
				return false;
		} else if (v < (int)seamLine_.size() && seamLine_[v]) {
			// on the seam, under no corner of a top: only a point that is straight on the border goes (the border is the top's own line before and
			// after). The cut leaves chains of them, one where each line of the pieces beside it crosses the top's edge, hundredths apart at a
			// corner where several pieces meet (kenshi-k16.7.310: five within 0.13 u at zone 18,35, a face a lattice step wide at that end)
			if (std::fabs(turn) / std::sqrt(len2) > kSeamOn || chord > prm_.buildingTol)
				return false;
		} else {
			// The ground's border is a terrain loop wherever no top lies across it, beside a building's wall as anywhere else: the original's building
			// block is chosen by the material of the faces on the loop, and a wall has no face (kenshi-k16.7.334: the shipped ground keeps 7 % of its wall
			// corners straight, ours kept 56 % at zone 18,35, one where each terrain triangle's edge crosses a wall's line). The concave pass reads the
			// same height error as the convex one (FUN_140de5740: block + 0x1c).
			const bool nearRim = prm_.materialRule && nearRim_[v];
			const double limArea = nearRim ? prm_.rimBorderArea : prm_.borderArea, limHeight = nearRim ? prm_.rimBorderHeight : prm_.borderHeight;
			if (area > (turn > 0 ? limArea : prm_.concaveArea) || chord > limHeight)
				return false;
			// ours, off by default: a long thin cut is under the area rule yet takes a corner of a passage off (the Hub bar's stoop, a stale zone: two
			// 3 u cuts left 8 u of 14), but the shipped outline of 8 current zones is nearer without it (kenshi-k16.7.334); the original's guards are loopGuard's
			if (turn > 0 && prm_.borderDepth > 0 && std::fabs(turn) > prm_.borderDepth * std::sqrt(len2))
			{
				++refusedDepth_;
				return false;
			}
			if (turn > 0 && !loopGuard(v, p, n, loopCut(A, V, B)))
				return false;
			if (turn <= 0 && capOverTop(A, V, B))
				return false;
		}
		if (turn <= 0 && capOverGround(v, A, V, B))
		{
			++refusedGround_;
			return false;
		}
		// the closing edge n -> p must not cross the ring
		for (size_t k = 1; k + 2 < plan.ring.size(); ++k)
			if (properCross(B, A, P_[plan.ring[k]], P_[plan.ring[k + 1]]))
				return false;
		if (plan.ring.size() >= 3 && !earClip(plan.ring, plan.tris))
			return false;
	} else if (!earClip(plan.ring, plan.tris)) {
		return false;
	}
	if (prm_.loopOnly && !topPass_)
	{
		// no sample rule: the border's chord test above is the loop's own height bound (rwh.291), an inner vertex is thrown away whole (rwh.375)
		for (const auto& t : plan.tris)
			if (boundary && !walkable(P_[t[0]], P_[t[1]], P_[t[2]]))
				return false;
		plan.cost = 0;
		plan.key = boundary && prm_.areaOrder ? 1e6 + capArea : 0;
		if (boundary)
			plan.cut = loopCut(P_[plan.ring.front()], V, P_[plan.ring.back()]);
		return true;
	}
	for (const auto& t : plan.tris)
		if (!walkable(P_[t[0]], P_[t[1]], P_[t[2]]))
			return false;

	// every sample the old triangles covered (and v) against the new surface
	double worst = 0;
	const auto check = [&](int q)
	{
		const P3& Q = P_[q];
		for (const auto& t : plan.tris)
		{
			double y;
			if (heightAt(P_[t[0]], P_[t[1]], P_[t[2]], Q, y))
			{
				worst = std::max(worst, std::fabs(Q[1] - y));
				return true;
			}
		}
		return boundary;	// a boundary removal may cut a sample off the walkable area
	};
	const double tol = flatTol_ >= 0 ? flatTol_ : prm_.heightError;
	if (!check(v))
		return false;
	for (const int t : inc)
		for (const int q : T_[t].pts)
			if (!check(q) || worst > tol)
				return false;
	if (worst > tol)
		return false;
	plan.cost = worst;
	if (boundary)
	{
		const P3& A = P_[plan.ring.front()], & B = P_[plan.ring.back()];
		plan.cut = loopCut(A, V, B);
	}
	plan.key = boundary && prm_.areaOrder ? 1e6 + capArea : worst;
	return true;
}

void Gen::apply(int v, const Plan& plan)
{
	if (plan.border && v < (int)loopOf_.size() && loopOf_[v] >= 0)
	{
		loopArea_[loopOf_[v]] -= plan.cut;
		addLoopSeg(plan.ring.front(), plan.ring.back(), loopOf_[v]);
	}
	if (plan.border)
		addBorderSeg(plan.ring.front(), plan.ring.back());
	std::vector<int> pts = { v };
	int label = -1;
	int piece = -1;
	for (const int t : vt_[v])
	{
		if (!T_[t].alive)
			continue;
		label = T_[t].label;
		piece = T_[t].piece;
		T_[t].alive = false;
		pts.insert(pts.end(), T_[t].pts.begin(), T_[t].pts.end());
		T_[t].pts.clear();
		T_[t].pts.shrink_to_fit();
	}
	vt_[v].clear();
	std::vector<std::vector<int>> share(plan.tris.size());
	for (const int q : pts)
	{
		for (size_t k = 0; k < plan.tris.size(); ++k)
		{
			double y;
			const auto& t = plan.tris[k];
			if (heightAt(P_[t[0]], P_[t[1]], P_[t[2]], P_[q], y))
			{
				share[k].push_back(q);
				break;
			}
		}
	}
	for (size_t k = 0; k < plan.tris.size(); ++k)
		addTri(plan.tris[k], std::move(share[k]), label, piece);
	removed_[v] = 1;
}

// The border loops before the pass: each loop's signed xz area and its edges in an 8 u grid (the guards below). A vertex with two outgoing
// border edges (a pinch) puts its loop out of the guard: -1.
void Gen::indexLoops()
{
	loopOf_.assign(P_.size(), -1);
	loopArea_.clear();
	loopSegs_.clear();
	loopCells_.clear();
	std::set<std::pair<int, int>> dir;
	for (const Tri& t : T_)
		if (t.alive)
			for (int k = 0; k < 3; ++k)
				dir.insert({ t.v[k], t.v[(k + 1) % 3] });
	std::unordered_map<int, int> next;
	std::unordered_set<int> pinch;
	borderSegs_.clear();
	borderCells_.clear();
	for (const auto& [a, b] : dir)
		if (!dir.count({ b, a }))
		{
			addBorderSeg(a, b);
			if (!next.emplace(a, b).second)
				pinch.insert(a);
		}
	std::unordered_set<int> seen;
	for (const auto& [start, first] : next)
	{
		if (seen.count(start))
			continue;
		std::vector<int> loop;
		bool ok = true;
		for (int u = start; !seen.count(u); )
		{
			seen.insert(u);
			loop.push_back(u);
			ok = ok && !pinch.count(u);
			const auto it = next.find(u);
			if (it == next.end())
			{
				ok = false;
				break;
			}
			u = it->second;
			if (u == start)
				break;
		}
		if (!ok || next.at(loop.back()) != start)
			continue;
		const int id = (int)loopArea_.size();
		double area = 0;
		for (size_t i = 0; i < loop.size(); ++i)
		{
			const P3& p = P_[loop[i]], & q = P_[loop[(i + 1) % loop.size()]];
			area += p[0] * q[2] - q[0] * p[2];
			loopOf_[loop[i]] = id;
			addLoopSeg(loop[i], loop[(i + 1) % loop.size()], id);
		}
		loopArea_.push_back(area * 0.5);
	}
}

void Gen::addBorderSeg(int s, int e)
{
	borderSegs_.push_back({ s, e });
	const P3& S = P_[s], & E = P_[e];
	for (int cx = (int)std::floor(std::min(S[0], E[0]) / 8); cx <= (int)std::floor(std::max(S[0], E[0]) / 8); ++cx)
		for (int cz = (int)std::floor(std::min(S[2], E[2]) / 8); cz <= (int)std::floor(std::max(S[2], E[2]) / 8); ++cz)
			borderCells_[cellKey(cx, cz)].push_back((int)borderSegs_.size() - 1);
}

// Whether the cap a concave border removal adds to the ground (the triangle A, V, B) reaches other ground within characterHeight: a border
// corner inside it, or a border edge across the new border A - B. The notch it fills is then not empty: a tongue of ground stands in it, across a
// slit from this side (kenshi-k16.7.307: the cap lay over the tongue, 0.3 u2 of ground twice at zone 52,52).
bool Gen::capOverGround(int v, const P3& A, const P3& V, const P3& B) const
{
	const double s = cross2(A, V, B) >= 0 ? 1 : -1;
	const double y = (A[1] + V[1] + B[1]) / 3;
	for (int cx = (int)std::floor(std::min({ A[0], V[0], B[0] }) / 8); cx <= (int)std::floor(std::max({ A[0], V[0], B[0] }) / 8); ++cx)
		for (int cz = (int)std::floor(std::min({ A[2], V[2], B[2] }) / 8); cz <= (int)std::floor(std::max({ A[2], V[2], B[2] }) / 8); ++cz)
		{
			const auto it = borderCells_.find(cellKey(cx, cz));
			if (it == borderCells_.end())
				continue;
			for (const int k : it->second)
			{
				const std::array<int, 2>& g = borderSegs_[k];
				if (removed_[g[0]] || removed_[g[1]] || g[0] == v || g[1] == v)
					continue;
				const P3& S = P_[g[0]], & E = P_[g[1]];
				if (std::fabs((S[1] + E[1]) / 2 - y) > prm_.characterHeight)
					continue;
				if (properCross(A, B, S, E))
					return true;
				for (const P3* q : { &S, &E })
					if (s * cross2(A, V, *q) > 1e-9 && s * cross2(V, B, *q) > 1e-9 && s * cross2(B, A, *q) > 1e-9)
						return true;
			}
		}
	return false;
}

// Whether a top's outline edge a - b may be the one the tops' link step joins to another face's edge: a border edge of the ground or of another top runs
// against it (the matcher's alignment) within the matcher's separation and step. The top pass keeps such an edge as it is: moving it would drop the
// link (kenshi-k16.7.346: the Metal Arch Bridge's deck lost the join to the ground at its end).
bool Gen::linkCandidate(int a, int b) const
{
	const P3& A = P_[a], & B = P_[b];
	const double dx = B[0] - A[0], dz = B[2] - A[2], len = std::hypot(dx, dz), sep = prm_.matchSeparation;
	if (len < 1e-9)
		return false;
	const double cosAlign = std::cos(prm_.matchAlignDeg * 3.14159265358979 / 180.0);
	for (int cx = (int)std::floor((std::min(A[0], B[0]) - sep) / 8); cx <= (int)std::floor((std::max(A[0], B[0]) + sep) / 8); ++cx)
		for (int cz = (int)std::floor((std::min(A[2], B[2]) - sep) / 8); cz <= (int)std::floor((std::max(A[2], B[2]) + sep) / 8); ++cz)
		{
			const auto it = borderCells_.find(cellKey(cx, cz));
			if (it == borderCells_.end())
				continue;
			for (const int k : it->second)
			{
				const std::array<int, 2>& g = borderSegs_[k];
				if (removed_[g[0]] || removed_[g[1]] || g[0] == a || g[1] == a || g[0] == b || g[1] == b)
					continue;
				const P3& S = P_[g[0]], & E = P_[g[1]];
				const double ex = E[0] - S[0], ez = E[2] - S[2], elen = std::hypot(ex, ez);
				// either direction: the same stretch of a top's edge comes wound both ways where two pieces fold over a step (kenshi-k16.7.346: 33,31, a
				// stair of tops lost its one join to the rest at a removal the matcher's direction test let through)
				if (elen < 1e-9 || std::fabs(dx * ex + dz * ez) / (len * elen) < cosAlign)
					continue;
				for (const P3* q : { &S, &E })
					if (segDist(A, B, *q) <= sep && std::fabs(q->at(1) - segY(A, B, *q)) <= prm_.matchStep)
						return true;
				for (const P3* q : { &A, &B })
					if (segDist(S, E, *q) <= sep && std::fabs(q->at(1) - segY(S, E, *q)) <= prm_.matchStep)
						return true;
			}
		}
	return false;
}

void Gen::addLoopSeg(int s, int e, int loop)
{
	loopSegs_.push_back({ s, e, loop });
	const P3& S = P_[s], & E = P_[e];
	const int c0x = (int)std::floor(std::min(S[0], E[0]) / 8), c1x = (int)std::floor(std::max(S[0], E[0]) / 8);
	const int c0z = (int)std::floor(std::min(S[2], E[2]) / 8), c1z = (int)std::floor(std::max(S[2], E[2]) / 8);
	for (int cx = c0x; cx <= c1x; ++cx)
		for (int cz = c0z; cz <= c1z; ++cz)
			loopCells_[cellKey(cx, cz)].push_back((int)loopSegs_.size() - 1);
}

// The original's two border-loop guards on a convex removal of v (chord a-b; `cut` is the signed loop area it takes away), as the helper
// measured them (rwh291; FUN_140de3df0 / FUN_140de1e10): the loop through v may not shrink to 0.75 of its area or flip its sign, and a corridor
// between the loop's stretches and those of any other loop (min 4 / max 6 u) that the chord would narrow from within the maximum to under the
// minimum keeps its corner (across loops: kenshi-k16.7.344, a yard whose only way out is a slit between two walls is two loops' gap).
// UNSURE: the corridor test's exact form, and its "both sides the same region" condition (every ground loop here is one region, so it is not
// tested). The loop area is carried, the corridor test looks at the border edges within reach of the chord.
bool Gen::loopGuard(int v, int a, int b, double cut) const
{
	if (v >= (int)loopOf_.size() || loopOf_[v] < 0)
		return true;
	const int loop = loopOf_[v];
	const double area = loopArea_[loop], after = area - cut;
	if (after * area <= 0 || std::fabs(after) <= prm_.loopShrink * std::fabs(area))
	{
		const_cast<Gen*>(this)->refusedLoop_++;
		return false;
	}
	const P3& A = P_[a], & B = P_[b], & V = P_[v];
	const double r = prm_.corridorMax;
	const int c0x = (int)std::floor((std::min(A[0], B[0]) - r) / 8), c1x = (int)std::floor((std::max(A[0], B[0]) + r) / 8);
	const int c0z = (int)std::floor((std::min(A[2], B[2]) - r) / 8), c1z = (int)std::floor((std::max(A[2], B[2]) + r) / 8);
	std::vector<int> seen;
	for (int cx = c0x; cx <= c1x; ++cx)
		for (int cz = c0z; cz <= c1z; ++cz)
		{
			const auto it = loopCells_.find(cellKey(cx, cz));
			if (it == loopCells_.end())
				continue;
			for (const int k : it->second)
			{
				const LoopSeg& g = loopSegs_[k];
				if (removed_[g.s] || removed_[g.e] || g.s == v || g.e == v || g.s == a || g.e == b
					|| std::find(seen.begin(), seen.end(), k) != seen.end())
					continue;
				seen.push_back(k);
				const P3& S = P_[g.s], & E = P_[g.e];
				const double before = std::min({ segDist(S, E, V), segDist(S, E, A), segDist(S, E, B) });
				const double now = std::min({ segDist(A, B, S), segDist(A, B, E), segDist(S, E, A), segDist(S, E, B) });
				if (before <= prm_.corridorMax && now < prm_.corridorMin && now < before)
				{
					const_cast<Gen*>(this)->refusedCorridor_++;
					return false;
				}
			}
		}
	return true;
}

// materialRule: which rule each border vertex takes. A loop (open at the rim or not) with a vertex within rimBand of the window rim takes the rim
// rule, every other the terrain rule: the ground beside a building's wall is a terrain loop (kenshi-k16.7.334, no building rule). A vertex on no loop
// (a pinch) goes by its own edges.
void Gen::classifyBorder(Stats& st)
{
	nearRim_.assign(P_.size(), 0);
	const double x1 = g_.x0 + (g_.nx - 1) * g_.step, z1 = g_.z0 + (g_.nz - 1) * g_.step;
	std::set<std::pair<int, int>> dir;
	for (const Tri& t : T_)
		if (t.alive)
			for (int k = 0; k < 3; ++k)
				dir.insert({ t.v[k], t.v[(k + 1) % 3] });
	std::map<int, std::vector<int>> byLoop;	// loop id -> its vertices
	const auto near = [&](int v)
	{
		const P3& p = P_[v];
		return std::min({ p[0] - g_.x0, x1 - p[0], p[2] - g_.z0, z1 - p[2] }) < prm_.rimBand;
	};
	for (const Tri& t : T_)
	{
		if (!t.alive)
			continue;
		for (int k = 0; k < 3; ++k)
		{
			const int a = t.v[k], b = t.v[(k + 1) % 3];
			if (dir.count({ b, a }))
				continue;
			if (std::hypot(P_[b][0] - P_[a][0], P_[b][2] - P_[a][2]) < 1e-9)
				continue;
			for (const int v : { a, b })
				nearRim_[v] = nearRim_[v] | (uint8_t)near(v);
		}
	}
	for (int v = 0; v < (int)P_.size(); ++v)
		if (loopOf_[v] >= 0)
			byLoop[loopOf_[v]].push_back(v);
	for (const auto& [lp, vs] : byLoop)
	{
		bool r = false;
		for (const int v : vs)
			r = r || nearRim_[v];
		for (const int v : vs)
			nearRim_[v] = nearRim_[v] | r;
		st.rimLoops += r;
		st.terrainLoops += !r;
	}
}

void Gen::simplify(Stats& st)
{
	indexLoops();
	if (prm_.materialRule)
		classifyBorder(st);
	drain(st);
	if (prm_.loopOnly)
		retriangulate(st);
	st.refusedLoop = refusedLoop_;
	st.refusedCorridor = refusedCorridor_;
	st.refusedDepth = refusedDepth_;
	st.refusedGround = refusedGround_;
}

// The original's stage 0x11 (rwh.374 / rwh.375): a region's interior is thrown away and re-triangulated from the simplified border loops by a
// constrained Delaunay triangulation, no interior vertex kept (a Steiner point only for a region over 1e5 u2, not ported). Every inner vertex
// goes by an ear-clipped ring (no height rule), then the edges that are not on a border are flipped by the in-circle test (Lawson) until none is
// left: from any triangulation of the same points that ends in the constrained Delaunay one. A vertex fixed or on a seam stays, as a point.
void Gen::retriangulate(Stats& st)
{
	flatten_ = true;
	std::vector<std::pair<int, int>> order;	// (degree, vertex): the small stars first, so the rings stay small
	for (int v = 0; v < (int)P_.size(); ++v)
		if (!removed_[v] && !fixed_[v])
		{
			int deg = 0;
			for (const int t : vt_[v])
				deg += T_[t].alive;
			if (deg > 0)
				order.push_back({ deg, v });
		}
	std::sort(order.begin(), order.end());
	Plan plan;
	for (const auto& [deg, v] : order)
	{
		(void)deg;
		if (evaluate(v, plan) && !plan.border)
		{
			apply(v, plan);
			++st.flattened;
		}
	}
	flatten_ = false;
	lawson(st, -1);
}

// The contour ground's inner vertices and fans (Params::contourFlatten, kenshi-ffmi.144): every inner vertex of one contour piece whose removal keeps
// the surface within contourFlatten of it goes (an ear-clipped ring, the smallest stars first), then the edges flip to the Delaunay choice within
// the piece. The cut's lines leave chains of points across a piece (one where each other line ends on it); the merge could only fan to them.
void Gen::delaunayGround(Stats& st)
{
	flatten_ = true;
	flatTol_ = prm_.contourFlatten;
	std::vector<std::pair<int, int>> order;	// (degree, vertex)
	for (int v = 0; v < (int)P_.size(); ++v)
		if (!removed_[v] && !fixed_[v])
		{
			int deg = 0;
			for (const int t : vt_[v])
				deg += T_[t].alive;
			if (deg > 0)
				order.push_back({ deg, v });
		}
	std::sort(order.begin(), order.end());
	for (const auto& [deg, v] : order)
	{
		(void)deg;
		if (unpinSeam(v))
			++st.unpinned;
	}
	Plan plan;
	for (const auto& [deg, v] : order)
	{
		(void)deg;
		if (evaluate(v, plan) && !plan.border)
		{
			apply(v, plan);
			++st.flattened;
		}
	}
	flatten_ = false;
	flatTol_ = -1;
	lawson(st, prm_.contourFlatten);
}

// A vertex on the line between two contour pieces (a tile line) that lies straight on it, between its two neighbours along the line, goes: the
// cut's lines end there on both sides (the T-junction repair put each one into the other piece's edge), and every one was the middle of a fan on
// both sides that the inner pass could not take, the piece rule holding it (kenshi-ffmi.144: the Hub ground had 2.5 times the grid ground's
// polygons, plain searches took 3.4 times as long and chose longer corridors). Each side is ear-clipped on its own and keeps its piece; the
// height bound is contourFlatten, as for an inner vertex. Detour links tiles over partial edges, so neither side needs the point.
bool Gen::unpinSeam(int v)
{
	if (fixed_[v] || removed_[v] || (v < (int)seamLine_.size() && seamLine_[v]))
		return false;
	std::vector<int>& inc = vt_[v];
	inc.erase(std::remove_if(inc.begin(), inc.end(), [&](int t) { return !T_[t].alive; }), inc.end());
	if (inc.size() < 3)
		return false;
	int pieceA = T_[inc[0]].piece, pieceB = -1;
	for (const int t : inc)
	{
		if (T_[t].label >= 0)
			return false;
		if (T_[t].piece != pieceA)
		{
			if (pieceB >= 0 && T_[t].piece != pieceB)
				return false;
			pieceB = T_[t].piece;
		}
	}
	if (pieceB < 0)
		return false;
	// the ring round v, counter-clockwise, and the piece of the triangle (v, ring[k], ring[k + 1])
	std::unordered_map<int, std::pair<int, int>> next;	// a -> (b, piece) for the triangle (v, a, b)
	for (const int t : inc)
	{
		const auto& tv = T_[t].v;
		const int k = tv[0] == v ? 0 : tv[1] == v ? 1 : 2;
		if (!next.emplace(tv[(k + 1) % 3], std::make_pair(tv[(k + 2) % 3], T_[t].piece)).second)
			return false;
	}
	std::vector<int> ring, side;
	int cur = next.begin()->first;
	for (size_t guard = 0; guard < next.size(); ++guard)
	{
		const auto it = next.find(cur);
		if (it == next.end())
			return false;	// open: v is on the ground's border
		ring.push_back(cur);
		side.push_back(it->second.second);
		cur = it->second.first;
	}
	if (cur != ring.front())
		return false;
	// the two ring vertices where the piece changes: the line through v
	std::vector<size_t> turns;
	for (size_t k = 0; k < ring.size(); ++k)
		if (side[k] != side[(k + ring.size() - 1) % ring.size()])
			turns.push_back(k);
	if (turns.size() != 2)
		return false;
	const int a = ring[turns[0]], b = ring[turns[1]];
	const P3& A = P_[a], & B = P_[b], & V = P_[v];
	const double dx = B[0] - A[0], dz = B[2] - A[2], len2 = dx * dx + dz * dz;
	if (len2 < 1e-6)
		return false;
	const double t = ((V[0] - A[0]) * dx + (V[2] - A[2]) * dz) / len2;
	if (t <= 0 || t >= 1 || std::fabs(cross2(A, B, V)) / std::sqrt(len2) > 1e-4)
		return false;
	if (std::fabs(V[1] - (A[1] + t * (B[1] - A[1]))) > prm_.contourFlatten)
		return false;
	// each side: the ring from one turn to the other, closed over the chord
	std::vector<std::array<int, 3>> tris[2];
	int pieces[2];
	for (int s = 0; s < 2; ++s)
	{
		std::vector<int> poly;
		for (size_t k = turns[s];; k = (k + 1) % ring.size())
		{
			poly.push_back(ring[k]);
			if (k == turns[1 - s])
				break;
		}
		pieces[s] = side[turns[s]];
		if (poly.size() < 3 || !earClip(poly, tris[s]))
			return false;
		for (const auto& tr : tris[s])
			if (!walkable(P_[tr[0]], P_[tr[1]], P_[tr[2]]))
				return false;
	}
	std::vector<int> pts = { v };
	for (const int t : inc)
	{
		T_[t].alive = false;
		pts.insert(pts.end(), T_[t].pts.begin(), T_[t].pts.end());
		T_[t].pts.clear();
		T_[t].pts.shrink_to_fit();
	}
	vt_[v].clear();
	for (int s = 0; s < 2; ++s)
		for (const auto& tr : tris[s])
		{
			std::vector<int> share;
			for (auto it = pts.begin(); it != pts.end();)
			{
				double y;
				if (heightAt(P_[tr[0]], P_[tr[1]], P_[tr[2]], P_[*it], y))
				{
					share.push_back(*it);
					it = pts.erase(it);
				} else {
					++it;
				}
			}
			addTri(tr, std::move(share), -1, pieces[s]);
		}
	removed_[v] = 1;
	return true;
}

// The border rules on the contour ground (kenshi-ffmi.144): the generator's simplifier, held to one contour piece and to contourFlatten in height. The
// contour's own outline is straight already; what it takes is the cut's: every building and rock outline kept each point the cut's lines left on it,
// chains hundredths apart beside a wall and at its corners, each the middle of a fan (the Hub ground stayed at 2.4 times the grid ground's polygons).
void Gen::simplifyContour(Stats& st)
{
	flatTol_ = prm_.contourFlatten;
	// the window's rim is the neighbouring window's too: a point on it goes only when it is straight there (the grid ground's rimFree_ rule)
	const double x1 = g_.x0 + (g_.nx - 1) * g_.step, z1 = g_.z0 + (g_.nz - 1) * g_.step;
	rimFree_.resize(P_.size(), 0);
	for (size_t v = 0; v < P_.size(); ++v)
		if (std::min({ std::fabs(P_[v][0] - g_.x0), std::fabs(P_[v][0] - x1), std::fabs(P_[v][2] - g_.z0), std::fabs(P_[v][2] - z1) }) < 1e-6)
			rimFree_[v] = 1;
	simplify(st);
	flatTol_ = -1;
	lawson(st, prm_.contourFlatten);
}

// Lawson's flips over the ground's inner edges (in-circle test, xz) until none is left. `heightTol` >= 0 (the contour ground): an edge flips only
// between two triangles of one contour piece, and only when the new diagonal's middle lies within heightTol of the old surface there.
void Gen::lawson(Stats& st, double heightTol)
{
	const auto key = [](int a, int b) { return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b; };
	std::unordered_map<uint64_t, int> owner;	// directed edge -> its alive triangle
	for (size_t t = 0; t < T_.size(); ++t)
		if (T_[t].alive && T_[t].label < 0)
			for (int k = 0; k < 3; ++k)
				owner[key(T_[t].v[k], T_[t].v[(k + 1) % 3])] = (int)t;
	std::vector<uint64_t> stack;
	for (const auto& [e, t] : owner)
		if (owner.count(key((int)(uint32_t)e, (int)(e >> 32))))
			stack.push_back(e);
	std::sort(stack.begin(), stack.end());
	size_t budget = 20 * (stack.size() + 16);
	while (!stack.empty() && budget-- > 0)
	{
		const uint64_t e = stack.back();
		stack.pop_back();
		const int a = (int)(e >> 32), b = (int)(uint32_t)e;
		const auto ia = owner.find(key(a, b)), ib = owner.find(key(b, a));
		if (ia == owner.end() || ib == owner.end())
			continue;
		const int t1 = ia->second, t2 = ib->second;
		const auto third = [&](int t, int x, int y)
		{
			for (const int w : T_[t].v)
				if (w != x && w != y)
					return w;
			return -1;
		};
		const int c = third(t1, a, b), d = third(t2, a, b);	// t1 = (a, b, c), t2 = (b, a, d), both counter-clockwise
		if (c < 0 || d < 0 || c == d)
			continue;
		const P3& A = P_[a], & B = P_[b], & C = P_[c], & D = P_[d];
		// the quad a d b c must be strictly convex at a and b for the flip c-d to stay inside it
		if (cross2(C, A, D) <= 1e-9 || cross2(C, D, B) <= 1e-9)
			continue;
		// d strictly inside the circle of (a, b, c): the determinant of the corners relative to d
		const double ax = A[0] - D[0], az = A[2] - D[2], bx = B[0] - D[0], bz = B[2] - D[2], cx = C[0] - D[0], cz = C[2] - D[2];
		const double det = (ax * ax + az * az) * (bx * cz - bz * cx) - (bx * bx + bz * bz) * (ax * cz - az * cx) + (cx * cx + cz * cz) * (ax * bz - az * bx);
		if (det <= 1e-9 * (std::fabs(ax) + std::fabs(az) + std::fabs(bx) + std::fabs(bz) + 1))
			continue;
		if (heightTol >= 0)
		{
			if (T_[t1].piece != T_[t2].piece)
				continue;
			// the new diagonal's middle on the old surface: the crossing of c-d with a-b, at the old edge's height there
			const double s = cross2(C, D, A) / (cross2(C, D, A) - cross2(C, D, B));	// share along a -> b where c-d crosses it
			const double atOld = A[1] + s * (B[1] - A[1]);
			const double tCd = cross2(A, B, C) / (cross2(A, B, C) - cross2(A, B, D));	// share along c -> d
			const double atNew = C[1] + tCd * (D[1] - C[1]);
			if (std::fabs(atOld - atNew) > heightTol || !walkable(C, D, B) || !walkable(D, C, A))
				continue;
		}
		const int piece = T_[t1].piece;
		for (const int t : { t1, t2 })
		{
			T_[t].alive = false;
			for (int k = 0; k < 3; ++k)
				owner.erase(key(T_[t].v[k], T_[t].v[(k + 1) % 3]));
		}
		const std::array<std::array<int, 3>, 2> made = { { { c, d, b }, { d, c, a } } };	// (c, d, b) and (d, c, a): both counter-clockwise
		for (const auto& m : made)
		{
			addTri(m, {}, -1, piece);
			const int t = (int)T_.size() - 1;
			for (int k = 0; k < 3; ++k)
				owner[key(m[k], m[(k + 1) % 3])] = t;
		}
		++st.flips;
		for (const auto& [x, y] : { std::pair<int, int>{ b, c }, { c, a }, { a, d }, { d, b } })
			if (owner.count(key(x, y)) && owner.count(key(y, x)))
				stack.push_back(key(x, y));
	}
}

// The greedy removal over every vertex `evaluate` accepts: cheapest first, a removal puts its ring back in the queue.
void Gen::drain(Stats& st)
{
	using Item = std::tuple<double, int, uint32_t>;
	std::priority_queue<Item, std::vector<Item>, std::greater<Item>> pq;
	Plan plan;
	for (int v = 0; v < (int)P_.size(); ++v)
		if (evaluate(v, plan))
			pq.push({ plan.key, v, stamp_[v] });
	while (!pq.empty())
	{
		const auto [cost, v, stamp] = pq.top();
		pq.pop();
		if (stamp != stamp_[v] || removed_[v])
			continue;
		if (!evaluate(v, plan))
			continue;
		if (plan.key > cost + 1e-9 && !pq.empty() && plan.key > std::get<0>(pq.top()))
		{
			pq.push({ plan.key, v, ++stamp_[v] });
			continue;
		}
		st.maxError = std::max(st.maxError, plan.cost);
		if (plan.border && prm_.materialRule)
		{
			st.removedRim += nearRim_[v];
			st.removedTerrain += !nearRim_[v];
		}
		apply(v, plan);
		++st.removed;
		const std::vector<int> ring = plan.ring;
		for (const int r : ring)
		{
			++stamp_[r];
			if (evaluate(r, plan))
				pq.push({ plan.key, r, stamp_[r] });
		}
	}
}

// The tops of map features and walkable foliage through the same vertex removal as the ground (kenshi-k16.7.346; the original: a rock is terrain
// material in the one mesh, rwh336, and the one simplifier takes its loops by the terrain block, rwh291 stages 0xe-0x14). Inner vertices go by the
// sample rule, the outline by the border rule; a building's top stays as it is. It runs after the ground's pass, on the tops' own triangles: a
// vertex whose faces are not all one owner's top is left alone, and so is one the join depends on: a step's corner (a ground corner stands on its
// xz, the link matches the two), a corner an edge of another top passes through (T-junction), a corner of a face that stays out.
void Gen::simplifyTops(Stats& st)
{
	if (topPolys_.empty() || !prm_.simplifyTops)
		return;
	// The tops among themselves first: a corner another top's edge passes through is put into that edge, so a piece's neighbour is its neighbour in
	// the mesh and the ring of a corner on the line between two pieces is closed (the same step finish takes for all faces; it finds nothing left here)
	{
		const auto key = [](int x, int y) { return ((uint64_t)(uint32_t)x << 32) | (uint32_t)y; };
		std::vector<std::vector<int>> poly = topPolys_;
		std::unordered_map<uint64_t, int> owner;
		for (size_t f = 0; f < poly.size(); ++f)
			for (size_t k = 0; k < poly[f].size(); ++k)
				owner[key(poly[f][k], poly[f][(k + 1) % poly[f].size()])] = (int)f;
		conform(poly, std::vector<uint8_t>(poly.size(), 0), owner, st);
		topPolys_ = std::move(poly);
		topStuck_.assign(P_.size(), 0);
	}
	std::vector<uint8_t> eligible(topLabels_.size(), 0);
	bool any = false;
	for (size_t l = 0; l < topLabels_.size(); ++l)
	{
		const Material m = materialOfLabel(topLabels_[l]);
		eligible[l] = (m == Material::Feature || m == Material::Foliage) && !topCutter_[l]->prebuilt;
		any = any || eligible[l];
	}
	if (!any)
		return;
	const auto cellOf = [](double v) { return (int64_t)std::floor(v / 8); };
	std::vector<uint8_t> onGround(P_.size(), 0);
	std::unordered_map<uint64_t, std::vector<int>> groundCells;
	for (const Tri& t : T_)
		if (t.alive)
			for (const int v : t.v)
				if (!onGround[v])
				{
					onGround[v] = 1;
					groundCells[cellKeyOf(cellOf(P_[v][0]), cellOf(P_[v][2]))].push_back(v);
				}
	std::unordered_map<uint64_t, std::vector<int>> topCells;	// every top polygon's corners
	std::vector<uint8_t> seenVert(P_.size(), 0);
	for (const std::vector<int>& tp : topPolys_)
		for (const int v : tp)
			if (!seenVert[v])
			{
				seenVert[v] = 1;
				topCells[cellKeyOf(cellOf(P_[v][0]), cellOf(P_[v][2]))].push_back(v);
				if (onGround[v])
					continue;	// a seam vertex: fixed already
				for (int64_t dx = -1; dx <= 1; ++dx)
					for (int64_t dz = -1; dz <= 1; ++dz)
					{
						const auto it = groundCells.find(cellKeyOf(cellOf(P_[v][0]) + dx, cellOf(P_[v][2]) + dz));
						if (it != groundCells.end())
							for (const int g : it->second)
								if (std::fabs(P_[g][0] - P_[v][0]) <= kSeamOn && std::fabs(P_[g][2] - P_[v][2]) <= kSeamOn)
									topStuck_[v] |= 1;
					}
			}
	std::vector<std::vector<int>> polys;	// the polygons that stay as they are
	std::vector<int> labels;
	std::vector<std::array<int, 3>> tris;
	std::vector<int> triLabel;
	std::vector<int> passPoly;	// the polygons that went into the pass, and where their triangles start in `tris`
	std::vector<std::size_t> passFirst;
	for (size_t i = 0; i < topPolys_.size(); ++i)
	{
		const std::vector<int>& tp = topPolys_[i];
		std::vector<std::array<int, 3>> fan;
		const bool ok = eligible[topLabel_[i]] && earClip(tp, fan);
		if (!ok)
		{
			for (const int v : tp)
				topStuck_[v] |= 2;
			polys.push_back(tp);
			labels.push_back(topLabel_[i]);
			continue;
		}
		passPoly.push_back((int)i);
		passFirst.push_back(tris.size());
		for (const auto& t : fan)
		{
			tris.push_back(t);
			triLabel.push_back(topLabel_[i]);
		}
	}
	// T-junctions: a corner of any top inside the edge of a triangle of the pass, and that edge's own ends
	std::set<std::pair<int, int>> dirTop;
	for (const std::vector<int>& tp : topPolys_)
		for (size_t k = 0; k < tp.size(); ++k)
			dirTop.insert({ tp[k], tp[(k + 1) % tp.size()] });
	for (const auto& t : tris)
		for (int k = 0; k < 3; ++k)
		{
			const int a = t[k], b = t[(k + 1) % 3];
			if (dirTop.count({ b, a }))
				continue;	// paired: no corner of another top can lie inside
			const P3& A = P_[a], & B = P_[b];
			for (int64_t cx = cellOf(std::min(A[0], B[0]) - 0.01); cx <= cellOf(std::max(A[0], B[0]) + 0.01); ++cx)
				for (int64_t cz = cellOf(std::min(A[2], B[2]) - 0.01); cz <= cellOf(std::max(A[2], B[2]) + 0.01); ++cz)
				{
					const auto it = topCells.find(cellKeyOf(cx, cz));
					if (it == topCells.end())
						continue;
					for (const int q : it->second)
					{
						// a corner on an end's own xz at another height: two tops' corners one step apart (not in the edge)
						for (const int e : { a, b })
							if (q != e && std::fabs(P_[q][0] - P_[e][0]) <= kSeamOn && std::fabs(P_[q][2] - P_[e][2]) <= kSeamOn)
								topStuck_[q] |= 1, topStuck_[e] |= 1;
						if (std::fabs(P_[q][0] - A[0]) <= kSeamOn && std::fabs(P_[q][2] - A[2]) <= kSeamOn)
							continue;
						if (std::fabs(P_[q][0] - B[0]) <= kSeamOn && std::fabs(P_[q][2] - B[2]) <= kSeamOn)
							continue;
						if (q != a && q != b && segDist(A, B, P_[q]) <= kSeamOn && std::fabs(P_[q][1] - segY(A, B, P_[q])) <= prm_.matchStep)
						{
							topStuck_[q] |= 4, topStuck_[a] |= 4, topStuck_[b] |= 4;
							++st.topStuckJunction;
						}
					}
				}
		}
	const std::size_t first = T_.size();
	for (size_t i = 0; i < tris.size(); ++i)
		addTri(tris[i], {}, triLabel[i]);
	for (const auto& t : tris)
		for (const int v : t)
			if (seenVert[v] == 1)
			{
				seenVert[v] = 2;
				++(topStuck_[v] || fixed_[v] ? st.topVertsStuck : st.topVertsFree);
			}
	// a concave cap of the pass never covers a top that stays out of it (the ground's capOverTop, over the polygons the pass does not hold: a
	// building's top, a stuck one; the pass's own polygons are borders in capOverGround). One rule for all tops (kenshi-k16.7.346: 14,49 / 14,50
	// had a simplified outline across 3-4 neighbours)
	topVertCells_.clear();
	topEdgeCells_.clear();
	for (const std::vector<int>& tp : polys)
		for (size_t k = 0; k < tp.size(); ++k)
		{
			const int u = tp[k], w = tp[(k + 1) % tp.size()];
			topVertCells_[cellKeyOf(cellOf(P_[u][0]), cellOf(P_[u][2]))].push_back(u);
			for (int64_t cx = cellOf(std::min(P_[u][0], P_[w][0])); cx <= cellOf(std::max(P_[u][0], P_[w][0])); ++cx)
				for (int64_t cz = cellOf(std::min(P_[u][2], P_[w][2])); cz <= cellOf(std::max(P_[u][2], P_[w][2])); ++cz)
					topEdgeCells_[cellKeyOf(cx, cz)].push_back({ u, w });
		}
	topPass_ = true;
	cosTop_ = std::cos(std::max(prm_.topSlopeDeg, prm_.featureSlopeDeg) * 3.14159265358979 / 180.0);
	indexLoops();
	Stats tmp;
	if (prm_.materialRule)
		classifyBorder(tmp);
	drain(tmp);
	topPass_ = false;
	st.topSimplified = tmp.removed;
	// the tops again: what stayed out, then the live triangles of the pass (merged by finish)
	// a polygon none of whose triangles the pass touched is the surfgen polygon again (its fan would merge back worse)
	for (size_t k = 0; k < passPoly.size(); ++k)
	{
		const std::size_t from = first + passFirst[k], to = first + (k + 1 < passPoly.size() ? passFirst[k + 1] : tris.size());
		bool whole = true;
		for (std::size_t t = from; t < to; ++t)
			whole = whole && T_[t].alive;
		if (!whole)
			continue;
		for (std::size_t t = from; t < to; ++t)
			T_[t].alive = false;
		polys.push_back(topPolys_[passPoly[k]]);
		labels.push_back(topLabel_[passPoly[k]]);
	}
	for (size_t t = first; t < T_.size(); ++t)
	{
		if (!T_[t].alive)
			continue;
		T_[t].alive = false;
		polys.push_back({ T_[t].v[0], T_[t].v[1], T_[t].v[2] });
		labels.push_back(T_[t].label);
	}
	topPolys_ = std::move(polys);
	topLabel_ = std::move(labels);
}

// ---- walkable tops (NAVMESH_GENERATOR.md section 12 steps 1-5) ----

Gen::TerrTri Gen::terrTri(const std::array<P3, 3>& v)
{
	TerrTri o;
	for (int k = 0; k < 3; ++k)
		o.v[k] = v[k];
	const P3 n = normal(o.v[0], o.v[1], o.v[2]);
	o.A = -n[0] / n[1];
	o.B = -n[2] / n[1];
	o.C = o.v[0][1] - o.A * o.v[0][0] - o.B * o.v[0][2];
	for (int k = 0; k < 3; ++k)
	{
		const P3& p = o.v[k], & q = o.v[(k + 1) % 3];
		const double dx = q[0] - p[0], dz = q[2] - p[2], len = std::hypot(dx, dz);
		o.edge[k] = Line{ -dz / len, dx / len, (dz * p[0] - dx * p[2]) / len };
	}
	return o;
}

// The terrain triangles of grid cell (i, j) as build() made them: the two of cellSplit, or up to 8 where the slope rule cut the cell finer
// (slopeRefine). Returns how many.
int Gen::terrTris(int i, int j, TerrTri out[8]) const
{
	if (contour())
	{
		// the contour ground's terrain: the cell's 4 half-step cells of Grid::fine, each split on its b - c diagonal (fineSplit, the contour mask's own)
		const double hs = g_.step / 2;
		const int oi = (int)std::lround((g_.x0 - g_.fineX0) / hs) + 2 * i, oj = (int)std::lround((g_.z0 - g_.fineZ0) / hs) + 2 * j;
		const auto pt = [&](int fi, int fj) { return P3{ g_.fineX0 + fi * hs, g_.fine[(size_t)fj * g_.fineNx + fi], g_.fineZ0 + fj * hs }; };
		int n = 0;
		for (int dj = 0; dj < 2; ++dj)
			for (int di = 0; di < 2; ++di)
			{
				const int fi = oi + di, fj = oj + dj;
				const std::array<std::array<P3, 3>, 2> tri = fineSplit(pt(fi, fj), pt(fi + 1, fj), pt(fi, fj + 1), pt(fi + 1, fj + 1));
				out[n++] = terrTri(tri[0]);
				out[n++] = terrTri(tri[1]);
			}
		return n;
	}
	if (!refinedCells_.empty())
	{
		const auto cell = refinedCells_.find(j * (g_.nx - 1) + i);
		if (cell != refinedCells_.end())
		{
			for (size_t t = 0; t < cell->second.size(); ++t)
				out[t] = terrTri(cell->second[t]);
			return (int)cell->second.size();
		}
	}
	const int nx = g_.nx;
	const int a = j * nx + i, b = a + 1, c = a + nx, d = c + 1;
	const auto pt = [&](int id) { return P3{ g_.x0 + (id % nx) * g_.step, g_.y[id], g_.z0 + (id / nx) * g_.step }; };
	const std::array<std::array<P3, 3>, 2> tri = cellSplit(pt(a), pt(b), pt(c), pt(d));
	out[0] = terrTri(tri[0]);
	out[1] = terrTri(tri[1]);
	return 2;
}

// The terrain's own height at q (xz): the grid cell's triangle under it.
double Gen::terrainAt(const P2& q) const
{
	if (contour())
	{
		// Grid::fine's triangle under q (fineSplit: the cell split on b - c, kworld::Heightmap::groundHeight's)
		const double hs = g_.step / 2, fx = (q[0] - g_.fineX0) / hs, fz = (q[1] - g_.fineZ0) / hs;
		const int fi = std::clamp((int)std::floor(fx), 0, g_.fineNx - 2), fj = std::clamp((int)std::floor(fz), 0, g_.fineNz - 2);
		const double u = std::clamp(fx - fi, 0.0, 1.0), w = std::clamp(fz - fj, 0.0, 1.0);
		const auto at = [&](int di, int dj) { return g_.fine[(size_t)(fj + dj) * g_.fineNx + fi + di]; };
		const double a = at(0, 0), b = at(1, 0), c = at(0, 1), d = at(1, 1);
		return u + w <= 1 ? a + u * (b - a) + w * (c - a) : d + (1 - u) * (c - d) + (1 - w) * (b - d);	// (a, b, c) below the diagonal, (b, d, c) above
	}
	const int i = std::clamp((int)std::floor((q[0] - g_.x0) / g_.step), 0, g_.nx - 2), j = std::clamp((int)std::floor((q[1] - g_.z0) / g_.step), 0, g_.nz - 2);
	TerrTri tt[8];
	const int count = terrTris(i, j, tt);
	if (count == 2)
	{
		const TerrTri& t = tt[0].edge[2].at(q) >= 0 ? tt[0] : tt[1];	// the cell splits on a - d: the first triangle (a, b, d) lies left of d -> a
		return t.A * q[0] + t.B * q[1] + t.C;
	}
	// a cell the slope rule cut finer: the triangle q is deepest inside of
	int best = 0;
	double bestIn = -1e300;
	for (int k = 0; k < count; ++k)
	{
		const double in = std::min({ tt[k].edge[0].at(q), tt[k].edge[1].at(q), tt[k].edge[2].at(q) });
		if (in > bestIn)
		{
			bestIn = in;
			best = k;
		}
	}
	return tt[best].A * q[0] + tt[best].B * q[1] + tt[best].C;
}

// A top's corner. Over a corner of the ground's (the cut made both on the same lines: equal within kSeamOn) it is the seam: within the cut's
// threshold in height the top meets the ground there and the two share the vertex; further apart it is a step, on the ground corner's own xz.
int Gen::topVertex(double x, double y, double z)
{
	const auto cellAt = [](double v) { return (int64_t)std::floor(v * 1e3); };
	int ground = -1;
	for (int64_t dx = -1; dx <= 1 && ground < 0; ++dx)
		for (int64_t dz = -1; dz <= 1 && ground < 0; ++dz)
		{
			const auto gt = groundPos_.find(cellKeyOf(cellAt(x) + dx, cellAt(z) + dz));
			if (gt != groundPos_.end())
				for (const int v : gt->second)
					if (std::fabs(P_[v][0] - x) < kSeamOn && std::fabs(P_[v][2] - z) < kSeamOn)
						ground = v;
		}
	if (ground >= 0)
	{
		if (std::fabs(P_[ground][1] - y) <= prm_.cutBase + 1e-3)
			return ground;
		x = P_[ground][0];
		z = P_[ground][2];
	}
	// the tops' own corners, looked up on the xz the corner ends with
	for (int64_t dx = -1; dx <= 1; ++dx)
		for (int64_t dz = -1; dz <= 1; ++dz)
		{
			const auto it = topPos_.find(cellKeyOf(cellAt(x) + dx, cellAt(z) + dz));
			if (it != topPos_.end())
				for (const int v : it->second)
					if (std::fabs(P_[v][0] - x) < kSeamOn && std::fabs(P_[v][2] - z) < kSeamOn && std::fabs(P_[v][1] - y) < 1e-3)
						return v;
		}
	const int v = addVertex({ x, y, z });
	topPos_[cellKeyOf(cellAt(x), cellAt(z))].push_back(v);
	return v;
}

// A made wall (docs/MADE_WALL.md; kworld::MadeWall, world coordinates) as cutters. Its boxes (8 corners) are the wall's solids: they cut the ground
// and have no top. Its stations give the strip, one quad per pair of consecutive stations of a run (inner0, outer0, outer1, inner1), taken as a
// prebuilt top: the only walkable surface of the wall. The placed ramps stay as they are: a ramp's own top reaches the strip's inner edge between
// its pair of ramp stations (a head band 4.7 u wide, 0.16 u under the strip; a landing quad added there lay double on it and one ramp lost its
// join). The placed blocks the wall stands in for leave the bake whole (AreaGeometry::replacedByMadeWall).
struct MadeWallCutters
{
	std::vector<Cutter> boxes;
	Cutter strip;
};

// The part of a triangle that no triangle of `over` (a flat list, three corners each) shares in xz at a height from `below` to `above` over it
// (measured at the middle of the shared part), as convex pieces. A triangle of `over` that shares less than 0.01 u2 with a piece leaves it whole.
// walkableOnly: only the triangles of `over` that face up (wound outward: cross2 < 0) and are no steeper than a top may be count.
std::vector<std::vector<std::array<double, 3>>> freeOf(const std::array<std::array<double, 3>, 3>& tri, const std::vector<std::array<double, 3>>& over, double below, double above,
	bool walkableOnly)
{
	using Poly = std::vector<std::array<double, 3>>;
	// the part of a convex polygon on one side of the line a -> b in xz (side > 0: where cross2(a, b, point) > 0)
	const auto half = [](const Poly& in, const std::array<double, 3>& a, const std::array<double, 3>& b, double side)
	{
		Poly kept;
		for (std::size_t i = 0; i < in.size(); ++i)
		{
			const std::array<double, 3>& u = in[i], & w = in[(i + 1) % in.size()];
			const double du = side * cross2(a, b, u), dw = side * cross2(a, b, w);
			if (du >= 0)
				kept.push_back(u);
			if ((du >= 0) != (dw >= 0))
			{
				const double t = du / (du - dw);
				kept.push_back({ u[0] + t * (w[0] - u[0]), u[1] + t * (w[1] - u[1]), u[2] + t * (w[2] - u[2]) });
			}
		}
		return kept;
	};
	const auto areaOf = [](const Poly& poly)
	{
		double sum = 0;
		for (std::size_t i = 1; i + 1 < poly.size(); ++i)
			sum += cross2(poly[0], poly[i], poly[i + 1]);
		return std::fabs(sum) / 2;
	};
	std::vector<Poly> pieces = { Poly(tri.begin(), tri.end()) };
	const double lo[2] = { std::min({ tri[0][0], tri[1][0], tri[2][0] }), std::min({ tri[0][2], tri[1][2], tri[2][2] }) };
	const double hi[2] = { std::max({ tri[0][0], tri[1][0], tri[2][0] }), std::max({ tri[0][2], tri[1][2], tri[2][2] }) };
	for (std::size_t t = 0; t + 2 < over.size() && !pieces.empty(); t += 3)
	{
		const std::array<double, 3>& a = over[t], & b = over[t + 1], & c = over[t + 2];
		if (std::max({ a[0], b[0], c[0] }) < lo[0] || std::min({ a[0], b[0], c[0] }) > hi[0] || std::max({ a[2], b[2], c[2] }) < lo[1] || std::min({ a[2], b[2], c[2] }) > hi[1]
			|| std::fabs(cross2(a, b, c)) < 1e-9)
			continue;
		// the plane of the triangle: y = a.y + gx (x - a.x) + gz (z - a.z)
		const double det = (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
		const double gx = ((b[1] - a[1]) * (c[2] - a[2]) - (c[1] - a[1]) * (b[2] - a[2])) / det, gz = ((b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1])) / det;
		if (walkableOnly && (cross2(a, b, c) > 0 || gx * gx + gz * gz > 0.73))	// tan(40.5 deg) squared
			continue;
		const double inside = cross2(a, b, c) > 0 ? 1.0 : -1.0;
		std::vector<Poly> next;
		for (const Poly& piece : pieces)
		{
			const Poly both = half(half(half(piece, a, b, inside), b, c, inside), c, a, inside);
			bool shared = both.size() >= 3 && areaOf(both) >= 0.01;
			if (shared)
			{
				std::array<double, 3> mid{};
				for (const std::array<double, 3>& v : both)
					for (std::size_t k = 0; k < 3; ++k)
						mid[k] += v[k] / (double)both.size();
				const double up = a[1] + gx * (mid[0] - a[0]) + gz * (mid[2] - a[2]) - mid[1];
				shared = up >= below && up <= above;
			}
			if (!shared)
			{
				next.push_back(piece);
				continue;
			}
			Poly rest = piece;
			for (const auto& [u, w] : { std::pair{ a, b }, std::pair{ b, c }, std::pair{ c, a } })
			{
				Poly outside = half(rest, u, w, -inside);
				if (outside.size() >= 3 && areaOf(outside) >= 0.01)
					next.push_back(std::move(outside));
				rest = half(rest, u, w, inside);
				if (rest.size() < 3)
					break;
			}
		}
		pieces = std::move(next);
	}
	return pieces;
}

MadeWallCutters madeWallCutters(const kworld::MadeWall& made)
{
	MadeWallCutters out;
	const kwall::Wall& wall = made.wall;
	out.strip.top = Cutter::Top::Zone;
	out.strip.prebuilt = true;
	out.strip.label = "wallstrip";
	out.strip.min = { 1e300, 1e300, 1e300 };
	out.strip.max = { -1e300, -1e300, -1e300 };
	const auto emit = [&](const std::array<std::array<double, 3>, 3>& tri)
	{
		std::array<std::array<double, 3>, 3> p = tri;
		if (std::fabs(cross2(p[0], p[1], p[2])) < 1e-6)
			return;
		if (cross2(p[0], p[1], p[2]) > 0)	// up-facing is cross2 < 0 (tops())
			std::swap(p[1], p[2]);
		for (const auto& v : p)
		{
			out.strip.tris.push_back(v);
			for (int k = 0; k < 3; ++k)
			{
				out.strip.min[k] = std::min(out.strip.min[k], v[k]);
				out.strip.max[k] = std::max(out.strip.max[k], v[k]);
			}
		}
	};
	// A triangle that gives way: only the part of it no triangle of the strip so far lies over or under (within 18 u) is added. A balcony floor at
	// an inside corner runs on under the next leg's walkway or into the other leg's balcony, 0.6 to 1.5 u apart (Okran's Shield); the strip is
	// taken as it is, so what lies double here stays double in the mesh.
	const auto emitFree = [&](const std::array<std::array<double, 3>, 3>& tri)
	{
		for (const std::vector<std::array<double, 3>>& piece : freeOf(tri, out.strip.tris, -18, 18, false))
			for (std::size_t i = 1; i + 1 < piece.size(); ++i)
				emit({ piece[0], piece[i], piece[i + 1] });
	};
	// a quad of the strip (not planar, need not be convex): the diagonal whose two triangles both face up, the shorter one when both do
	const auto quad = [&](const std::array<std::array<double, 3>, 4>& q, bool givesWay)
	{
		const auto up = [&](int a, int b, int c) { return std::fabs(cross2(q[a], q[b], q[c])) > 1e-6 ? (cross2(q[a], q[b], q[c]) < 0 ? 1 : -1) : 0; };
		const int s02 = up(0, 1, 2) * up(0, 2, 3), s13 = up(0, 1, 3) * up(1, 2, 3);
		const double d02 = std::hypot(q[2][0] - q[0][0], q[2][2] - q[0][2]), d13 = std::hypot(q[3][0] - q[1][0], q[3][2] - q[1][2]);
		const bool use02 = s02 > 0 && (s13 <= 0 || d02 <= d13);
		const std::array<std::array<int, 3>, 2> tris = use02 ? std::array<std::array<int, 3>, 2>{ { { 0, 1, 2 }, { 0, 2, 3 } } } : std::array<std::array<int, 3>, 2>{ { { 0, 1, 3 }, { 1, 2, 3 } } };
		for (const auto& tri : tris)
		{
			if (std::fabs(cross2(q[tri[0]], q[tri[1]], q[tri[2]])) < 1e-6)
				continue;
			if (givesWay)
				emitFree({ q[tri[0]], q[tri[1]], q[tri[2]] });
			else
				emit({ q[tri[0]], q[tri[1]], q[tri[2]] });
		}
	};
	// A patch (a balcony floor beside the strip, one quad: near a, near b, far b, far a; the near points lie on the run's inner line) is a quad of
	// the same top. A strip quad is split at every patch point on its inner edge (the outer edge at the same fraction), so strip and patch share
	// whole edges.
	// The patches come after the whole strip and give way to it and to the patches before them.
	// At a tight corner the generator's mitred line on the inside of the turn runs back (Heft's west corner: the inner line by 2 u at each of
	// three stations): the quads there are folded and the two legs lie over each other beside the corner, 2 u apart in height. Every stretch of
	// a side that runs against the wall's direction becomes one point, where the lines of the two legs on that side cross (the mean of the
	// stretch when there is no leg on one end or they are nearly in line), at the stretch's mean height: the corner is a fan from that point.
	std::vector<kwall::Wall::Station> stations = wall.stations;
	for (std::size_t first = 0; first < stations.size();)
	{
		std::size_t end = first + 1;
		while (end < stations.size() && stations[end].run == stations[first].run)
			++end;
		for (const bool inner : { true, false })
		{
			const auto side = [&](std::size_t k) -> std::array<double, 3>& { return inner ? stations[k].inner : stations[k].outer; };
			const auto back = [&](std::size_t k)	// the side's edge k -> k + 1 runs against the centre line's
			{
				const kwall::Wall::Station& u = wall.stations[k];
				const kwall::Wall::Station& w = wall.stations[k + 1];
				const std::array<double, 3>& su = inner ? u.inner : u.outer, & sw = inner ? w.inner : w.outer;
				return (sw[0] - su[0]) * (w.inner[0] + w.outer[0] - u.inner[0] - u.outer[0]) + (sw[2] - su[2]) * (w.inner[2] + w.outer[2] - u.inner[2] - u.outer[2]) < 0;
			};
			for (std::size_t a = first; a + 1 < end; ++a)
			{
				if (!back(a))
					continue;
				std::size_t b = a + 1;
				while (b + 1 < end && back(b))
					++b;
				std::array<double, 3> at{};
				for (std::size_t k = a; k <= b; ++k)
					for (std::size_t c = 0; c < 3; ++c)
						at[c] += side(k)[c] / (double)(b - a + 1);
				if (a > first && b + 1 < end)
				{
					const std::array<double, 3>& p0 = side(a - 1), & p1 = side(a), & q0 = side(b), & q1 = side(b + 1);
					const double ux = p1[0] - p0[0], uz = p1[2] - p0[2], vx = q1[0] - q0[0], vz = q1[2] - q0[2], den = ux * vz - uz * vx;
					if (std::fabs(den) > 1e-6 * std::hypot(ux, uz) * std::hypot(vx, vz))
					{
						const double t = ((q0[0] - p0[0]) * vz - (q0[2] - p0[2]) * vx) / den;
						if (std::hypot(p0[0] + t * ux - at[0], p0[2] + t * uz - at[2]) < 50)	// not a crossing far off, of two legs nearly in line
						{
							at[0] = p0[0] + t * ux;
							at[2] = p0[2] + t * uz;
						}
					}
				}
				for (std::size_t k = a; k <= b; ++k)
					side(k) = at;
				a = b;
			}
		}
		first = end;
	}
	for (std::size_t i = 1; i < stations.size(); ++i)
	{
		const kwall::Wall::Station& a = stations[i - 1];
		const kwall::Wall::Station& b = stations[i];
		if (a.run != b.run)
			continue;
		const double dx = b.inner[0] - a.inner[0], dz = b.inner[2] - a.inner[2], len2 = dx * dx + dz * dz;
		std::vector<std::pair<double, std::array<double, 3>>> cuts;	// fraction along the inner edge, the patch's point
		for (const kwall::Wall::Patch& patch : wall.patches)
			for (std::size_t k = 0; k < 2 && patch.run == a.run && len2 > 1e-9; ++k)
			{
				const std::array<double, 3>& q = patch.at[k];
				const double u = ((q[0] - a.inner[0]) * dx + (q[2] - a.inner[2]) * dz) / len2;
				if (u * std::sqrt(len2) > 0.05 && (1 - u) * std::sqrt(len2) > 0.05 && std::hypot(a.inner[0] + u * dx - q[0], a.inner[2] + u * dz - q[2]) < 0.05)
					cuts.push_back({ u, q });
			}
		std::sort(cuts.begin(), cuts.end(), [](const auto& l, const auto& r) { return l.first < r.first; });
		std::array<std::array<double, 3>, 2> from = { a.inner, a.outer };
		double at = 0;
		for (const auto& [u, p] : cuts)
		{
			if (u - at < 1e-6)
				continue;
			std::array<double, 3> outer{};
			for (std::size_t k = 0; k < 3; ++k)
				outer[k] = a.outer[k] + u * (b.outer[k] - a.outer[k]);
			quad({ from[0], from[1], outer, p }, false);
			from = { p, outer };
			at = u;
		}
		quad({ from[0], from[1], b.outer, b.inner }, false);
	}
	for (const kwall::Wall::Patch& patch : wall.patches)
		quad(patch.at, true);
	for (const std::array<std::array<double, 3>, 8>& v : wall.boxes)
	{
		std::array<double, 3> m{};
		Cutter c;
		c.top = Cutter::Top::None;
		c.label = "wallstrip";
		c.min = { 1e300, 1e300, 1e300 };
		c.max = { -1e300, -1e300, -1e300 };
		for (std::size_t i = 0; i < 8; ++i)
			for (std::size_t k = 0; k < 3; ++k)
			{
				m[k] += v[i][k] / 8.0;
				c.min[k] = std::min(c.min[k], v[i][k]);
				c.max[k] = std::max(c.max[k], v[i][k]);
			}
		// 4 corners at one station, the same 4 at the next: two ends and four sides, each turned to face out
		static const int kFace[6][4] = { { 0, 1, 2, 3 }, { 4, 5, 6, 7 }, { 0, 1, 5, 4 }, { 1, 2, 6, 5 }, { 2, 3, 7, 6 }, { 3, 0, 4, 7 } };
		for (const auto& face : kFace)
			for (const auto& tri : { std::array<int, 3>{ face[0], face[1], face[2] }, std::array<int, 3>{ face[0], face[2], face[3] } })
			{
				std::array<std::array<double, 3>, 3> p = { v[tri[0]], v[tri[1]], v[tri[2]] };
				const std::array<double, 3> u = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] }, w = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
				const std::array<double, 3> n = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
				if (n[0] * (p[0][0] - m[0]) + n[1] * (p[0][1] - m[1]) + n[2] * (p[0][2] - m[2]) < 0)
					std::swap(p[1], p[2]);
				for (const auto& q : p)
					c.tris.push_back(q);
			}
		out.boxes.push_back(std::move(c));
	}
	return out;
}

void Gen::topFaces(const std::vector<Cutter>& cutters, const Params& prm, Stats& st)
{
	const auto t0 = std::chrono::steady_clock::now();
	const double x1 = g_.x0 + (g_.nx - 1) * g_.step, z1 = g_.z0 + (g_.nz - 1) * g_.step;
	const auto minNyOf = [](double deg) { return std::cos(deg * 3.14159265358979 / 180.0) - 1e-9; };
	const double terrainMin = g_.y.empty() ? 0.0 : *std::min_element(g_.y.begin(), g_.y.end());
	// Step 1 (kenshi-k16.7.290; the original, kenshi-rwh.349): every walkable top is cut by the shadow of every shape within characterHeight above it,
	// whoever owns it. One surfgen call per group of walkable shapes: each member's up-facing triangles (under its own slope limit) are a walkable
	// input, and every shape near a member, the members included, is an obstacle input. Inside a group surfgen also leaves one surface where two
	// lie on each other (its merge). A group is a building's walkable shapes (its label); with `topClusters`, also every walkable shape whose box
	// meets a member's in xz within characterHeight in y: buildings, features and foliage alike. No narrow cut and no pruning (the prune is step 4's).
	// A prebuilt top (a building's zone side) is surfgen's already and joins no group.
	const auto slopeOf = [&](const Cutter& c) { return materialOfLabel(c.label) == Material::Feature ? prm.featureSlopeDeg : prm.topSlopeDeg; };
	std::vector<size_t> members;
	for (size_t ci = 0; ci < cutters.size(); ++ci)
	{
		const Cutter& c = cutters[ci];
		if (c.top == Cutter::Top::None || (c.max[0] < g_.x0 - 200 || c.min[0] > x1 + 200 || c.max[2] < g_.z0 - 200 || c.min[2] > z1 + 200))
			continue;
		if (c.max[1] + prm.cutBase < terrainMin)	// wholly under the lowest terrain of the window: keeps nothing
		{
			st.underTerrain.push_back(c.label);
			continue;
		}
		++st.topShapes;
		if (!c.prebuilt)
			members.push_back(ci);
	}
	{
		const auto tg = std::chrono::steady_clock::now();
		const auto near = [&](const Cutter& a, const Cutter& b)	// b within characterHeight above or below a, their xz boxes meeting
		{
			return a.min[0] <= b.max[0] + 0.25 && b.min[0] <= a.max[0] + 0.25 && a.min[2] <= b.max[2] + 0.25 && b.min[2] <= a.max[2] + 0.25
				&& a.min[1] <= b.max[1] + prm.characterHeight && b.min[1] <= a.max[1] + prm.characterHeight;
		};
		std::vector<size_t> group(members.size());
		for (size_t i = 0; i < group.size(); ++i)
			group[i] = i;
		const std::function<size_t(size_t)> root = [&](size_t i) { return group[i] == i ? i : group[i] = root(group[i]); };
		const auto join = [&](size_t i, size_t j)
		{
			const size_t a = root(i), b = root(j);
			group[std::max(a, b)] = std::min(a, b);	// a group is named by its first member: the order of the groups does not hang on the order of the joins
		};
		std::unordered_map<std::string, size_t> building;
		for (size_t i = 0; i < members.size(); ++i)
			if (materialOfLabel(cutters[members[i]].label) == Material::Building)
			{
				const auto [it, fresh] = building.try_emplace(cutters[members[i]].label, i);
				if (!fresh)
					join(i, it->second);
			}
		if (prm.topClusters)
		{
			// x-sorted sweep over the members' boxes
			std::vector<size_t> byX(members.size());
			for (size_t i = 0; i < byX.size(); ++i)
				byX[i] = i;
			std::sort(byX.begin(), byX.end(), [&](size_t a, size_t b) { return cutters[members[a]].min[0] < cutters[members[b]].min[0]; });
			for (size_t a = 0; a < byX.size(); ++a)
				for (size_t b = a + 1; b < byX.size() && cutters[members[byX[b]]].min[0] <= cutters[members[byX[a]]].max[0] + 0.25; ++b)
					if (near(cutters[members[byX[a]]], cutters[members[byX[b]]]))
						join(byX[a], byX[b]);
		}
		std::map<size_t, std::vector<size_t>> groups;	// first member -> members, in the cutters' order
		for (size_t i = 0; i < members.size(); ++i)
			groups[root(i)].push_back(members[i]);
		const auto put = [](kworld::WorldShape& s, const P3& a, const P3& b, const P3& d)
		{
			for (const P3* q : { &a, &b, &d })
			{
				s.indices.push_back((std::uint32_t)(s.vertices.size() / 3));
				for (int i = 0; i < 3; ++i)
				{
					s.vertices.push_back((float)(*q)[i]);
					s.min[i] = std::min(s.min[i], s.vertices.back());
					s.max[i] = std::max(s.max[i], s.vertices.back());
				}
			}
		};
		const auto blank = [](kworld::NavUse use)
		{
			kworld::WorldShape s;
			s.use = use;
			s.min = { 1e30f, 1e30f, 1e30f };
			s.max = { -1e30f, -1e30f, -1e30f };
			return s;
		};
		for (const auto& [first, list] : groups)
		{
			std::deque<kworld::WorldShape> shapes;
			std::vector<const kworld::WorldShape*> stepShapes;	// the walkable solids among the obstacles (kTopMergeHeight)
			std::vector<const Cutter*> walkOf;	// per walkable input shape, in the input's order
			std::array<double, 3> lo = { 1e300, 1e300, 1e300 }, hi = { -1e300, -1e300, -1e300 };
			for (const size_t ci : list)
			{
				// the up-facing faces of the shape (normal() is w x u, y > 0 for the xz-counter-clockwise order cross2 takes; a mesh's outward normal is
				// u x w, so up-facing is cross2 < 0), 200 u round the window so a deck's far end is known. A map feature is a plain Havok input: its top
				// is walkable below 40 deg (kenshi-rwh.338), a building's by surfgen's limit.
				const Cutter& c = cutters[ci];
				const double minNy = minNyOf(slopeOf(c));
				kworld::WorldShape walk = blank(kworld::NavUse::Walkable);
				for (size_t k = 0; k + 2 < c.tris.size(); k += 3)
				{
					const P3& a = c.tris[k], & b = c.tris[k + 1], & d = c.tris[k + 2];
					const P3 un = normal(a, b, d);
					const P3 n = { -un[0], -un[1], -un[2] };
					const double len = length(n);
					if (len < 1e-9 || n[1] <= 0 || n[1] / len < minNy)
						continue;
					const double area = -cross2(a, b, d) * 0.5, longest = std::max({ std::hypot(b[0] - a[0], b[2] - a[2]), std::hypot(d[0] - b[0], d[2] - b[2]), std::hypot(a[0] - d[0], a[2] - d[2]) });
					if (area <= 0 || area * 2 / longest < 0.05)
						continue;
					if (std::max({ a[0], b[0], d[0] }) < g_.x0 - 200 || std::min({ a[0], b[0], d[0] }) > x1 + 200 || std::max({ a[2], b[2], d[2] }) < g_.z0 - 200
						|| std::min({ a[2], b[2], d[2] }) > z1 + 200)
						continue;
					put(walk, a, b, d);
				}
				if (walk.indices.empty())
					continue;
				shapes.push_back(std::move(walk));
				walkOf.push_back(&c);
				for (int i = 0; i < 3; ++i)
				{
					lo[i] = std::min(lo[i], c.min[i]);
					hi[i] = std::max(hi[i], c.max[i]);
				}
			}
			if (walkOf.empty())
				continue;
			// the obstacles: every solid near a member, whoever owns it (a prebuilt top is no solid)
			for (const Cutter& o : cutters)
			{
				if (o.prebuilt || o.max[0] < lo[0] - 0.25 || o.min[0] > hi[0] + 0.25 || o.max[2] < lo[2] - 0.25 || o.min[2] > hi[2] + 0.25
					|| o.max[1] < lo[1] || o.min[1] > hi[1] + prm.characterHeight)
					continue;
				bool reaches = false;
				for (size_t k = 0; k < walkOf.size() && !reaches; ++k)
					reaches = near(*walkOf[k], o);
				if (!reaches)
					continue;
				kworld::WorldShape whole = blank(o.projected ? kworld::NavUse::Projected : kworld::NavUse::Obstacle);
				for (size_t k = 0; k + 2 < o.tris.size(); k += 3)
					put(whole, o.tris[k], o.tris[k + 1], o.tris[k + 2]);
				shapes.push_back(std::move(whole));
				if (o.top != Cutter::Top::None)
					stepShapes.push_back(&shapes.back());
			}
			surfgen::Input in;
			in.stepShapes = stepShapes;
			for (const kworld::WorldShape& s : shapes)
				in.shapes.push_back(&s);
			in.paintDoors = false;
			in.clip = { g_.x0, g_.z0, x1, z1 };	// a top that crosses the window's rim ends on it at its own outline's points, as in the neighbour window
			surfgen::Settings sg;
			sg.slopeDegrees = std::max(prm.topSlopeDeg, prm.featureSlopeDeg);	// each member's own limit chose its triangles above
			sg.characterHeight = prm.characterHeight;
			sg.mergeHeight = sg.stepBase = kTopMergeHeight;
			sg.cutBase = kTopRayStart;	// the original's ray starts 0.01 u over a top piece: a shape 0.01 u over it shadows it
			sg.confirmBase = prm.cutBase;	// ... but one that only grazes the plane (never over 0.1 u) cuts nothing: its sliver cut a stair top's band away (13,12)
			sg.keepIslands = true;
			// no narrow cut: surfgen normalises the tops here, it does not decide what is walkable. The tops had no width rule before (a fallen
			// tree's trunk, TreeFall01 in knav_ground_objects, is under minPassage wide and lost its top with it); one is ksim's call.
			sg.minPassage = 0;
			surfgen::Report made;
			const native::Mesh mesh = surfgen::generate(in, sg, &made);
			++st.topSurfgen;
			st.topGroupMax = std::max(st.topGroupMax, list.size());
			// each face goes to the member whose plane it lies on
			std::vector<Cutter*> facesOf(walkOf.size(), nullptr);
			for (size_t f = 0; f < mesh.faces.size(); ++f)
			{
				const native::Face& face = mesh.faces[f];
				const size_t shape = made.faceShape[f];
				if (shape >= walkOf.size())
					continue;
				if (facesOf[shape] == nullptr)
				{
					facesOf[shape] = &madeTops_.emplace_back();
					facesOf[shape]->label = walkOf[shape]->label;
					sources_.push_back({ walkOf[shape], facesOf[shape] });
				}
				for (std::uint32_t k = 1; k + 1 < face.numEdges; ++k)
				{
					std::array<P3, 3> t = { mesh.vertices[mesh.edges[face.startEdge].a], mesh.vertices[mesh.edges[face.startEdge + k].a], mesh.vertices[mesh.edges[face.startEdge + k + 1].a] };
					if (cross2(t[0], t[1], t[2]) > 0)	// up-facing is cross2 < 0
						std::swap(t[1], t[2]);
					facesOf[shape]->tris.insert(facesOf[shape]->tris.end(), t.begin(), t.end());
				}
			}
		}
		st.msTopGroups = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tg).count();
	}
	// a zone side's faces as given, but the degenerate ones and those over the slope limit
	for (const Cutter& c : cutters)
	{
		if (!c.prebuilt || c.top == Cutter::Top::None || c.max[0] < g_.x0 - 200 || c.min[0] > x1 + 200 || c.max[2] < g_.z0 - 200 || c.min[2] > z1 + 200
			|| c.max[1] + prm.cutBase < terrainMin)
			continue;
		Cutter& faces = madeTops_.emplace_back();
		faces.label = c.label;
		faces.prebuilt = true;
		for (size_t tk = 0; tk + 2 < c.tris.size(); tk += 3)
		{
			const P3& a = c.tris[tk], & b = c.tris[tk + 1], & d = c.tris[tk + 2];
			const P3 un = normal(a, b, d);
			const P3 n = { -un[0], -un[1], -un[2] };
			const double len = length(n);
			if (len < 1e-9 || n[1] <= 0)
				continue;
			const double area = -cross2(a, b, d) * 0.5, longest = std::max({ std::hypot(b[0] - a[0], b[2] - a[2]), std::hypot(d[0] - b[0], d[2] - b[2]), std::hypot(a[0] - d[0], a[2] - d[2]) });
			if (n[1] / len < minNyOf(slopeOf(c)) || area <= 0 || area * 2 / longest < 0.05)
				continue;
			faces.tris.insert(faces.tris.end(), { a, b, d });
		}
		sources_.push_back({ &c, &faces });
	}
	st.msTops = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// Step 2: each top face is cut against the terrain it stands on and becomes pieces: it stays where it is more than cutBase over the terrain's
// own triangle under it. The intersection lines are computed here, once; the ground is then cut along the pieces' own edges (cut(), facePcs_).
void Gen::topPieces(const Params& prm, Stats& st)
{
	const auto t0 = std::chrono::steady_clock::now();
	const double x1 = g_.x0 + (g_.nx - 1) * g_.step, z1 = g_.z0 + (g_.nz - 1) * g_.step;
	const std::array<Line, 4> window = { Line{ 1, 0, -g_.x0 }, Line{ -1, 0, x1 }, Line{ 0, 1, -g_.z0 }, Line{ 0, -1, z1 } };
	const auto clipKeep = [](std::vector<P2>& p, const Line& L)
	{
		std::vector<P2> neg, pos;
		if (splitBy(p, L, neg, pos))
		{
			p = std::move(pos);
		} else {
			for (const P2& q : p)
				if (L.at(q) < -1e-4)
				{
					p.clear();
					break;
				}
		}
		return p.size() >= 3 && std::fabs(area2(p)) > 2e-3;
	};
	std::vector<double> buriedHits;
	std::vector<int> buriedNear;
	for (size_t si = 0; si < sources_.size(); ++si)
	{
		const Cutter& c = *sources_[si].owner;
		const Cutter* src = sources_[si].faces;
		for (size_t tk = 0; tk + 2 < src->tris.size(); tk += 3)
		{
			const P3& a = src->tris[tk], & b = src->tris[tk + 1], & d = src->tris[tk + 2];
			const P3 un = normal(a, b, d);
			const P3 n = { -un[0], -un[1], -un[2] };
			const double len = length(n);
			if (len < 1e-9 || n[1] <= 0)
				continue;
			const double fA = -n[0] / n[1], fB = -n[2] / n[1], fC = a[1] - fA * a[0] - fB * a[2];
			std::vector<P2> poly = { { a[0], a[2] }, { d[0], d[2] }, { b[0], b[2] } };
			bool alive = true;
			for (const Line& L : window)
				alive = alive && clipKeep(poly, L);
			if (!alive)
				continue;
			++st.topTris;
			const Box2 pb = boxOf(poly);
			const int i0 = std::clamp((int)std::floor((pb.x0 - g_.x0) / g_.step), 0, g_.nx - 2), i1 = std::clamp((int)std::floor((pb.x1 - g_.x0) / g_.step), 0, g_.nx - 2);
			const int j0 = std::clamp((int)std::floor((pb.z0 - g_.z0) / g_.step), 0, g_.nz - 2), j1 = std::clamp((int)std::floor((pb.z1 - g_.z0) / g_.step), 0, g_.nz - 2);
			std::vector<std::vector<P2>> pieces;
			// well above every terrain sample under its box (the 4 cell corners of each cell it touches): the face stays whole
			double under = -1e300, faceMin = 1e300;
			for (int j = j0; j <= j1 + 1; ++j)
				for (int i = i0; i <= i1 + 1; ++i)
					under = std::max(under, g_.at(std::min(i, g_.nx - 1), std::min(j, g_.nz - 1)));
			// the contour ground's terrain has samples between the corners
			if (contour())
			{
				const double hs = g_.step / 2;
				const int oi = (int)std::lround((g_.x0 - g_.fineX0) / hs), oj = (int)std::lround((g_.z0 - g_.fineZ0) / hs);
				for (int fj = oj + 2 * j0; fj <= std::min(oj + 2 * (j1 + 1), g_.fineNz - 1); ++fj)
					for (int fi = oi + 2 * i0; fi <= std::min(oi + 2 * (i1 + 1), g_.fineNx - 1); ++fi)
						under = std::max(under, g_.fine[(size_t)fj * g_.fineNx + fi]);
			}
			// a cell the slope rule cut finer has samples between the corners
			for (int j = j0; j <= j1 && !refinedCells_.empty(); ++j)
				for (int i = i0; i <= i1; ++i)
				{
					const auto cell = refinedCells_.find(j * (g_.nx - 1) + i);
					if (cell != refinedCells_.end())
						for (const std::array<P3, 3>& t : cell->second)
							under = std::max({ under, t[0][1], t[1][1], t[2][1] });
				}
			for (const P2& p : poly)
				faceMin = std::min(faceMin, fA * p[0] + fB * p[1] + fC);
			if (faceMin > under + prm.cutBase)
			{
				pieces.push_back(poly);
			} else {
				// The face stays where it is more than cutBase over the terrain: per terrain triangle under it, the part on the upper side of the line
				// where the two planes are cutBase apart. The ground is cut along the same pieces after, so the two meet on that line.
				bool whole = true;	// no terrain triangle's line takes anything off its part of the face
				for (int j = j0; j <= j1; ++j)
					for (int i = i0; i <= i1; ++i)
					{
						TerrTri tt[8];
						const int count = terrTris(i, j, tt);
						for (int tk = 0; tk < count; ++tk)
						{
							const TerrTri& t = tt[tk];
							std::vector<P2> piece = poly;
							bool ok = true;
							for (int e = 0; e < 3 && ok; ++e)
								ok = clipKeep(piece, t.edge[e]);
							if (!ok)
								continue;
							const double da = fA - t.A, db = fB - t.B, dc = fC - t.C - prm.cutBase, dl = std::hypot(da, db);
							const double before = std::fabs(area2(piece));
							if (dl < 1e-9)
								ok = dc >= 0;
							else
								ok = clipKeep(piece, Line{ da / dl, db / dl, dc / dl });
							whole = whole && ok && std::fabs(std::fabs(area2(piece)) - before) <= 1e-9;
							if (ok)
								pieces.push_back(std::move(piece));
						}
					}
				// A face the terrain cuts nowhere is one piece, not a slice per terrain triangle: the slices' corners on the grid lines were corners
				// of the top, fixed vertices of the seam and, after the tiles' six-corner split, fans (kenshi-k16.7.334: 48 % of the top corners of zone
				// 18,35 lay on a terrain line, 69 % at 40,19)
				if (whole)
					pieces.assign(1, poly);
			}
			if (pieces.empty())
				continue;
			// A prebuilt top (a building's zone side) was cut by its own building's shapes in its own surfgen call and joins no group: every solid that
			// is not its building's cuts it here, by the ground's span rule (kenshi-k16.7.234: a tall wall piece of another building stood on the floor
			// faces of Shark's wall complex and left a walkable lane under its body, round the end of the wall line)
			const Box2 fb = boxOf(poly);
			if (c.prebuilt)
				for (const PreparedCutter& pc : pcs_)
				{
					if (pieces.empty())
						break;
					if (!pc.box.overlaps(fb) || pc.src->label == c.label)
						continue;
					const std::size_t before = pieces.size();
					const std::size_t dropped = cutByCutter(pc, pieces, fA, fB, fC, kTopRayStart, prm.characterHeight, kTopRayStart);
					if (dropped > 0 || pieces.size() != before)
						++st.topForeignCut;
				}
			else
				// Any other top was cut in step 1 along the shadow of every surface within characterHeight above it, a wall through it included (a slit). A
				// piece that still stands inside a solid, under more of its body than that, is no walkable face (a rock's top inside a bigger rock,
				// kenshi-k16.7.262): dropped whole by its centre, no new cut line. Its own shape cannot bury it.
				std::erase_if(pieces, [&](const std::vector<P2>& piece)
				{
					P2 m = { 0, 0 };
					for (const P2& p : piece)
						m = { m[0] + p[0] / piece.size(), m[1] + p[1] / piece.size() };
					const double g = fA * m[0] + fB * m[1] + fC;
					for (const PreparedCutter& pc : pcs_)
					{
						if (pc.src == &c || !pc.box.contains(m))
							continue;
						hitsAt(pc, m, buriedHits, buriedNear);
						std::erase_if(buriedHits, [&](double h) { return std::fabs(h - g) <= 0.05; });
						if (cutterDrops(pc, m, g, prm.cutBase, prm.characterHeight, buriedHits, false, true))
							return true;
					}
					return false;
				});
			for (std::vector<P2>& piece : pieces)
			{
				double perimeter = 0;
				for (size_t k = 0; k < piece.size(); ++k)
					perimeter += std::hypot(piece[(k + 1) % piece.size()][0] - piece[k][0], piece[(k + 1) % piece.size()][1] - piece[k][1]);
				if (std::fabs(area2(piece)) < 0.04 || std::fabs(area2(piece)) / perimeter < 0.02)	// a sliver (the cuts leave them along a cell border)
					continue;
				if (area2(piece) < 0)
					std::reverse(piece.begin(), piece.end());
				pieces_.push_back({ std::move(piece), fA, fB, fC, (int)si });
			}
		}
	}
	trimThinOverlaps(prm, st);
	// the pieces as cutters of the ground, one per source: each piece's fan on its plane
	std::vector<Cutter*> of(sources_.size(), nullptr);
	for (const TopPiece& tp : pieces_)
	{
		if (of[tp.source] == nullptr)
		{
			of[tp.source] = &pieceCutters_.emplace_back();
			of[tp.source]->label = sources_[tp.source].owner->label;
			of[tp.source]->min = { 1e300, 1e300, 1e300 };
			of[tp.source]->max = { -1e300, -1e300, -1e300 };
		}
		Cutter& pcut = *of[tp.source];
		const auto at = [&](const P2& p) { return P3{ p[0], tp.A * p[0] + tp.B * p[1] + tp.C, p[1] }; };
		for (size_t k = 1; k + 1 < tp.poly.size(); ++k)
			for (const P3& q : { at(tp.poly[0]), at(tp.poly[k]), at(tp.poly[k + 1]) })
			{
				pcut.tris.push_back(q);
				for (int i = 0; i < 3; ++i)
				{
					pcut.min[i] = std::min(pcut.min[i], q[i]);
					pcut.max[i] = std::max(pcut.max[i], q[i]);
				}
			}
	}
	for (const Cutter& pcut : pieceCutters_)
	{
		facePcs_.push_back(prepare(pcut));
		facePcs_.back().top = true;
	}
	st.msTops += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// Two tops of different sources that still lie over each other within characterHeight along a strip under 0.1 u wide, or on one plane within cutBase (kenshi-k16.7.322): surfgen
// closes cracks under 0.04 u in each surface's region on its own, so two surfaces that meet along a line each reach over it, and the shadow cut
// (an exact outline) leaves that reach. The higher surface there (its height at the overlap's centre; a tie: the lower source) keeps the strip, the
// other piece loses it, as surfgen's own merge leaves the loser's edge on the winner's. A wider overlap is a shadow the cut missed: reported, not trimmed.
void Gen::trimThinOverlaps(const Params& prm, Stats& st)
{
	constexpr double cell = 32.0;
	const auto cellOf = [&](double v) { return (int64_t)std::floor(v / cell); };
	std::unordered_map<uint64_t, std::vector<size_t>> cells;
	std::vector<Box2> box(pieces_.size());
	std::vector<std::vector<size_t>> beaten(pieces_.size());	// per piece: the pieces whose strips it gives up
	std::vector<P2> both, neg, pos;
	for (size_t i = 0; i < pieces_.size(); ++i)
	{
		const TopPiece& a = pieces_[i];
		box[i] = boxOf(a.poly);
		std::set<size_t> seen;
		for (int64_t cx = cellOf(box[i].x0); cx <= cellOf(box[i].x1); ++cx)
			for (int64_t cz = cellOf(box[i].z0); cz <= cellOf(box[i].z1); ++cz)
			{
				std::vector<size_t>& here = cells[cellKeyOf(cx, cz)];
				seen.insert(here.begin(), here.end());
				here.push_back(i);
			}
		for (const size_t j : seen)
		{
			const TopPiece& b = pieces_[j];
			if (b.source == a.source || !box[j].overlaps(box[i], 0))
				continue;
			both = a.poly;
			for (size_t e = 0; e < b.poly.size() && both.size() >= 3; ++e)
			{
				const P2& u = b.poly[e], & w = b.poly[(e + 1) % b.poly.size()];
				const double l = std::hypot(w[0] - u[0], w[1] - u[1]);
				if (l < 1e-12)
					continue;
				const Line L{ -(w[1] - u[1]) / l, (w[0] - u[0]) / l, ((w[1] - u[1]) * u[0] - (w[0] - u[0]) * u[1]) / l };
				if (splitBy(both, L, neg, pos))
				{
					both = pos;
				} else {
					bool outside = false;
					for (const P2& q : both)
						outside = outside || L.at(q) < -1e-9;
					if (outside)
						both.clear();
				}
			}
			const double area = both.size() < 3 ? 0.0 : std::fabs(area2(both)) / 2;
			if (area <= 1e-6)
				continue;
			P2 mid = { 0, 0 };
			for (const P2& q : both)
				mid = { mid[0] + q[0] / both.size(), mid[1] + q[1] / both.size() };
			const double ha = a.A * mid[0] + a.B * mid[1] + a.C, hb = b.A * mid[0] + b.B * mid[1] + b.C;
			if (std::fabs(ha - hb) > prm.characterHeight)
				continue;
			double reach = 0;
			for (const P2& q : both)
				for (const P2& r : both)
					reach = std::max(reach, std::hypot(q[0] - r[0], q[1] - r[1]));
			// coincident surfaces (within cutBase over the whole overlap: surfgen's coplanar) shadow neither the other: we keep one
			double apart = 0;
			for (const P2& q : both)
				apart = std::max(apart, std::fabs(a.A * q[0] + a.B * q[1] + a.C - (b.A * q[0] + b.B * q[1] + b.C)));
			if (area / reach > 0.1 && apart > prm.cutBase)
				continue;
			const bool aLoses = ha < hb || (ha == hb && a.source > b.source);
			beaten[aLoses ? i : j].push_back(aLoses ? j : i);
			st.topThinTrim += area;
			++st.topThinTrimPairs;
		}
	}
	std::vector<TopPiece> out;
	out.reserve(pieces_.size());
	for (size_t i = 0; i < pieces_.size(); ++i)
	{
		if (beaten[i].empty())
		{
			out.push_back(pieces_[i]);	// a copy: a loser later in the list clips against this piece's polygon (a moved-from one is empty and the loser vanished whole, 15,47)
			continue;
		}
		std::vector<std::vector<P2>> left = { pieces_[i].poly };
		for (const size_t w : beaten[i])
		{
			const std::vector<P2>& win = pieces_[w].poly;
			std::vector<std::vector<P2>> next;
			for (std::vector<P2>& frag : left)
			{
				for (size_t e = 0; e < win.size() && frag.size() >= 3; ++e)
				{
					const P2& u = win[e], & v = win[(e + 1) % win.size()];
					const double l = std::hypot(v[0] - u[0], v[1] - u[1]);
					if (l < 1e-12)
						continue;
					const Line L{ -(v[1] - u[1]) / l, (v[0] - u[0]) / l, ((v[1] - u[1]) * u[0] - (v[0] - u[0]) * u[1]) / l };
					if (splitBy(frag, L, neg, pos))
					{
						if (neg.size() >= 3)
							next.push_back(neg);
						frag = pos;
					} else {
						bool outside = false;
						for (const P2& q : frag)
							outside = outside || L.at(q) < -1e-9;
						if (outside)
						{
							next.push_back(std::move(frag));
							frag.clear();
						}
					}
				}
				// what is left of the fragment inside every edge of the winner is the strip: gone
			}
			left = std::move(next);
		}
		for (std::vector<P2>& frag : left)
		{
			double perimeter = 0;
			for (size_t k = 0; k < frag.size(); ++k)
				perimeter += std::hypot(frag[(k + 1) % frag.size()][0] - frag[k][0], frag[(k + 1) % frag.size()][1] - frag[k][1]);
			if (frag.size() < 3 || std::fabs(area2(frag)) < 0.04 || std::fabs(area2(frag)) / perimeter < 0.02)
				continue;
			out.push_back({ std::move(frag), pieces_[i].A, pieces_[i].B, pieces_[i].C, pieces_[i].source });
		}
	}
	pieces_ = std::move(out);
}

// The pieces become polygons over P_ once the ground is cut: a piece's corner over a corner of the ground's is the seam (topVertex).
void Gen::tops(const Params& prm, Stats& st)
{
	const auto t0 = std::chrono::steady_clock::now();
	groundPos_.clear();
	{
		std::vector<uint8_t> seen(P_.size(), 0);
		for (const Tri& t : T_)
			if (t.alive)
				for (const int v : t.v)
					if (!seen[v])
					{
						seen[v] = 1;
						groundPos_[cellKeyOf((int64_t)std::floor(P_[v][0] * 1e3), (int64_t)std::floor(P_[v][2] * 1e3))].push_back(v);
					}
	}
	std::vector<std::array<double, 3>> planeOf;	// per top polygon: its plane (the census below)
	std::vector<const Cutter*> facesOf;	// per top polygon: the cutter its faces came from
	std::vector<int> labelOf(sources_.size(), -1);
	for (const TopPiece& tp : pieces_)
	{
		std::vector<int> ids;
		for (const P2& p : tp.poly)
		{
			const int v = topVertex(p[0], tp.A * p[0] + tp.B * p[1] + tp.C, p[1]);
			if (ids.empty() || (ids.back() != v && ids.front() != v))
				ids.push_back(v);
		}
		if (ids.size() < 3)
			continue;
		if (labelOf[tp.source] < 0)
		{
			labelOf[tp.source] = (int)topLabels_.size();
			topLabels_.push_back(sources_[tp.source].owner->label);
			topCutter_.push_back(sources_[tp.source].owner);
		}
		topPolys_.push_back(std::move(ids));
		topLabel_.push_back(labelOf[tp.source]);
		planeOf.push_back({ tp.A, tp.B, tp.C });
		facesOf.push_back(sources_[tp.source].faces);
		++st.topPieces;
	}
	if (prm.topOverlapCensus)
	{
		// The tops' own output, before any link, merge or weld: no two pieces lie over each other within characterHeight (the lower one was cut by
		// the upper one's shadow, or surfgen's merge left one of them). The pieces are convex (a triangle clipped by lines).
		constexpr double cell = 32.0;
		const auto cellOf = [&](double v) { return (int64_t)std::floor(v / cell); };
		std::unordered_map<uint64_t, std::vector<size_t>> cells;
		std::vector<std::vector<P2>> xz(topPolys_.size());
		std::vector<Box2> box(topPolys_.size());
		for (size_t i = 0; i < topPolys_.size(); ++i)
		{
			for (const int v : topPolys_[i])
				xz[i].push_back({ P_[v][0], P_[v][2] });
			if (area2(xz[i]) < 0)
				std::reverse(xz[i].begin(), xz[i].end());
			box[i] = boxOf(xz[i]);
			std::set<size_t> seen;
			for (int64_t cx = cellOf(box[i].x0); cx <= cellOf(box[i].x1); ++cx)
				for (int64_t cz = cellOf(box[i].z0); cz <= cellOf(box[i].z1); ++cz)
				{
					std::vector<size_t>& here = cells[cellKeyOf(cx, cz)];
					seen.insert(here.begin(), here.end());
					here.push_back(i);
				}
			for (const size_t j : seen)
			{
				if (!box[j].overlaps(box[i], 0))
					continue;
				std::vector<P2> both = xz[i], neg, pos;
				for (size_t e = 0; e < xz[j].size() && both.size() >= 3; ++e)
				{
					const P2& u = xz[j][e], & w = xz[j][(e + 1) % xz[j].size()];
					const double l = std::hypot(w[0] - u[0], w[1] - u[1]);
					if (l < 1e-12)
						continue;
					const Line L{ -(w[1] - u[1]) / l, (w[0] - u[0]) / l, ((w[1] - u[1]) * u[0] - (w[0] - u[0]) * u[1]) / l };
					if (splitBy(both, L, neg, pos))
					{
						both = pos;
					} else {
						bool outside = false;
						for (const P2& q : both)
							outside = outside || L.at(q) < -1e-9;
						if (outside)
							both.clear();
					}
				}
				const double area = both.size() < 3 ? 0.0 : std::fabs(area2(both)) / 2;
				if (area <= 0)
					continue;
				P2 mid = { 0, 0 };
				for (const P2& q : both)
					mid = { mid[0] + q[0] / both.size(), mid[1] + q[1] / both.size() };
				const double apart = std::fabs(planeOf[i][0] * mid[0] + planeOf[i][1] * mid[1] + planeOf[i][2] - (planeOf[j][0] * mid[0] + planeOf[j][1] * mid[1] + planeOf[j][2]));
				if (apart > prm.characterHeight)
					continue;
				// The noise floor: an overlap narrower than 0.1 u. surfgen closes cracks under 2 weld (0.04 u) in each surface's region on its own, so two
				// surfaces that meet along a line (a slope's top edge on a flat) each reach that far over it.
				double reach = 0;
				for (const P2& q : both)
					for (const P2& r : both)
						reach = std::max(reach, std::hypot(q[0] - r[0], q[1] - r[1]));
				if (area / reach <= 0.1)
				{
					st.topOverlapNoise += area;
					continue;
				}
				if (facesOf[i] == facesOf[j] && facesOf[i]->prebuilt)	// inside one building's zone side: the building bake's own output (surfgen's invariant), not step 1's
				{
					st.topOverlapZoneSide += area;
					continue;
				}
				st.topOverlapArea += area;
				++st.topOverlapPairs;
				st.topOverlaps.push_back({ area, mid[0], mid[1], apart, topLabels_[topLabel_[j]], topLabels_[topLabel_[i]] });
			}
		}
		std::sort(st.topOverlaps.begin(), st.topOverlaps.end(), [](const Stats::TopOverlap& a, const Stats::TopOverlap& b) { return a.area > b.area; });
	}
	st.msTops += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// The seam's vertices stay through the simplifier: a ground vertex a top piece uses, one that lies on a top piece's edge (xz, within
// characterHeight in height: the band the top's faces cut the ground in), and both ends of a ground border edge that a top piece's corner lies on.
// Of the last two kinds, one with no top corner on its own xz is held to the line only (`seamLine_`): the simplifier takes it when it is straight
// on the ground's border, which moves nothing. An interior floor's doorway edges (Cutter::outline) are a seam of the same kind, to a mesh that is not in
// this one: the ground's border vertices on it are held alike, so the border the cut left on the interior's edge stays on it. The convex border rule
// took it otherwise: a wedge of ground under 100 u2 between a doorway's edge and the mask carver's line, and the doorway met the ground at a point
// (kenshi-k16.7.448: zone 16,3, no body of radius 1-4 through the door).
void Gen::fixSeams(const std::vector<Cutter>& cutters)
{
	constexpr double cell = 8, on = kSeamOn;
	const auto cellOf = [&](double v) { return (int64_t)std::floor(v / cell); };
	std::vector<uint8_t> ground(P_.size(), 0), top(P_.size(), 0);
	std::set<std::pair<int, int>> dir;
	for (const Tri& t : T_)
		if (t.alive)
			for (int k = 0; k < 3; ++k)
			{
				ground[t.v[k]] = 1;
				dir.insert({ t.v[k], t.v[(k + 1) % 3] });
			}
	for (const std::vector<int>& tp : topPolys_)
		for (size_t k = 0; k < tp.size(); ++k)
		{
			const int u = tp[k], w = tp[(k + 1) % tp.size()];
			if (ground[u])
				fixed_[u] = 1;
			if (!top[u])
			{
				top[u] = 1;
				topVertCells_[cellKeyOf(cellOf(P_[u][0]), cellOf(P_[u][2]))].push_back(u);
			}
			for (int64_t cx = cellOf(std::min(P_[u][0], P_[w][0]) - on); cx <= cellOf(std::max(P_[u][0], P_[w][0]) + on); ++cx)
				for (int64_t cz = cellOf(std::min(P_[u][2], P_[w][2]) - on); cz <= cellOf(std::max(P_[u][2], P_[w][2]) + on); ++cz)
					topEdgeCells_[cellKeyOf(cx, cz)].push_back({ u, w });
		}
	const auto heightOn = [&](const P3& a, const P3& b, const P3& q)
	{
		const double dx = b[0] - a[0], dz = b[2] - a[2], len2 = dx * dx + dz * dz;
		const double t = len2 < 1e-12 ? 0 : std::clamp(((q[0] - a[0]) * dx + (q[2] - a[2]) * dz) / len2, 0.0, 1.0);
		return a[1] + t * (b[1] - a[1]);
	};
	seamLine_.assign(P_.size(), 0);
	// a top's corner on the vertex's own xz: the seam turns there, or a step stands on it
	const auto underCorner = [&](int v)
	{
		for (int64_t cx = cellOf(P_[v][0] - on); cx <= cellOf(P_[v][0] + on); ++cx)
			for (int64_t cz = cellOf(P_[v][2] - on); cz <= cellOf(P_[v][2] + on); ++cz)
				if (const auto it = topVertCells_.find(cellKeyOf(cx, cz)); it != topVertCells_.end())
					for (const int q : it->second)
						if (std::fabs(P_[q][0] - P_[v][0]) <= on && std::fabs(P_[q][2] - P_[v][2]) <= on)
							return true;
		return false;
	};
	const auto hold = [&](int v)
	{
		if (underCorner(v))
			fixed_[v] = 1;
		else
			seamLine_[v] = 1;
	};
	for (int v = 0; v < (int)P_.size(); ++v)
	{
		if (!ground[v] || fixed_[v])
			continue;
		const auto it = topEdgeCells_.find(cellKeyOf(cellOf(P_[v][0]), cellOf(P_[v][2])));
		if (it == topEdgeCells_.end())
			continue;
		for (const auto& e : it->second)
			if (segDist(P_[e[0]], P_[e[1]], P_[v]) <= on && std::fabs(heightOn(P_[e[0]], P_[e[1]], P_[v]) - P_[v][1]) <= prm_.characterHeight)
			{
				hold(v);
				break;
			}
	}
	for (const auto& [a, b] : dir)
	{
		if (dir.count({ b, a }) || ((fixed_[a] || seamLine_[a]) && (fixed_[b] || seamLine_[b])))
			continue;
		const P3& A = P_[a], & B = P_[b];
		bool seam = false;
		for (int64_t cx = cellOf(std::min(A[0], B[0]) - on); cx <= cellOf(std::max(A[0], B[0]) + on) && !seam; ++cx)
			for (int64_t cz = cellOf(std::min(A[2], B[2]) - on); cz <= cellOf(std::max(A[2], B[2]) + on) && !seam; ++cz)
			{
				const auto it = topVertCells_.find(cellKeyOf(cx, cz));
				if (it == topVertCells_.end())
					continue;
				for (const int q : it->second)
					if (segDist(A, B, P_[q]) <= on && std::fabs(heightOn(A, B, P_[q]) - P_[q][1]) <= prm_.characterHeight)
					{
						seam = true;
						break;
					}
			}
		if (seam)
			for (const int v : { a, b })
				if (!fixed_[v] && !seamLine_[v])
					hold(v);
	}
	// the interiors' outlines: a vertex of the ground's border on one, fixed where the outline has a corner
	std::unordered_map<uint64_t, std::vector<const std::array<P3, 2>*>> outlineCells;
	for (const Cutter& c : cutters)
		for (const std::array<P3, 2>& sg : c.outline)
			for (int64_t cx = cellOf(std::min(sg[0][0], sg[1][0]) - on); cx <= cellOf(std::max(sg[0][0], sg[1][0]) + on); ++cx)
				for (int64_t cz = cellOf(std::min(sg[0][2], sg[1][2]) - on); cz <= cellOf(std::max(sg[0][2], sg[1][2]) + on); ++cz)
					outlineCells[cellKeyOf(cx, cz)].push_back(&sg);
	if (outlineCells.empty())
		return;
	const auto onOutline = [&](const P3& q, bool& corner)
	{
		bool found = false;
		const auto it = outlineCells.find(cellKeyOf(cellOf(q[0]), cellOf(q[2])));
		if (it != outlineCells.end())
			for (const std::array<P3, 2>* sg : it->second)
				if (segDist((*sg)[0], (*sg)[1], q) <= on && std::fabs(heightOn((*sg)[0], (*sg)[1], q) - q[1]) <= prm_.characterHeight)
				{
					found = true;
					for (const P3& e : *sg)
						corner = corner || (std::fabs(e[0] - q[0]) <= on && std::fabs(e[2] - q[2]) <= on);
				}
		return found;
	};
	for (const auto& [a, b] : dir)
	{
		if (dir.count({ b, a }))
			continue;
		for (const int v : { a, b })
		{
			bool corner = false;
			if (fixed_[v] || !onOutline(P_[v], corner))
				continue;
			if (corner)
			{
				fixed_[v] = 1;
				seamLine_[v] = 0;
			} else {
				seamLine_[v] = 1;
			}
		}
	}
}

// Whether the cap a concave border removal adds to the ground (the triangle A, V, B) reaches a top piece within characterHeight: a corner of one
// inside it, or one's edge across the new border A - B.
bool Gen::capOverTop(const P3& A, const P3& V, const P3& B) const
{
	constexpr double cell = 8;
	const auto cellOf = [&](double v) { return (int64_t)std::floor(v / cell); };
	const double s = cross2(A, V, B) >= 0 ? 1 : -1;
	const double y = (A[1] + V[1] + B[1]) / 3;
	for (int64_t cx = cellOf(std::min({ A[0], V[0], B[0] })); cx <= cellOf(std::max({ A[0], V[0], B[0] })); ++cx)
		for (int64_t cz = cellOf(std::min({ A[2], V[2], B[2] })); cz <= cellOf(std::max({ A[2], V[2], B[2] })); ++cz)
		{
			const auto vt = topVertCells_.find(cellKeyOf(cx, cz));
			if (vt != topVertCells_.end())
				for (const int q : vt->second)
					if (std::fabs(P_[q][1] - y) <= prm_.characterHeight && s * cross2(A, V, P_[q]) > 1e-9 && s * cross2(V, B, P_[q]) > 1e-9 && s * cross2(B, A, P_[q]) > 1e-9)
						return true;
			const auto et = topEdgeCells_.find(cellKeyOf(cx, cz));
			if (et != topEdgeCells_.end())
				for (const auto& e : et->second)
					if (std::fabs((P_[e[0]][1] + P_[e[1]][1]) / 2 - y) <= prm_.characterHeight && properCross(A, B, P_[e[0]], P_[e[1]]))
						return true;
		}
	return false;
}

// Before the links: a boundary edge takes every corner of another face's boundary that lies on it in xz (within float noise: the cut made both on the
// same lines). At the edge's own height there the corner itself goes in (the two faces then share it); a step up or down within matchStep gets a
// vertex of the edge's own on the corner's xz. After it two borders that run on one line have the same xz corners, so a ground / top seam is shared
// edges where they meet and whole-edge steps where the top hovers, and no later stage has to move a vertex to pair them.
void Gen::conform(std::vector<std::vector<int>>& poly, const std::vector<uint8_t>& dead, std::unordered_map<uint64_t, int>& owner, Stats& st)
{
	const auto key = [](int a, int b) { return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b; };
	constexpr double cell = 16, on = kSeamOn;
	std::vector<uint8_t> border(P_.size(), 0);
	std::unordered_map<uint64_t, std::vector<int>> byCell, byPos;
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		for (size_t k = 0; k < poly[f].size(); ++k)
		{
			const int u = poly[f][k], w = poly[f][(k + 1) % poly[f].size()];
			if (!owner.count(key(w, u)))
				border[u] = border[w] = 1;
		}
	}
	for (size_t f = 0; f < poly.size(); ++f)
		if (!dead[f])
			for (const int v : poly[f])
				if (border[v] != 3)
				{
					if (border[v] == 1)
						byCell[cellKeyOf((int64_t)std::floor(P_[v][0] / cell), (int64_t)std::floor(P_[v][2] / cell))].push_back(v);
					byPos[cellKeyOf((int64_t)std::floor(P_[v][0] * 1e3), (int64_t)std::floor(P_[v][2] * 1e3))].push_back(v);
					border[v] = 3;	// entered
				}
	const auto vertexAt = [&](double x, double y, double z)
	{
		const int64_t cx = (int64_t)std::floor(x * 1e3), cz = (int64_t)std::floor(z * 1e3);
		for (int64_t dx = -1; dx <= 1; ++dx)
			for (int64_t dz = -1; dz <= 1; ++dz)
			{
				const auto it = byPos.find(cellKeyOf(cx + dx, cz + dz));
				if (it == byPos.end())
					continue;
				for (const int v : it->second)
					if (std::fabs(P_[v][0] - x) < on && std::fabs(P_[v][2] - z) < on && std::fabs(P_[v][1] - y) < 1e-3)
						return v;
			}
		const int v = addVertex({ x, y, z });
		byPos[cellKeyOf(cx, cz)].push_back(v);
		return v;
	};
	std::vector<std::pair<double, int>> found;
	std::vector<int> out;
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		out.clear();
		bool any = false;
		const std::vector<int> ring = poly[f];
		for (size_t k = 0; k < ring.size(); ++k)
		{
			const int u = ring[k], w = ring[(k + 1) % ring.size()];
			out.push_back(u);
			if (owner.count(key(w, u)))
				continue;
			const P3 U = P_[u], W = P_[w];	// copies: vertexAt grows P_
			const double dx = W[0] - U[0], dz = W[2] - U[2], len2 = dx * dx + dz * dz, len = std::sqrt(len2);
			if (len < 2 * on)
				continue;
			found.clear();
			for (int64_t cx = (int64_t)std::floor((std::min(U[0], W[0]) - on) / cell); cx <= (int64_t)std::floor((std::max(U[0], W[0]) + on) / cell); ++cx)
				for (int64_t cz = (int64_t)std::floor((std::min(U[2], W[2]) - on) / cell); cz <= (int64_t)std::floor((std::max(U[2], W[2]) + on) / cell); ++cz)
				{
					const auto it = byCell.find(cellKeyOf(cx, cz));
					if (it == byCell.end())
						continue;
					for (const int q : it->second)
					{
						if (q == u || q == w)
							continue;
						const P3 Q = P_[q];
						const double t = ((Q[0] - U[0]) * dx + (Q[2] - U[2]) * dz) / len2;
						if (t * len <= on || (1 - t) * len <= on || std::fabs((Q[0] - U[0]) * dz - (Q[2] - U[2]) * dx) / len >= on)
							continue;
						const double y = U[1] + t * (W[1] - U[1]);
						if (std::fabs(Q[1] - y) > prm_.matchStep)
							continue;
						// within the cut's threshold in height the two meet there (topVertex's rule): the corner itself
						found.push_back({ t, std::fabs(Q[1] - y) <= prm_.cutBase + 1e-3 ? q : vertexAt(Q[0], y, Q[2]) });
					}
				}
			std::sort(found.begin(), found.end());
			for (const auto& [t, q] : found)
			{
				(void)t;
				if (std::find(ring.begin(), ring.end(), q) != ring.end() || std::find(out.begin(), out.end(), q) != out.end())
					continue;
				// near a needle's tip the corner can lie beyond the face's next edge (the face is thinner there than the tolerance): it stays out
				bool crosses = false;
				for (size_t i = 0; i < ring.size() && !crosses; ++i)
					crosses = i != k && (properCross(P_[out.back()], P_[q], P_[ring[i]], P_[ring[(i + 1) % ring.size()]]) || properCross(P_[q], W, P_[ring[i]], P_[ring[(i + 1) % ring.size()]]));
				if (crosses)
					continue;
				out.push_back(q);
				++st.conformed;
				any = true;
			}
		}
		if (!any)
			continue;
		for (size_t k = 0; k < ring.size(); ++k)
		{
			const auto it = owner.find(key(ring[k], ring[(k + 1) % ring.size()]));
			if (it != owner.end() && it->second == (int)f)
				owner.erase(it);
		}
		poly[f] = out;
		for (size_t k = 0; k < out.size(); ++k)
			owner[key(out[k], out[(k + 1) % out.size()])] = (int)f;
	}
}

// Step 3: link the tops' boundary edges to the ground's and to each other: the steps a character takes. The original's predicate (kinspect rwh.346,
// findings/rwh346_edge_match_predicate_static.md): two boundary edges of different faces link where they run against each other within matchAlignDeg
// in xz, their slopes within matchSlopeDeg of each other, over the stretch of their overlap where they are within matchSeparation in xz (one not more
// than matchOverhang behind the other) and matchStep in height, at least matchOverlap long unless it is a whole edge; an edge is split at the stretch's
// ends (each side at its own end), and a stretch links once. A pair of ground edges never links here.
void Gen::linkTops(std::vector<std::vector<int>>& poly, std::vector<uint8_t>& dead, std::vector<uint8_t>& isTop,
	std::unordered_map<uint64_t, int>& owner, std::vector<Link>& links, std::vector<std::pair<int, int>>& touching, Stats& st)
{
	const auto t0 = std::chrono::steady_clock::now();
	const auto key = [](int a, int b) { return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b; };
	struct Edge
	{
		int f, k, u, w;
		double len;
		std::vector<std::pair<double, double>> claimed;	// fractions along the edge
		std::vector<double> cuts;
		std::map<double, int> at;	// fraction -> vertex id after the split
		// fraction -> the other edge's end it faces, when the two are one point in xz (kSeamOn): the cut is made on its xz, and is that end's own
		// vertex (`id`, when it has one yet) if the heights agree too
		struct Facing
		{
			P2 xz;
			int id;
		};
		std::map<double, Facing> over;
	};
	std::vector<Edge> E;
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		for (size_t k = 0; k < poly[f].size(); ++k)
		{
			const int u = poly[f][k], w = poly[f][(k + 1) % poly[f].size()];
			if (owner.count(key(w, u)))
				continue;
			const double len = std::hypot(P_[w][0] - P_[u][0], P_[w][2] - P_[u][2]);
			if (len < 1e-3)
				continue;
			E.push_back({ (int)f, (int)k, u, w, len, {}, {}, {}, {} });
		}
	}
	constexpr double cell = 8;
	std::unordered_map<uint64_t, std::vector<int>> byCell;
	for (size_t e = 0; e < E.size(); ++e)
	{
		const P3& U = P_[E[e].u], & W = P_[E[e].w];
		for (int64_t cx = (int64_t)std::floor(std::min(U[0], W[0]) / cell); cx <= (int64_t)std::floor(std::max(U[0], W[0]) / cell); ++cx)
			for (int64_t cz = (int64_t)std::floor(std::min(U[2], W[2]) / cell); cz <= (int64_t)std::floor(std::max(U[2], W[2]) / cell); ++cz)
				byCell[cellKeyOf(cx, cz)].push_back((int)e);
	}
	struct Cand
	{
		int a, b;
		double lo, hi;	// overlap, fractions of a
		double len;
	};
	std::vector<Cand> cands;
	// the edge that last tested each edge: an edge lies in several cells and is tested once (a list searched per test was quadratic in the edges near a
	// long edge: 52,52's ground took 1000 s on it, kenshi-k16.7.212)
	std::vector<int> seenBy(E.size(), -1);
	const double alignCos = std::cos(prm_.matchAlignDeg * 3.14159265358979 / 180.0), slopeMax = prm_.matchSlopeDeg * 3.14159265358979 / 180.0;
	for (size_t ea = 0; ea < E.size(); ++ea)
	{
		const Edge& A = E[ea];
		if (!isTop[A.f])
			continue;
		const P3& a0 = P_[A.u], & a1 = P_[A.w];
		const double dax = a1[0] - a0[0], daz = a1[2] - a0[2];
		for (int64_t cx = (int64_t)std::floor((std::min(a0[0], a1[0]) - 2.5) / cell); cx <= (int64_t)std::floor((std::max(a0[0], a1[0]) + 2.5) / cell); ++cx)
			for (int64_t cz = (int64_t)std::floor((std::min(a0[2], a1[2]) - 2.5) / cell); cz <= (int64_t)std::floor((std::max(a0[2], a1[2]) + 2.5) / cell); ++cz)
			{
				const auto it = byCell.find(cellKeyOf(cx, cz));
				if (it == byCell.end())
					continue;
				for (const int eb : it->second)
				{
					if ((size_t)eb == ea || E[eb].f == A.f || (isTop[E[eb].f] && (size_t)eb < ea) || seenBy[eb] == (int)ea)
						continue;
					seenBy[eb] = (int)ea;
					const Edge& B = E[eb];
					const P3& b0 = P_[B.u], & b1 = P_[B.w];
					const double dbx = b1[0] - b0[0], dbz = b1[2] - b0[2];
					if ((dax * dbx + daz * dbz) / (A.len * B.len) > -alignCos)
						continue;
					// the slopes along the edges (B's read against its direction)
					if (std::fabs(std::atan2(a1[1] - a0[1], A.len) - std::atan2(b0[1] - b1[1], B.len)) > slopeMax)
						continue;
					const double t0a = ((b0[0] - a0[0]) * dax + (b0[2] - a0[2]) * daz) / (A.len * A.len), t1a = ((b1[0] - a0[0]) * dax + (b1[2] - a0[2]) * daz) / (A.len * A.len);
					double lo = std::max(0.0, std::min(t0a, t1a)), hi = std::min(1.0, std::max(t0a, t1a));
					const bool whole = (lo <= 1e-9 && hi >= 1 - 1e-9) || (std::min(t0a, t1a) >= -1e-9 && std::max(t0a, t1a) <= 1 + 1e-9);	// all of A, or all of B
					if ((hi - lo) * A.len < (whole ? 1e-3 : prm_.matchOverlap))
						continue;
					// the rule at a point of A: the nearest point of B within matchSeparation in xz and matchStep in height
					const auto meets = [&](double t)
					{
						const double px = a0[0] + t * dax, pz = a0[2] + t * daz, py = a0[1] + t * (a1[1] - a0[1]);
						const double s = std::clamp(((px - b0[0]) * dbx + (pz - b0[2]) * dbz) / (B.len * B.len), 0.0, 1.0);
						const double qx = b0[0] + s * dbx, qz = b0[2] + s * dbz, qy = b0[1] + s * (b1[1] - b0[1]);
						return std::hypot(qx - px, qz - pz) <= prm_.matchSeparation && std::fabs(qy - py) <= prm_.matchStep
							&& ((px - b0[0]) * dbz - (pz - b0[2]) * dbx) / B.len >= -prm_.matchOverhang - 1e-9;	// not behind B's edge, inside its face
					};
					if (!meets(lo) || !meets(hi))
					{
						// Two edges that run against each other for part of the overlap link over that part (kenshi-k16.7.212: with both ends tested only,
						// a long edge linked nothing and the link hung on how finely the faces happened to be cut). Along A the distance to B's line and
						// the height over it are linear: the stretch where both are within the limits, checked by the rule at its ends.
						const auto off = [&](double t, double& gap, double& step)
						{
							const double px = a0[0] + t * dax, pz = a0[2] + t * daz;
							const double s = ((px - b0[0]) * dbx + (pz - b0[2]) * dbz) / (B.len * B.len);
							gap = ((px - b0[0]) * dbz - (pz - b0[2]) * dbx) / B.len;
							step = a0[1] + t * (a1[1] - a0[1]) - (b0[1] + s * (b1[1] - b0[1]));
						};
						double gap0, step0, gap1, step1, u0 = 0, u1 = 1;	// the stretch as fractions of lo .. hi
						off(lo, gap0, step0);
						off(hi, gap1, step1);
						const auto clip = [&](double f0, double f1, double below, double above)
						{
							for (const double sign : { 1.0, -1.0 })
							{
								// -below <= f(u) <= above, f linear from f0 to f1
								const double limit = sign > 0 ? above : below;
								const double g0 = sign * f0 - limit, g1 = sign * f1 - limit;
								if (g0 > 0 && g1 > 0)
									u1 = -1;
								else if (g0 > 0)
									u0 = std::max(u0, g0 / (g0 - g1));
								else if (g1 > 0)
									u1 = std::min(u1, g0 / (g0 - g1));
							}
						};
						clip(gap0, gap1, prm_.matchOverhang, prm_.matchSeparation);
						clip(step0, step1, prm_.matchStep, prm_.matchStep);
						if (u1 <= u0)
							continue;
						// a hair inside, so the rule holds at the ends in floating point
						const double nlo = lo + (u0 > 0 ? u0 + 1e-9 : 0.0) * (hi - lo), nhi = lo + (u1 < 1 ? u1 - 1e-9 : 1.0) * (hi - lo);
						lo = nlo;
						hi = nhi;
						if ((hi - lo) * A.len < prm_.matchOverlap || !meets(lo) || !meets(hi))
							continue;
					}
					cands.push_back({ (int)ea, eb, lo, hi, (hi - lo) * A.len });
					touching.push_back({ A.f, B.f });
				}
			}
	}
	std::sort(cands.begin(), cands.end(), [](const Cand& x, const Cand& y) { return x.len > y.len; });
	struct Piece
	{
		int ea, eb;
		double a0, a1, b0, b1;	// fractions: a0 < a1 along A, b0 < b1 along B
	};
	std::vector<Piece> pieces;
	// free parts of [lo, hi] (fractions of A) once the claimed stretches of both edges are taken out
	for (const Cand& cd : cands)
	{
		Edge& A = E[cd.a];
		Edge& B = E[cd.b];
		const P3& a0 = P_[A.u], & a1 = P_[A.w], & b0 = P_[B.u], & b1 = P_[B.w];
		const double dax = a1[0] - a0[0], daz = a1[2] - a0[2], dbx = b1[0] - b0[0], dbz = b1[2] - b0[2];
		const auto bOfA = [&](double t)
		{
			return std::clamp(((a0[0] + t * dax - b0[0]) * dbx + (a0[2] + t * daz - b0[2]) * dbz) / (B.len * B.len), 0.0, 1.0);
		};
		const auto aOfB = [&](double s)
		{
			return ((b0[0] + s * dbx - a0[0]) * dax + (b0[2] + s * dbz - a0[2]) * daz) / (A.len * A.len);
		};
		std::vector<std::pair<double, double>> taken = A.claimed;
		for (const auto& [s0, s1] : B.claimed)
			taken.push_back({ std::min(aOfB(s0), aOfB(s1)), std::max(aOfB(s0), aOfB(s1)) });
		std::sort(taken.begin(), taken.end());
		double at = cd.lo;
		std::vector<std::pair<double, double>> free;
		for (const auto& [x, y] : taken)
		{
			if (y <= at)
				continue;
			if (x >= cd.hi)
				break;
			if (x > at)
				free.push_back({ at, x });
			at = std::max(at, y);
		}
		if (at < cd.hi)
			free.push_back({ at, cd.hi });
		for (const auto& [p, q] : free)
		{
			const double sp = bOfA(p), sq = bOfA(q);
			const bool whole = (p <= 1e-9 && q >= 1 - 1e-9) || (std::min(sp, sq) <= 1e-9 && std::max(sp, sq) >= 1 - 1e-9);	// a whole edge links at any length
			if ((q - p) * A.len < (whole ? 1e-3 : prm_.matchOverlap))
				continue;
			Piece pc = { cd.a, cd.b, p, q, std::min(sp, sq), std::max(sp, sq) };
			// B's claims in B's own fractions: the projection of A's free part can reach a few hundredths into a stretch B already linked
			// (the edges are not parallel), and a cut inside that stretch leaves the earlier link's ends on two sub-edges, so it is lost
			// at emission (a Metal Arch Bridge deck fell in two at a 0.8 u step, kenshi-ffmi.7). Shrink the piece to B's free part.
			bool inside = false, lo = false, hi = false;
			for (const auto& [x, y] : B.claimed)
			{
				if (y <= pc.b0 || x >= pc.b1)
					continue;
				if (x <= pc.b0)
				{
					pc.b0 = y;
					lo = true;
				} else if (y >= pc.b1) {
					pc.b1 = x;
					hi = true;
				} else {
					inside = true;
				}
			}
			if (inside || pc.b1 <= pc.b0)
				continue;
			// the A end that faces a moved B end follows it (antiparallel: B's low end pairs with A's high end)
			const bool same = sp < sq;
			if (lo)
				*(same ? &pc.a0 : &pc.a1) = std::clamp(aOfB(pc.b0), p, q);
			if (hi)
				*(same ? &pc.a1 : &pc.a0) = std::clamp(aOfB(pc.b1), p, q);
			for (double* f : { &pc.a0, &pc.a1 })
			{
				if (*f * A.len < 0.01) *f = 0;
				if ((1 - *f) * A.len < 0.01) *f = 1;
			}
			for (double* f : { &pc.b0, &pc.b1 })
			{
				if (*f * B.len < 0.01) *f = 0;
				if ((1 - *f) * B.len < 0.01) *f = 1;
			}
			// an end that lands within 0.01 u of an earlier cut of the edge reuses it (no sliver edge between two vertices of one split)
			const auto snapCut = [](const Edge& ed, double& f)
			{
				for (const double c : ed.cuts)
					if (std::fabs(c - f) * ed.len < 0.01)
					{
						f = c;
						return;
					}
			};
			snapCut(A, pc.a0);
			snapCut(A, pc.a1);
			snapCut(B, pc.b0);
			snapCut(B, pc.b1);
			if ((pc.a1 - pc.a0) * A.len < (whole ? 1e-3 : prm_.matchOverlap) || (pc.b1 - pc.b0) * B.len < (whole ? 1e-3 : prm_.matchOverlap))
				continue;
			// The ends of the stretch face each other in pairs. Where a pair is one point in xz (the edges run on one line: a top's border over the
			// ground's) a new cut takes the xz of the end it faces, so the two sides of the link have the same xz ends.
			for (const auto& [fa, fb] : { std::pair{ pc.a0, same ? pc.b0 : pc.b1 }, std::pair{ pc.a1, same ? pc.b1 : pc.b0 } })
			{
				const P2 pa = { a0[0] + fa * dax, a0[2] + fa * daz }, pb = { b0[0] + fb * dbx, b0[2] + fb * dbz };
				if (std::hypot(pa[0] - pb[0], pa[1] - pb[1]) >= kSeamOn)
					continue;
				const bool cutA = fa > 0 && fa < 1 && !A.over.count(fa), cutB = fb > 0 && fb < 1 && !B.over.count(fb);
				if (cutB)
					B.over[fb] = A.over.count(fa) ? A.over[fa] : Edge::Facing{ pa, fa <= 0 ? A.u : fa >= 1 ? A.w : -1 };
				else if (cutA)
					A.over[fa] = B.over.count(fb) ? B.over[fb] : Edge::Facing{ pb, fb <= 0 ? B.u : fb >= 1 ? B.w : -1 };
			}
			A.claimed.push_back({ pc.a0, pc.a1 });
			B.claimed.push_back({ pc.b0, pc.b1 });
			for (const double f : { pc.a0, pc.a1 })
				if (f > 0 && f < 1)
					A.cuts.push_back(f);
			for (const double f : { pc.b0, pc.b1 })
				if (f > 0 && f < 1)
					B.cuts.push_back(f);
			pieces.push_back(pc);
		}
	}
	// split the edges at the cut fractions, each cut a new vertex on the edge's own line and height
	std::unordered_map<uint64_t, int> edgeAt;	// (f, k) -> edge index
	std::map<P2, std::vector<int>> cutAt;	// the cuts made, by xz
	for (size_t e = 0; e < E.size(); ++e)
	{
		Edge& ed = E[e];
		ed.at[0.0] = ed.u;
		ed.at[1.0] = ed.w;
		std::sort(ed.cuts.begin(), ed.cuts.end());
		const P3 U = P_[ed.u], W = P_[ed.w];
		for (const double f : ed.cuts)
			if (!ed.at.count(f))
			{
				auto on = ed.over.find(f);
				if (on != ed.over.end())
				{
					// near a needle's tip the facing end can lie beyond the face's next edge: the cut then stays on the edge's own line
					const P3 q = { on->second.xz[0], 0, on->second.xz[1] };
					const std::vector<int>& ring = poly[ed.f];
					for (size_t i = 0; i < ring.size() && on != ed.over.end(); ++i)
						if ((int)i != ed.k && (properCross(U, q, P_[ring[i]], P_[ring[(i + 1) % ring.size()]]) || properCross(q, W, P_[ring[i]], P_[ring[(i + 1) % ring.size()]])))
							on = ed.over.end();
				}
				const P3 at = { on != ed.over.end() ? on->second.xz[0] : U[0] + f * (W[0] - U[0]), U[1] + f * (W[1] - U[1]), on != ed.over.end() ? on->second.xz[1] : U[2] + f * (W[2] - U[2]) };
				// one vertex where the heights agree as well: the facing end's own, or the cut another edge made on this xz
				int v = -1;
				if (on != ed.over.end() && on->second.id >= 0 && std::fabs(P_[on->second.id][1] - at[1]) <= 1e-3)
					v = on->second.id;
				std::vector<int>& here = cutAt[{ at[0], at[2] }];
				for (const int made : here)
					if (v < 0 && std::fabs(P_[made][1] - at[1]) <= 1e-3)
						v = made;
				if (v < 0)
				{
					v = addVertex(at);
					here.push_back(v);
				}
				ed.at[f] = v;
			}
		edgeAt[key(ed.f, ed.k)] = (int)e;
	}
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		std::vector<int> out;
		for (size_t k = 0; k < poly[f].size(); ++k)
		{
			out.push_back(poly[f][k]);
			const auto it = edgeAt.find(key((int)f, (int)k));
			if (it == edgeAt.end())
				continue;
			const Edge& ed = E[it->second];
			for (const auto& [frac, v] : ed.at)
				if (frac > 0 && frac < 1)
					out.push_back(v);
		}
		poly[f] = std::move(out);
	}
	for (const Piece& pc : pieces)
	{
		const Edge& A = E[pc.ea];
		const Edge& B = E[pc.eb];
		links.push_back({ A.f, B.f, A.at.at(pc.a0), A.at.at(pc.a1), B.at.at(pc.b0), B.at.at(pc.b1) });
	}
	st.topLinks = links.size();
	st.msLink = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	(void)isTop;
}

native::Mesh Gen::finish(const std::vector<std::array<double, 2>>& seeds, Stats& st)
{
	const auto t0 = std::chrono::steady_clock::now();
	// Hertel-Mehlhorn: polygons start as the live triangles; drop shared edges, longest first, while the union stays convex and planar enough
	std::vector<std::vector<int>> poly;
	std::vector<uint8_t> dead;
	std::unordered_map<uint64_t, int> owner;
	const auto key = [](int a, int b) { return ((uint64_t)(uint32_t)a << 32) | (uint32_t)b; };
	std::vector<int> polyPiece;	// Params::contour: the ground merges within one contour polygon only, with no planarity test
	const bool onTerrain = contour();
	for (const Tri& t : T_)
	{
		if (!t.alive)
			continue;
		poly.push_back({ t.v[0], t.v[1], t.v[2] });
		polyPiece.push_back(t.piece);
		dead.push_back(0);
		for (int k = 0; k < 3; ++k)
			owner[key(t.v[k], t.v[(k + 1) % 3])] = (int)poly.size() - 1;
	}
	st.trisAfter = poly.size();
	std::vector<uint8_t> isTop(poly.size(), 0);
	std::vector<int> polyLabel(poly.size(), -1);
	for (size_t i = 0; i < topPolys_.size(); ++i)
	{
		const std::vector<int>& tp = topPolys_[i];
		for (size_t k = 0; k < tp.size(); ++k)
			owner[key(tp[k], tp[(k + 1) % tp.size()])] = (int)poly.size();
		poly.push_back(tp);
		polyPiece.push_back(-1);
		dead.push_back(0);
		isTop.push_back(1);
		polyLabel.push_back(topLabel_[i]);
	}
	const auto polyNormal = [&](const std::vector<int>& p)
	{
		P3 n = { 0, 0, 0 };
		for (size_t k = 1; k + 1 < p.size(); ++k)
		{
			const P3 m = normal(P_[p[0]], P_[p[k]], P_[p[k + 1]]);
			for (int c = 0; c < 3; ++c)
				n[c] += m[c];
		}
		const double len = length(n);
		if (len > 0)
			for (double& c : n)
				c /= len;
		return n;
	};
	{
		std::vector<std::tuple<double, int, int>> shared;
		for (const auto& [k, f] : owner)
		{
			(void)f;
			const int a = (int)(k >> 32), b = (int)(k & 0xffffffffu);
			if (a < b && owner.count(key(b, a)))
				shared.push_back({ std::hypot(P_[a][0] - P_[b][0], P_[a][2] - P_[b][2]), a, b });
		}
		// Longest first; edges of one length (most are: the grid's 36 u sides and diagonals) in the order of their place, not of the map's
		// iteration: that order followed the vertex numbers, so a triangle more or less anywhere in the window gave another set of merged faces,
		// and the prune's refined-face rule, read off the merged faces, then kept or dropped ground 1,000 u away (zone 18,25: 9,234 u2 at a
		// cliff edge went with the interior cull's 5 cut triangles, kenshi-k16.7.590).
		std::sort(shared.begin(), shared.end(), [&](const auto& x, const auto& y)
		{
			const auto place = [&](const auto& e)
			{
				const P3& a = P_[std::get<1>(e)], & b = P_[std::get<2>(e)];
				return std::make_tuple(-std::get<0>(e), a[0] + b[0], a[2] + b[2], a[1] + b[1], a[0], a[2], std::get<1>(e), std::get<2>(e));
			};
			return place(x) < place(y);
		});
		for (const auto& [len, a, b] : shared)
		{
			(void)len;
			const auto ia = owner.find(key(a, b)), ib = owner.find(key(b, a));
			if (ia == owner.end() || ib == owner.end())
				continue;
			const int fp = ia->second, fq = ib->second;
			if (fp == fq || dead[fp] || dead[fq] || isTop[fp] != isTop[fq])	// a top that meets the ground shares the edge and stays a top
				continue;
			const std::vector<int>& p = poly[fp], & q = poly[fq];
			if (onTerrain && !isTop[fp])
			{
				if (polyPiece[fp] != polyPiece[fq])
					continue;
			} else {
				const P3 np = polyNormal(p), nq = polyNormal(q);
				if (np[0] * nq[0] + np[1] * nq[1] + np[2] * nq[2] < prm_.planarCos)
					continue;
			}
			// p holds a -> b, q holds b -> a: p from b round to a, then q's vertices after a up to before b
			const size_t pb = std::find(p.begin(), p.end(), b) - p.begin(), qa = std::find(q.begin(), q.end(), a) - q.begin();
			std::vector<int> m;
			for (size_t k = 0; k < p.size(); ++k)
				m.push_back(p[(pb + k) % p.size()]);
			for (size_t k = 1; k + 1 < q.size(); ++k)
				m.push_back(q[(qa + k) % q.size()]);
			// two faces that share edges apart (a ring round a hole) would union into a ring that visits a corner twice
			bool convex = true;
			for (size_t k = 0; k < m.size() && convex; ++k)
				for (size_t l = k + 1; l < m.size() && convex; ++l)
					convex = m[k] != m[l];
			for (size_t k = 0; k < m.size() && convex; ++k)
				convex = cross2(P_[m[k]], P_[m[(k + 1) % m.size()]], P_[m[(k + 2) % m.size()]]) >= -1e-9;
			if (!convex || m.size() >= 255)	// the original's maxNumEdgesPerFace: nA + nB - 2 < 255 (kenshi-rwh.337)
				continue;
			owner.erase(key(a, b));
			owner.erase(key(b, a));
			for (size_t k = 0; k < q.size(); ++k)
			{
				const int x = q[k], y = q[(k + 1) % q.size()];
				if (!(x == b && y == a))
					owner[key(x, y)] = fp;
			}
			poly[fp] = std::move(m);
			dead[fq] = 1;
		}
	}
	std::vector<Link> links;
	std::vector<std::pair<int, int>> touching;
	if (!topPolys_.empty())
	{
		conform(poly, dead, owner, st);
		linkTops(poly, dead, isTop, owner, links, touching, st);
	}
	// The unlinked drop (Params::contour, user 2026-12-13: a polygon that shares fewer than 2 points with another goes): a ground face with no shared
	// edge, no rim edge, no link and no touching top is no walkable place a character reaches. Dropping one can leave its neighbour alone: repeat.
	if (onTerrain)
	{
		std::vector<uint8_t> held(poly.size(), 0);
		for (const Link& l : links)
			held[l.fa] = held[l.fb] = 1;
		for (const auto& [fa, fb] : touching)
			held[fa] = held[fb] = 1;
		for (bool again = true; again;)
		{
			again = false;
			for (size_t f = 0; f < poly.size(); ++f)
			{
				if (dead[f] || isTop[f] || held[f])
					continue;
				const std::vector<int>& p = poly[f];
				bool joined = false;
				for (size_t k = 0; k < p.size() && !joined; ++k)
				{
					const int a = p[k], b = p[(k + 1) % p.size()];
					joined = (rim_[a] & rim_[b]) != 0 || owner.count(key(b, a)) != 0;
				}
				if (joined)
					continue;
				dead[f] = 1;
				for (size_t k = 0; k < p.size(); ++k)
					owner.erase(key(p[k], p[(k + 1) % p.size()]));
				++st.contourUnlinked;
				again = true;
			}
		}
	}
	const auto t1 = std::chrono::steady_clock::now();

	// Components over shared edges and the tops' links; keep those with a seed point, and (undecided, for cullUnseeded) those with a rim edge
	std::vector<int> parent(poly.size());
	for (size_t f = 0; f < poly.size(); ++f)
		parent[f] = (int)f;
	const std::function<int(int)> root = [&](int f) { while (parent[f] != f) f = parent[f] = parent[parent[f]]; return f; };
	// Ground cut from a triangle over the slope limit (slopeRefine) never bridges two components: it joins a plateau that no seed reaches to seeded
	// ground along a slope the original dropped whole, and the cull then kept the plateau (zone 38,57 area 1.07 -> 1.97 of shipped, kenshi-k16.7.404).
	// Such faces join each other; a join with any other face is only an attachment: the group stays if a component it touches stays.
	std::vector<uint8_t> refinedFace(poly.size(), 0);
	if (!steepKept_.empty())
		for (size_t f = 0; f < poly.size(); ++f)
		{
			if (dead[f] || isTop[f])
				continue;
			P3 c = { 0, 0, 0 };
			for (const int v : poly[f])
				for (int a = 0; a < 3; a += 2)
					c[a] += P_[v][a] / poly[f].size();
			const int ci = (int)std::floor((c[0] - g_.x0) / g_.step), cj = (int)std::floor((c[2] - g_.z0) / g_.step);
			const auto it = ci >= 0 && cj >= 0 && ci < g_.nx - 1 && cj < g_.nz - 1 ? steepKept_.find(cj * (g_.nx - 1) + ci) : steepKept_.end();
			if (it == steepKept_.end())
				continue;
			// refined ground: a face wholly inside a cell where a steep triangle kept a part (the cell's other triangle's faces too: the cut
			// parts and what lies beside them, kenshi-k16.7.404), or a merged face whose centre lies in a part a steep triangle kept
			// (kenshi-k16.7.411). Only the centre rule (411) unflagged the whole-cell faces: 36,36 island 1.42 -> 0.01 M u2 (shipped 1.37)
			bool wholeCell = true;
			for (const int v : poly[f])
				wholeCell = wholeCell && P_[v][0] > g_.x0 + ci * g_.step - 0.01 && P_[v][0] < g_.x0 + (ci + 1) * g_.step + 0.01
					&& P_[v][2] > g_.z0 + cj * g_.step - 0.01 && P_[v][2] < g_.z0 + (cj + 1) * g_.step + 0.01;
			if (wholeCell)
			{
				refinedFace[f] = 1;
				continue;
			}
			const auto inTri = [](const std::array<P3, 3>& t, double x, double z, double eps)
			{
				const auto edge = [&](const P3& a, const P3& b) { return (b[0] - a[0]) * (z - a[2]) - (b[2] - a[2]) * (x - a[0]); };
				const double d0 = edge(t[0], t[1]), d1 = edge(t[1], t[2]), d2 = edge(t[2], t[0]);
				return (d0 >= -eps && d1 >= -eps && d2 >= -eps) || (d0 <= eps && d1 <= eps && d2 <= eps);
			};
			for (const SteepKept& sk : it->second)
			{
				bool centre = false;
				for (const auto& part : sk.parts)
					centre = centre || inTri(part, c[0], c[2], 1e-9);
				if (centre)
				{
					refinedFace[f] = 1;
					break;
				}
			}
		}
	std::vector<std::pair<int, int>> attached;	// (refined face, other face)
	const auto join = [&](int a, int b)
	{
		if (refinedFace[a] != refinedFace[b])
			attached.push_back(refinedFace[a] ? std::make_pair(a, b) : std::make_pair(b, a));
		else
			parent[root(a)] = root(b);
	};
	const auto joinAll = [&]()
	{
		for (size_t f = 0; f < poly.size(); ++f)
			parent[f] = (int)f;
		attached.clear();
		for (const auto& [k, f] : owner)
		{
			const auto o = owner.find(key((int)(k & 0xffffffffu), (int)(k >> 32)));
			if (o != owner.end())
				join(f, o->second);
		}
		for (const Link& l : links)
			join(l.fa, l.fb);
		// Every pair of faces whose edges meet the matcher's rule is one component for the prune, linked or not: a stretch of an edge links once, so a
		// face that meets an edge already linked to another gets no link there, and a deck hung on that one meeting was dropped whole (zone 41,54,
		// kenshi-k16.7.212; before, the fragments of the cut left enough spare edges). nativeTiles pairs the edges still open.
		for (const auto& [fa, fb] : touching)
			join(fa, fb);
	};
	joinAll();
	// A small plain patch hung on refined ground counts as refined: the prune would drop it whole and cut the pass it sits in, leaving the ground
	// beyond as an island (45,46, kenshi-ffmi.113). Each flagged patch can free its neighbours, so repeat until none changes.
	for (int pass = 0; pass < prm_.scrapPasses; ++pass)
	{
		std::unordered_map<int, double> area;
		std::unordered_set<int> hung;
		for (size_t f = 0; f < poly.size(); ++f)
			if (!dead[f] && !isTop[f] && !refinedFace[f])
				for (size_t k = 0; k < poly[f].size(); ++k)
					area[root((int)f)] += cross2(P_[poly[f][0]], P_[poly[f][k]], P_[poly[f][(k + 1) % poly[f].size()]]) / 2;
		for (const auto& [a, b] : attached)
			if (!isTop[b])
				hung.insert(root(b));
		std::vector<int> scrap;
		for (size_t f = 0; f < poly.size(); ++f)
			if (!dead[f] && !isTop[f] && !refinedFace[f] && hung.count(root((int)f)) && area[root((int)f)] < prm_.scrapArea)
				scrap.push_back((int)f);
		if (scrap.empty())
			break;
		for (const int f : scrap)
			refinedFace[f] = 1;
		joinAll();
	}
	// A seed or a rim edge inside a feature or foliage solid keeps nothing: the band-only cut leaves the ground inside a sunk rock (its surface never
	// crosses the band there), and an island there touching the window rim or holding a seed would pass the prune whole (zone 52,52,
	// kenshi-k16.7.262). The span rule on the hits at the point, over ground height y.
	std::vector<double> solidHits;
	std::vector<int> solidNear;
	const auto inSolid = [&](const P2& q, double y)
	{
		for (const PreparedCutter& pc : pcs_)
		{
			if (!pc.band || !pc.box.contains(q))
				continue;
			hitsAt(pc, q, solidHits, solidNear);
			if (solidHits.size() % 2)
				solidHits.insert(solidHits.begin(), -1e300);
			for (size_t k = 0; k + 1 < solidHits.size(); k += 2)
				if (solidHits[k] < y + prm_.characterHeight && solidHits[k + 1] > y + prm_.cutBase)
					return true;
		}
		return false;
	};
	const auto seedInSolid = [&](const std::vector<int>& p, const std::array<double, 2>& s)
	{
		// the face's plane by its fan normal: the first three corners of a merged face can lie on one line (three rim corners in a row), and the
		// test was then skipped and a seed inside a rock taken (kenshi-k16.7.310: zone 28,44, 20,500 u2 kept or not by where the ring started)
		const P3 n = polyNormal(p);
		return std::fabs(n[1]) >= 1e-9 && inSolid(s, P_[p[0]][1] - (n[0] * (s[0] - P_[p[0]][0]) + n[2] * (s[1] - P_[p[0]][2])) / n[1]);
	};
	std::vector<uint8_t> keepRoot(poly.size(), 0), seededRoot(poly.size(), 0);
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		const std::vector<int>& p = poly[f];
		bool keep = false, rimKeep = false;
		for (size_t k = 0; k < p.size() && !rimKeep && prm_.keepRim; ++k)
		{
			const P3& u = P_[p[k]], & w = P_[p[(k + 1) % p.size()]];
			rimKeep = (rim_[p[k]] & rim_[p[(k + 1) % p.size()]]) != 0 && (isTop[f] || !inSolid({ (u[0] + w[0]) / 2, (u[2] + w[2]) / 2 }, (u[1] + w[1]) / 2));
		}
		for (const auto& s : seeds)
		{
			if (keep || isTop[f])
				break;
			bool inside = true;
			const P3 q = { s[0], 0, s[1] };
			for (size_t k = 0; k < p.size() && inside; ++k)
				inside = cross2(P_[p[k]], P_[p[(k + 1) % p.size()]], q) >= -1e-9;
			keep = inside && !seedInSolid(p, s);
		}
		if (!keep && isTop[f] && !topCutter_[polyLabel[f]]->seam.empty())
			for (size_t k = 0; k < p.size() && !keep; ++k)
			{
				const P3& u = P_[p[k]], & w = P_[p[(k + 1) % p.size()]];
				const P3 m = { (u[0] + w[0]) / 2, (u[1] + w[1]) / 2, (u[2] + w[2]) / 2 };
				for (const auto& sg : topCutter_[polyLabel[f]]->seam)
				{
					const double dx = sg[1][0] - sg[0][0], dz = sg[1][2] - sg[0][2], l2 = dx * dx + dz * dz;
					const double t = l2 > 0 ? std::clamp(((m[0] - sg[0][0]) * dx + (m[2] - sg[0][2]) * dz) / l2, 0.0, 1.0) : 0.0;
					if (std::hypot(sg[0][0] + t * dx - m[0], sg[0][2] + t * dz - m[2]) <= 0.05 && std::fabs(sg[0][1] + t * (sg[1][1] - sg[0][1]) - m[1]) <= 1.0)
					{
						keep = true;
						break;
					}
				}
			}
		if (keep || (isTop[f] && prm_.keepLooseTops))
			seededRoot[root((int)f)] = 1;
		if (keep || rimKeep || (isTop[f] && prm_.keepLooseTops))
			keepRoot[root((int)f)] = 1;
	}
	for (const auto& [a, b] : attached)
	{
		const int ra = root(a), rb = root(b);
		keepRoot[ra] |= keepRoot[rb];
		seededRoot[ra] |= seededRoot[rb];
	}
	for (const auto& [a, b] : attached)	// a top hung on refined ground that stays keeps with it (only unseeded ground is cut off)
		if (isTop[b])
		{
			keepRoot[root(b)] |= keepRoot[root(a)];
			seededRoot[root(b)] |= seededRoot[root(a)];
		}
	std::vector<uint8_t> seenRoot(poly.size(), 0);
	std::vector<Params::Poly> pruned;	// debug (onStage "pruned")
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		const int r = root((int)f);
		if (!seenRoot[r])
		{
			seenRoot[r] = 1;
			++st.components;
			st.droppedComponents += !keepRoot[r];
		}
		if (!keepRoot[r])
		{
			dead[f] = 1;
			if (prm_.onStage)
			{
				Params::Poly q;
				for (const int v : poly[f])
					q.push_back(P_[v]);
				pruned.push_back(std::move(q));
			}
			if (isTop[f])
			{
				double a2 = 0;
				for (size_t k = 0; k < poly[f].size(); ++k)
					a2 += cross2(P_[poly[f][0]], P_[poly[f][k]], P_[poly[f][(k + 1) % poly[f].size()]]);
				++st.topDroppedFaces;
				st.topDroppedArea += a2 / 2;
				st.topDropped[topLabels_[polyLabel[f]]] += a2 / 2;
			} else {
				++st.droppedFaces;
			}
		}
	}
	if (prm_.onStage)
		prm_.onStage("pruned", pruned);
	const auto t2 = std::chrono::steady_clock::now();

	// materialRule: a building's top keeps every corner of its outline but the collinear ones (the original's one simplifier takes a building shape's
	// loop that way). A vertex goes from a top face when it belongs to that face alone, both its edges are walls (no face across, no seam, no rim link)
	// and it lies within buildingTol of the chord of its neighbours. Feature and foliage tops stay as they are (kenshi-k16.7.246).
	if (prm_.materialRule)
	{
		std::unordered_map<int, int> users;
		std::set<std::pair<int, int>> dirEdges;
		for (size_t f = 0; f < poly.size(); ++f)
			if (!dead[f])
				for (size_t k = 0; k < poly[f].size(); ++k)
				{
					++users[poly[f][k]];
					dirEdges.insert({ poly[f][k], poly[f][(k + 1) % poly[f].size()] });
				}
		std::unordered_set<int> linkEnds;
		for (const Link& l : links)
			linkEnds.insert({ l.a0, l.a1, l.b0, l.b1 });
		for (size_t f = 0; f < poly.size(); ++f)
		{
			if (dead[f] || !isTop[f] || materialOfLabel(topLabels_[polyLabel[f]]) != Material::Building || poly[f].size() < 4)
				continue;
			const Cutter& src = *topCutter_[polyLabel[f]];
			const auto wall = [&](int a, int b)
			{
				if (dirEdges.count({ b, a }) || (rim_[a] & rim_[b]))
					return false;
				const P3& u = P_[a], & w = P_[b];
				const P3 mid = { (u[0] + w[0]) / 2, (u[1] + w[1]) / 2, (u[2] + w[2]) / 2 };
				for (const auto& sg : src.seam)
				{
					const double dx = sg[1][0] - sg[0][0], dz = sg[1][2] - sg[0][2], l2 = dx * dx + dz * dz;
					const double t = l2 > 0 ? std::clamp(((mid[0] - sg[0][0]) * dx + (mid[2] - sg[0][2]) * dz) / l2, 0.0, 1.0) : 0.0;
					if (std::hypot(sg[0][0] + t * dx - mid[0], sg[0][2] + t * dz - mid[2]) <= 0.25 && std::fabs(sg[0][1] + t * (sg[1][1] - sg[0][1]) - mid[1]) <= 1.0)
						return false;
				}
				return true;
			};
			std::vector<int> ring = poly[f];
			for (size_t k = 0; k < ring.size() && ring.size() > 3;)
			{
				const int prev = ring[(k + ring.size() - 1) % ring.size()], v = ring[k], next = ring[(k + 1) % ring.size()];
				bool drop = false;
				if (users[v] == 1 && !linkEnds.count(v) && !rim_[v] && wall(prev, v) && wall(v, next))
				{
					const P3& A = P_[prev], & B = P_[next], & V = P_[v];
					const double dx = B[0] - A[0], dy = B[1] - A[1], dz = B[2] - A[2], l2 = dx * dx + dy * dy + dz * dz;
					const double t = l2 > 0 ? std::clamp(((V[0] - A[0]) * dx + (V[1] - A[1]) * dy + (V[2] - A[2]) * dz) / l2, 0.0, 1.0) : 0.0;
					drop = std::sqrt((A[0] + t * dx - V[0]) * (A[0] + t * dx - V[0]) + (A[1] + t * dy - V[1]) * (A[1] + t * dy - V[1])
						+ (A[2] + t * dz - V[2]) * (A[2] + t * dz - V[2])) <= prm_.topCollinearTol && l2 > 1e-6;
				}
				if (drop)
				{
					dirEdges.erase({ prev, v });
					dirEdges.erase({ v, next });
					dirEdges.insert({ prev, next });
					--users[v];
					ring.erase(ring.begin() + k);
					++st.topCollinearDropped;
				} else {
					++k;
				}
			}
			poly[f] = std::move(ring);
		}
	}

	native::Mesh mesh;
	std::vector<int> remap(P_.size(), -1), meshFace(poly.size(), -1);
	std::unordered_map<uint64_t, int> edgeAt;
	for (size_t f = 0; f < poly.size(); ++f)
	{
		if (dead[f])
			continue;
		native::Face face;
		face.top = isTop[f];
		face.startEdge = (uint32_t)mesh.edges.size();
		face.numEdges = (uint16_t)poly[f].size();
		for (size_t k = 0; k < poly[f].size(); ++k)
		{
			const int a = poly[f][k], b = poly[f][(k + 1) % poly[f].size()];
			for (const int x : { a, b })
				if (remap[x] < 0)
				{
					remap[x] = (int)mesh.vertices.size();
					mesh.vertices.push_back(P_[x]);
				}
			native::Edge e;
			e.a = (uint32_t)remap[a];
			e.b = (uint32_t)remap[b];
			e.linked = (rim_[a] & rim_[b]) != 0;
			// a zone side's seam to the interior (its mask boundary, the doorways among it): the world side of the streaming link nativeTiles pairs with the interior's
			if (!e.linked && isTop[f] && !topCutter_[polyLabel[f]]->seam.empty())
			{
				const P3& u = P_[a], & w = P_[b];
				const P3 mid = { (u[0] + w[0]) / 2, (u[1] + w[1]) / 2, (u[2] + w[2]) / 2 };
				for (const auto& sg : topCutter_[polyLabel[f]]->seam)
				{
					const double dx = sg[1][0] - sg[0][0], dz = sg[1][2] - sg[0][2], l2 = dx * dx + dz * dz;
					const double t = l2 > 0 ? std::clamp(((mid[0] - sg[0][0]) * dx + (mid[2] - sg[0][2]) * dz) / l2, 0.0, 1.0) : 0.0;
					if (std::hypot(sg[0][0] + t * dx - mid[0], sg[0][2] + t * dz - mid[2]) <= 0.05 && std::fabs(sg[0][1] + t * (sg[1][1] - sg[0][1]) - mid[1]) <= 1.0)
					{
						e.linked = true;
						break;
					}
				}
			}
			edgeAt[key(a, b)] = (int)mesh.edges.size();
			mesh.edges.push_back(e);
		}
		mesh.faces.push_back(face);
		st.faceSeeded.push_back(seededRoot[root((int)f)]);
		meshFace[f] = (int)mesh.faces.size() - 1;
		if (isTop[f])
		{
			st.topFaceIndex.push_back((uint32_t)mesh.faces.size() - 1);
			++st.topFaces;
			for (size_t k = 0; k < poly[f].size(); ++k)
			{
				const double a2 = cross2(P_[poly[f][0]], P_[poly[f][k]], P_[poly[f][(k + 1) % poly[f].size()]]) / 2;
				st.topArea += a2;
				st.topKept[topLabels_[polyLabel[f]]] += a2;
			}
		}
	}
	// opposite edges: the reverse key, in the same map
	std::vector<int> faceOf(mesh.edges.size());
	for (size_t f = 0; f < mesh.faces.size(); ++f)
		for (uint32_t k = mesh.faces[f].startEdge; k < mesh.faces[f].startEdge + mesh.faces[f].numEdges; ++k)
			faceOf[k] = (int)f;
	for (const auto& [k, e] : edgeAt)
	{
		const auto o = edgeAt.find(key((int)(k & 0xffffffffu), (int)(k >> 32)));
		if (o != edgeAt.end())
		{
			mesh.edges[e].oppositeEdge = o->second;
			mesh.edges[e].oppositeFace = faceOf[o->second];
			mesh.edges[e].linked = false;
		}
	}
	for (const Link& l : links)
	{
		const auto a = edgeAt.find(key(l.a0, l.a1)), b = edgeAt.find(key(l.b0, l.b1));
		if (a == edgeAt.end() || b == edgeAt.end() || mesh.edges[a->second].oppositeEdge >= 0 || mesh.edges[b->second].oppositeEdge >= 0)
			continue;
		mesh.edges[a->second].oppositeEdge = b->second;
		mesh.edges[a->second].oppositeFace = faceOf[b->second];
		mesh.edges[b->second].oppositeEdge = a->second;
		mesh.edges[b->second].oppositeFace = faceOf[a->second];
		mesh.edges[a->second].linked = mesh.edges[b->second].linked = false;
	}
	for (const auto& [fa, fb] : touching)
		if (meshFace[fa] >= 0 && meshFace[fb] >= 0)
			st.topTouching.push_back({ (uint32_t)meshFace[fa], (uint32_t)meshFace[fb] });
	st.faces = mesh.faces.size();
	st.msMerge = std::chrono::duration<double, std::milli>(t1 - t0).count();
	st.msPrune = std::chrono::duration<double, std::milli>(t2 - t1).count();
	return mesh;
}

} // namespace

native::Mesh generate(const Grid& grid, const std::vector<std::array<double, 2>>& seeds, const std::vector<Cutter>& cutters, const Params& params,
	Stats* stats)
{
	Stats local;
	Stats& st = stats ? *stats : local;
	st = {};
	Gen gen(grid, params);
	// The order (kenshi-k16.7.297, review kenshi-k16.7.289 item B as written): the terrain grid; the tops (step 1) and their pieces, cut against the
	// terrain; the pieces and the shapes cut into the terrain, so the ground's border under a top is the top's own outline and the two meet on shared
	// vertices by construction; the trim; then the simplifier once, on the joined mesh, with the seam's vertices fixed. A runtime rebake of a zone
	// runs the same code.
	const auto t0 = std::chrono::steady_clock::now();
	// Params::contour: the contour polygons for the grid triangles, and no simplifier on the ground (user 2026-12-14: "no ground simplify")
	const bool onTerrain = gen.contour();
	if (onTerrain)
		gen.buildContour(st);
	else
		gen.build(st);
	if (params.onStage)
	{
		params.onStage("grid", gen.gridAll_);
		params.onStage("slope", gen.slopeDropped_);
	}
	const auto t1 = std::chrono::steady_clock::now();
	gen.prepareCutters(cutters);
	gen.topFaces(cutters, params, st);
	gen.topPieces(params, st);
	const auto t3 = std::chrono::steady_clock::now();
	gen.cut(cutters, st);
	gen.snapshot("cut");
	const auto t4 = std::chrono::steady_clock::now();
	gen.trim(st);
	gen.snapshot("trim");
	const auto t5 = std::chrono::steady_clock::now();
	gen.tops(params, st);
	gen.fixSeams(cutters);
	if (onTerrain && params.contourFlatten > 0)
		gen.delaunayGround(st);
	gen.snapshot("tops");
	const auto t6 = std::chrono::steady_clock::now();
	if (!onTerrain)
		gen.simplify(st);
	else if (params.contourFlatten > 0)
		gen.simplifyContour(st);
	gen.simplifyTops(st);
	gen.snapshot("simplify");
	if (params.trimAfterSimplify && !onTerrain)
	{
		const std::size_t tips = st.trimmedTips;
		const double area = st.trimmedArea;
		gen.trim(st);
		st.postTrimmedTips = st.trimmedTips - tips;
		st.postTrimmedArea = st.trimmedArea - area;
		gen.snapshot("retrim");
	}
	st.msSimplify = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t6).count();
	st.msGrid = std::chrono::duration<double, std::milli>(t1 - t0).count();
	st.msCut = std::chrono::duration<double, std::milli>(t4 - t3).count();
	st.msTrim = std::chrono::duration<double, std::milli>(t5 - t4).count();
	return gen.finish(seeds, st);
}

namespace
{

// Inserts into `m`'s boundary edges on the line the vertices `pts` (xz) that fall inside them. Returns the count.
std::size_t insertOnLine(native::Mesh& m, int axis, double edge, const std::vector<std::array<double, 3>>& pts)
{
	const int other = axis == 0 ? 2 : 0;
	std::vector<std::vector<std::uint32_t>> split(m.edges.size());	// per edge: new vertex ids, sorted along it
	std::size_t n = 0;
	std::map<std::array<long long, 3>, std::uint32_t> made;	// a vertex inserted once serves every edge that meets it
	for (std::uint32_t f = 0; f < m.faces.size(); ++f)
		for (std::uint32_t e = m.faces[f].startEdge; e < m.faces[f].startEdge + m.faces[f].numEdges; ++e)
		{
			const native::Edge& ed = m.edges[e];
			if (ed.oppositeEdge >= 0)
				continue;
			const std::array<double, 3> u = m.vertices[ed.a], w = m.vertices[ed.b];	// copies: the insert below grows m.vertices (references dangled, kenshi-k16.7.212)
			if (std::fabs(u[axis] - edge) > 1e-6 || std::fabs(w[axis] - edge) > 1e-6 || std::fabs(w[other] - u[other]) < 1e-3)
				continue;
			std::vector<std::pair<double, std::uint32_t>> at;
			for (const auto& p : pts)
			{
				const double t = (p[other] - u[other]) / (w[other] - u[other]);
				if (t * std::fabs(w[other] - u[other]) < 1e-3 || (1 - t) * std::fabs(w[other] - u[other]) < 1e-3 || t >= 1)
					continue;
				if (std::fabs(u[1] + t * (w[1] - u[1]) - p[1]) > 5.0)	// another surface over or under the edge (the matcher's step)
					continue;
				const std::array<long long, 3> key = { std::llround(p[0] * 1000), std::llround((u[1] + t * (w[1] - u[1])) * 100), std::llround(p[2] * 1000) };
				auto it = made.find(key);
				if (it == made.end())
				{
					std::array<double, 3> v = p;
					v[1] = u[1] + t * (w[1] - u[1]);
					m.vertices.push_back(v);
					it = made.emplace(key, (std::uint32_t)m.vertices.size() - 1).first;
					++n;
				}
				at.push_back({ t, it->second });
			}
			std::sort(at.begin(), at.end());
			// a point two of the neighbour's faces hold comes twice: once into the edge (a second copy was an edge of no length, kenshi-k16.7.297)
			for (const auto& [t, v] : at)
				if (split[e].empty() || split[e].back() != v)
					split[e].push_back(v);
		}
	if (n == 0)
		return 0;
	native::Mesh out = m;
	out.faces.clear();
	out.edges.clear();
	std::vector<std::uint32_t> first(m.edges.size());	// the old edge's first new edge (its opposite keeps the index of the part that faces it)
	for (const native::Face& src : m.faces)
	{
		native::Face face = src;
		face.startEdge = (std::uint32_t)out.edges.size();
		for (std::uint32_t e = src.startEdge; e < src.startEdge + src.numEdges; ++e)
		{
			first[e] = (std::uint32_t)out.edges.size();
			native::Edge ed = m.edges[e];
			std::uint32_t from = ed.a;
			for (const std::uint32_t v : split[e])
			{
				native::Edge part = ed;
				part.a = from;
				part.b = v;
				out.edges.push_back(part);
				from = v;
			}
			ed.a = from;
			out.edges.push_back(ed);
		}
		face.numEdges = (std::uint16_t)(out.edges.size() - face.startEdge);
		out.faces.push_back(face);
	}
	// opposite edges: an edge that was split had none; the others point at the first of the (unsplit) new edge
	for (std::size_t e = 0; e < m.edges.size(); ++e)
		if (m.edges[e].oppositeEdge >= 0)
			out.edges[first[e]].oppositeEdge = (std::int32_t)first[(std::size_t)m.edges[e].oppositeEdge];
	m = std::move(out);
	return n;
}

} // namespace

std::size_t stitchRims(native::Mesh& a, native::Mesh& b, int axis, double edge)
{
	const auto onLine = [&](const native::Mesh& m)
	{
		std::vector<std::array<double, 3>> v;
		for (const native::Edge& e : m.edges)
			if (e.oppositeEdge < 0)
				for (const std::uint32_t x : { e.a, e.b })
					if (std::fabs(m.vertices[x][axis] - edge) < 1e-6)
						v.push_back(m.vertices[x]);
		return v;
	};
	const std::vector<std::array<double, 3>> va = onLine(a), vb = onLine(b);
	return insertOnLine(a, axis, edge, vb) + insertOnLine(b, axis, edge, va);
}

CullStats cullUnseeded(native::Mesh& world, std::vector<std::uint8_t>& seeded, const CullWindow& own, const CullFetch& fetch, int maxWindows)
{
	CullStats stats;
	// A window as the flood sees it: its faces' components (opposite edges and touching pairs), which hold a seed, and the boundary edges on each
	// side of its box as stretches of that side's line.
	struct Rim
	{
		double lo, hi, yLo, yHi;	// along the side's line, with the heights at the two ends
		std::uint32_t root;
	};
	struct Win
	{
		int state = 1;	// CullFetch's answer
		std::vector<std::uint32_t> root;
		std::vector<std::uint8_t> rootSeeded;
		std::array<std::vector<Rim>, 4> rims;	// sides: 0 x1, 1 x0, 2 z1, 3 z0
	};
	const auto prepare = [](const CullWindow& w, Win& out)
	{
		const native::Mesh& m = *w.mesh;
		out.root.resize(m.faces.size());
		for (std::size_t f = 0; f < m.faces.size(); ++f)
			out.root[f] = (std::uint32_t)f;
		const std::function<std::uint32_t(std::uint32_t)> find = [&](std::uint32_t x) { while (out.root[x] != x) x = out.root[x] = out.root[out.root[x]]; return x; };
		if (w.touching != nullptr)
			for (const auto& pair : *w.touching)
				if (pair[0] < m.faces.size() && pair[1] < m.faces.size())
					out.root[find(pair[0])] = find(pair[1]);
		for (std::size_t f = 0; f < m.faces.size(); ++f)
			for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges; ++k)
				if (m.edges[k].oppositeEdge >= 0 && m.edges[k].oppositeFace >= 0)
					out.root[find((std::uint32_t)f)] = find((std::uint32_t)m.edges[k].oppositeFace);
		out.rootSeeded.assign(m.faces.size(), 0);
		const double side[4] = { w.x1, w.x0, w.z1, w.z0 };
		for (std::size_t f = 0; f < m.faces.size(); ++f)
		{
			out.root[f] = find((std::uint32_t)f);
			out.rootSeeded[out.root[f]] |= f < w.seeded->size() && (*w.seeded)[f] != 0;
			for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges; ++k)
			{
				const native::Edge& e = m.edges[k];
				if (e.oppositeEdge >= 0)
					continue;
				const auto& a = m.vertices[e.a];
				const auto& b = m.vertices[e.b];
				for (int s = 0; s < 4; ++s)
				{
					const int axis = s < 2 ? 0 : 2, along = 2 - axis;
					if (std::fabs(a[axis] - side[s]) > 1e-3 || std::fabs(b[axis] - side[s]) > 1e-3 || std::fabs(a[along] - b[along]) < 1e-6)
						continue;
					const bool forward = a[along] < b[along];
					out.rims[s].push_back({ forward ? a[along] : b[along], forward ? b[along] : a[along], forward ? a[1] : b[1], forward ? b[1] : a[1], 0 });
					out.rims[s].back().root = (std::uint32_t)f;	// the face for now: roots are final after this loop
				}
			}
		}
		for (auto& list : out.rims)
			for (Rim& r : list)
				r.root = out.root[r.root];
	};
	std::map<std::pair<int, int>, Win> wins;
	prepare(own, wins[{ 0, 0 }]);
	const auto window = [&](int dx, int dz) -> Win&
	{
		const auto found = wins.find({ dx, dz });
		if (found != wins.end())
			return found->second;
		Win& made = wins[{ dx, dz }];
		if ((int)wins.size() - 1 > maxWindows)
		{
			made.state = 2;	// past the cap: undecided
			return made;
		}
		CullWindow w;
		made.state = fetch(dx, dz, w);
		if (made.state == 1)
		{
			prepare(w, made);
			++stats.windows;
		}
		return made;
	};
	// verdict per (window, component): 1 reaches seeded ground, 2 does not
	std::map<std::array<int, 3>, int> verdict;
	const Win& mine = wins[{ 0, 0 }];
	static constexpr int kDx[4] = { 1, -1, 0, 0 }, kDz[4] = { 0, 0, 1, -1 }, kMirror[4] = { 1, 0, 3, 2 };
	for (std::size_t f = 0; f < world.faces.size(); ++f)
	{
		const std::array<int, 3> start = { 0, 0, (int)mine.root[f] };
		if (mine.rootSeeded[mine.root[f]] || verdict.count(start) != 0)
			continue;
		std::vector<std::array<int, 3>> queue{ start };
		std::set<std::array<int, 3>> seen{ start };
		bool alive = false, undecided = false;
		for (std::size_t at = 0; at < queue.size() && !alive; ++at)
		{
			const std::array<int, 3> node = queue[at];
			// the stretches of this component on each side, against the neighbour's on the mirrored side: an overlap within the matcher's step joins them
			for (int s = 0; s < 4 && !alive; ++s)
			{
				const std::vector<Rim>& here = wins[{ node[0], node[1] }].rims[s];
				bool any = false;
				for (const Rim& r : here)
					any = any || (int)r.root == node[2];
				if (!any)
					continue;
				const Win& next = window(node[0] + kDx[s], node[1] + kDz[s]);
				if (next.state == 0)
					continue;
				if (next.state == 2)
				{
					undecided = true;
					continue;
				}
				for (const Rim& r : wins[{ node[0], node[1] }].rims[s])
				{
					if ((int)r.root != node[2])
						continue;
					for (const Rim& o : next.rims[kMirror[s]])
					{
						const double lo = std::max(r.lo, o.lo), hi = std::min(r.hi, o.hi);
						if (hi - lo < 1e-3)
							continue;
						const double mid = (lo + hi) / 2;
						const double yr = r.yLo + (r.yHi - r.yLo) * (mid - r.lo) / (r.hi - r.lo), yo = o.yLo + (o.yHi - o.yLo) * (mid - o.lo) / (o.hi - o.lo);
						if (std::fabs(yr - yo) > 5.0)
							continue;
						if (next.rootSeeded[o.root])
						{
							alive = true;
							break;
						}
						const std::array<int, 3> to = { node[0] + kDx[s], node[1] + kDz[s], (int)o.root };
						if (seen.insert(to).second)
							queue.push_back(to);
					}
					if (alive)
						break;
				}
			}
		}
		if (!alive && undecided)
		{
			alive = true;
			++stats.capped;
		}
		for (const std::array<int, 3>& node : seen)
			verdict[node] = alive ? 1 : 2;
	}
	std::vector<uint8_t> dead(world.faces.size(), 0);
	seeded.resize(world.faces.size(), 0);
	for (std::size_t f = 0; f < world.faces.size(); ++f)
	{
		if (mine.rootSeeded[mine.root[f]])
			continue;
		double twice = 0;
		for (std::uint32_t k = world.faces[f].startEdge; k < world.faces[f].startEdge + world.faces[f].numEdges; ++k)
			twice += world.vertices[world.edges[k].a][0] * world.vertices[world.edges[k].b][2] - world.vertices[world.edges[k].b][0] * world.vertices[world.edges[k].a][2];
		if (verdict[{ 0, 0, (int)mine.root[f] }] == 1)
		{
			seeded[f] = 1;	// reaches seeded ground through a neighbour
			stats.keptArea += std::fabs(twice) / 2;
			continue;
		}
		dead[f] = 1;
		++stats.faces;
		(world.faces[f].top ? stats.topArea : stats.groundArea) += std::fabs(twice) / 2;
	}
	if (stats.faces == 0)
		return stats;
	native::Mesh out = world;
	out.faces.clear();
	out.edges.clear();
	std::vector<std::int32_t> newEdge(world.edges.size(), -1), newFace(world.faces.size(), -1);
	std::vector<std::uint8_t> keptSeeded;
	for (std::size_t f = 0; f < world.faces.size(); ++f)
	{
		if (dead[f])
			continue;
		native::Face face = world.faces[f];
		face.startEdge = (std::uint32_t)out.edges.size();
		newFace[f] = (std::int32_t)out.faces.size();
		for (std::uint32_t k = world.faces[f].startEdge; k < world.faces[f].startEdge + world.faces[f].numEdges; ++k)
		{
			newEdge[k] = (std::int32_t)out.edges.size();
			out.edges.push_back(world.edges[k]);
		}
		out.faces.push_back(face);
		keptSeeded.push_back(seeded[f]);
	}
	for (native::Edge& e : out.edges)
		if (e.oppositeEdge >= 0)
		{
			const std::int32_t to = newEdge[(std::size_t)e.oppositeEdge];
			e.oppositeFace = to >= 0 ? newFace[(std::size_t)e.oppositeFace] : -1;
			e.oppositeEdge = to;
		}
	world = std::move(out);
	seeded = std::move(keptSeeded);
	return stats;
}

WeldStats weldMesh(native::Mesh& m, double grid, double climb, double step)
{
	WeldStats stats;
	const std::size_t nv = m.vertices.size();
	// (i) No cluster weld (removed, kenshi-k16.7.291): the generator makes its seams on shared vertices (the insertion, conform) and the door cut keeps
	// the corners it does not make, so nothing is left to pull together; a vertex is never moved here. Vertices at one position are one.
	std::vector<std::uint32_t> rep(nv);
	for (std::size_t i = 0; i < nv; ++i)
		rep[i] = (std::uint32_t)i;
	std::vector<uint8_t> used(nv, 0);
	for (const native::Edge& e : m.edges)
		used[e.a] = used[e.b] = 1;
	{
		std::map<std::array<double, 3>, std::uint32_t> at;
		for (std::size_t i = 0; i < nv; ++i)
			if (used[i] && rep[i] == i)
			{
				const auto [it, fresh] = at.try_emplace({ m.vertices[i][0], m.vertices[i][1], m.vertices[i][2] }, (std::uint32_t)i);
				if (!fresh)
					rep[i] = it->second;
			}
		for (std::size_t i = 0; i < nv; ++i)
			rep[i] = rep[rep[i]];
	}
	for (std::size_t i = 0; i < nv; ++i)
	{
		stats.welded += used[i] && rep[i] != i;
		stats.moved += used[i] && rep[i] != i && m.vertices[rep[i]] != m.vertices[i];
	}
	// the faces as loops of entries: the old edge each came from, -1 for a part made by a split
	struct Entry
	{
		std::uint32_t a, b;
		std::int32_t old;
		bool linked;
		std::uint8_t flags;
	};
	std::vector<std::vector<Entry>> loops(m.faces.size());
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges; ++k)
		{
			const native::Edge& e = m.edges[k];
			if (rep[e.a] != rep[e.b])
				loops[f].push_back({ rep[e.a], rep[e.b], (std::int32_t)k, e.linked, e.flags });
		}
	// (ii) vertices on boundary edges
	struct Ref
	{
		std::uint32_t face, at;
	};
	std::unordered_map<uint64_t, std::vector<Ref>> byCell;
	constexpr double cell = 4;
	const auto isBoundary = [&](const Entry& en) { return !en.linked && (en.old < 0 || m.edges[en.old].oppositeEdge < 0); };
	for (std::uint32_t f = 0; f < loops.size(); ++f)
		for (std::uint32_t k = 0; k < loops[f].size(); ++k)
		{
			const Entry& en = loops[f][k];
			if (!isBoundary(en))
				continue;
			const auto& p = m.vertices[en.a];
			const auto& q = m.vertices[en.b];
			for (int64_t cx = (int64_t)std::floor((std::min(p[0], q[0]) - 2 * grid) / cell); cx <= (int64_t)std::floor((std::max(p[0], q[0]) + 2 * grid) / cell); ++cx)
				for (int64_t cz = (int64_t)std::floor((std::min(p[2], q[2]) - 2 * grid) / cell); cz <= (int64_t)std::floor((std::max(p[2], q[2]) + 2 * grid) / cell); ++cz)
					byCell[cellKeyOf(cx, cz)].push_back({ f, k });
		}
	std::vector<std::vector<std::pair<double, std::uint32_t>>> cuts(0);
	std::unordered_map<uint64_t, std::vector<std::pair<double, std::uint32_t>>> cutsOf; // (face, entry) -> (t, vertex)
	std::vector<uint8_t> done(nv, 0);
	std::unordered_set<uint64_t> insertedIn;	// (face, vertex)
	for (std::size_t i = 0; i < nv; ++i)
	{
		if (rep[i] != i || done[i] || !used[i])
			continue;
		const auto& v = m.vertices[i];
		const auto it = byCell.find(cellKeyOf((int64_t)std::floor(v[0] / cell), (int64_t)std::floor(v[2] / cell)));
		if (it == byCell.end())
			continue;
		for (const Ref& r : it->second)
		{
			const Entry& en = loops[r.face][r.at];
			if (en.a == i || en.b == i)
				continue;
			const auto& p = m.vertices[en.a];
			const auto& q = m.vertices[en.b];
			const double dx = q[0] - p[0], dz = q[2] - p[2], l2 = dx * dx + dz * dz;
			if (l2 < 1e-12)
				continue;
			const double t = ((v[0] - p[0]) * dx + (v[2] - p[2]) * dz) / l2;
			if (t <= 0 || t >= 1)
				continue;
			const double d = std::hypot(p[0] + t * dx - v[0], p[2] + t * dz - v[2]);
			if (d > grid || std::hypot(v[0] - p[0], v[2] - p[2]) <= grid || std::hypot(v[0] - q[0], v[2] - q[2]) <= grid
				|| std::fabs(p[1] + t * (q[1] - p[1]) - v[1]) > climb)
				continue;
			bool own = false;
			for (const Entry& other : loops[r.face])
				own = own || other.a == i;
			if (own)
				continue;
			// once per face (two edges of one strip: a pinch). A vertex inside the face is still a cut (refusing those left the bridge open edge
			// pairs for 26 fewer Deadlands corners over 0.01 u)
			if (!insertedIn.insert(((uint64_t)r.face << 32) | (std::uint32_t)i).second)
				continue;
			cutsOf[((uint64_t)r.face << 32) | r.at].push_back({ t, (std::uint32_t)i });
		}
	}
	for (auto& [k, list] : cutsOf)
	{
		std::sort(list.begin(), list.end());
		list.erase(std::unique(list.begin(), list.end(), [](const auto& x, const auto& y) { return x.second == y.second; }), list.end());
		stats.split += list.size();
	}
	// the new faces, and the old edge -> new edge map for the opposites that stay
	native::Mesh out = m;
	out.faces.clear();
	out.edges.clear();
	std::vector<std::int32_t> newOf(m.edges.size(), -1);
	std::vector<std::int32_t> faceIndex(m.faces.size(), -1);
	for (std::uint32_t f = 0; f < loops.size(); ++f)
	{
		std::vector<Entry> list;
		for (std::uint32_t k = 0; k < loops[f].size(); ++k)
		{
			const Entry& en = loops[f][k];
			const auto it = cutsOf.find(((uint64_t)f << 32) | k);
			if (it == cutsOf.end())
			{
				list.push_back(en);
				continue;
			}
			std::uint32_t from = en.a;
			for (const auto& [t, v] : it->second)
			{
				list.push_back({ from, v, -1, false, en.flags });
				from = v;
			}
			list.push_back({ from, en.b, -1, false, en.flags });
		}
		// a cut that makes the face cross itself (a vertex beside a thin lobe): the face keeps its uncut edges
		if (list.size() != loops[f].size())
		{
			const auto crosses = [&](const std::vector<Entry>& ring)
			{
				const auto orient = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c)
				{
					return (m.vertices[b][0] - m.vertices[a][0]) * (m.vertices[c][2] - m.vertices[a][2]) - (m.vertices[b][2] - m.vertices[a][2]) * (m.vertices[c][0] - m.vertices[a][0]);
				};
				const std::size_t n = ring.size();
				for (std::size_t i = 0; i < n; ++i)
					for (std::size_t j = i + 2; j < n; ++j)
					{
						if (i == 0 && j == n - 1)
							continue;
						const double o1 = orient(ring[i].a, ring[i].b, ring[j].a), o2 = orient(ring[i].a, ring[i].b, ring[j].b);
						const double o3 = orient(ring[j].a, ring[j].b, ring[i].a), o4 = orient(ring[j].a, ring[j].b, ring[i].b);
						if (((o1 > 1e-6 && o2 < -1e-6) || (o1 < -1e-6 && o2 > 1e-6)) && ((o3 > 1e-6 && o4 < -1e-6) || (o3 < -1e-6 && o4 > 1e-6)))
							return true;
					}
				return false;
			};
			if (crosses(list) && !crosses(loops[f]))
			{
				list = loops[f];
				++stats.cutRefused;
			}
		}
		if (list.size() < 3)
			continue;
		native::Face face = m.faces[f];
		face.startEdge = (std::uint32_t)out.edges.size();
		face.numEdges = (std::uint16_t)list.size();
		faceIndex[f] = (std::int32_t)out.faces.size();
		for (const Entry& en : list)
		{
			native::Edge e;
			e.a = en.a;
			e.b = en.b;
			e.linked = en.linked;
			e.flags = en.flags;
			if (en.old >= 0)
			{
				newOf[en.old] = (std::int32_t)out.edges.size();
				e.oppositeEdge = m.edges[en.old].oppositeEdge;
				e.oppositeFace = m.edges[en.old].oppositeFace;
			}
			out.edges.push_back(e);
		}
		out.faces.push_back(face);
	}
	for (native::Edge& e : out.edges)
	{
		if (e.oppositeEdge < 0)
			continue;
		const std::int32_t to = newOf[(std::size_t)e.oppositeEdge];
		const std::int32_t toFace = e.oppositeFace >= 0 ? faceIndex[(std::size_t)e.oppositeFace] : -1;
		e.oppositeEdge = to;
		e.oppositeFace = to >= 0 ? toFace : -1;
	}
	// pair the boundary edges that now run over the same two vertices, opposite ways
	std::unordered_map<uint64_t, std::int32_t> at;
	std::vector<std::int32_t> faceOfNew(out.edges.size());
	for (std::size_t f = 0; f < out.faces.size(); ++f)
		for (std::uint32_t k = out.faces[f].startEdge; k < out.faces[f].startEdge + out.faces[f].numEdges; ++k)
			faceOfNew[k] = (std::int32_t)f;
	for (std::size_t k = 0; k < out.edges.size(); ++k)
	{
		native::Edge& e = out.edges[k];
		if (e.oppositeEdge >= 0 || e.linked)
			continue;
		const auto o = at.find(((uint64_t)e.b << 32) | e.a);
		if (o != at.end() && out.edges[(std::size_t)o->second].oppositeEdge < 0)
		{
			native::Edge& other = out.edges[(std::size_t)o->second];
			e.oppositeEdge = o->second;
			e.oppositeFace = faceOfNew[(std::size_t)o->second];
			other.oppositeEdge = (std::int32_t)k;
			other.oppositeFace = faceOfNew[k];
			++stats.paired;
		} else {
			at[((uint64_t)e.a << 32) | e.b] = (std::int32_t)k;
		}
	}
	// and those whose ends are apart by no more than the merge reach (a corner the shape check gave back, or two vertices the reach kept apart): a
	// declared pair, no vertex moved (nativeTiles' weldedVertices joins the ends within its own 0.25 u)
	{
		std::unordered_map<uint64_t, std::vector<std::int32_t>> byMid;
		const auto midCell = [&](const native::Edge& e)
		{
			const auto& p = out.vertices[e.a];
			const auto& q = out.vertices[e.b];
			return std::pair<std::int64_t, std::int64_t>{ (std::int64_t)std::floor((p[0] + q[0]) / 2 / 4), (std::int64_t)std::floor((p[2] + q[2]) / 2 / 4) };
		};
		for (std::size_t k = 0; k < out.edges.size(); ++k)
			if (out.edges[k].oppositeEdge < 0 && !out.edges[k].linked)
			{
				const auto [cx, cz] = midCell(out.edges[k]);
				byMid[cellKeyOf(cx, cz)].push_back((std::int32_t)k);
			}
		const auto close = [&](std::uint32_t a, std::uint32_t b)
		{
			const auto& p = out.vertices[a];
			const auto& q = out.vertices[b];
			return std::hypot(p[0] - q[0], p[2] - q[2]) <= grid && std::fabs(p[1] - q[1]) <= climb;
		};
		// a ground edge and a top edge: their ends may differ by `step` in height (the ground at its own height beside a top at the top's)
		const auto meets = [&](std::uint32_t a, std::uint32_t b, bool across)
		{
			const auto& p = out.vertices[a];
			const auto& q = out.vertices[b];
			return std::hypot(p[0] - q[0], p[2] - q[2]) <= grid && std::fabs(p[1] - q[1]) <= (across ? std::max(climb, step) : climb);
		};
		for (std::size_t k = 0; k < out.edges.size(); ++k)
		{
			native::Edge& e = out.edges[k];
			if (e.oppositeEdge >= 0 || e.linked || close(e.a, e.b))
				continue;
			const auto [cx, cz] = midCell(e);
			std::int32_t best = -1;
			double bestD = 1e300;
			for (std::int64_t dx = -1; dx <= 1; ++dx)
				for (std::int64_t dz = -1; dz <= 1; ++dz)
				{
					const auto it = byMid.find(cellKeyOf(cx + dx, cz + dz));
					if (it == byMid.end())
						continue;
					for (const std::int32_t j : it->second)
					{
						const native::Edge& o = out.edges[(std::size_t)j];
						if ((std::size_t)j == k || o.oppositeEdge >= 0 || faceOfNew[(std::size_t)j] == faceOfNew[k])
							continue;
						const bool across = out.faces[(std::size_t)faceOfNew[(std::size_t)j]].top != out.faces[(std::size_t)faceOfNew[k]].top;
						if (!meets(e.a, o.b, across) || !meets(e.b, o.a, across))
							continue;
						const double d = std::hypot(out.vertices[e.a][0] - out.vertices[o.b][0], out.vertices[e.a][2] - out.vertices[o.b][2])
							+ std::hypot(out.vertices[e.b][0] - out.vertices[o.a][0], out.vertices[e.b][2] - out.vertices[o.a][2]);
						if (d < bestD)
						{
							bestD = d;
							best = j;
						}
					}
				}
			if (best < 0)
				continue;
			native::Edge& other = out.edges[(std::size_t)best];
			e.oppositeEdge = best;
			e.oppositeFace = faceOfNew[(std::size_t)best];
			other.oppositeEdge = (std::int32_t)k;
			other.oppositeFace = faceOfNew[k];
			++stats.declared;
		}
	}
	m = std::move(out);
	return stats;
}

std::vector<std::array<double, 3>> linkCorners(const native::Mesh& m, const TileLines& tiles)
{
	std::vector<std::array<double, 3>> out;
	const auto onLine = [&](const std::array<double, 3>& a, const std::array<double, 3>& b)
	{
		return tiles.size > 0 && ((a[0] == b[0] && std::remainder(a[0] - tiles.x0, tiles.size) == 0) || (a[2] == b[2] && std::remainder(a[2] - tiles.z0, tiles.size) == 0));
	};
	for (const native::Edge& e : m.edges)
		if (e.linked && e.oppositeFace < 0 && !onLine(m.vertices[e.a], m.vertices[e.b]))
		{
			out.push_back(m.vertices[e.a]);
			out.push_back(m.vertices[e.b]);
		}
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

std::vector<std::array<std::array<double, 3>, 2>> linkEdges(const native::Mesh& m, const TileLines& tiles)
{
	std::vector<std::array<std::array<double, 3>, 2>> out;
	for (const native::Edge& e : m.edges)
	{
		const std::array<double, 3>& a = m.vertices[e.a];
		const std::array<double, 3>& b = m.vertices[e.b];
		if (e.linked && e.oppositeFace < 0
			&& !(tiles.size > 0 && ((a[0] == b[0] && std::remainder(a[0] - tiles.x0, tiles.size) == 0) || (a[2] == b[2] && std::remainder(a[2] - tiles.z0, tiles.size) == 0))))
			out.push_back({ a, b });
	}
	return out;
}

LatticeStats latticeMesh(native::Mesh& m, double cell, double meet, double layer, const TileLines& tiles, double join, const LatticeLinks* links, const std::function<double(double, double)>& groundY,
	const std::vector<std::pair<std::int64_t, std::int64_t>>* prior)
{
	LatticeStats stats;
	// The seam's corners are decided once (kenshi-k16.7.422): a corner this mesh was made with on the very point the other mesh had one goes where the
	// other mesh's pass put that one, whatever lies nearer. The two then hold one corner set along the seam, and what the columns and the doorway snap
	// below still do there they do to corners the other mesh never had.
	if (links != nullptr && !links->moved.empty())
	{
		std::map<std::array<double, 3>, std::array<double, 3>> to;
		for (const auto& [from, at] : links->moved)
			to.try_emplace(from, at);
		// (a corner of this mesh's link edges within `join` of one the other mesh had is that corner too: the column rule's one point of the plan)
		std::vector<uint8_t> onLink(m.vertices.size(), 0);
		for (const native::Edge& e : m.edges)
			if (e.linked && e.oppositeFace < 0)
				onLink[e.a] = onLink[e.b] = 1;
		for (std::size_t i = 0; i < m.vertices.size(); ++i)
		{
			std::array<double, 3>& v = m.vertices[i];
			const std::array<double, 3>* at = nullptr;
			if (const auto it = to.find(v); it != to.end())
				at = &it->second;
			else if (onLink[i])
			{
				double nearest = join;
				for (const auto& [from, there] : links->moved)
					if (const double apart = std::hypot(from[0] - v[0], from[1] - v[1], from[2] - v[2]); apart <= nearest)
					{
						nearest = apart;
						at = &there;
					}
			}
			if (at != nullptr && (v[0] != (*at)[0] || v[2] != (*at)[2]))
			{
				v[0] = (*at)[0];
				v[2] = (*at)[2];
				++stats.seamTaken;
			}
		}
	}
	// the tile lines in lattice steps (the tile's side and corner are on the lattice)
	const std::int64_t tileSteps = tiles.size > 0 ? std::llround(tiles.size / cell) : 0;
	const std::int64_t tileAt[2] = { std::llround(tiles.x0 / cell), std::llround(tiles.z0 / cell) };
	const std::size_t nv = m.vertices.size();
	struct Q
	{
		std::int64_t x, z;
	};
	std::vector<Q> q(nv);
	std::vector<std::array<double, 2>> exact(nv);	// where the corner was, in lattice steps
	const auto faceArea = [&](const native::Face& f)
	{
		double twice = 0;
		for (std::uint32_t k = f.startEdge; k < f.startEdge + f.numEdges; ++k)
			twice += m.vertices[m.edges[k].a][0] * m.vertices[m.edges[k].b][2] - m.vertices[m.edges[k].b][0] * m.vertices[m.edges[k].a][2];
		return twice / 2;
	};
	std::vector<std::int64_t> sign(m.faces.size(), 0);
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		const double area = faceArea(m.faces[f]);
		sign[f] = area < 0 ? -1 : 1;
		stats.areaIn += std::fabs(area);
	}
	// Columns (kenshi-k16.7.306). Two faces the generator linked along an edge (opposites) each end that edge on a corner of their own; where the two
	// corners are within `join` of each other in xz they are one point of the plan, whatever their heights (the surfaces of two shapes that meet
	// stop a crack apart, and surfgen closes a crack that narrow only inside one surface). Left as two they round to two lattice points as often
	// as to one, and the two edges, a step apart at one end, lie over each other along their whole length. The later one takes the earlier one's
	// xz before the rounding.
	if (join > 0)
	{
		std::vector<std::uint32_t> column(nv);
		for (std::size_t i = 0; i < nv; ++i)
			column[i] = (std::uint32_t)i;
		const auto root = [&column](std::uint32_t v)
		{
			while (column[v] != v)
				v = column[v] = column[column[v]];
			return v;
		};
		for (const native::Edge& e : m.edges)
		{
			if (e.oppositeEdge < 0 || (std::size_t)e.oppositeEdge >= m.edges.size())
				continue;
			const native::Edge& o = m.edges[(std::size_t)e.oppositeEdge];
			for (const auto& [u, w] : { std::pair{ e.a, o.b }, std::pair{ e.b, o.a } })
			{
				const std::uint32_t ru = root(u), rw = root(w);
				if (ru != rw && std::hypot(m.vertices[u][0] - m.vertices[w][0], m.vertices[u][2] - m.vertices[w][2]) <= join)
					column[std::max(ru, rw)] = std::min(ru, rw);
			}
		}
		// An edge shorter than `join` is no edge (kenshi-k16.7.307): its two ends are one point of the plan too. The generator's cut and surfgen's
		// partition leave corners that near each other (a cut point beside the corner it was cut next to, two parts' corners a crack apart with no
		// link between them); on the lattice the short edge is a step or two long, and a face that narrow at one end turns over or lies over
		// its neighbour. Never a chain: a corner joins a column only within `join` of the column's own place.
		for (const native::Edge& e : m.edges)
		{
			const std::uint32_t ra = root(e.a), rb = root(e.b);
			if (ra == rb || (ra != e.a && rb != e.b))
				continue;
			const std::uint32_t keep = ra != e.a ? ra : rb != e.b ? rb : std::min(ra, rb), go = keep == ra ? rb : ra;
			if (std::hypot(m.vertices[keep][0] - m.vertices[go][0], m.vertices[keep][2] - m.vertices[go][2]) <= join)
			{
				column[go] = keep;
				++stats.shortEdges;
			}
		}
		// And two corners of any two faces within `join` of each other in xz and `layer` in height: two tops that abut with no link, each cut on its
		// own, end the one line on corners a hundredth apart. Same rule: one point of the plan, never a chain.
		{
			std::vector<uint8_t> edged(nv, 0), holds(nv, 0);
			for (const native::Edge& e : m.edges)
				edged[e.a] = edged[e.b] = 1;
			for (std::size_t i = 0; i < nv; ++i)
				if (const std::uint32_t r = root((std::uint32_t)i); r != i)
					holds[r] = 1;
			const auto cellOf = [&](double v) { return (std::int64_t)std::floor(v / join); };
			std::unordered_map<uint64_t, std::vector<std::uint32_t>> roots;
			for (std::uint32_t i = 0; i < nv; ++i)
			{
				if (!edged[i] || root(i) != i)
					continue;
				std::uint32_t to = i;
				for (std::int64_t cx = cellOf(m.vertices[i][0]) - 1; cx <= cellOf(m.vertices[i][0]) + 1 && to == i; ++cx)
					for (std::int64_t cz = cellOf(m.vertices[i][2]) - 1; cz <= cellOf(m.vertices[i][2]) + 1 && to == i; ++cz)
						if (const auto it = roots.find(cellKeyOf(cx, cz)); it != roots.end())
							for (const std::uint32_t r : it->second)
								if (!(holds[i] && holds[r]) && root(r) == r && std::fabs(m.vertices[r][1] - m.vertices[i][1]) <= layer
									&& std::hypot(m.vertices[r][0] - m.vertices[i][0], m.vertices[r][2] - m.vertices[i][2]) <= join)
								{
									to = r;
									break;
								}
				if (to == i)
				{
					roots[cellKeyOf(cellOf(m.vertices[i][0]), cellOf(m.vertices[i][2]))].push_back(i);
					continue;
				}
				// the one that holds a column already keeps its place
				if (holds[i])
				{
					column[to] = i;
					roots[cellKeyOf(cellOf(m.vertices[i][0]), cellOf(m.vertices[i][2]))].push_back(i);
				} else {
					column[i] = to;
					holds[to] = 1;
				}
				++stats.nearCorners;
			}
		}
		// A column is a point of the plan: every corner on the xz of one that moved comes with it (the same corner at another height: a step's two
		// ends, a top's corner over the ground's), or the two copies of one line end a step apart.
		{
			std::map<std::pair<double, double>, std::uint32_t> movedTo;
			for (std::uint32_t i = 0; i < nv; ++i)
				if (const std::uint32_t r = root(i); r != i && (m.vertices[i][0] != m.vertices[r][0] || m.vertices[i][2] != m.vertices[r][2]))
					movedTo.try_emplace({ m.vertices[i][0], m.vertices[i][2] }, r);
			for (std::uint32_t i = 0; i < nv; ++i)
				if (root(i) == i)
					if (const auto it = movedTo.find({ m.vertices[i][0], m.vertices[i][2] }); it != movedTo.end() && root(it->second) != i)
						column[i] = root(it->second);
		}
		for (std::size_t i = 0; i < nv; ++i)
			if (const std::uint32_t r = root((std::uint32_t)i); r != i && (m.vertices[i][0] != m.vertices[r][0] || m.vertices[i][2] != m.vertices[r][2]))
			{
				m.vertices[i][0] = m.vertices[r][0];
				m.vertices[i][2] = m.vertices[r][2];
				++stats.columned;
			}
	}
	// The doorway's corners (kenshi-k16.7.306): a corner of this mesh's streaming-link edges takes the place of the nearest corner the other mesh
	// has there (within `snap`), and every copy of it on its xz comes with it (after the columns above). Done here, before the rounding, so the faces round it are made
	// simple again by the pass below (the tile converter did it after, on the finished mesh, and folded what it moved a corner across).
	const auto onOneTileLine = [&](const std::array<double, 3>& a, const std::array<double, 3>& b)
	{
		return tiles.size > 0 && ((a[0] == b[0] && std::remainder(a[0] - tiles.x0, tiles.size) == 0) || (a[2] == b[2] && std::remainder(a[2] - tiles.z0, tiles.size) == 0));
	};
	if (links != nullptr && links->snap > 0 && !links->corners.empty())
	{
		std::map<std::pair<double, double>, std::vector<std::uint32_t>> copies;
		for (std::size_t i = 0; i < nv; ++i)
			copies[{ m.vertices[i][0], m.vertices[i][2] }].push_back((std::uint32_t)i);
		std::vector<uint8_t> done(nv, 0);
		const std::vector<std::array<double, 3>> mine = linkCorners(m, tiles);
		for (const native::Edge& e : m.edges)
		{
			if (!e.linked || e.oppositeFace >= 0 || onOneTileLine(m.vertices[e.a], m.vertices[e.b]))
				continue;
			for (const std::uint32_t v : { e.a, e.b })
			{
				if (done[v])
					continue;
				const std::array<double, 3> from = m.vertices[v];
				const std::array<double, 3>* to = nullptr;
				double nearest = links->snap;
				for (const std::array<double, 3>& c : links->corners)
					if (const double apart = std::hypot(c[0] - from[0], c[1] - from[1], c[2] - from[2]); apart < nearest)
					{
						nearest = apart;
						to = &c;
					}
				if (to == nullptr)
					continue;
				// one corner of the other mesh is one corner here: it goes to the nearest of this mesh's link corners only (kenshi-k16.7.422: along a
				// seam of piece outlines two of them lie within `snap` of one, and the farther one, drawn across its own faces, folded them)
				bool nearer = false;
				for (const std::array<double, 3>& other : mine)
					nearer = nearer || ((other[0] != from[0] || other[2] != from[2]) && std::hypot(other[0] - (*to)[0], other[1] - (*to)[1], other[2] - (*to)[2]) < nearest);
				if (nearer)
					continue;
				for (const std::uint32_t copy : copies[{ from[0], from[2] }])
					if (std::fabs(m.vertices[copy][1] - from[1]) < 0.25 && !done[copy])
					{
						stats.linkSnapped += m.vertices[copy][0] != (*to)[0] || m.vertices[copy][2] != (*to)[2];
						// (its place in the plan; the height only of a corner at this one's height: across a step each face keeps its own, or it tilts
						// over its neighbour, kenshi-k16.7.422)
						m.vertices[copy] = { (*to)[0], std::fabs((*to)[1] - m.vertices[copy][1]) <= meet ? (*to)[1] : m.vertices[copy][1], (*to)[2] };
						done[copy] = 1;
					}
			}
		}
	}
	// the lattice, and one vertex per lattice point and height
	std::vector<uint8_t> used(nv, 0);
	for (const native::Edge& e : m.edges)
		used[e.a] = used[e.b] = 1;
	std::vector<std::uint32_t> rep(nv);
	std::map<std::pair<std::int64_t, std::int64_t>, std::vector<std::uint32_t>> onLine;	// the corners made here (on tile lines, on the other mesh's doorway corners), by lattice point
	{
		std::map<std::pair<std::int64_t, std::int64_t>, std::vector<std::uint32_t>> at;
		for (std::size_t i = 0; i < nv; ++i)
		{
			rep[i] = (std::uint32_t)i;
			exact[i] = { m.vertices[i][0] / cell, m.vertices[i][2] / cell };
			q[i] = { std::llround(exact[i][0]), std::llround(exact[i][1]) };
			const double x = (double)q[i].x * cell, z = (double)q[i].z * cell;
			stats.moved += used[i] && (x != m.vertices[i][0] || z != m.vertices[i][2]);
			m.vertices[i][0] = x;
			m.vertices[i][2] = z;
			if (used[i])
				at[{ q[i].x, q[i].z }].push_back((std::uint32_t)i);
		}
		for (auto& [key, list] : at)
		{
			std::sort(list.begin(), list.end(), [&](std::uint32_t a, std::uint32_t b) { return m.vertices[a][1] != m.vertices[b][1] ? m.vertices[a][1] < m.vertices[b][1] : a < b; });
			std::uint32_t first = list[0];
			for (std::size_t k = 1; k < list.size(); ++k)
				if (m.vertices[list[k]][1] - m.vertices[first][1] <= meet)
				{
					rep[list[k]] = first;
					++stats.joined;
				} else {
					first = list[k];
				}
		}
	}
	// the faces as rings of corners, each with the old edge that leaves it (-1: a part of a split edge)
	struct Corner
	{
		std::uint32_t v;
		std::int32_t old;
		bool linked;
		std::uint8_t flags;
		bool paired;	// the edge, or the edge it is a part of, had an opposite
		std::uint32_t a0;	// the edge's own start vertex before the copies became one (its position before the rounding)
		std::int32_t parent = -1;	// a part of a cut edge: the old edge it came from (old is -1 for a part)
	};
	struct Ring
	{
		std::vector<Corner> c;
		std::uint32_t face;
	};
	std::vector<Ring> rings;
	const auto twiceArea = [&](const std::vector<Corner>& c)
	{
		std::int64_t sum = 0;
		for (std::size_t k = 1; k + 1 < c.size(); ++k)
			sum += (q[c[k].v].x - q[c[0].v].x) * (q[c[k + 1].v].z - q[c[0].v].z) - (q[c[k].v].z - q[c[0].v].z) * (q[c[k + 1].v].x - q[c[0].v].x);
		return sum;
	};
	// A ring made simple in xz: an edge of no length and a spike (out and back over one edge) go; a point passed twice splits the ring there. By
	// lattice point, not by vertex (kenshi-k16.7.306): two corners of one face on one point at two heights (a top's corner over the ground's, more
	// than `meet` apart) are one point of its outline, and the edge out and back between them has no area. The edges that lose their run here pair
	// up again by lattice point at the end.
	const auto same = [&](std::uint32_t a, std::uint32_t b) { return q[a].x == q[b].x && q[a].z == q[b].z; };
	std::vector<std::pair<std::int32_t, std::int32_t>> collapsed;	// the old edges of a ring or spike that went (out and back over one run): what lay across them pairs up
	const auto wholeOf = [](const Corner& c) { return c.old >= 0 ? c.old : c.parent; };
	const auto tidy = [&](std::vector<Corner> c, std::vector<std::vector<Corner>>& out)
	{
		std::vector<std::vector<Corner>> work;
		work.push_back(std::move(c));
		while (!work.empty())
		{
			std::vector<Corner> r = std::move(work.back());
			work.pop_back();
			for (bool again = true; again && r.size() >= 2;)
			{
				again = false;
				for (std::size_t k = 0; k < r.size() && r.size() >= 2; ++k)
				{
					const std::size_t n = r.size(), next = (k + 1) % n, prev = (k + n - 1) % n;
					if (same(r[k].v, r[next].v))
					{
						r.erase(r.begin() + (std::ptrdiff_t)k);	// the edge of no length leaves k: the corner stays with the next edge
						again = true;
						--k;
					} else if (n >= 3 && same(r[prev].v, r[next].v)) {
						// prev -> k -> next (= prev): both edges go, the corner stays with next's edge
						collapsed.push_back({ wholeOf(r[prev]), wholeOf(r[k]) });
						if (k > prev)
						{
							r.erase(r.begin() + (std::ptrdiff_t)k);
							r.erase(r.begin() + (std::ptrdiff_t)prev);
						} else {
							r.erase(r.begin() + (std::ptrdiff_t)prev);
							r.erase(r.begin() + (std::ptrdiff_t)k);
						}
						again = true;
						k = (std::size_t)-1;
					}
				}
			}
			if (r.size() < 3)
			{
				if (r.size() == 2)
					collapsed.push_back({ wholeOf(r[0]), wholeOf(r[1]) });
				continue;
			}
			bool split = false;
			for (std::size_t i = 0; i < r.size() && !split; ++i)
				for (std::size_t j = i + 1; j < r.size() && !split; ++j)
					if (same(r[i].v, r[j].v))
					{
						work.emplace_back(r.begin() + (std::ptrdiff_t)i, r.begin() + (std::ptrdiff_t)j);
						std::vector<Corner> rest(r.begin(), r.begin() + (std::ptrdiff_t)i);
						rest.insert(rest.end(), r.begin() + (std::ptrdiff_t)j, r.end());
						work.push_back(std::move(rest));
						split = true;
					}
			if (!split)
				out.push_back(std::move(r));
		}
	};
	for (std::uint32_t f = 0; f < m.faces.size(); ++f)
	{
		std::vector<Corner> c;
		for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges; ++k)
			c.push_back({ rep[m.edges[k].a], (std::int32_t)k, m.edges[k].linked, m.edges[k].flags, m.edges[k].oppositeEdge >= 0, m.edges[k].a });
		std::vector<std::vector<Corner>> made;
		tidy(std::move(c), made);
		for (std::vector<Corner>& one : made)
			rings.push_back({ std::move(one), f });
	}
	// A ring that went out and back between a streaming-link edge and an edge with a face across leaves that face on the seam: its edge is the link
	// edge now (kenshi-k16.7.422: a floor piece a hundredth wide along the seam took the link with it, and the floor behind it, no link edge any more,
	// was never led through the other mesh's corners there).
	{
		std::vector<uint8_t> seam(m.edges.size(), 0);
		bool any = false;
		for (const auto& [a, b] : collapsed)
			for (const auto& [link, kept] : { std::pair{ a, b }, std::pair{ b, a } })
				if (link >= 0 && kept >= 0 && m.edges[(std::size_t)link].linked && m.edges[(std::size_t)link].oppositeEdge < 0 && m.edges[(std::size_t)kept].oppositeEdge >= 0)
					seam[(std::size_t)m.edges[(std::size_t)kept].oppositeEdge] = any = true;
		if (any)
			for (Ring& r : rings)
				for (Corner& c : r.c)
					if (wholeOf(c) >= 0 && seam[(std::size_t)wholeOf(c)])
					{
						c.linked = true;
						c.paired = false;
					}
	}
	// The open edges of the tops and door faces (kenshi-ffmi.55): a ground edge that lies on one is unpaired until the weld, and the weld pairs the two
	// only when their corners agree in height. Where such a ground edge crosses a tile line its corner takes that edge's height, not the ground's
	// (a gate's door face beside the ground the gate no longer carves: the two were 0.125 u apart on the tile line and stayed walls).
	struct OtherEdge
	{
		std::array<double, 3> a, b;
	};
	std::vector<OtherEdge> others;
	std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> otherCells;
	constexpr double kOtherCell = 8;
	if (groundY)
		for (const native::Face& f : m.faces)
		{
			if (!f.top && f.data != 4 && f.data != 5)
				continue;
			for (std::uint32_t k = 0; k < f.numEdges; ++k)
			{
				const native::Edge& e = m.edges[f.startEdge + k];
				if (e.linked || e.oppositeFace >= 0)
					continue;
				const std::array<double, 3>& A = m.vertices[e.a], & B = m.vertices[e.b];
				for (std::int64_t cx = (std::int64_t)std::floor(std::min(A[0], B[0]) / kOtherCell); cx <= (std::int64_t)std::floor(std::max(A[0], B[0]) / kOtherCell); ++cx)
					for (std::int64_t cz = (std::int64_t)std::floor(std::min(A[2], B[2]) / kOtherCell); cz <= (std::int64_t)std::floor(std::max(A[2], B[2]) / kOtherCell); ++cz)
						otherCells[cellKeyOf(cx, cz)].push_back((std::uint32_t)others.size());
				others.push_back({ A, B });
			}
		}
	// The corners of the ground's own faces (no top; a door painted on the ground is the ground's), and the rule for a ground face's edge with one in
	// its way (kenshi-ffmi.55): the edge is led through that corner itself up to `layer` off its own height, not `meet`. Both are the one ground sheet, and the simplifier leaves a long
	// ground edge that far off the corners beside it; a second corner on the point at the edge's height left the faces round it unpaired (a gate's
	// door face corner on a 30 u ground edge, 0.106 u over it: three faces met there on two corners).
	std::vector<std::uint8_t> groundCorner(m.vertices.size(), 0);
	if (groundY)
		for (std::uint32_t fi = 0; fi < m.faces.size(); ++fi)
			if (!m.faces[fi].top)
				for (std::uint32_t k = 0; k < m.faces[fi].numEdges; ++k)
					groundCorner[m.edges[m.faces[fi].startEdge + k].a] = 1;
	const auto meetOf = [&](std::uint32_t face, std::uint32_t corner) { return corner < groundCorner.size() && groundCorner[corner] && !m.faces[face].top ? layer : meet; };
	// the height of such an edge at a point on it (within a lattice step of its line, between its ends, within `layer` of `near`)
	const auto otherAt = [&](double x, double z, double near, double& y)
	{
		const auto here = otherCells.find(cellKeyOf((std::int64_t)std::floor(x / kOtherCell), (std::int64_t)std::floor(z / kOtherCell)));
		if (here == otherCells.end())
			return false;
		for (const std::uint32_t i : here->second)
		{
			const OtherEdge& o = others[i];
			const double dx = o.b[0] - o.a[0], dz = o.b[2] - o.a[2], len2 = dx * dx + dz * dz;
			if (len2 <= 0)
				continue;
			const double t = ((x - o.a[0]) * dx + (z - o.a[2]) * dz) / len2;
			if (t < 0 || t > 1 || std::fabs((x - o.a[0]) * dz - (z - o.a[2]) * dx) > cell * std::sqrt(len2))
				continue;
			const double at = o.a[1] + t * (o.b[1] - o.a[1]);
			if (std::fabs(at - near) > layer)
				continue;
			y = at;
			return true;
		}
		return false;
	};
	// corners in an edge's way, until none is
	std::map<std::array<std::int64_t, 3>, std::uint32_t> over;	// (x, z, height in 1e-3 u) -> a corner made over another, at an edge's own height
	for (int round = 0; round < 16; ++round)
	{
		constexpr std::int64_t block = 256;
		const auto blockOf = [](std::int64_t v) { return v >= 0 ? v / block : -((-v + block - 1) / block); };
		std::unordered_map<uint64_t, std::vector<std::uint32_t>> cells;
		std::vector<uint8_t> entered(m.vertices.size(), 0);
		for (const Ring& r : rings)
			for (const Corner& c : r.c)
				if (!entered[c.v])
				{
					entered[c.v] = 1;
					cells[cellKeyOf(blockOf(q[c.v].x), blockOf(q[c.v].z))].push_back(c.v);
				}
		bool any = false;
		std::vector<Ring> next;
		std::vector<std::pair<double, std::uint32_t>> found;
		// the corners near an edge a -> b that lie between its ends: fn(corner, its place along the edge, its side)
		const auto scan = [&](std::uint32_t a, std::uint32_t b, const auto& fn)
		{
			const std::int64_t dx = q[b].x - q[a].x, dz = q[b].z - q[a].z;
			const double len2 = (double)dx * (double)dx + (double)dz * (double)dz;
			const std::int64_t bx0 = blockOf(std::min(q[a].x, q[b].x) - 1), bx1 = blockOf(std::max(q[a].x, q[b].x) + 1), bz0 = blockOf(std::min(q[a].z, q[b].z) - 1), bz1 = blockOf(std::max(q[a].z, q[b].z) + 1);
			for (std::int64_t bx = bx0; bx <= bx1; ++bx)
				for (std::int64_t bz = bz0; bz <= bz1; ++bz)
				{
					// the blocks the edge itself comes near (a long diagonal's box holds many it does not)
					if (bx1 - bx0 > 2 && bz1 - bz0 > 2)
					{
						const double cx = ((double)bx + 0.5) * block - (double)q[a].x, cz = ((double)bz + 0.5) * block - (double)q[a].z;
						if (std::fabs(cx * (double)dz - cz * (double)dx) > (double)block * 1.5 * std::sqrt(len2))
							continue;
					}
					const auto it = cells.find(cellKeyOf(bx, bz));
					if (it == cells.end())
						continue;
					for (const std::uint32_t v : it->second)
					{
						if (v == a || v == b || (q[v].x == q[a].x && q[v].z == q[a].z) || (q[v].x == q[b].x && q[v].z == q[b].z))
							continue;
						const std::int64_t px = q[v].x - q[a].x, pz = q[v].z - q[a].z;
						const double t = (double)px * (double)dx + (double)pz * (double)dz;
						if (t > 0 && t < len2)
							fn(v, t, dx * pz - dz * px);
					}
				}
		};
		// An edge not yet split is tested where it was before the rounding (its two ends' own positions): a corner whose cell that segment passes
		// through is in its way, whichever side of the rounded edge it ends on. Every edge over one run of the lattice (the two faces either side of
		// it, each with its own copies of the ends; a top's edge over the ground's) decides alike: a cell that the segment of any of them passes
		// through is in the way of all (kenshi-k16.7.306: each tested only its own, and a sliver whose neighbour was led through a corner while it
		// was not stayed, lying over that neighbour).
		const auto isFirst = [&](const Corner& from, std::uint32_t a, std::uint32_t b) { return from.old >= 0 && a < nv && b < nv; };
		const auto runOf = [&](std::uint32_t a, std::uint32_t b)
		{
			const bool swap = std::pair{ q[b].x, q[b].z } < std::pair{ q[a].x, q[a].z };
			return std::array<std::int64_t, 4>{ q[swap ? b : a].x, q[swap ? b : a].z, q[swap ? a : b].x, q[swap ? a : b].z };
		};
		std::map<std::array<std::int64_t, 4>, std::vector<std::pair<std::int64_t, std::int64_t>>> inWay;
		std::map<std::array<std::int64_t, 4>, std::set<std::pair<std::int64_t, std::int64_t>>> nearWay, hitWay;	// of those: only near the run, on it
		std::size_t nearOnly = 0;
		for (const Ring& r : rings)
			for (std::size_t k = 0; k < r.c.size(); ++k)
			{
				const Corner& from = r.c[k];
				const std::uint32_t a = from.v, b = r.c[(k + 1) % r.c.size()].v;
				if (!isFirst(from, a, b))
					continue;
				const std::array<double, 2>& ea = exact[from.a0];
				const std::array<double, 2>& eb = exact[m.edges[from.old].b];
				std::vector<std::pair<std::int64_t, std::int64_t>>* list = nullptr;
				scan(a, b, [&](std::uint32_t v, double, std::int64_t)
				{
					// the segment against the open unit square round q[v] (Liang-Barsky)
					double t0 = 0, t1 = 1;
					bool hit = true;
					for (int axis = 0; axis < 2 && hit; ++axis)
					{
						const double d = eb[axis] - ea[axis], lo = (axis == 0 ? (double)q[v].x : (double)q[v].z) - 0.5 - ea[axis], hi = lo + 1.0;
						if (std::fabs(d) < 1e-12)
						{
							hit = lo < 0 && hi > 0;
							continue;
						}
						const double u0 = std::min(lo / d, hi / d), u1 = std::max(lo / d, hi / d);
						t0 = std::max(t0, u0);
						t1 = std::min(t1, u1);
						hit = t0 < t1;
					}
					// Or the corner's own place lies within `join` of the segment, between its ends (kenshi-k16.7.310): the same point of the plan
					// as a point of the edge, as two corners that near are one column. The columns alone close a slit at its corners and leave
					// its edges a hair apart, a moved one across the corners of the other side.
					bool near = false;
					if (!hit && join > 0 && v < nv)
					{
						const double ex = eb[0] - ea[0], ez = eb[1] - ea[1], el2 = ex * ex + ez * ez;
						const double along = el2 > 0 ? ((exact[v][0] - ea[0]) * ex + (exact[v][1] - ea[1]) * ez) / el2 : -1;
						near = along > 0 && along < 1 && std::fabs((exact[v][0] - ea[0]) * ez - (exact[v][1] - ea[1]) * ex) <= join / cell * std::sqrt(el2);
					}
					if (!hit && !near)
						return;
					if (list == nullptr)
						list = &inWay[runOf(a, b)];
					list->push_back({ q[v].x, q[v].z });
					(hit ? hitWay : nearWay)[runOf(a, b)].insert({ q[v].x, q[v].z });
					nearOnly += !hit;
				});
			}
		stats.nearEdges += nearOnly;
		// Corners only near a run (no cell of theirs on it) lead it to one side of its line, the side of the nearest (kenshi-ffmi.144). Led through two
		// on opposite sides, the run zigzags: at 18,35 (-62532, 14652) the edges off a tile corner on the diagonal ran through the corners 3 steps up each
		// tile line, (3,0) then (0,3), and the two faces either side each kept the little triangle behind the zigzag (the sliver between them, wound the
		// other way there, went): two faces over each other. Decided by the run (its rounded ends), so every face that holds it decides alike.
		for (const auto& [run, near] : nearWay)
		{
			const std::int64_t dx = run[2] - run[0], dz = run[3] - run[1];
			const auto crossOf = [&](const std::pair<std::int64_t, std::int64_t>& p) { return dx * (p.second - run[1]) - dz * (p.first - run[0]); };
			const std::set<std::pair<std::int64_t, std::int64_t>>* hits = nullptr;
			if (const auto it = hitWay.find(run); it != hitWay.end())
				hits = &it->second;
			const std::pair<std::int64_t, std::int64_t>* keep = nullptr;
			bool left = false, right = false;
			for (const auto& p : near)
			{
				if (hits != nullptr && hits->count(p))
					continue;
				const std::int64_t cross = crossOf(p);
				left = left || cross > 0;
				right = right || cross < 0;
				if (cross != 0 && (keep == nullptr || std::llabs(cross) < std::llabs(crossOf(*keep))))
					keep = &p;	// (the set is in lattice order: of two as near, the lower)
			}
			if (!left || !right)
				continue;
			const bool keepLeft = crossOf(*keep) > 0;
			std::erase_if(inWay[run], [&](const std::pair<std::int64_t, std::int64_t>& p)
			{
				const std::int64_t cross = crossOf(p);
				return near.count(p) && (hits == nullptr || !hits->count(p)) && cross != 0 && (cross > 0) != keepLeft;
			});
			++stats.nearOneSide;
		}
		// the corner on lattice point `at` at height y: one that is there (within `meet`), or a new one, counted
		const auto cornerAt = [&](const Q& at, double y, std::size_t& made)
		{
			std::vector<std::uint32_t>& column = onLine[{ at.x, at.z }];
			std::uint32_t v = (std::uint32_t)m.vertices.size();
			for (const std::uint32_t c : column)
				if (std::fabs(m.vertices[c][1] - y) <= meet)
					v = c;
			if (const auto here = cells.find(cellKeyOf(blockOf(at.x), blockOf(at.z))); here != cells.end())
				for (const std::uint32_t c : here->second)
					if (q[c].x == at.x && q[c].z == at.z && std::fabs(m.vertices[c][1] - y) <= meet)
						v = c;
			if (v == m.vertices.size())
			{
				m.vertices.push_back({ (double)at.x * cell, y, (double)at.z * cell });
				q.push_back(at);
				column.push_back(v);
				++made;
			}
			return v;
		};
		// A face whose outline crosses itself on the lattice (surfgen leaves a few, crossed by a step of its own finer lattice near a needle's tip,
		// with no corner near the crossing for the rounding to lead an edge through): the crossing is a point of both edges, a corner on its lattice
		// point goes into each, and the ring splits there into its lobes (the one wound the other way goes at the end).
		// Not in the first round (kenshi-k16.7.310): the edges are led through the corners in their way first, each on its own unrounded segment. A
		// wedge that crosses itself here mostly has a corner of its own within `join` of the crossed edge; split first, the parts of that edge
		// were tested between cell centres only and the face across it, led through the corner, lay over the wedge.
		for (std::size_t ri = 0, count = round == 0 ? 0 : rings.size(); ri < count; ++ri)
		{
			std::vector<Corner>& rc = rings[ri].c;
			const std::size_t n = rc.size();
			bool crossed = false;
			for (std::size_t i = 0; i < n && !crossed; ++i)
				for (std::size_t j = i + 2; j < n && !crossed; ++j)
				{
					if (i == 0 && j == n - 1)
						continue;
					const std::uint32_t a = rc[i].v, b = rc[i + 1].v, c = rc[j].v, d = rc[(j + 1) % n].v;
					const auto orient = [&](std::uint32_t u, std::uint32_t w, std::uint32_t p) { return (q[w].x - q[u].x) * (q[p].z - q[u].z) - (q[w].z - q[u].z) * (q[p].x - q[u].x); };
					const std::int64_t o1 = orient(a, b, c), o2 = orient(a, b, d), o3 = orient(c, d, a), o4 = orient(c, d, b);
					if (!(((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0)) && ((o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0))))
						continue;
					const double t = (double)o3 / (double)(o3 - o4), u = (double)o1 / (double)(o1 - o2);
					const Q at{ std::llround((double)q[a].x + t * (double)(q[b].x - q[a].x)), std::llround((double)q[a].z + t * (double)(q[b].z - q[a].z)) };
					const std::uint32_t vi = cornerAt(at, m.vertices[a][1] + (m.vertices[b][1] - m.vertices[a][1]) * t, stats.crossed);
					std::size_t other = 0;
					const std::uint32_t vj = cornerAt(at, m.vertices[c][1] + (m.vertices[d][1] - m.vertices[c][1]) * u, other);
					rc[i].old = rc[j].old = -1;
					rc.insert(rc.begin() + (std::ptrdiff_t)j + 1, Corner{ vj, -1, rc[j].linked, rc[j].flags, rc[j].paired, vj });
					rc.insert(rc.begin() + (std::ptrdiff_t)i + 1, Corner{ vi, -1, rc[i].linked, rc[i].flags, rc[i].paired, vi });
					crossed = true;
				}
			if (!crossed)
				continue;
			any = true;
			std::vector<std::vector<Corner>> made;
			tidy(std::move(rc), made);
			const std::uint32_t face = rings[ri].face;
			rings[ri].c.clear();
			for (std::vector<Corner>& one : made)
				rings.push_back({ std::move(one), face });
		}
		std::erase_if(rings, [](const Ring& r) { return r.c.empty(); });
		for (Ring& r : rings)
		{
			std::vector<Corner> c;
			bool cut = false;
			for (std::size_t k = 0; k < r.c.size(); ++k)
			{
				const Corner& from = r.c[k];
				const std::uint32_t a = from.v, b = r.c[(k + 1) % r.c.size()].v;
				c.push_back(from);
				const std::int64_t dx = q[b].x - q[a].x, dz = q[b].z - q[a].z;
				const double len2 = (double)dx * (double)dx + (double)dz * (double)dz;
				// a part of a split edge runs between cell centres
				const bool first = isFirst(from, a, b);
				// (kenshi-k16.7.532) an edge of a ground face that meets no other mesh: its tile-line corners take the ground's height
				bool onGround = false;
				if (groundY && !from.linked && wholeOf(from) >= 0 && !m.faces[r.face].top && m.faces[r.face].data != 4 && m.faces[r.face].data != 5)
				{
					const native::Edge& whole = m.edges[(std::size_t)wholeOf(from)];
					onGround = !whole.linked && (whole.oppositeFace < 0 || (!m.faces[(std::size_t)whole.oppositeFace].top && m.faces[(std::size_t)whole.oppositeFace].data != 4 && m.faces[(std::size_t)whole.oppositeFace].data != 5));
				}
				const std::array<std::array<double, 2>, 2> ends = { first ? exact[from.a0] : std::array<double, 2>{ (double)q[a].x, (double)q[a].z },
					first ? exact[m.edges[from.old].b] : std::array<double, 2>{ (double)q[b].x, (double)q[b].z } };
				const std::vector<std::pair<std::int64_t, std::int64_t>>* list = nullptr;
				if (first)
					if (const auto it = inWay.find(runOf(a, b)); it != inWay.end())
						list = &it->second;
				found.clear();
				scan(a, b, [&](std::uint32_t v, double t, std::int64_t cross)
				{
					if (cross != 0 && (first ? list == nullptr || std::find(list->begin(), list->end(), std::pair{ q[v].x, q[v].z }) == list->end()
						: 2 * std::llabs(cross) >= std::llabs(dx) + std::llabs(dz)))
						return;
					const double y = m.vertices[a][1] + (m.vertices[b][1] - m.vertices[a][1]) * t / len2;
					if (std::fabs(m.vertices[v][1] - y) <= layer)
						found.push_back({ t, v });
				});
				// A corner the other mesh has on this streaming-link edge (within `on` of it in xz and `level` in height, between its ends): the edge is
				// led through its lattice point, so the two meshes' doorway edges end on the same points (an edge on a tile line is a zone seam, left alone)
				if (first && from.linked && links != nullptr && links->on > 0 && !onOneTileLine(m.vertices[a], m.vertices[b]))
				{
					const double ex = ends[1][0] - ends[0][0], ez = ends[1][1] - ends[0][1], el = std::hypot(ex, ez);
					// (as the end of an edge that runs along this one: the corner where the other mesh's seam turns off, within `on` of this edge's line
					// but not on it, bent the edge over the other mesh's faces, kenshi-k16.7.422)
					std::vector<std::array<double, 3>> ledIn;
					if (links->edges.empty())
						ledIn = links->corners;
					else if (el > 0)
						for (const auto& [ca, cb] : links->edges)
							if (runsAlong(ca, cb, ex, ez))
							{
								ledIn.push_back(ca);
								ledIn.push_back(cb);
							}
					for (const std::array<double, 3>& c : ledIn)
					{
						const double fx = c[0] / cell, fz = c[2] / cell;
						if (el <= 0 || std::min(ends[0][0], ends[1][0]) - links->on / cell > fx || std::max(ends[0][0], ends[1][0]) + links->on / cell < fx
							|| std::min(ends[0][1], ends[1][1]) - links->on / cell > fz || std::max(ends[0][1], ends[1][1]) + links->on / cell < fz)
							continue;
						const double along = ((fx - ends[0][0]) * ex + (fz - ends[0][1]) * ez) / el;
						const Q at{ std::llround(fx), std::llround(fz) };
						const double t = (double)(at.x - q[a].x) * (double)dx + (double)(at.z - q[a].z) * (double)dz;
						if (along < 0.05 / cell || along > el - 0.05 / cell || std::fabs((fx - ends[0][0]) * ez - (fz - ends[0][1]) * ex) / el > links->on / cell || t <= 0 || t >= len2
							|| (at.x == q[a].x && at.z == q[a].z) || (at.x == q[b].x && at.z == q[b].z))
							continue;
						const double y = m.vertices[a][1] + (m.vertices[b][1] - m.vertices[a][1]) * t / len2;
						bool have = std::fabs(y - c[1]) > links->level;
						for (const auto& [ft, fv] : found)
							have = have || (q[fv].x == at.x && q[fv].z == at.z);
						if (!have)
							found.push_back({ t, cornerAt(at, y, stats.linkLed) });
					}
				}
				// An end of the linked edge across (the opposite) that lies within `join` of this edge, between its ends: the same point of the plan as
				// a point of this edge, so the edge is led through it, at any height (a step link's two edges are then one run in xz).
				if (first && join > 0 && m.edges[from.old].oppositeEdge >= 0)
				{
					const native::Edge& o = m.edges[(std::size_t)m.edges[from.old].oppositeEdge];
					const double ex = ends[1][0] - ends[0][0], ez = ends[1][1] - ends[0][1], el2 = ex * ex + ez * ez;
					for (const std::uint32_t v : { rep[o.a], rep[o.b] })
					{
						if (v == a || v == b || same(v, a) || same(v, b) || el2 <= 0)
							continue;
						const double along = ((exact[v][0] - ends[0][0]) * ex + (exact[v][1] - ends[0][1]) * ez) / el2;
						const double t = (double)(q[v].x - q[a].x) * (double)dx + (double)(q[v].z - q[a].z) * (double)dz;
						if (along <= 0 || along >= 1 || t <= 0 || t >= len2 || std::fabs((exact[v][0] - ends[0][0]) * ez - (exact[v][1] - ends[0][1]) * ex) / std::sqrt(el2) > join / cell)
							continue;
						bool have = false;
						for (const auto& [ft, fv] : found)
							have = have || same(fv, v);
						if (!have)
						{
							found.push_back({ t, v });
							++stats.ledToLink;
						}
					}
				}
				// The tile lines the edge crosses: a corner on each, at the lattice point nearest the crossing of the edge between its two (rounded) ends,
				// taken from the lower end so the face on the other side gets the same point. An existing corner there is found above, or is the one made
				// for the other face (within `meet` in height: the same vertex).
				for (int axis = 0; axis < 2 && tileSteps > 0; ++axis)
				{
					const auto co = [&](std::uint32_t v, int ax) { return ax == 0 ? q[v].x : q[v].z; };
					const std::int64_t lo = std::min(co(a, axis), co(b, axis)), hi = std::max(co(a, axis), co(b, axis));
					const auto floorDiv = [](std::int64_t v, std::int64_t d) { return v >= 0 ? v / d : -((-v + d - 1) / d); };
					for (std::int64_t line = (floorDiv(lo - tileAt[axis], tileSteps) + 1) * tileSteps + tileAt[axis]; line < hi; line += tileSteps)
					{
						const bool swap = std::pair{ q[b].x, q[b].z } < std::pair{ q[a].x, q[a].z };
						const std::uint32_t u = swap ? b : a, w = swap ? a : b;
						std::int64_t other = co(u, 1 - axis) + std::llround((double)(line - co(u, axis)) * (double)(co(w, 1 - axis) - co(u, 1 - axis)) / (double)(co(w, axis) - co(u, axis)));
						// A crossing one step from a tile corner is the tile corner (kenshi-k16.7.307): an edge that passes that near it crosses the
						// other line there too, and the two crossings a step apart made the same edge of 1/64 u (the Hub bar's zone, at -49152,-512).
						if (const std::int64_t past = other - tileAt[1 - axis] - floorDiv(other - tileAt[1 - axis], tileSteps) * tileSteps; past == 1 || past == tileSteps - 1)
							other += past == 1 ? -1 : 1;
						// A corner already on the line one step along it is the crossing: two corners a step apart there make a tile-side edge of
						// 1/64 u, under what Detour links across a tile side (it shrinks both ends of a side's edge by 0.01 u), a wall in the open.
						for (const std::int64_t step : { std::int64_t(-1), std::int64_t(1) })
						{
							const Q beside = axis == 0 ? Q{ line, other + step } : Q{ other + step, line };
							bool taken = onLine.count({ beside.x, beside.z }) != 0 || (prior != nullptr && std::binary_search(prior->begin(), prior->end(), std::pair{ beside.x, beside.z }));
							if (const auto here = cells.find(cellKeyOf(blockOf(beside.x), blockOf(beside.z))); here != cells.end() && !taken)
								for (const std::uint32_t c : here->second)
									taken = taken || (q[c].x == beside.x && q[c].z == beside.z);
							if (taken && !(beside.x == q[a].x && beside.z == q[a].z) && !(beside.x == q[b].x && beside.z == q[b].z))
							{
								other += step;
								break;
							}
						}
						const Q at = axis == 0 ? Q{ line, other } : Q{ other, line };
						if ((at.x == q[a].x && at.z == q[a].z) || (at.x == q[b].x && at.z == q[b].z))
							continue;
						const double t = (double)(at.x - q[a].x) * (double)dx + (double)(at.z - q[a].z) * (double)dz;
						if (t <= 0 || t >= len2)
							continue;
						double y = m.vertices[a][1] + (m.vertices[b][1] - m.vertices[a][1]) * t / len2;
						if (double onOther = 0; onGround && !otherAt((double)at.x * cell, (double)at.z * cell, y, onOther))
							y = groundY((double)at.x * cell, (double)at.z * cell);
						else if (onGround)
							y = onOther;
						// (a corner the edge is already led through on this line is its crossing: the other mesh's, on a doorway edge)
						bool have = false;
						for (const auto& [ft, fv] : found)
							have = have || co(fv, axis) == line;
						if (have)
							continue;
						const std::uint32_t v = cornerAt(at, y, stats.onTileLine);
						found.push_back({ t, v });
					}
				}
				if (found.empty())
					continue;
				// Corners at one distance along the edge (one each side of it: 18,35 at -62532, 14652, two corners 3 lattice steps up the two tile
				// lines from the tile corner, the edge on the diagonal) go in lattice order along the run from its lower end, so the face that holds
				// the edge the other way takes them in the other order and the two stay opposites. By the vertex id instead, both took them in one
				// order and the edges crossed: two faces over each other (0.016 u2, kenshi-ffmi.144).
				const bool forward = std::pair{ q[a].x, q[a].z } < std::pair{ q[b].x, q[b].z };
				std::sort(found.begin(), found.end(), [&](const auto& l, const auto& r)
				{
					if (l.first != r.first)
						return l.first < r.first;
					const auto kl = std::pair{ q[l.second].x, q[l.second].z }, kr = std::pair{ q[r.second].x, q[r.second].z };
					if (kl != kr)
						return forward ? kl < kr : kr < kl;
					return l.second < r.second;
				});
				std::int64_t lastX = q[a].x, lastZ = q[a].z;
				for (const auto& [t, v0] : found)
				{
					if (q[v0].x == lastX && q[v0].z == lastZ)
						continue;	// a second corner over the one just taken (another layer's)
					std::uint32_t v = v0;
					// (a corner made here on a ground edge is the ground's own height: not moved back onto the edge's plane)
					const double y = onGround && v0 >= nv ? m.vertices[v0][1] : m.vertices[a][1] + (m.vertices[b][1] - m.vertices[a][1]) * t / len2;
					if (std::fabs(m.vertices[v0][1] - y) > meetOf(r.face, v0))
					{
						const auto [it, fresh] = over.try_emplace({ q[v0].x, q[v0].z, std::llround(y * 1e3) }, (std::uint32_t)m.vertices.size());
						if (fresh)
						{
							m.vertices.push_back({ m.vertices[v0][0], y, m.vertices[v0][2] });
							q.push_back(q[v0]);
						}
						v = it->second;
					}
					lastX = q[v0].x;
					lastZ = q[v0].z;
					const std::int32_t whole = c.back().old >= 0 ? c.back().old : c.back().parent;
					c.back().old = -1;
					c.back().parent = whole;
					c.push_back({ v, -1, from.linked, from.flags, from.paired, v, whole });
					++stats.inserted;
					cut = true;
				}
			}
			if (!cut)
			{
				next.push_back(std::move(r));
				continue;
			}
			any = true;
			std::vector<std::vector<Corner>> made;
			tidy(std::move(c), made);
			stats.pinched += made.size() > 1;
			for (std::vector<Corner>& one : made)
				next.push_back({ std::move(one), r.face });
		}
		rings = std::move(next);
		if (!any && round > 0)
			break;
	}
	// A ring that turned over (kenshi-k16.7.307). A face narrower than a step whose corner ends on the far side of its own edge has the area of
	// its neighbours' overlap: dropped as it is, the faces either side of it lie over each other there. The corner is a point of that edge: the
	// edge is led through it in every ring that runs it (either way), so the ring closes to nothing and its neighbours meet on one line.
	for (int round = 0; round < 8; ++round)
	{
		std::map<std::array<std::int64_t, 4>, std::uint32_t> lead;	// the run (lower end first) -> the corner it is led through
		for (const Ring& r : rings)
		{
			const std::int64_t twice = twiceArea(r.c);
			if (twice == 0 || (twice < 0) == (sign[r.face] < 0))
				continue;
			const std::size_t n = r.c.size();
			double nearest = 1e300;
			std::array<std::size_t, 2> pick{ n, n };
			for (std::size_t k = 0; k < n; ++k)
				for (std::size_t i = 0; i < n; ++i)
				{
					const std::uint32_t v = r.c[k].v, a = r.c[i].v, b = r.c[(i + 1) % n].v;
					if (same(v, a) || same(v, b) || same(a, b))
						continue;
					const double dx = (double)(q[b].x - q[a].x), dz = (double)(q[b].z - q[a].z), px = (double)(q[v].x - q[a].x), pz = (double)(q[v].z - q[a].z);
					const double t = std::clamp((px * dx + pz * dz) / (dx * dx + dz * dz), 0.0, 1.0);
					const double apart = std::hypot(px - t * dx, pz - t * dz);
					if (apart < nearest)
					{
						nearest = apart;
						pick = { k, i };
					}
				}
			if (pick[0] == n)
				continue;
			const std::uint32_t a = r.c[pick[1]].v, b = r.c[(pick[1] + 1) % n].v;
			const bool swap = std::pair{ q[b].x, q[b].z } < std::pair{ q[a].x, q[a].z };
			lead.try_emplace({ q[swap ? b : a].x, q[swap ? b : a].z, q[swap ? a : b].x, q[swap ? a : b].z }, r.c[pick[0]].v);
		}
		if (lead.empty())
			break;
		std::vector<Ring> next;
		for (Ring& r : rings)
		{
			std::vector<Corner> c;
			bool cut = false;
			for (std::size_t k = 0; k < r.c.size(); ++k)
			{
				const Corner& from = r.c[k];
				const std::uint32_t a = from.v, b = r.c[(k + 1) % r.c.size()].v;
				c.push_back(from);
				const bool swap = std::pair{ q[b].x, q[b].z } < std::pair{ q[a].x, q[a].z };
				const auto it = lead.find({ q[swap ? b : a].x, q[swap ? b : a].z, q[swap ? a : b].x, q[swap ? a : b].z });
				if (it == lead.end())
					continue;
				// at the edge's own height there (the corner itself where it is within `meet` of that)
				const std::uint32_t v0 = it->second;
				const double dx = (double)(q[b].x - q[a].x), dz = (double)(q[b].z - q[a].z);
				const double t = std::clamp(((double)(q[v0].x - q[a].x) * dx + (double)(q[v0].z - q[a].z) * dz) / (dx * dx + dz * dz), 0.0, 1.0);
				const double y = m.vertices[a][1] + (m.vertices[b][1] - m.vertices[a][1]) * t;
				std::uint32_t v = v0;
				if (std::fabs(m.vertices[v0][1] - y) > meetOf(r.face, v0))
				{
					const auto [at, fresh] = over.try_emplace({ q[v0].x, q[v0].z, std::llround(y * 1e3) }, (std::uint32_t)m.vertices.size());
					if (fresh)
					{
						m.vertices.push_back({ m.vertices[v0][0], y, m.vertices[v0][2] });
						q.push_back(q[v0]);
					}
					v = at->second;
				}
				const std::int32_t whole = c.back().old >= 0 ? c.back().old : c.back().parent;
				c.back().old = -1;
				c.back().parent = whole;
				c.push_back({ v, -1, from.linked, from.flags, from.paired, v, whole });
				cut = true;
			}
			if (!cut)
			{
				next.push_back(std::move(r));
				continue;
			}
			++stats.turned;
			std::vector<std::vector<Corner>> made;
			tidy(std::move(c), made);
			for (std::vector<Corner>& one : made)
				next.push_back({ std::move(one), r.face });
		}
		rings = std::move(next);
	}
	// A sliver that lies over its neighbour's corner (kenshi-k16.7.306): a triangle x, y, z whose edges x -> y and y -> z another face runs too, the
	// same way round, through its own corner y. The generator leaves such pairs (a cut piece a hundredth of a unit wide beside the piece it was cut
	// from, one corner apart from it; on the lattice the sliver is a step wide and the two lie over each other over its whole area). The other
	// face's corner goes: it runs x -> z, the chord, against the sliver's third edge, and the two are neighbours, not copies. A face that is the
	// sliver again, corner for corner, goes whole.
	for (bool again = true; again;)
	{
		again = false;
		std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> ringsAt;	// corner -> the rings that hold it
		for (std::uint32_t ri = 0; ri < rings.size(); ++ri)
			for (const Corner& c : rings[ri].c)
				ringsAt[c.v].push_back(ri);
		for (std::uint32_t ti = 0; ti < rings.size(); ++ti)
		{
			std::vector<Corner>& t = rings[ti].c;
			if (t.size() != 3 || twiceArea(t) == 0)
				continue;
			for (std::size_t k = 0; k < 3; ++k)
			{
				const std::uint32_t x = t[k].v, y = t[(k + 1) % 3].v, z = t[(k + 2) % 3].v;
				for (const std::uint32_t ri : ringsAt[y])
				{
					std::vector<Corner>& r = rings[ri].c;
					const std::size_t n = r.size();
					std::size_t at = n;
					for (std::size_t i = 0; i < n && ri != ti; ++i)
						if (r[i].v == y && r[(i + n - 1) % n].v == x && r[(i + 1) % n].v == z)
							at = i;
					if (at == n || (twiceArea(r) < 0) != (twiceArea(t) < 0))
						continue;
					// the sliver's two edges stand for the other face's from here on: what was paired across those is paired across these
					t[k].paired = t[k].paired || r[(at + n - 1) % n].paired;
					t[(k + 1) % 3].paired = t[(k + 1) % 3].paired || r[at].paired;
					if (n == 3)
					{
						r.clear();
					} else {
						Corner& from = r[(at + n - 1) % n];
						from.old = -1;
						from.linked = false;
						from.paired = true;
						t[(k + 2) % 3].paired = true;
						r.erase(r.begin() + (std::ptrdiff_t)at);
					}
					++stats.earsCut;
					again = true;
					break;
				}
				if (again)
					break;
			}
			if (again)
				break;
		}
		std::erase_if(rings, [](const Ring& r) { return r.c.empty(); });
	}
	// the mesh again: a ring with no area or wound against its face goes
	native::Mesh out = m;
	out.faces.clear();
	out.edges.clear();
	std::vector<std::int32_t> newOf(m.edges.size(), -1), faceOfNew;
	std::unordered_map<std::int32_t, std::vector<std::int32_t>> partsOf;	// a linked old edge -> the edges it became (itself, or its parts), in order along it
	for (const Ring& r : rings)
	{
		const std::int64_t twice = twiceArea(r.c);
		if (twice == 0 || (twice < 0) != (sign[r.face] < 0))
		{
			++(twice == 0 ? stats.dropped : stats.flipped);
			continue;
		}
		native::Face face = m.faces[r.face];
		face.startEdge = (std::uint32_t)out.edges.size();
		face.numEdges = (std::uint16_t)r.c.size();
		for (std::size_t k = 0; k < r.c.size(); ++k)
		{
			native::Edge e;
			e.a = r.c[k].v;
			e.b = r.c[(k + 1) % r.c.size()].v;
			e.linked = r.c[k].linked;
			e.flags = r.c[k].flags;
			// an old edge that still runs between its two corners keeps its opposite, if that one does too
			if (r.c[k].old >= 0 && rep[m.edges[r.c[k].old].b] == e.b)
			{
				newOf[r.c[k].old] = (std::int32_t)out.edges.size();
				e.oppositeEdge = m.edges[r.c[k].old].oppositeEdge;
			}
			if (const std::int32_t whole = r.c[k].old >= 0 ? r.c[k].old : r.c[k].parent; whole >= 0 && m.edges[(std::size_t)whole].oppositeEdge >= 0)
				partsOf[whole].push_back((std::int32_t)out.edges.size());
			faceOfNew.push_back((std::int32_t)out.faces.size());
			out.edges.push_back(e);
		}
		out.faces.push_back(face);
	}
	for (native::Edge& e : out.edges)
	{
		const std::int32_t to = e.oppositeEdge >= 0 ? newOf[(std::size_t)e.oppositeEdge] : -1;
		e.oppositeEdge = to;
		e.oppositeFace = to >= 0 ? faceOfNew[(std::size_t)to] : -1;
	}
	for (std::size_t k = 0; k < out.edges.size(); ++k)
	{
		// one whose opposite went: mutual or nothing
		native::Edge& e = out.edges[k];
		if (e.oppositeEdge >= 0 && out.edges[(std::size_t)e.oppositeEdge].oppositeEdge != (std::int32_t)k)
			e.oppositeEdge = e.oppositeFace = -1;
	}
	// what lost its opposite here pairs with the edge that runs back over its two corners
	{
		std::vector<uint8_t> was(out.edges.size(), 0);	// had an opposite coming in, or is a part of an edge that had: never a wall
		std::size_t k = 0;
		for (const Ring& r : rings)
		{
			const std::int64_t twice = twiceArea(r.c);
			if (twice == 0 || (twice < 0) != (sign[r.face] < 0))
				continue;
			for (std::size_t i = 0; i < r.c.size(); ++i, ++k)
				was[k] = r.c[i].paired && !r.c[i].linked;
		}
		std::unordered_map<uint64_t, std::int32_t> open;
		for (std::size_t i = 0; i < out.edges.size(); ++i)
		{
			native::Edge& e = out.edges[i];
			if (e.oppositeEdge >= 0 || !was[i])
				continue;
			const auto o = open.find(((uint64_t)e.b << 32) | e.a);
			if (o != open.end() && out.edges[(std::size_t)o->second].oppositeEdge < 0 && faceOfNew[(std::size_t)o->second] != faceOfNew[i])
			{
				native::Edge& other = out.edges[(std::size_t)o->second];
				e.oppositeEdge = o->second;
				e.oppositeFace = faceOfNew[(std::size_t)o->second];
				other.oppositeEdge = (std::int32_t)i;
				other.oppositeFace = faceOfNew[i];
			} else {
				open[((uint64_t)e.a << 32) | e.b] = (std::int32_t)i;
			}
		}
		// and what is still open, with the edge that runs back over its two lattice points at another height (within the edge matcher's 5 u step, the
		// nearest): the two sides of a spike that went, or an edge whose end is now the other corner on its point
		std::map<std::array<std::int64_t, 4>, std::vector<std::int32_t>> openAt;
		for (std::size_t i = 0; i < out.edges.size(); ++i)
			if (out.edges[i].oppositeEdge < 0 && was[i])
				openAt[{ q[out.edges[i].a].x, q[out.edges[i].a].z, q[out.edges[i].b].x, q[out.edges[i].b].z }].push_back((std::int32_t)i);
		for (std::size_t i = 0; i < out.edges.size(); ++i)
		{
			native::Edge& e = out.edges[i];
			if (e.oppositeEdge >= 0 || !was[i])
				continue;
			const auto back = openAt.find({ q[e.b].x, q[e.b].z, q[e.a].x, q[e.a].z });
			if (back == openAt.end())
				continue;
			std::int32_t best = -1;
			double apart = 5.0;
			for (const std::int32_t j : back->second)
			{
				const native::Edge& o = out.edges[(std::size_t)j];
				const double d = std::max(std::fabs(m.vertices[o.b][1] - m.vertices[e.a][1]), std::fabs(m.vertices[o.a][1] - m.vertices[e.b][1]));
				if (o.oppositeEdge < 0 && faceOfNew[(std::size_t)j] != faceOfNew[i] && d <= apart)
				{
					apart = d;
					best = j;
				}
			}
			if (best < 0)
				continue;
			native::Edge& other = out.edges[(std::size_t)best];
			e.oppositeEdge = best;
			e.oppositeFace = faceOfNew[(std::size_t)best];
			other.oppositeEdge = (std::int32_t)i;
			other.oppositeFace = faceOfNew[i];
			++stats.pairedAcross;
		}
	}
	// The tile (column, row) an edge part lies in, by its midpoint: latticeMesh cuts every edge at the tile lines, so a part lies in one tile (the faces are
	// cut later, in nativeTiles, so a face's tile is not known here). A pair across a tile line is a border in Detour, never an internal link (recipe 103),
	// so the re-pairing below joins parts of the same tile only (kenshi-k16.7.365).
	const auto tileOfPart = [&](std::int32_t k)
	{
		const auto& a = m.vertices[out.edges[(std::size_t)k].a];
		const auto& b = m.vertices[out.edges[(std::size_t)k].b];
		return std::pair<std::int64_t, std::int64_t>(tiles.size > 0 ? (std::int64_t)std::floor(((a[0] + b[0]) * 0.5 - tiles.x0) / tiles.size) : 0, tiles.size > 0 ? (std::int64_t)std::floor(((a[2] + b[2]) * 0.5 - tiles.z0) / tiles.size) : 0);
	};
	// A linked seam cut into the same number of parts on both sides, at different lattice points (its two edges ended a few hundredths apart, so each
	// cut put its corner on its own line), has lost its link part by part. The parts pair in order, as declared opposites, when their ends are within
	// kSeamReach in xz and the edge matcher's 5 u step in height (kenshi-k16.7.350: a deck's riser seam, 61 u long, ends 0.06 u apart, was cut at a tile
	// line and the deck closed there; kenshi-k16.7.365: a whole top linked to a ramp's top at a 0.38 u step lost its link at the tile line the same way,
	// and the walkway behind it was cut as unreachable, 30,15).
	{
		constexpr double kSeamReach = 0.1, kSeamStep = 5.0;
		const auto apart = [&](std::uint32_t u, std::uint32_t w)
		{
			return std::hypot(m.vertices[u][0] - m.vertices[w][0], m.vertices[u][2] - m.vertices[w][2]) > kSeamReach || std::fabs(m.vertices[u][1] - m.vertices[w][1]) > kSeamStep;
		};
		for (const auto& [oldEdge, parts] : partsOf)
		{
			const std::int32_t across = m.edges[(std::size_t)oldEdge].oppositeEdge;
			const auto other = partsOf.find(across);
			if (across < oldEdge || other == partsOf.end() || other->second.size() != parts.size() || parts.size() < 2)
				continue;	// once per pair; a part count that differs is not a seam cut the same way
			for (std::size_t i = 0; i < parts.size(); ++i)
			{
				const std::int32_t j = other->second[parts.size() - 1 - i];
				native::Edge& e = out.edges[(std::size_t)parts[i]];
				native::Edge& o = out.edges[(std::size_t)j];
				if (e.oppositeEdge >= 0 || o.oppositeEdge >= 0 || faceOfNew[(std::size_t)parts[i]] == faceOfNew[(std::size_t)j] || tileOfPart(parts[i]) != tileOfPart(j) || apart(e.a, o.b) || apart(e.b, o.a))
					continue;
				e.oppositeEdge = j;
				e.oppositeFace = faceOfNew[(std::size_t)j];
				o.oppositeEdge = parts[i];
				o.oppositeFace = faceOfNew[(std::size_t)parts[i]];
				++stats.pairedAcross;
			}
		}
	}
	// The same seam with a different number of parts (a tile line crosses one edge a hair from its end and the other not at all: 52,53 ramp top over
	// the ground, kenshi-k16.7.365) pairs the parts that still run back along each other: over the edge matcher's 2 u in xz and 5 u in height, at least
	// half of the shorter one's length in common. A part with no such partner stays open, as before.
	{
		constexpr double kReach = 2.0, kStep = 5.0;
		// the part i of a linked edge pairs with the part of `others` that runs back along it, if one does
		const auto repair = [&](const std::int32_t i, const std::vector<std::int32_t>& others)
		{
			native::Edge& e = out.edges[(std::size_t)i];
			if (e.oppositeEdge >= 0)
				return;
			const auto& a0 = m.vertices[e.a];
			const auto& a1 = m.vertices[e.b];
			const double dx = a1[0] - a0[0], dz = a1[2] - a0[2], len = std::hypot(dx, dz);
			if (len < 1e-9)
				return;
			std::int32_t best = -1;
			double most = 0;
			for (const std::int32_t j : others)
			{
				const native::Edge& o = out.edges[(std::size_t)j];
				if (o.oppositeEdge >= 0 || faceOfNew[(std::size_t)j] == faceOfNew[(std::size_t)i] || tileOfPart(j) != tileOfPart(i))
					continue;
				const auto& b0 = m.vertices[o.a];
				const auto& b1 = m.vertices[o.b];
				const double ex = b1[0] - b0[0], ez = b1[2] - b0[2], olen = std::hypot(ex, ez);
				if (olen < 1e-9 || dx * ex + dz * ez >= 0)
					continue;
				const double t0 = ((b1[0] - a0[0]) * dx + (b1[2] - a0[2]) * dz) / len, t1 = ((b0[0] - a0[0]) * dx + (b0[2] - a0[2]) * dz) / len;
				const double shared = std::min(len, std::max(t0, t1)) - std::max(0.0, std::min(t0, t1));
				bool near = shared >= 0.5 * std::min(len, olen);
				for (const auto& v : { b0, b1 })
					near = near && std::fabs((v[0] - a0[0]) * dz - (v[2] - a0[2]) * dx) / len <= kReach;
				if (near && std::fabs((a0[1] + a1[1] - b0[1] - b1[1]) * 0.5) <= kStep && shared > most)
				{
					most = shared;
					best = j;
				}
			}
			if (best < 0)
				return;
			native::Edge& o = out.edges[(std::size_t)best];
			e.oppositeEdge = best;
			e.oppositeFace = faceOfNew[(std::size_t)best];
			o.oppositeEdge = i;
			o.oppositeFace = faceOfNew[(std::size_t)i];
			++stats.pairedAcross;
		};
		for (const auto& [oldEdge, parts] : partsOf)
		{
			const std::int32_t across = m.edges[(std::size_t)oldEdge].oppositeEdge;
			const auto other = partsOf.find(across);
			if (across < oldEdge || other == partsOf.end())
				continue;
			for (const std::int32_t i : parts)
				repair(i, other->second);
		}
		// A ring that went out and back over one run (a top's sliver a hundredth of a unit wide, its edge linked to the ground along a stretch of the
		// top's own edge: rounded to the lattice the two edges are a spike) leaves what lay across its two edges side by side: those pair, part with part
		// as above (kenshi-k16.7.367: 28,39's ramp tops were cut as unreachable, their one link to the ground was on such a spike).
		for (const auto& [a, b] : collapsed)
		{
			const std::int32_t across = a >= 0 ? m.edges[(std::size_t)a].oppositeEdge : -1, back = b >= 0 ? m.edges[(std::size_t)b].oppositeEdge : -1;
			const auto first = partsOf.find(across), second = partsOf.find(back);
			if (across < 0 || back < 0 || first == partsOf.end() || second == partsOf.end())
				continue;
			for (const std::int32_t i : first->second)
				repair(i, second->second);
		}
	}
	// A pair whose two parts lie in two tiles (neither along a tile line) is no link Detour can hold (kenshi-ffmi.144): a step across a riser gap that
	// runs beside a tile line, its top's edge on one side and the ground's on the other (52,52 at 96471, 92927: 1.3 u apart over the line z 92928, a
	// 0.75 u part), is never cut by the line, so it kept its declared opposite. It is a wall of its own tile; counted.
	for (std::size_t i = 0; i < out.edges.size(); ++i)
	{
		native::Edge& e = out.edges[i];
		if (tiles.size <= 0 || e.oppositeEdge < 0 || (std::size_t)e.oppositeEdge < i)
			continue;
		native::Edge& o = out.edges[(std::size_t)e.oppositeEdge];
		if (onOneTileLine(m.vertices[e.a], m.vertices[e.b]) || onOneTileLine(m.vertices[o.a], m.vertices[o.b]) || tileOfPart((std::int32_t)i) == tileOfPart(e.oppositeEdge))
			continue;
		o.oppositeEdge = o.oppositeFace = -1;
		e.oppositeEdge = e.oppositeFace = -1;
		++stats.acrossTile;
	}
	m = std::move(out);
	for (const native::Face& f : m.faces)
		stats.areaOut += std::fabs(faceArea(f));
	for (const auto& [key, list] : onLine)
		stats.lineAt.push_back(key);
	return stats;
}

std::size_t oppositeAsymmetry(const native::Mesh& m)
{
	std::vector<std::int32_t> faceOf(m.edges.size(), -1);
	for (std::size_t f = 0; f < m.faces.size(); ++f)
		for (std::uint32_t k = m.faces[f].startEdge; k < m.faces[f].startEdge + m.faces[f].numEdges && k < m.edges.size(); ++k)
			faceOf[k] = (std::int32_t)f;
	std::size_t bad = 0;
	for (std::size_t e = 0; e < m.edges.size(); ++e)
	{
		const std::int32_t o = m.edges[e].oppositeEdge;
		if (o >= 0 && ((std::size_t)o >= m.edges.size() || m.edges[(std::size_t)o].oppositeEdge != (std::int32_t)e || faceOf[(std::size_t)o] != m.edges[e].oppositeFace))
			++bad;
	}
	return bad;
}

std::size_t dropCollinearWallVertices(native::Mesh& m, double tol, double tolY, const TileLines& tiles)
{
	const auto onTileLine = [&](const std::array<double, 3>& v)
	{
		return tiles.size > 0 && (std::remainder(v[0] - tiles.x0, tiles.size) == 0 || std::remainder(v[2] - tiles.z0, tiles.size) == 0);
	};
	std::vector<std::uint16_t> holders(m.vertices.size(), 0);
	for (const native::Edge& e : m.edges)
		++holders[e.a];	// every face has one edge starting at each of its vertices
	std::vector<std::uint8_t> drop(m.edges.size(), 0);	// the edge ending at a dropped vertex
	std::size_t dropped = 0;
	for (const native::Face& f : m.faces)
	{
		if (f.top)	// a top's drop opened shared edges in knav_cutover (+1 / +6 / +6 on its three zones): the tops keep theirs (their link matcher reads the outline)
			continue;
		std::uint32_t keep = f.numEdges;
		for (std::uint32_t k = 0; k < f.numEdges && keep > 3; ++k)
		{
			const std::uint32_t e1 = f.startEdge + k, e2 = f.startEdge + (k + 1) % f.numEdges;
			const std::uint32_t pe = f.startEdge + (k + f.numEdges - 1) % f.numEdges;
			if (!m.wall(e1) || !m.wall(e2) || drop[e1] || drop[e2] || drop[pe] || holders[m.edges[e2].a] != 1)
				continue;
			const auto& a = m.vertices[m.edges[e1].a], & b = m.vertices[m.edges[e2].a], & c = m.vertices[m.edges[e2].b];
			const double len = std::hypot(c[0] - a[0], c[2] - a[2]);
			if (len < 1e-9 || onTileLine(b))
				continue;
			const double dx = (c[0] - a[0]) / len, dz = (c[2] - a[2]) / len;
			const double t = (b[0] - a[0]) * dx + (b[2] - a[2]) * dz;
			if (t <= 0 || t >= len || std::fabs((b[0] - a[0]) * dz - (b[2] - a[2]) * dx) > tol || std::fabs(b[1] - (a[1] + (c[1] - a[1]) * t / len)) > tolY)
				continue;
			drop[e1] = 1;	// e1 (a -> b) is merged with e2 (b -> c): the merged edge is e2's slot, starting at a
			--keep;
			++dropped;
		}
	}
	if (dropped == 0)
		return 0;
	native::Mesh out = m;
	out.faces.clear();
	out.edges.clear();
	std::vector<std::int32_t> remap(m.edges.size(), -1);
	for (const native::Face& f : m.faces)
	{
		native::Face nf = f;
		nf.startEdge = (std::uint32_t)out.edges.size();
		nf.numEdges = 0;
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
		{
			const std::uint32_t e = f.startEdge + k;
			if (drop[e])
				continue;
			remap[e] = (std::int32_t)out.edges.size();
			native::Edge ne = m.edges[e];
			const std::uint32_t pe = f.startEdge + (k + f.numEdges - 1) % f.numEdges;
			if (drop[pe])
				ne.a = m.edges[pe].a;	// starts where the dropped edge did
			out.edges.push_back(ne);
			++nf.numEdges;
		}
		out.faces.push_back(nf);
	}
	for (native::Edge& e : out.edges)
		if (e.oppositeEdge >= 0)
			e.oppositeEdge = remap[e.oppositeEdge];
	m = std::move(out);
	return dropped;
}

Material materialOfLabel(const std::string& label)
{
	return label == "foliage" ? Material::Foliage : label.rfind("feature @", 0) == 0 ? Material::Feature : Material::Building;
}

std::vector<Material> wallMaterials(const native::Mesh& m, const std::vector<Cutter>& cutters, const Params& params, std::vector<int>* owner)
{
	std::vector<PreparedCutter> pcs;
	for (const Cutter& c : cutters)
		pcs.push_back(prepare(c));
	std::vector<Material> out(m.edges.size(), Material::Terrain);
	if (owner)
		owner->assign(m.edges.size(), -1);
	std::vector<double> hits;
	std::vector<int> near;
	for (const native::Face& f : m.faces)
	{
		P2 mid = { 0, 0 };
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
		{
			const auto& v = m.vertices[m.edges[f.startEdge + k].a];
			mid[0] += v[0] / f.numEdges;
			mid[1] += v[2] / f.numEdges;
		}
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
		{
			const std::uint32_t e = f.startEdge + k;
			if (!m.wall(e))
				continue;
			const auto& A = m.vertices[m.edges[e].a], & B = m.vertices[m.edges[e].b];
			const double dx = B[0] - A[0], dz = B[2] - A[2], len = std::hypot(dx, dz);
			if (len < 1e-9)
				continue;
			double nx = -dz / len, nz = dx / len;
			const P2 c = { (A[0] + B[0]) / 2, (A[2] + B[2]) / 2 };
			if (nx * (mid[0] - c[0]) + nz * (mid[1] - c[1]) > 0)
			{
				nx = -nx;
				nz = -nz;
			}
			const double y = (A[1] + B[1]) / 2;
			for (const PreparedCutter& pc : pcs)
			{
				if (pc.src->prebuilt && !f.top)
					continue;
				const bool topHit = f.top;
				const P2 q = topHit ? P2{ c[0] - 0.05 * nx, c[1] - 0.05 * nz } : P2{ c[0] + 0.05 * nx, c[1] + 0.05 * nz };
				if (!pc.box.contains(q) || (topHit && pc.src->top == Cutter::Top::None))
					continue;
				hitsAt(pc, q, hits, near);
				bool hit = false;
				if (topHit)
					for (const double h : hits)
						hit = hit || std::fabs(h - y) < 1.0;
				else
					hit = cutterDrops(pc, q, y, params.cutBase, params.characterHeight, hits);
				if (hit)
				{
					out[e] = materialOfLabel(pc.src->label);
					if (owner)
						(*owner)[e] = (int)(&pc - pcs.data());
					break;
				}
			}
		}
	}
	return out;
}

void wallStripsGiveWay(std::vector<Cutter>& cutters)
{
	for (Cutter& strip : cutters)
	{
		if (!strip.prebuilt || strip.top == Cutter::Top::None || strip.label != "wallstrip")
			continue;
		for (const Cutter& other : cutters)
		{
			if (other.top == Cutter::Top::None || other.label == "wallstrip" || other.carve || other.max[0] < strip.min[0] || other.min[0] > strip.max[0]
				|| other.max[2] < strip.min[2] || other.min[2] > strip.max[2] || other.max[1] < strip.min[1] || other.min[1] > strip.max[1] + kTopMergeHeight)
				continue;
			std::vector<std::array<double, 3>> kept;
			for (std::size_t t = 0; t + 2 < strip.tris.size(); t += 3)
				for (const std::vector<std::array<double, 3>>& piece : freeOf({ strip.tris[t], strip.tris[t + 1], strip.tris[t + 2] }, other.tris, kTopRayStart, kTopMergeHeight, !other.prebuilt))
					for (std::size_t i = 1; i + 1 < piece.size(); ++i)
					{
						if (std::fabs(cross2(piece[0], piece[i], piece[i + 1])) < 1e-6)
							continue;
						const bool turn = cross2(piece[0], piece[i], piece[i + 1]) > 0;	// up-facing is cross2 < 0 (tops())
						kept.insert(kept.end(), { piece[0], piece[turn ? i + 1 : i], piece[turn ? i : i + 1] });
					}
			strip.tris = std::move(kept);
		}
	}
}

Cutter zoneSideCutter(const native::Mesh& m, const std::string& label)
{
	Cutter c;
	c.top = Cutter::Top::Zone;
	c.prebuilt = true;
	c.label = label;
	c.min = { 1e300, 1e300, 1e300 };
	c.max = { -1e300, -1e300, -1e300 };
	for (const native::Face& f : m.faces)
	{
		for (std::uint32_t k = 1; k + 1 < f.numEdges; ++k)
		{
			std::array<std::array<double, 3>, 3> t = { m.vertices[m.edges[f.startEdge].a], m.vertices[m.edges[f.startEdge + k].a], m.vertices[m.edges[f.startEdge + k + 1].a] };
			if (cross2(t[0], t[1], t[2]) > 0)	// up-facing is cross2 < 0 (tops())
				std::swap(t[1], t[2]);
			for (const auto& p : t)
			{
				c.tris.push_back(p);
				for (int i = 0; i < 3; ++i)
				{
					c.min[i] = std::min(c.min[i], p[i]);
					c.max[i] = std::max(c.max[i], p[i]);
				}
			}
		}
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
		{
			const native::Edge& e = m.edges[f.startEdge + k];
			if (e.linked && e.oppositeEdge < 0)
				c.seam.push_back({ m.vertices[e.a], m.vertices[e.b] });
		}
	}
	return c;
}

Cutter interiorFloorCutter(const native::Mesh& interior, const std::string& label, double reach, const std::vector<std::array<float, 4>>* hull, double outsideReach)
{
	// The interior's floor as a slab 2 x `reach` thick: a surface `reach` over each floor triangle and one `reach` under it, so the span rule takes
	// out the ground up to reach - cutBase over the floor. A floor buried under the terrain by less than that left the ground over it, folded on
	// it (14,35 after recipe 130: kenshi-k16.7.420).
	Cutter c;
	c.label = label;
	c.min = { 1e300, 1e300, 1e300 };
	c.max = { -1e300, -1e300, -1e300 };
	for (const native::Face& f : interior.faces)
		for (std::uint32_t k = 0; k < f.numEdges; ++k)
			if (const native::Edge& e = interior.edges[f.startEdge + k]; e.oppositeEdge < 0 && e.linked)
				c.outline.push_back({ interior.vertices[e.a], interior.vertices[e.b] });
	for (const native::Face& f : interior.faces)
		for (std::uint32_t k = 1; k + 1 < f.numEdges; ++k)
		{
			std::array<std::array<double, 3>, 3> t = { interior.vertices[interior.edges[f.startEdge].a], interior.vertices[interior.edges[f.startEdge + k].a],
				interior.vertices[interior.edges[f.startEdge + k + 1].a] };
			double r = reach;
			if (hull != nullptr)
				for (const auto& p : t)
					for (const std::array<float, 4>& pl : *hull)
						if (pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] > pl[3] + 0.1)
							r = std::max(r, outsideReach);
			for (const double dy : { r, -r })
				for (const auto& p : t)
				{
					c.tris.push_back({ p[0], p[1] + dy, p[2] });
					for (int i = 0; i < 3; ++i)
					{
						c.min[i] = std::min(c.min[i], c.tris.back()[i]);
						c.max[i] = std::max(c.max[i], c.tris.back()[i]);
					}
				}
		}
	return c;
}

// The sea: the exe's one water plane at y = 100 (docs/reference/WATER.md), and the original's ground over a basin is that plane: the shipped meshes are one flat
// y = 100.0 over every lake and sea (zone 21,41: 6.0 M u2 of 16.7 M, terrain 93-96 under it), and its ground height for a placement and for a nav seed is
// max(100, terrain) (kinspect findings/rwh275_placement_ground_height.md, navseed_static.md). The grid is clamped to it (kenshi-k16.7.313; GROUND_NAVGEN.md TQ1).
using kworld::kSeaLevel;

Grid makeGrid(const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1, int stride)
{
	// the original's zone height grid: fullmap.tif every `stride` samples (2: 129 x 129 per zone, 36 u; docs/reference/FOLIAGE_EXE.md)
	const int k = std::max(1, stride);
	const double s = kworld::kHeightmapSpacing * k;
	const int lastX = (terrain.sampleCountX() - 1) / k, lastZ = (terrain.sampleCountZ() - 1) / k;
	const int c0 = std::max(0, static_cast<int>(std::floor((x0 - kworld::kWorldMin) / s))), r0 = std::max(0, static_cast<int>(std::floor((z0 - kworld::kWorldMin) / s)));
	const int c1 = std::min(lastX, static_cast<int>(std::ceil((x1 - kworld::kWorldMin) / s)));
	const int r1 = std::min(lastZ, static_cast<int>(std::ceil((z1 - kworld::kWorldMin) / s)));
	Grid g;
	g.nx = c1 - c0 + 1;
	g.nz = r1 - r0 + 1;
	g.x0 = kworld::kWorldMin + c0 * s;
	g.z0 = kworld::kWorldMin + r0 * s;
	g.step = s;
	g.y.resize(static_cast<std::size_t>(g.nx) * g.nz);
	for (int j = 0; j < g.nz; ++j)
		for (int i = 0; i < g.nx; ++i)
			g.y[static_cast<std::size_t>(j) * g.nx + i] = std::max(kSeaLevel, static_cast<double>(terrain.sampleHeight((c0 + i) * k, (r0 + j) * k)));
	if (k % 2 == 0)
	{
		g.half.resize(static_cast<std::size_t>(2 * g.nx - 1) * (2 * g.nz - 1));
		for (int j = 0; j < 2 * g.nz - 1; ++j)
			for (int i = 0; i < 2 * g.nx - 1; ++i)
				g.half[static_cast<std::size_t>(j) * (2 * g.nx - 1) + i] = std::max(kSeaLevel, static_cast<double>(terrain.sampleHeight(c0 * k + i * (k / 2), r0 * k + j * (k / 2))));
		// the contour ground's samples: the half samples and one more round them (kenshi-ffmi.144)
		const int h = k / 2;
		const int fi0 = std::max(0, c0 * k - h), fj0 = std::max(0, r0 * k - h);
		const int fi1 = std::min((terrain.sampleCountX() - 1) / h * h, (c0 + g.nx - 1) * k + h), fj1 = std::min((terrain.sampleCountZ() - 1) / h * h, (r0 + g.nz - 1) * k + h);
		g.fineNx = (fi1 - fi0) / h + 1;
		g.fineNz = (fj1 - fj0) / h + 1;
		g.fineX0 = kworld::kWorldMin + fi0 * kworld::kHeightmapSpacing;
		g.fineZ0 = kworld::kWorldMin + fj0 * kworld::kHeightmapSpacing;
		g.fine.resize(static_cast<std::size_t>(g.fineNx) * g.fineNz);
		for (int j = 0; j < g.fineNz; ++j)
			for (int i = 0; i < g.fineNx; ++i)
				g.fine[static_cast<std::size_t>(j) * g.fineNx + i] = std::max(kSeaLevel, static_cast<double>(terrain.sampleHeight(fi0 + i * h, fj0 + j * h)));
	}
	return g;
}

std::vector<Cutter> gatherCutters(const std::string& dataDir, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1,
	CutterCounts* counts)
{
	const auto clampCell = [](kworld::ZoneCell c)
	{
		c.x = std::clamp(c.x, 0, kworld::kZoneCellsPerAxis - 1);
		c.z = std::clamp(c.z, 0, kworld::kZoneCellsPerAxis - 1);
		return c;
	};
	const kworld::AreaGeometry area = kworld::gatherArea(dataDir, terrain, clampCell(kworld::zoneCellOf(x0, z0)), clampCell(kworld::zoneCellOf(x1, z1)));
	return cuttersOfArea(area, terrain, x0, z0, x1, z1, counts);
}

std::vector<Cutter> cuttersOfArea(const kworld::AreaGeometry& area, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1,
	CutterCounts* counts)
{
	CutterCounts n;
	std::vector<Cutter> cutters;
	// Walkable foliage whose every vertex is within the climb of the terrain under it is the ground's: no cut, no tops (kenshi-ffmi.14,
	// TreeFall01 at -77686, -83856: a slab 1-3 u over the terrain, walked straight across in the original; the shipped mesh there has
	// no hole). Taken from the full-detail terrain, not the window's grid, so every window decides alike.
	constexpr double kLowWalkable = 5;	// the original's climb (HAVOK_NAV.md)
	const auto lowWalkable = [&](const kworld::WorldShape& s)
	{
		if (!s.foliage || s.use != kworld::NavUse::Walkable)
			return false;
		for (std::size_t i = 0; i + 2 < s.vertices.size(); i += 3)
			if (s.vertices[i + 1] - terrain.terrainHeight(s.vertices[i], s.vertices[i + 2]) > kLowWalkable)
				return false;
		return true;
	};
	const auto add = [&](const kworld::WorldShape& s, std::size_t& count, Cutter::Top top, const std::string& label)
	{
		if (s.use == kworld::NavUse::Door)
		{
			++n.doorsSkipped;
			return;
		}
		if (s.max[0] < x0 - 1 || s.min[0] > x1 + 1 || s.max[2] < z0 - 1 || s.min[2] > z1 + 1 || s.indices.size() < 3)
			return;
		if (lowWalkable(s))
		{
			++n.lowWalkable;
			return;
		}
		Cutter c;
		c.projected = s.use == kworld::NavUse::Projected;
		c.top = s.use == kworld::NavUse::Walkable ? top : Cutter::Top::None;
		c.label = label;
		c.min = { s.min[0], s.min[1], s.min[2] };
		c.max = { s.max[0], s.max[1], s.max[2] };
		for (const std::uint32_t i : s.indices)
			c.tris.push_back({ s.vertices[i * 3], s.vertices[i * 3 + 1], s.vertices[i * 3 + 2] });
		if ((s.solid || s.closed) && c.top != Cutter::Top::None)
		{
			// a convex solid's triangles wound outward, as surfgen reads them (an open mesh keeps the cooker's winding)
			std::array<double, 3> m{};
			for (const auto& p : c.tris)
				for (int k = 0; k < 3; ++k)
					m[k] += p[k] / c.tris.size();
			for (std::size_t t = 0; t + 2 < c.tris.size(); t += 3)
			{
				const auto& a = c.tris[t], & b = c.tris[t + 1], & d = c.tris[t + 2];
				const std::array<double, 3> u = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, w = { d[0] - a[0], d[1] - a[1], d[2] - a[2] };
				const std::array<double, 3> n = { u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
				if (n[0] * (a[0] - m[0]) + n[1] * (a[1] - m[1]) + n[2] * (a[2] - m[2]) < 0)
					std::swap(c.tris[t + 1], c.tris[t + 2]);
			}
		}
		cutters.push_back(std::move(c));
		++count;
	};
	for (const kworld::AreaBuilding& b : area.buildings)
	{
		const std::vector<kworld::WorldShape> special = b.shapes ? specialGroundShapes(b) : std::vector<kworld::WorldShape>{};	// a named building's made ramp (special/special.hpp, kenshi-ffmi.77)
		if (area.replacedByMadeWall(b.placed))	// a placed wall block a made wall stands in for (docs/MADE_WALL.md)
			continue;
		if (b.shapes)
			for (const kworld::WorldShape& s : !special.empty() ? special : *b.shapes)
				if (!s.boundary)	// a ruin's destroyed boundary cuts the interior job's floor only (rwh.350), not the ground or the ramp up to its door
					add(s, n.buildingShapes, b.mask ? Cutter::Top::None : Cutter::Top::Zone, b.id);	// a masked building's tops are surfgen's (sections 0-6)
		// A wall gate (GatewayBuilding) gets no Interior job (rwh.402, rwh.404 Q3), so nothing gives back what a carver takes inside its mask's hull: its
		// floor is the zone side's, a top the terrain rule trims where the ground lies over it, and the carved ground left that stretch with neither
		// (Berserker Village's gate, sunk 1 to 2 u: the gateway bare for 16 to 28 u; kenshi-ffmi.55). No carver for it: its solids cut by the span rule
		// and the ground stays where the floor is under it.
		if (b.mask && !b.mask->empty() && !b.nav.wallGate)
		{
			// the mask is no cutter: the original's carver takes the ground inside each mask shape's own hull (rwh381, rwh406)
			Cutter c;
			c.label = b.id;
			c.min = { 1e300, 1e300, 1e300 };
			c.max = { -1e300, -1e300, -1e300 };
			std::vector<solid::Solid> solids;
			for (const kworld::WorldShape& s : *b.mask)
			{
				++n.maskShapes;
				solid::Solid one;
				for (const std::array<float, 4>& pl : kworld::interiorMaskHull({ s }))
				{
					const double len = std::sqrt((double)pl[0] * pl[0] + (double)pl[1] * pl[1] + (double)pl[2] * pl[2]);
					if (len > 0)
						one.planes.push_back({ { pl[0] / len, pl[1] / len, pl[2] / len }, pl[3] / len });
				}
				if (one.planes.empty())
					continue;
				for (int k = 0; k < 3; ++k)
				{
					one.min[k] = s.min[k];
					one.max[k] = s.max[k];
					c.min[k] = std::min(c.min[k], (double)s.min[k]);
					c.max[k] = std::max(c.max[k], (double)s.max[k]);
				}
				solids.push_back(std::move(one));
			}
			if (!solids.empty())
			{
				c.carve = std::make_shared<const std::vector<solid::Solid>>(std::move(solids));
				c.maskParts = std::make_shared<const kworld::InteriorMaskVolumes>(kworld::interiorMaskVolumes(*b.mask, b.maskMesh.get()));
				cutters.push_back(std::move(c));
			}
		}
	}
	if (area.foliage)
		for (const kworld::WorldShape& s : *area.foliage)
			add(s, n.foliage, Cutter::Top::Zone, "foliage");
	if (area.features)
		for (const kworld::WorldShape& s : *area.features)
			add(s, n.features, Cutter::Top::Zone, "feature @ " + std::to_string((int)((s.min[0] + s.max[0]) / 2)) + ", " + std::to_string((int)((s.min[2] + s.max[2]) / 2)));
	// The original's input weld (kenshi-rwh.341, weldInputVertices): on the whole soup before the top cut, an x-sorted sweep; the first vertex not yet
	// merged is the representative and keeps its position, every later one within 0.1 u (3D) joins it. No averaging, not transitive.
	{
		std::vector<std::array<double, 3>*> v;
		for (Cutter& c : cutters)
			if (!c.prebuilt) // surfgen's zone sides are already cut and linked, their seam segments sit on these vertices: never moved
				for (auto& p : c.tris)
					v.push_back(&p);
		std::stable_sort(v.begin(), v.end(), [](const auto* a, const auto* b) { return (*a)[0] < (*b)[0]; });
		std::vector<uint8_t> merged(v.size(), 0);
		for (size_t i = 0; i < v.size(); ++i)
		{
			if (merged[i])
				continue;
			const std::array<double, 3> rep = *v[i];
			for (size_t j = i + 1; j < v.size() && (*v[j])[0] - rep[0] <= 0.1; ++j)
			{
				if (merged[j])
					continue;
				const auto& q = *v[j];
				if (std::hypot(std::hypot(q[0] - rep[0], q[1] - rep[1]), q[2] - rep[2]) <= 0.1)
				{
					merged[j] = 1;
					*v[j] = rep;
				}
			}
		}
		for (Cutter& c : cutters) // a moved vertex may leave the box by up to 0.1 u: grow it (the shape's own box stays the floor)
			if (!c.prebuilt)
			{
				for (const auto& p : c.tris)
					for (int k = 0; k < 3; ++k)
					{
						c.min[k] = std::min(c.min[k], p[k]);
						c.max[k] = std::max(c.max[k], p[k]);
					}
			}
	}
	std::stable_sort(cutters.begin(), cutters.end(), [](const Cutter& a, const Cutter& b)
	{
		return (a.max[0] - a.min[0]) * (a.max[2] - a.min[2]) > (b.max[0] - b.min[0]) * (b.max[2] - b.min[2]);
	});
	// the made walls: each window takes the boxes that meet it, and the whole strip of a wall whose strip comes near
	for (const auto& made : area.madeWalls)
	{
		MadeWallCutters wall = madeWallCutters(*made);
		if (wall.strip.tris.empty() || wall.strip.max[0] < x0 - 200 || wall.strip.min[0] > x1 + 200 || wall.strip.max[2] < z0 - 200 || wall.strip.min[2] > z1 + 200)
			continue;
		for (Cutter& box : wall.boxes)
			if (box.max[0] >= x0 - 1 && box.min[0] <= x1 + 1 && box.max[2] >= z0 - 1 && box.min[2] <= z1 + 1)
				cutters.push_back(std::move(box));
		cutters.push_back(std::move(wall.strip));
	}
	// Interior cull (kenshi-k16.7.585, trial kenshi-ffmi.88; user 2026-12-08: "Any outside building that tries to exist inside 'interrior space', should get chopped up and culled.
	// No navmesh, no art."): the part of another building's solids (a made wall's boxes too) inside a building's interior space, the hull of its
	// mask as the carver has it, is cut away: it cuts no ground there and leaves no top there. Foliage, map features and zone sides are left alone.
	{
		for (std::size_t h = 0; h < cutters.size(); ++h)
		{
			if (!cutters[h].carve)
				continue;
			const kworld::InteriorMaskVolumes volumes = *cutters[h].maskParts;
			const std::array<double, 3> lo = cutters[h].min, hi = cutters[h].max;
			const std::string owner = cutters[h].label;
			for (Cutter& c : cutters)
			{
				if (c.carve || c.prebuilt || c.tris.empty() || c.label == owner || c.label == "foliage" || c.label.rfind("feature @", 0) == 0)
					continue;
				if (c.max[0] < lo[0] || c.min[0] > hi[0] || c.max[1] < lo[1] || c.min[1] > hi[1] || c.max[2] < lo[2] || c.min[2] > hi[2])
					continue;
				std::vector<std::array<double, 3>> kept;
				std::size_t cut = 0;
				for (std::size_t t = 0; t + 2 < c.tris.size(); t += 3)
				{
					// Only what faces up is cut (what could leave a top there). Sides and undersides stay whole so the solid stays closed: a box cut
					// open at the hull no longer took the ground out under its part outside the hull (Sho-Battai 43,11, the wall end at the
					// Watchtower: ground at local 1445.8, 426.4 stayed walkable under the made wall). The ground inside the hull goes to the carver.
					const std::array<std::array<double, 3>, 3> tri{ c.tris[t], c.tris[t + 1], c.tris[t + 2] };
					const std::array<double, 3> u{ tri[1][0] - tri[0][0], tri[1][1] - tri[0][1], tri[1][2] - tri[0][2] }, w{ tri[2][0] - tri[0][0], tri[2][1] - tri[0][1], tri[2][2] - tri[0][2] };
					const std::array<double, 3> nrm{ u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
					if (nrm[1] > 0.3 * std::sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]) && kworld::cutTriangleOutsideInteriorMask(volumes, tri, kept))
						++cut;
					else
						kept.insert(kept.end(), tri.begin(), tri.end());
				}
				if (cut)
				{
					c.tris.swap(kept);
					n.cullTris += cut;
					++n.cullSolids;
					n.culled.push_back({ c.label, owner, cut });
				}
			}
		}
	}
	if (counts)
		*counts = n;
	return cutters;
}

native::Mesh generateBox(const std::string& dataDir, const kworld::Heightmap& terrain, double x0, double z0, double x1, double z1, const Params& params,
	const std::vector<std::array<double, 2>>& extraSeeds, bool cut, Stats* stats, CutterCounts* counts, double* msGather,
	const std::vector<Cutter>* extra)
{
	const Grid g = makeGrid(terrain, x0, z0, x1, z1, params.stride);
	std::vector<std::array<double, 2>> seeds = extraSeeds;
	const double s = g.step;
	for (const double fx : { 1.0 / 6, 0.5, 5.0 / 6 })
		for (const double fz : { 1.0 / 6, 0.5, 5.0 / 6 })
			seeds.push_back({ g.x0 + fx * (g.nx - 1) * s, g.z0 + fz * (g.nz - 1) * s });
	const auto tg = std::chrono::steady_clock::now();
	std::vector<Cutter> cutters = cut ? gatherCutters(dataDir, terrain, g.x0, g.z0, g.x0 + (g.nx - 1) * s, g.z0 + (g.nz - 1) * s, counts)
		: std::vector<Cutter>{};
	if (extra)
		cutters.insert(cutters.end(), extra->begin(), extra->end());
	if (msGather)
		*msGather = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tg).count();
	return generate(g, seeds, cutters, params, stats);
}

} // namespace knav::ground
