#include "wallpath.hpp"

#include <algorithm>
#include <cmath>

namespace kwall
{

namespace
{

constexpr double kPi = 3.14159265358979323846;
constexpr double kPairPlan = 45.0;		// two piece ends meet when closer than this in plan ...
constexpr double kPairHeight = 130.0;	// ... and in height. A step is joined with a slope (level 3 has a 42 u one; Heft's wall climbs its hill in steps of up
										// to 106 u, the user 2026-12-08: "join it, declare it super steep"). More than a wall's own height apart = two walls.
constexpr double kPairFold = 0.5;		// two ends do not meet when their pieces leave the joint the same way (cosine of the angle between them above this)
constexpr double kCovered = 0.9, kCoverSide = 5.0;	// a piece with this share of its length lying along other pieces (no further than kCoverSide from their centrelines) is left out: see build_wall_path()
constexpr double kLapSide = 8.0, kLapShare = 0.4;	// two blocks in one line, one laid over the other's end: see build_wall_path()
constexpr double kCrossMinSin = 0.05;	// below about 3 degrees the centrelines count as parallel
constexpr double kCrossReach = 60.0;	// a crossing further than this from either end is not the joint
constexpr double kPatchReach = 30.0;		// a lone piece's end this close to another run's path lies on that run
constexpr double kCornerMinTurn = 8.0;		// degrees: a joint turning more than this is cut into an angled join
constexpr double kCornerCut = 16.0;			// u: how far along each wall the cut starts at least (at most 45 % of the span)
constexpr double kCornerRadius = 1.3;		// the corner's arc has at least this many half walkway widths of radius
constexpr double kCornerPerPiece = 35.0;	// degrees of turn one cut piece takes: 80 degrees -> 3 pieces
constexpr double kStationStep = 40.0;		// u: the longest stretch without a station (about one bay)
constexpr double kWalkRise = 0.70, kWalkGive = 15.0;	// rise / shortest edge a span is brought under (35 deg; the baker's limit is 40.5), and how far a station moves for it at most: see make_line()
constexpr int kWalkPasses = 200;
constexpr int kSmoothPasses = 8;			// height smoothing passes over the stations that are not fixed
constexpr double kButtReach = 45.0;			// a run's end this close to a gate's end plane (and within kButtSide of the gate's axis) butts against it
constexpr double kButtSide = 80.0;
constexpr double kButtThere = 6.0;			// u: an end this close to where the gate ends at the wall's own height stands there already
constexpr double kPassageSide = 30.0, kPassageHeight = 60.0;	// a run's end this close to a tower's doorway (beside its middle, above or under its floor) goes through it
constexpr double kMitreLimit = 3.0;		// the strip's corner is at most this many half-widths out
constexpr double kFoldShort = 1.0;		// u: an edge of a side shorter than this, beside one that runs back, goes into the same point
constexpr double kFoldReach = 50.0;		// u: the two legs' crossing is taken when it lies within this of the folded stretch
constexpr int kFoldPasses = 4;

struct End
{
	int seg, which;	// which: 0 = a, 1 = b
};

const double* end_pos(const std::vector<WallSeg>& segs, End e) { return e.which ? segs[e.seg].b : segs[e.seg].a; }

double plan_dist(const double* p, const double* q) { return std::hypot(p[0] - q[0], p[2] - q[2]); }

// unit plan direction p -> q
void plan_dir(const double* p, const double* q, double d[2])
{
	const double len = std::max(1e-9, plan_dist(p, q));
	d[0] = (q[0] - p[0]) / len;
	d[1] = (q[2] - p[2]) / len;
}

// The strip's two edges at every node: the path offset by the half width, the corners mitred. Level across.
void make_edges(std::vector<PathNode>& nodes, double half)
{
	const size_t n = nodes.size();
	for (size_t i = 0; i < n; i++)
	{
		// the spans before and after: to the nearest node that is not at the same place (a ramp's two pins may be: a span of no length has
		// no direction, and the mitre against it would throw the edge points three half widths out)
		size_t before = i, after = i;
		while (before > 0 && plan_dist(nodes[before].pos, nodes[i].pos) < 0.01) { before--; }
		while (after + 1 < n && plan_dist(nodes[after].pos, nodes[i].pos) < 0.01) { after++; }
		const bool hasIn = plan_dist(nodes[before].pos, nodes[i].pos) >= 0.01, hasOut = plan_dist(nodes[after].pos, nodes[i].pos) >= 0.01;
		double in[2] = { 1, 0 }, out[2] = { 1, 0 };
		if (hasIn) { plan_dir(nodes[before].pos, nodes[i].pos, in); }
		if (hasOut) { plan_dir(nodes[i].pos, nodes[after].pos, out); }
		if (!hasIn) { std::copy(out, out + 2, in); }
		if (!hasOut) { std::copy(in, in + 2, out); }
		// left normals of the two spans (y up, left of the direction of travel), and their mitre
		const double n1[2] = { in[1], -in[0] }, n2[2] = { out[1], -out[0] };
		double m[2] = { n1[0] + n2[0], n1[1] + n2[1] };
		const double ml = std::max(1e-9, std::hypot(m[0], m[1]));
		m[0] /= ml;
		m[1] /= ml;
		const double reach = half * std::min(kMitreLimit, 1.0 / std::max(1e-6, m[0] * n1[0] + m[1] * n1[1]));
		PathNode& node = nodes[i];
		node.left[0] = node.pos[0] + m[0] * reach;
		node.left[2] = node.pos[2] + m[1] * reach;
		node.right[0] = node.pos[0] - m[0] * reach;
		node.right[2] = node.pos[2] - m[1] * reach;
		node.left[1] = node.right[1] = node.pos[1];
	}
}


// At a corner tighter than the walkway is wide, the offset line on the inside of the turn runs back: the arc's stations bunch there and one
// or more of that side's edges point against the wall's direction, so the strip, the solids and the drawn wall lie folded over themselves
// (Heft's west corner, Okran's Shield, Mourn's west wall). Every such stretch of a side, with the edges under kFoldShort beside it (their
// direction means nothing), becomes one point: where that side's lines of the leg before and the leg after cross, or the stretch's mean
// when the two are nearly in line; a stretch at the run's end goes to the end's own point. The corner is then a fan from that point.
void unfold_edges(std::vector<PathNode>& st)
{
	for (const bool isLeft : { true, false })
	{
		const auto side = [&](size_t k) -> double* { return isLeft ? st[k].left : st[k].right; };
		for (int pass = 0; pass < kFoldPasses; pass++)
		{
			bool merged = false;
			const auto back = [&](size_t k)	// the side's edge k -> k + 1 runs against the centre line's
			{
				return (side(k + 1)[0] - side(k)[0]) * (st[k + 1].pos[0] - st[k].pos[0]) + (side(k + 1)[2] - side(k)[2]) * (st[k + 1].pos[2] - st[k].pos[2]) < 0 && plan_dist(side(k), side(k + 1)) > 1e-6;
			};
			const auto bad = [&](size_t k) { return back(k) || plan_dist(side(k), side(k + 1)) < kFoldShort; };
			for (size_t k = 0; k + 1 < st.size(); k++)
			{
				if (!back(k)) { continue; }
				size_t a = k, b = k + 1;	// the stations a..b of this side become one point
				while (a > 0 && bad(a - 1)) { a--; }
				while (b + 1 < st.size() && bad(b)) { b++; }
				double at[2] = { 0, 0 };
				for (size_t i = a; i <= b; i++)
				{
					at[0] += side(i)[0] / (double)(b - a + 1);
					at[1] += side(i)[2] / (double)(b - a + 1);
				}
				if (a == 0 || b + 1 == st.size())
				{
					// a run's end is where it is (against a gate it lies in the gate's plane): the stations beside it come to it
					at[0] = side(a == 0 ? 0 : b)[0];
					at[1] = side(a == 0 ? 0 : b)[2];
				}
				else
				{
					const double* p0 = side(a - 1);
					const double* q1 = side(b + 1);
					const double u[2] = { side(a)[0] - p0[0], side(a)[2] - p0[2] }, v[2] = { q1[0] - side(b)[0], q1[2] - side(b)[2] }, den = u[0] * v[1] - u[1] * v[0];
					if (std::fabs(den) > 1e-3 * std::hypot(u[0], u[1]) * std::hypot(v[0], v[1]))
					{
						const double t = ((side(b)[0] - p0[0]) * v[1] - (side(b)[2] - p0[2]) * v[0]) / den;
						const double cross[2] = { p0[0] + t * u[0], p0[2] + t * u[1] };
						if (std::hypot(cross[0] - at[0], cross[1] - at[1]) < kFoldReach) { at[0] = cross[0]; at[1] = cross[1]; }
					}
				}
				for (size_t i = a; i <= b; i++)
				{
					side(i)[0] = at[0];
					side(i)[2] = at[1];
				}
				merged = true;
				k = b;
			}
			if (!merged) { break; }	// (a point moved may leave the edge beside it running back: once more)
		}
	}
}

// A side's point shared by several stations (unfold_edges) has one height: the mean of theirs.
void level_shared_edges(std::vector<PathNode>& st)
{
	for (const bool isLeft : { true, false })
	{
		const auto side = [&](size_t k) -> double* { return isLeft ? st[k].left : st[k].right; };
		for (size_t a = 0; a < st.size();)
		{
			size_t b = a;
			double sum = side(a)[1];
			while (b + 1 < st.size() && plan_dist(side(b), side(b + 1)) < 1e-6) { sum += side(++b)[1]; }
			for (size_t i = a; i <= b && b > a; i++) { side(i)[1] = sum / (double)(b - a + 1); }
			a = b + 1;
		}
	}
}

// The run as one line (WallRun::stations) from its control line.
void make_stations(WallRun& run, double half)
{
	// Two corners too close together to each get an arc wide enough for the walkway (the inner edge would fold between them) are
	// taken as one corner: the point where the wall before the first and the wall after the second cross.
	std::vector<PathNode> ctrl = run.nodes;
	const auto turn_at = [&](size_t i)
	{
		double din[2], dout[2];
		plan_dir(ctrl[i - 1].pos, ctrl[i].pos, din);
		plan_dir(ctrl[i].pos, ctrl[i + 1].pos, dout);
		return std::atan2(din[0] * dout[1] - din[1] * dout[0], din[0] * dout[0] + din[1] * dout[1]);	// signed
	};
	const auto cut_wanted = [&](size_t i)
	{
		const double turn = std::fabs(turn_at(i));
		return turn < kCornerMinTurn * kPi / 180 ? 0.0 : std::max(kCornerCut, kCornerRadius * half * std::tan(turn / 2));
	};
	// A span that runs against both the span before it and the span after it (two pieces that overlap at their joint, a pin a few units
	// behind the joint before it) turns the line back on itself and folds the walkway over. Its two ends are taken as one point: the
	// pinned one where one is pinned, else where the line before and the line after cross. The same for two points at one place.
	for (size_t i = 1; i + 2 < ctrl.size(); i++)
	{
		// the spans before and after: to the nearest point that is not at the same place (a ramp's two pins may be)
		size_t b = i - 1, a = i + 2;
		while (b > 0 && plan_dist(ctrl[b].pos, ctrl[i].pos) < 1.0) { b--; }
		while (a + 1 < ctrl.size() && plan_dist(ctrl[i + 1].pos, ctrl[a].pos) < 1.0) { a++; }
		double d0[2], d1[2], d2[2];
		plan_dir(ctrl[b].pos, ctrl[i].pos, d0);
		plan_dir(ctrl[i].pos, ctrl[i + 1].pos, d1);
		plan_dir(ctrl[i + 1].pos, ctrl[a].pos, d2);
		const double span = plan_dist(ctrl[i].pos, ctrl[i + 1].pos);
		if (span >= 1.0 && (d0[0] * d1[0] + d0[1] * d1[1] >= 0 || d1[0] * d2[0] + d1[1] * d2[1] >= 0)) { continue; }
		if (ctrl[i].fixed && ctrl[i + 1].fixed) { continue; }
		if (!ctrl[i].fixed && !ctrl[i + 1].fixed)
		{
			double at[2] = { 0.5 * (ctrl[i].pos[0] + ctrl[i + 1].pos[0]), 0.5 * (ctrl[i].pos[2] + ctrl[i + 1].pos[2]) };
			const double den = d0[0] * d2[1] - d0[1] * d2[0];
			if (std::fabs(den) > 1e-6)
			{
				const double t = ((ctrl[i + 1].pos[0] - ctrl[i].pos[0]) * d2[1] - (ctrl[i + 1].pos[2] - ctrl[i].pos[2]) * d2[0]) / den;
				const double cross[2] = { ctrl[i].pos[0] + t * d0[0], ctrl[i].pos[2] + t * d0[1] };
				if (std::hypot(cross[0] - at[0], cross[1] - at[1]) <= span + kCornerCut) { at[0] = cross[0]; at[1] = cross[1]; }	// lines near parallel cross far off
			}
			ctrl[i].pos[0] = at[0];
			ctrl[i].pos[2] = at[1];
			ctrl[i].pos[1] = 0.5 * (ctrl[i].pos[1] + ctrl[i + 1].pos[1]);
		}
		ctrl.erase(ctrl.begin() + (long)i + (ctrl[i].fixed || !ctrl[i + 1].fixed ? 1 : 0));
		i--;	// the point left may end another such span
	}
	for (size_t i = 1; i + 2 < ctrl.size(); i++)
	{
		if (ctrl[i].fixed || ctrl[i + 1].fixed) { continue; }
		const double ta = turn_at(i), tb = turn_at(i + 1), wa = cut_wanted(i), wb = cut_wanted(i + 1);
		if (wa == 0 || wb == 0 || ta * tb < 0 || std::fabs(ta + tb) > 150 * kPi / 180 || plan_dist(ctrl[i].pos, ctrl[i + 1].pos) >= wa + wb) { continue; }
		// the crossing of the line through ctrl[i - 1], ctrl[i] and the line through ctrl[i + 1], ctrl[i + 2]
		double d1[2], d2[2];
		plan_dir(ctrl[i - 1].pos, ctrl[i].pos, d1);
		plan_dir(ctrl[i + 1].pos, ctrl[i + 2].pos, d2);
		const double den = d1[0] * d2[1] - d1[1] * d2[0];
		if (std::fabs(den) < 1e-6) { continue; }
		const double t = ((ctrl[i + 1].pos[0] - ctrl[i].pos[0]) * d2[1] - (ctrl[i + 1].pos[2] - ctrl[i].pos[2]) * d2[0]) / den;
		PathNode one = ctrl[i];
		one.pos[0] = ctrl[i].pos[0] + t * d1[0];
		one.pos[2] = ctrl[i].pos[2] + t * d1[1];
		one.pos[1] = 0.5 * (ctrl[i].pos[1] + ctrl[i + 1].pos[1]);
		ctrl[i] = one;
		ctrl.erase(ctrl.begin() + (long)i + 1);
		i--;	// the new corner may be too close to the next one as well
	}
	std::vector<PathNode> line;
	int ramps = 0;
	std::vector<bool> inRamp;	// per line point: the stretch after it lies under a ramp
	const auto push = [&](const PathNode& node)
	{
		line.push_back(node);
		if (node.kind == "ramp") { ramps++; }
		inRamp.push_back(node.kind == "ramp" && ramps % 2 == 1);	// ramp pins come in pairs: its start, its end
	};
	for (size_t i = 0; i < ctrl.size(); i++)
	{
		const PathNode& node = ctrl[i];
		if (node.fixed || i == 0 || i + 1 == ctrl.size())
		{
			push(node);
			continue;
		}
		const double* before = ctrl[i - 1].pos;
		const double* after = ctrl[i + 1].pos;
		double din[2], dout[2];
		plan_dir(before, node.pos, din);
		plan_dir(node.pos, after, dout);
		const double turn = std::atan2(std::fabs(din[0] * dout[1] - din[1] * dout[0]), din[0] * dout[0] + din[1] * dout[1]);	// radians, 0 .. pi
		if (turn < kCornerMinTurn * kPi / 180)
		{
			// a straight joint of two pieces means nothing on the line: it only leaves its height behind
			PathNode plain;
			std::copy(node.pos, node.pos + 3, plain.pos);
			if (node.kind == "walkend") { plain.kind = node.kind; }	// where the walkable strip stops: main.cpp looks for it among the stations
			push(plain);
			continue;
		}
		// An angled join: an arc from a point before the corner to a point after it, in straight pieces. The arc's radius stays above
		// half the walkway's width (else the inner edge would fold back over itself), as far as the two spans leave room.
		const double want = std::max(kCornerCut, kCornerRadius * half * std::tan(turn / 2));
		const double cut = std::min({ want, 0.45 * plan_dist(before, node.pos), 0.45 * plan_dist(node.pos, after) });
		const double radius = cut / std::tan(turn / 2);
		double a[3], b[3];
		for (int c = 0; c < 3; c++)
		{
			a[c] = node.pos[c] + (before[c] - node.pos[c]) * cut / plan_dist(before, node.pos);
			b[c] = node.pos[c] + (after[c] - node.pos[c]) * cut / plan_dist(node.pos, after);
		}
		// the arc's centre: from the corner toward the inside of the turn
		double inward[2] = { dout[0] - din[0], dout[1] - din[1] };
		const double il = std::max(1e-9, std::hypot(inward[0], inward[1]));
		const double ox = node.pos[0] + inward[0] / il * radius / std::cos(turn / 2), oz = node.pos[2] + inward[1] / il * radius / std::cos(turn / 2);
		const int pieces = std::max(1, (int)std::ceil(turn * 180 / kPi / kCornerPerPiece));
		for (int k = 0; k <= pieces; k++)
		{
			const double t = (double)k / pieces, wa = std::sin((1 - t) * turn) / std::sin(turn), wb = std::sin(t * turn) / std::sin(turn);
			PathNode p;
			p.pos[0] = ox + wa * (a[0] - ox) + wb * (b[0] - ox);
			p.pos[2] = oz + wa * (a[2] - oz) + wb * (b[2] - oz);
			p.pos[1] = a[1] + t * (b[1] - a[1]);
			p.kind = "corner";
			p.joint = k == 0 ? node.joint : -1;
			push(p);
		}
		run.corners++;
	}
	// a station at least every kStationStep
	std::vector<double> goal;
	for (size_t i = 0; i < line.size(); i++)
	{
		run.stations.push_back(line[i]);
		if (i + 1 == line.size()) { break; }
		const int parts = std::max(1, (int)std::ceil(plan_dist(line[i].pos, line[i + 1].pos) / kStationStep));
		for (int k = 1; k < parts; k++)
		{
			PathNode p;
			for (int c = 0; c < 3; c++) { p.pos[c] = line[i].pos[c] + (line[i + 1].pos[c] - line[i].pos[c]) * k / parts; }
			p.fixed = inRamp[i];	// the walkway under a ramp's landing keeps its line
			run.stations.push_back(p);
		}
	}
	// heights: every station that is not fixed moves toward the line between its two neighbours
	for (const PathNode& s : run.stations) { goal.push_back(s.pos[1]); }
	for (int pass = 0; pass < kSmoothPasses; pass++)
	{
		for (size_t i = 1; i + 1 < run.stations.size(); i++)
		{
			PathNode& s = run.stations[i];
			if (s.fixed) { continue; }
			const double dp = plan_dist(run.stations[i - 1].pos, s.pos), dn = plan_dist(s.pos, run.stations[i + 1].pos);
			const double between = run.stations[i - 1].pos[1] + (run.stations[i + 1].pos[1] - run.stations[i - 1].pos[1]) * dp / std::max(1e-9, dp + dn);
			s.pos[1] += 0.5 * (between - s.pos[1]);
		}
	}
	for (size_t i = 0; i < run.stations.size(); i++) { run.maxSmooth = std::max(run.maxSmooth, std::fabs(run.stations[i].pos[1] - goal[i])); }
}

}

void make_line(WallRun& run)
{
	const double half = run.halfWidth;
	run.stations.clear();
	run.corners = 0;
	run.length = run.maxSlope = run.maxSmooth = 0;
	make_stations(run, half);
	make_edges(run.stations, half);
	unfold_edges(run.stations);
	// An end that stands against a plane: its two edge points are put in the plane, so the wall ends square to the gate, not square to
	// itself, and nothing is left to fill between them.
	for (int e = 0; e < 2; e++)
	{
		PathNode& end = e ? run.stations.back() : run.stations.front();
		if (!end.butt || end.kind != "tower" || run.stations.size() < 2) { continue; }	// (a gate's end is square by construction: see build_wall_path())
		const PathNode& next = e ? run.stations[run.stations.size() - 2] : run.stations[1];
		// along the plane, as far as keeps each edge its half width from the centre line
		double dir[2];
		plan_dir(e ? next.pos : end.pos, e ? end.pos : next.pos, dir);
		const double left[2] = { dir[1], -dir[0] }, t[2] = { -end.buttNormal[1], end.buttNormal[0] };
		const double along = t[0] * left[0] + t[1] * left[1];
		if (std::fabs(along) < 0.3) { continue; }	// the wall runs nearly along the plane: leave its end square
		end.left[0] = end.pos[0] + t[0] * half / along;
		end.left[2] = end.pos[2] + t[1] * half / along;
		end.right[0] = end.pos[0] - t[0] * half / along;
		end.right[2] = end.pos[2] - t[1] * half / along;
	}
	unfold_edges(run.stations);	// (an end put into a gate's plane may lie behind the station after it)
	// The heights once more, now that the edges are known. The strip is level across, so on the inside of a corner the same rise lies on
	// a shorter edge: a span that is walkable along the centre line is too steep for the baker there, and the walkway beyond it is cut
	// off (Okran's Fist: a third of the wall behind one corner). A span whose rise is over kWalkRise of its shortest edge gives the rest
	// to the spans beside it, each station that is not fixed moving at most kWalkGive in all; what does not fit stays steep.
	std::vector<double> was;
	for (const PathNode& s : run.stations) { was.push_back(s.pos[1]); }
	for (int pass = 0; pass < kWalkPasses; pass++)
	{
		bool moved = false;
		for (size_t i = 0; i + 1 < run.stations.size(); i++)
		{
			PathNode& a = run.stations[i];
			PathNode& b = run.stations[i + 1];
			// (a side the two stations share one point of, at a corner's fan, sets no limit: the fan's triangle rises along the other two)
			const auto edge = [](const double* p, const double* q) { return plan_dist(p, q) < 1e-6 ? 1e30 : plan_dist(p, q); };
			const double most = kWalkRise * std::min({ plan_dist(a.pos, b.pos), edge(a.left, b.left), edge(a.right, b.right) });
			const double over = std::fabs(b.pos[1] - a.pos[1]) - most;
			if (over < 0.01 || (a.fixed && b.fixed)) { continue; }
			const double up = b.pos[1] > a.pos[1] ? 1.0 : -1.0, share = a.fixed || b.fixed ? 1.0 : 0.5;
			const auto give = [&](PathNode& s, size_t at, double by)	// toward the other station, within kWalkGive of where the smoothing left it
			{
				const double to = std::clamp(s.pos[1] + by, was[at] - kWalkGive, was[at] + kWalkGive);
				moved = moved || std::fabs(to - s.pos[1]) > 1e-3;
				s.pos[1] = to;
			};
			if (!a.fixed) { give(a, i, up * over * share); }
			if (!b.fixed) { give(b, i + 1, -up * over * share); }
		}
		if (!moved) { break; }
	}
	for (PathNode& s : run.stations) { s.left[1] = s.right[1] = s.pos[1]; }
	level_shared_edges(run.stations);
	for (size_t i = 0; i + 1 < run.stations.size(); i++)
	{
		const double len = plan_dist(run.stations[i].pos, run.stations[i + 1].pos);
		run.length += len;
		if (len > 1.0) { run.maxSlope = std::max(run.maxSlope, std::fabs(run.stations[i + 1].pos[1] - run.stations[i].pos[1]) / len); }
	}
}

WallPath build_wall_path(const std::vector<WallSeg>& segs, const std::vector<Pin>& pins, const std::vector<Butt>& butts)
{
	WallPath path;

	// 0. A piece laid over others along the same line (Heft: a Short on a long block's end, Shorts half over each other up a hill)
	// adds nothing to the line and would only tangle the pairing: the most covered one is left out, then the next, until none is
	// covered by kCovered of its length. Covered = within kCoverSide of another piece's centreline in plan, at any height. (A Short laid
	// across a corner is not: it is a patch, see the end of this function. Level 3 has three.)
	std::vector<bool> used(segs.size(), false);
	for (;;)
	{
		int worst = -1;
		double worstShare = kCovered;
		for (int i = 0; i < (int)segs.size(); i++)
		{
			if (used[(size_t)i]) { continue; }
			const WallSeg& s = segs[(size_t)i];
			const int samples = std::max(2, (int)(plan_dist(s.a, s.b) / 2.0));
			int covered = 0;
			for (int k = 0; k <= samples; k++)
			{
				const double x = s.a[0] + (s.b[0] - s.a[0]) * k / samples, z = s.a[2] + (s.b[2] - s.a[2]) * k / samples;
				bool on = false;
				for (int j = 0; j < (int)segs.size() && !on; j++)
				{
					if (j == i || used[(size_t)j]) { continue; }
					const WallSeg& o = segs[(size_t)j];
					const double dx = o.b[0] - o.a[0], dz = o.b[2] - o.a[2], t = ((x - o.a[0]) * dx + (z - o.a[2]) * dz) / std::max(1e-9, dx * dx + dz * dz);
					on = t >= 0 && t <= 1 && std::hypot(x - o.a[0] - t * dx, z - o.a[2] - t * dz) < kCoverSide;
				}
				covered += on;
			}
			const double share = (double)covered / (samples + 1);
			if (share > worstShare) { worst = i; worstShare = share; }
		}
		if (worst < 0) { break; }
		used[(size_t)worst] = true;
		path.covered.push_back(worst);
	}

	// 1. which ends meet: the closest pairs first, every end used once
	struct Pair { double dist; End p, q; };
	std::vector<Pair> pairs;
	for (int i = 0; i < (int)segs.size(); i++)
	{
		for (int j = i + 1; j < (int)segs.size(); j++)
		{
			if (used[(size_t)i] || used[(size_t)j]) { continue; }
			for (int wi = 0; wi < 2; wi++)
			{
				for (int wj = 0; wj < 2; wj++)
				{
					const double* p = end_pos(segs, { i, wi });
					const double* q = end_pos(segs, { j, wj });
					if (std::fabs(p[1] - q[1]) >= kPairHeight) { continue; }
					// the two pieces leave the joint in different directions (else: one laid back over the other)
					double di[2], dj[2];
					plan_dir(p, end_pos(segs, { i, 1 - wi }), di);
					plan_dir(q, end_pos(segs, { j, 1 - wj }), dj);
					if (di[0] * dj[0] + di[1] * dj[1] > kPairFold) { continue; }
					// Two blocks laid in one line, the one's end over the other's: each of the two ends lies on the other block's centreline.
					// They meet too, however far the one reaches into the other (up to kLapShare of the shorter).
					const auto on_line = [&](const double* at, int seg)
					{
						const double* a = segs[(size_t)seg].a;
						const double* b = segs[(size_t)seg].b;
						const double dx = b[0] - a[0], dz = b[2] - a[2], len2 = std::max(1e-9, dx * dx + dz * dz);
						const double t = ((at[0] - a[0]) * dx + (at[2] - a[2]) * dz) / len2;
						return t > 0 && t < 1 && std::hypot(at[0] - a[0] - t * dx, at[2] - a[2] - t * dz) < kLapSide;
					};
					const double shorter = std::min(plan_dist(segs[(size_t)i].a, segs[(size_t)i].b), plan_dist(segs[(size_t)j].a, segs[(size_t)j].b));
					const bool lapped = plan_dist(p, q) < kLapShare * shorter && on_line(p, j) && on_line(q, i);
					if (plan_dist(p, q) < kPairPlan || lapped) { pairs.push_back({ plan_dist(p, q), { i, wi }, { j, wj } }); }
				}
			}
		}
	}
	std::sort(pairs.begin(), pairs.end(), [](const Pair& x, const Pair& y) { return x.dist < y.dist; });
	std::vector<End> partner(segs.size() * 2, End{ -1, 0 });
	for (const Pair& pr : pairs)
	{
		End& a = partner[(size_t)pr.p.seg * 2 + pr.p.which];
		End& b = partner[(size_t)pr.q.seg * 2 + pr.q.which];
		if (a.seg >= 0 || b.seg >= 0) { continue; }
		a = pr.q;
		b = pr.p;
	}

	// 1b. Two pieces laid over each other from opposite sides, each joined to the wall on its own side (Heng's corner: the wall arrives
	// from both sides and each side's last block reaches past the other's): they would end two runs on top of each other. One of them is
	// left out (the one without a pin, else the shorter) and the other joins both sides, so the wall is one run there.
	const auto on_piece = [&](const double* at, int seg)
	{
		const double* a = segs[(size_t)seg].a;
		const double* b = segs[(size_t)seg].b;
		const double dx = b[0] - a[0], dz = b[2] - a[2], t = ((at[0] - a[0]) * dx + (at[2] - a[2]) * dz) / std::max(1e-9, dx * dx + dz * dz);
		return t > 0 && t < 1 && std::hypot(at[0] - a[0] - t * dx, at[2] - a[2] - t * dz) < kLapSide;
	};
	const auto pinned = [&](int seg) { return std::any_of(pins.begin(), pins.end(), [&](const Pin& pin) { return pin.seg == seg; }); };
	for (int i = 0; i < (int)segs.size(); i++)
	{
		for (int j = i + 1; j < (int)segs.size() && !used[(size_t)i]; j++)
		{
			if (used[(size_t)j]) { continue; }
			// each has one free end and one joined end
			int fi = -1, fj = -1;
			for (int w = 0; w < 2; w++)
			{
				if (partner[(size_t)i * 2 + w].seg < 0 && partner[(size_t)i * 2 + 1 - w].seg >= 0) { fi = w; }
				if (partner[(size_t)j * 2 + w].seg < 0 && partner[(size_t)j * 2 + 1 - w].seg >= 0) { fj = w; }
			}
			if (fi < 0 || fj < 0) { continue; }
			double di[2], dj[2];
			plan_dir(end_pos(segs, { i, 1 - fi }), end_pos(segs, { i, fi }), di);
			plan_dir(end_pos(segs, { j, 1 - fj }), end_pos(segs, { j, fj }), dj);
			if (di[0] * dj[0] + di[1] * dj[1] > -0.8 || !on_piece(end_pos(segs, { i, 1 - fi }), j) || !on_piece(end_pos(segs, { j, 1 - fj }), i)) { continue; }
			const bool dropJ = pinned(i) != pinned(j) ? pinned(i) : plan_dist(segs[(size_t)j].a, segs[(size_t)j].b) <= plan_dist(segs[(size_t)i].a, segs[(size_t)i].b);
			const int out = dropJ ? j : i, keep = dropJ ? i : j, outFree = dropJ ? fj : fi, keepFree = dropJ ? fi : fj;
			const End side = partner[(size_t)out * 2 + 1 - outFree];	// the wall end the dropped piece was joined to
			if (side.seg == keep || std::fabs(end_pos(segs, side)[1] - end_pos(segs, { keep, keepFree })[1]) >= kPairHeight) { continue; }
			partner[(size_t)side.seg * 2 + side.which] = { keep, keepFree };
			partner[(size_t)keep * 2 + keepFree] = side;
			partner[(size_t)out * 2 + 1 - outFree] = { -1, 0 };
			used[(size_t)out] = true;
			path.covered.push_back(out);
		}
	}

	// 2. the runs: from every free end, walk through the partners. (A closed ring has no free end: it is opened at its first piece.)
	const auto walk = [&](int seg, int entry)
	{
		WallRun run;
		while (seg >= 0 && !used[seg])
		{
			used[seg] = true;
			run.segs.push_back(seg);
			run.flipped.push_back(entry == 1);
			const End next = partner[(size_t)seg * 2 + (1 - entry)];
			seg = next.seg;
			entry = next.which;
		}
		path.runs.push_back(std::move(run));
	};
	for (int i = 0; i < (int)segs.size(); i++)
	{
		for (int w = 0; w < 2; w++)
		{
			if (!used[i] && partner[(size_t)i * 2 + w].seg < 0) { walk(i, w); }
		}
	}
	for (int i = 0; i < (int)segs.size(); i++)
	{
		if (!used[i]) { walk(i, 0); }
	}

	// 3. the nodes of each run
	for (WallRun& run : path.runs)
	{
		const auto entry = [&](size_t k) { return run.flipped[k] ? segs[run.segs[k]].b : segs[run.segs[k]].a; };
		const auto exit = [&](size_t k) { return run.flipped[k] ? segs[run.segs[k]].a : segs[run.segs[k]].b; };
		const auto add = [&](const double* p, const char* kind, bool fixed)
		{
			PathNode node;
			std::copy(p, p + 3, node.pos);
			node.kind = kind;
			node.fixed = fixed;
			run.nodes.push_back(node);
		};
		std::vector<double> entryY, exitY;	// the new height at each piece's two ends, for maxShift
		add(entry(0), "end", true);
		for (size_t k = 0; k < run.segs.size(); k++)
		{
			entryY.push_back(run.nodes.back().pos[1]);
			// the piece's pins, in path order
			std::vector<std::pair<double, const Pin*>> mine;
			for (const Pin& pin : pins)
			{
				if (pin.seg == run.segs[k]) { mine.emplace_back(run.flipped[k] ? 1.0 - pin.t : pin.t, &pin); }
			}
			std::sort(mine.begin(), mine.end());
			for (const auto& [t, pin] : mine)
			{
				double p[3];
				for (int c = 0; c < 3; c++) { p[c] = entry(k)[c] + t * (exit(k)[c] - entry(k)[c]); }
				add(p, pin->why.c_str(), pin->why != "-");
			}
			if (k + 1 == run.segs.size())
			{
				add(exit(k), "end", true);
				exitY.push_back(exit(k)[1]);
				break;
			}
			// the joint with the next piece: in plan where the two centrelines cross, else between the two ends; at the mean height
			const double* p1 = exit(k);
			const double* q0 = entry(k + 1);
			double d1[2], d2[2];
			plan_dir(entry(k), p1, d1);
			plan_dir(q0, exit(k + 1), d2);
			Joint joint;
			joint.segA = run.segs[k];
			joint.segB = run.segs[k + 1];
			const double cross = d1[0] * d2[1] - d1[1] * d2[0], rx = q0[0] - p1[0], rz = q0[2] - p1[2];
			joint.angle = std::asin(std::clamp(cross, -1.0, 1.0)) * 180 / kPi;
			joint.gap = plan_dist(p1, q0);
			joint.step = q0[1] - p1[1];
			double pos[3] = { 0.5 * (p1[0] + q0[0]), 0.5 * (p1[1] + q0[1]), 0.5 * (p1[2] + q0[2]) };
			if (std::fabs(cross) > kCrossMinSin)
			{
				const double s = (rx * d2[1] - rz * d2[0]) / cross, u = (rx * d1[1] - rz * d1[0]) / cross;
				if (std::fabs(s) < kCrossReach && std::fabs(u) < kCrossReach)
				{
					joint.crossed = true;
					pos[0] = p1[0] + s * d1[0];
					pos[2] = p1[2] + s * d1[1];
				}
			}
			add(pos, "joint", false);
			run.nodes.back().joint = (int)path.joints.size();
			path.joints.push_back(joint);
			exitY.push_back(pos[1]);
		}
		for (size_t k = 0; k < run.segs.size(); k++)
		{
			run.maxShift = std::max({ run.maxShift, std::fabs(entryY[k] - entry(k)[1]), std::fabs(exitY[k] - exit(k)[1]) });
		}
		double half = 0;
		for (const int s : run.segs) { half += segs[s].halfWidth / (double)run.segs.size(); }
		// An end near a gate's end plane is moved onto that plane (straight toward it) and marked: make_line() cuts the wall along it.
		for (int e = 0; e < 2; e++)
		{
			PathNode& end = e ? run.nodes.back() : run.nodes.front();
			// A tower's doorway: the end goes to the middle of the doorway's threshold, at the tower's floor (Heft: the game's wall arrives
			// 30 u above the floor on one side and 7 u beside the doorway on the other).
			const Butt* door = nullptr;
			for (const Butt& b : butts)
			{
				const double dx = end.pos[0] - b.at[0], dz = end.pos[2] - b.at[2];
				if (!b.passage || std::fabs(dx * b.normal[0] + dz * b.normal[1]) > kButtReach || std::fabs(-dx * b.normal[1] + dz * b.normal[0]) > kPassageSide || std::fabs(end.pos[1] - b.at[1]) > kPassageHeight) { continue; }
				if (!door || std::hypot(dx, dz) < plan_dist(end.pos, door->at)) { door = &b; }
			}
			if (door)
			{
				std::copy(door->at, door->at + 3, end.pos);
				end.kind = "tower";
				end.butt = true;
				end.buttNormal[0] = door->normal[0];
				end.buttNormal[1] = door->normal[1];
				continue;
			}
			for (const Butt& b : butts)
			{
				const auto off_side = [&](const Butt& to, double& off, double& side)
				{
					const double dx = end.pos[0] - to.at[0], dz = end.pos[2] - to.at[2];
					off = dx * to.normal[0] + dz * to.normal[1];
					side = std::fabs(-dx * to.normal[1] + dz * to.normal[0]);
				};
				double off, side;
				off_side(b, off, side);
				if (!b.whole || b.passage || std::fabs(off) > kButtReach || side > kButtSide) { continue; }
				// The attachment point is where the gate ends at the wall's own height: the whole gate's end, or, where the gate is shorter
				// at that height (Gate4's inset top, Heft's towers), that band's end. The end snaps to it: user rule 2026-12-11.
				const Butt* to = &b;
				double toOff = off;
				for (const Butt& at : butts)
				{
					double o, s;
					off_side(at, o, s);
					// only a band of this same gate end (same plane direction, within 1.7 u of its axis: a sloped gate's bands drift): another gate's band turned the end 90 deg
					const double axis = std::fabs(-(at.at[0] - b.at[0]) * b.normal[1] + (at.at[2] - b.at[2]) * b.normal[0]);
					if (std::fabs(at.normal[0] * b.normal[0] + at.normal[1] * b.normal[1]) < 0.99 || axis > 1.7) { continue; }
					if (!at.whole && !at.passage && end.pos[1] >= at.yLo && end.pos[1] < at.yHi && std::fabs(o) < kButtReach && s <= kButtSide && (to == &b || std::fabs(o) < std::fabs(toOff))) { to = &at; toOff = o; }
				}
				// How far the game's wall went on past the plane, into the gate: the built wall's collision goes as far (madewall.cpp), the
				// walkway and the art stop in the plane.
				const PathNode& before = e ? run.nodes[run.nodes.size() - 2] : run.nodes[1];
				const double out = (end.pos[0] - before.pos[0]) * to->normal[0] + (end.pos[2] - before.pos[2]) * to->normal[1] > 0 ? 1.0 : -1.0;
				end.buttPast = std::max(0.0, out * toOff);
				// A ramp pinned close to the end keeps it where it was along the plane (square, with its lead, not
				// centred): centring would make an S-bend into the pin.
				bool pinNear = false;
				for (size_t k = 1; k < run.nodes.size() && !pinNear; k++)
				{
					const PathNode& q = e ? run.nodes[run.nodes.size() - 1 - k] : run.nodes[k];
					if (plan_dist(q.pos, end.pos) > 2.5 * half) { break; }
					pinNear = q.kind == "ramp";
				}
				if (pinNear)
				{
					end.pos[0] -= toOff * to->normal[0];
					end.pos[2] -= toOff * to->normal[1];
				} else {
					end.pos[0] = to->at[0];
					end.pos[2] = to->at[2];
				}
				end.kind = "gate";
				end.butt = true;
				end.buttNormal[0] = to->normal[0];
				end.buttNormal[1] = to->normal[1];
				const double ax = -out * to->normal[0], az = -out * to->normal[1];
				// A free turret point within the lead (2 half widths of the end) goes: the lead stands in its place.
				for (size_t k = 1; k + 1 < run.nodes.size();)
				{
					const size_t i = e ? run.nodes.size() - 1 - k : k;
					if (run.nodes[i].kind == "-" && plan_dist(run.nodes[i].pos, end.pos) <= 2 * half) { run.nodes.erase(run.nodes.begin() + (long)i); }
					else if (plan_dist(run.nodes[i].pos, end.pos) > 2 * half) { break; }
					else { k++; }
				}
				// The run leaves square: one node on the gate's axis, a walkway's width out; never past the next fixed node (a ramp) along the
				// axis (0.8 of the way to it), else the walkway would fan back; a free joint may lie behind the lead (it is not a point the
				// game's line must keep).
				const PathNode& next = e ? run.nodes[run.nodes.size() - 2] : run.nodes[1];
				PathNode lead;
				const double nextAlong = (next.pos[0] - end.pos[0]) * ax + (next.pos[2] - end.pos[2]) * az;
				const double len = std::min(2 * half, 0.8 * (next.fixed ? std::min(plan_dist(end.pos, next.pos), std::max(nextAlong, 0.0)) : plan_dist(end.pos, next.pos)));
				lead.pos[0] = end.pos[0] + len * ax;
				lead.pos[2] = end.pos[2] + len * az;
				lead.pos[1] = end.pos[1];
				lead.kind = "lead";
				if (len >= 1) { run.nodes.insert(run.nodes.begin() + (e ? (long)run.nodes.size() - 1 : 1), lead); }
				break;
			}
		}
		run.halfWidth = half;
		make_edges(run.nodes, half);
	}
	// a single piece with both ends on another run's path is a patch over that run
	for (WallRun& run : path.runs)
	{
		if (run.segs.size() != 1) { continue; }
		int onOther = 0;
		for (const PathNode* end : { &run.nodes.front(), &run.nodes.back() })
		{
			bool near = false;
			for (const WallRun& other : path.runs)
			{
				for (size_t i = 0; &other != &run && i + 1 < other.nodes.size(); i++)
				{
					const double* a = other.nodes[i].pos;
					const double* b = other.nodes[i + 1].pos;
					const double dx = b[0] - a[0], dz = b[2] - a[2];
					const double t = std::clamp(((end->pos[0] - a[0]) * dx + (end->pos[2] - a[2]) * dz) / std::max(1e-9, dx * dx + dz * dz), 0.0, 1.0);
					near = near || std::hypot(end->pos[0] - a[0] - t * dx, end->pos[2] - a[2] - t * dz) < kPatchReach;
				}
			}
			onOther += near;
		}
		run.patch = onOther == 2;
	}
	return path;
}

}	// namespace kwall
