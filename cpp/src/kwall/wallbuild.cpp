#include "wallbuild.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <map>
#include <numeric>
#include <tuple>

namespace kwall
{

namespace
{

constexpr float kRigidMaxLength = 12.0f;	// a part shorter than this along the wall (mesh units) keeps its shape
constexpr float kSameKind = 0.6f;			// two rigid parts are one kind when their cross-sections (x and y extents) agree this closely
constexpr float kBendStep = 6.0f;			// a bent part's triangle edges are cut until none runs further than this along the wall, so it can follow a corner
constexpr float kPlateMaxHeight = 1.5f;		// a part flatter than this, lying on the walkway, is a patch plate
constexpr double kStairLift = 0.5;			// u: a staircase's treads lie this much over the sloped deck at their high end
constexpr float kTopBelow = 2.0f;			// a part starting no lower than this under the walkway belongs to the top layer
constexpr float kThrough = 0.8f;			// a bent part at least this share of the block's length runs through it: such parts say where the block ends
constexpr float kLip = 8.0f;				// how far into the wall a tile's section goes at each of its cuts (more than the face's relief is deep)
constexpr float kClipShare = 0.8f;			// a bent part longer than this share of the layer's pitch is cut at the tile's ends; a shorter one goes whole to the tile holding its middle
constexpr float kPostReach = 7.0f;			// a rigid part this close (along the wall) to a fence marker stands with that post
constexpr float kKerbShare = 0.5f;			// a bent part resting on the walkway, at least this share of the block long, is the kerb: it goes with its side's skin
constexpr float kFullPlate = 0.75f;			// a plate at least this share of the walkway wide lies over both lanes
constexpr double kPostClear = 12.0;			// u along the wall kept free of fence posts either side of a turret
constexpr double kPostClearSide = 16.0;		// a turret further than this from a side's edge line is not on that side
constexpr double kRampClear = 4.0;			// u kept free either side of a ramp's landing
constexpr int kMinMarkers = 3;				// a marker has to come at least this often (two cuts, one tile)
constexpr float kCutBefore = 3.0f;			// a sculpted side is cut this far before each of its features begins: in the plain stretch
constexpr float kOverhang = 10.0f;			// what hangs out further than this beyond the walkway's edge keeps its shape, with all that touches it
constexpr float kTouch = 0.5f;				// two parts closer than this touch
constexpr float kPatchOut = 5.0f;			// a floor box reaching this far beyond the walkway's edge is a balcony
constexpr float kCrownAbove = 2.0f;			// what begins this far above the walkway, on a feature of a sculpted side, stands on it (a shield)
constexpr float kStandSlice = 2.0f, kStandAlong = 0.75f;	// see WallKit::standIn
constexpr float kStandShare = 0.25f;		// what stands within this share of the walkway's width from an edge stands along that edge
constexpr bool kLevelStiff = true;			// a sculpted side on a slope: each feature keeps its shape as one object, the wall itself follows the slope. A feature that stands up (an archer window, a bastion's shield) stands level, stretched down to the walkway's low end under it; a low long one (over twice as long as high: a railing block) is turned to the slope about its middle
constexpr double kTurnFit = 2.0;			// a turned feature is left out where the walkway under it bends: where it is further than this (u) from the straight line between the feature's two ends
constexpr double kClearRamp = 4.0;			// and where it would stand in a ramp's landing, or nearer to it than this (u)

// Where a part of a feature goes: the distance whose height it takes (the feature's middle); top = the feature's height above the
// walkway (mesh units; 0 = no feature here). Level: drop = how far its foot is stretched down (the walkway's fall from the middle to
// the feature's low end), fading out at the top. Turned: slope = the rise / run it is turned to. gone: left out.
struct Level
{
	double at = 0, drop = 0, top = 0, slope = 0;
	bool turn = false, gone = false;
};
constexpr double kGiveMin = 0.35;			// the plain wall between two stiff ranges is never squeezed below this: then the whole stretch shares the squeeze
constexpr double kStretchMin = 0.6, kStretchMax = 1.6;	// an anchor that would stretch the stretches before it beyond this is given up

// The line by distance along it.
struct Line
{
	const std::vector<PathNode>& stations;
	std::vector<double> at;	// plan distance of each station from the start
	double halfWidth;
	int which;

	// measured along the centre line (edge 0), the left edge (+1) or the right edge (-1)
	Line(const std::vector<PathNode>& s, double half, int edge = 0) : stations(s), halfWidth(half), which(edge)
	{
		const auto point = [&](size_t i) { return edge > 0 ? s[i].left : edge < 0 ? s[i].right : s[i].pos; };
		at.push_back(0);
		for (size_t i = 1; i < s.size(); i++) { at.push_back(at.back() + std::hypot(point(i)[0] - point(i - 1)[0], point(i)[2] - point(i - 1)[2])); }
	}

	// The stretch distance d lies in: the index of its first station. A line of one station (a run whose strip is a single point: it goes
	// into a house at both ends) has no stretch: the station is both ends of it, and every point of the line is that station.
	size_t segment(double d) const
	{
		return (size_t)std::clamp<long>((std::upper_bound(at.begin(), at.end(), d) - at.begin()) - 1, 0, std::max<long>(0, (long)stations.size() - 2));
	}

	// The point of the walkway at distance d that a mesh point at lateral x (at walkway height) goes to.
	void point(double d, double x, double xMid, double scale, bool xIsLeft, double out[3]) const
	{
		double across[2], along[2];
		frame(d, out, across, along);
		out[0] += (x - xMid) * scale * (xIsLeft ? 1.0 : -1.0) * across[0];
		out[2] += (x - xMid) * scale * (xIsLeft ? 1.0 : -1.0) * across[1];
	}

	// The point of the measured line itself (the strip's edge) at distance d.
	double height(double d) const
	{
		double centre[3], across[2], along[2];
		frame(d, centre, across, along);
		return centre[1];
	}

	void on_line(double d, double out[3]) const
	{
		d = std::clamp(d, 0.0, at.back());
		const size_t j = segment(d);
		const size_t j1 = std::min(j + 1, stations.size() - 1);
		const double s = (d - at[j]) / std::max(1e-9, at[j1] - at[j]);
		const double* a = which > 0 ? stations[j].left : which < 0 ? stations[j].right : stations[j].pos;
		const double* b = which > 0 ? stations[j1].left : which < 0 ? stations[j1].right : stations[j1].pos;
		for (int k = 0; k < 3; k++) { out[k] = a[k] + s * (b[k] - a[k]); }
	}

	// At distance d: the centre, the plan vector across per u toward the left (longer than 1 inside a mitre), the unit plan direction along,
	// and (when asked) the walkway's rise per u of distance there.
	void frame(double d, double centre[3], double across[2], double along[2], double* slope = nullptr) const
	{
		d = std::clamp(d, 0.0, at.back());
		const size_t j = segment(d);
		const size_t j1 = std::min(j + 1, stations.size() - 1);
		const PathNode& a = stations[j];
		const PathNode& b = stations[j1];
		const double len = std::max(1e-9, at[j1] - at[j]), s = (d - at[j]) / len;
		for (int k = 0; k < 3; k++) { centre[k] = a.pos[k] + s * (b.pos[k] - a.pos[k]); }
		for (int k = 0; k < 2; k++)
		{
			const int c = k * 2;	// x, z
			const double wa = (a.left[c] - a.right[c]) / (2 * halfWidth), wb = (b.left[c] - b.right[c]) / (2 * halfWidth);
			across[k] = wa + s * (wb - wa);
		}
		const double run = std::max(1e-9, std::hypot(b.pos[0] - a.pos[0], b.pos[2] - a.pos[2]));
		along[0] = (b.pos[0] - a.pos[0]) / run;
		along[1] = (b.pos[2] - a.pos[2]) / run;
		if (slope) { *slope = (b.pos[1] - a.pos[1]) / len; }
	}
};

void bounds(KitPart& part)
{
	std::fill(part.mn, part.mn + 3, 1e30f);
	std::fill(part.mx, part.mx + 3, -1e30f);
	for (size_t v = 0; v < part.vtx.size(); v += 8)
	{
		for (int k = 0; k < 3; k++) { part.mn[k] = std::min(part.mn[k], part.vtx[v + k]); part.mx[k] = std::max(part.mx[k], part.vtx[v + k]); }
	}
}

// The part's triangles between z0 and z1 (cut where they cross).
KitPart clip(const KitPart& part, float z0, float z1)
{
	using Vertex = std::array<float, 8>;
	KitPart out;
	out.ground = part.ground;
	out.level = part.level;
	for (size_t t = 0; t + 2 < part.idx.size(); t += 3)
	{
		std::vector<Vertex> poly;
		for (int c = 0; c < 3; c++)
		{
			Vertex v;
			std::copy_n(&part.vtx[(size_t)part.idx[t + c] * 8], 8, v.begin());
			poly.push_back(v);
		}
		for (const auto& [plane, keepAbove] : { std::pair{ z0, true }, std::pair{ z1, false } })
		{
			std::vector<Vertex> next;
			for (size_t i = 0; i < poly.size(); i++)
			{
				const Vertex& a = poly[i];
				const Vertex& b = poly[(i + 1) % poly.size()];
				const bool ina = keepAbove ? a[2] >= plane : a[2] <= plane, inb = keepAbove ? b[2] >= plane : b[2] <= plane;
				if (ina) { next.push_back(a); }
				if (ina != inb)
				{
					const float s = (plane - a[2]) / (b[2] - a[2]);
					Vertex m;
					for (int k = 0; k < 8; k++) { m[k] = a[k] + s * (b[k] - a[k]); }
					m[2] = plane;
					next.push_back(m);
				}
			}
			poly = std::move(next);
		}
		for (size_t i = 1; i + 1 < poly.size(); i++)
		{
			for (const Vertex* v : { &poly[0], &poly[i], &poly[i + 1] })
			{
				out.idx.push_back((uint32_t)(out.vtx.size() / 8));
				out.vtx.insert(out.vtx.end(), v->begin(), v->end());
			}
		}
	}
	bounds(out);
	return out;
}

// The part's triangles on one side of the plane x = plane.
KitPart clip_x(const KitPart& part, float plane, bool keepAbove)
{
	using Vertex = std::array<float, 8>;
	KitPart out;
	out.ground = part.ground;
	out.level = part.level;
	for (size_t t = 0; t + 2 < part.idx.size(); t += 3)
	{
		std::vector<Vertex> poly, next;
		for (int c = 0; c < 3; c++)
		{
			Vertex v;
			std::copy_n(&part.vtx[(size_t)part.idx[t + c] * 8], 8, v.begin());
			poly.push_back(v);
		}
		for (size_t i = 0; i < poly.size(); i++)
		{
			const Vertex& a = poly[i];
			const Vertex& b = poly[(i + 1) % poly.size()];
			const bool ina = keepAbove ? a[0] >= plane : a[0] <= plane, inb = keepAbove ? b[0] >= plane : b[0] <= plane;
			if (ina) { next.push_back(a); }
			if (ina != inb)
			{
				const float s = (plane - a[0]) / (b[0] - a[0]);
				Vertex m;
				for (int k = 0; k < 8; k++) { m[k] = a[k] + s * (b[k] - a[k]); }
				m[0] = plane;
				next.push_back(m);
			}
		}
		for (size_t i = 1; i + 1 < next.size(); i++)
		{
			for (const Vertex* v : { &next[0], &next[i], &next[i + 1] })
			{
				out.idx.push_back((uint32_t)(out.vtx.size() / 8));
				out.vtx.insert(out.vtx.end(), v->begin(), v->end());
			}
		}
	}
	bounds(out);
	return out;
}

// A bent part needs vertices where the line turns: every edge running further than kBendStep along the wall is halved, again and
// again. An edge is always cut at its middle, so the two triangles sharing it end up cut at the same points.
void subdivide(KitPart& part)
{
	for (size_t t = 0; !part.rigid && t + 2 < part.idx.size();)
	{
		int longest = 0;
		float reach = 0;
		for (int e = 0; e < 3; e++)
		{
			const float dz = std::fabs(part.vtx[(size_t)part.idx[t + e] * 8 + 2] - part.vtx[(size_t)part.idx[t + (e + 1) % 3] * 8 + 2]);
			if (dz > reach) { reach = dz; longest = e; }
		}
		if (reach <= kBendStep) { t += 3; continue; }
		const uint32_t a = part.idx[t + longest], b = part.idx[t + (longest + 1) % 3], c = part.idx[t + (longest + 2) % 3], mid = (uint32_t)(part.vtx.size() / 8);
		for (int k = 0; k < 8; k++) { part.vtx.push_back(0.5f * (part.vtx[(size_t)a * 8 + k] + part.vtx[(size_t)b * 8 + k])); }
		// a b c -> a mid c (in place, looked at again) and mid b c
		part.idx[t] = a;
		part.idx[t + 1] = mid;
		part.idx[t + 2] = c;
		part.idx.insert(part.idx.end(), { mid, b, c });
	}
}

// The kinds of parts: same triangle count and cross-section (and both rigid or both bent).
std::vector<std::vector<const KitPart*>> kinds_of(const std::vector<KitPart>& parts)
{
	std::vector<std::vector<const KitPart*>> kinds;
	for (const KitPart& part : parts)
	{
		const auto same = std::find_if(kinds.begin(), kinds.end(), [&](const std::vector<const KitPart*>& kind)
		{
			const KitPart& o = *kind[0];
			bool ok = o.idx.size() == part.idx.size() && o.rigid == part.rigid;
			for (int k = 0; k < 2; k++) { ok = ok && std::fabs(o.mn[k] - part.mn[k]) < kSameKind && std::fabs(o.mx[k] - part.mx[k]) < kSameKind; }
			return ok;
		});
		if (same == kinds.end()) { kinds.push_back({ &part }); }
		else { same->push_back(&part); }
	}
	return kinds;
}

// The marker: the heaviest rigid kind that comes often enough. Null when there is none.
const std::vector<const KitPart*>* marker_of(const std::vector<std::vector<const KitPart*>>& kinds)
{
	const std::vector<const KitPart*>* marker = nullptr;
	for (const auto& kind : kinds)
	{
		if (kind[0]->rigid && (int)kind.size() >= kMinMarkers && (!marker || kind[0]->idx.size() > (*marker)[0]->idx.size())) { marker = &kind; }
	}
	return marker;
}

// Cuts the layer's parts into tiles at the middles between its markers; or, for a sculpted side, at the cuts given.
// side (0 = the mesh's -x, 1 = its +x) with yTop: the layer is a face of the wall, and each tile gets lips at its two cuts (below).
Layer make_layer(const std::vector<KitPart>& parts, const std::vector<float>* given = nullptr, int side = -1, float yTop = 0)
{
	Layer layer;
	const std::vector<std::vector<const KitPart*>> kinds = kinds_of(parts);
	const std::vector<const KitPart*>* marker = given ? nullptr : marker_of(kinds);
	const bool ends = marker || given;	// the block's two ends are a head and a tail
	// The block's own extent: its two ends become the head and the tail. It is what runs the block's whole length (a face, the top)
	// that says where the block ends, not what sticks out past it (a trim made to lap over the next block): else the face stops short
	// of the run's end and leaves a slot beside the end face (the user: the pattern doesn't meet the edge).
	float lo = 1e30f, hi = -1e30f;
	for (const KitPart& part : parts) { lo = std::min(lo, part.mn[2]); hi = std::max(hi, part.mx[2]); }
	float in0 = -1e30f, in1 = 1e30f;
	for (const KitPart& part : parts)
	{
		if (part.rigid || part.mx[2] - part.mn[2] < kThrough * (hi - lo)) { continue; }
		in0 = std::max(in0, part.mn[2]);
		in1 = std::min(in1, part.mx[2]);
	}
	if (in0 > -1e29f && in1 - in0 > kThrough * (hi - lo)) { lo = in0; hi = in1; }
	std::vector<float> cuts;
	if (given) { cuts = *given; }
	else if (marker)
	{
		std::vector<float> at;
		for (const KitPart* m : *marker) { at.push_back(0.5f * (m->mn[2] + m->mx[2])); }
		std::sort(at.begin(), at.end());
		for (size_t i = 0; i + 1 < at.size(); i++) { cuts.push_back(0.5f * (at[i] + at[i + 1])); }
		layer.markers = (int)at.size();
		layer.markerTris = (*marker)[0]->idx.size() / 3;
	} else {
		// no rhythm found: the whole block is the one tile
		if (!parts.empty()) { cuts = { lo, hi }; }
	}
	if (cuts.size() < 2) { return layer; }
	layer.pitch = (cuts.back() - cuts.front()) / (float)(cuts.size() - 1);
	std::vector<float> all = cuts;
	all.insert(all.begin(), lo);
	all.push_back(hi);
	for (size_t i = 0; i + 1 < all.size(); i++)
	{
		Tile tile;
		tile.z0 = all[i];
		tile.z1 = all[i + 1];
		if (tile.z1 - tile.z0 < 1.0f) { continue; }	// no end beyond the cut (a layer without a rhythm)
		for (const KitPart& part : parts)
		{
			const float mid = 0.5f * (part.mn[2] + part.mx[2]);
			if (!part.rigid && part.mx[2] - part.mn[2] > kClipShare * layer.pitch)
			{
				KitPart cut = clip(part, tile.z0, tile.z1);
				if (!cut.idx.empty()) { tile.parts.push_back(std::move(cut)); }
			}
			else if (mid >= tile.z0 && mid < tile.z1) { tile.parts.push_back(part); }
		}
		for (KitPart& part : tile.parts) { subdivide(part); }
		// Lips: where the tile was cut, its section goes kLip into the wall, as a sheet in the cut's plane. Any tile may follow any, and
		// the face's relief is not the same at every cut (in here, out there): without the lips the step between two tiles is an open
		// slot into the hollow wall (the user: the in/out pattern doesn't meet the edge). Below the walkway only.
		if (side >= 0)
		{
			KitPart lips;
			for (const KitPart& part : tile.parts)
			{
				if (part.rigid) { continue; }
				for (size_t t = 0; t + 2 < part.idx.size(); t += 3)
				{
					for (int e = 0; e < 3; e++)
					{
						const float* a = &part.vtx[(size_t)part.idx[t + (size_t)e] * 8];
						const float* b = &part.vtx[(size_t)part.idx[t + (size_t)(e + 1) % 3] * 8];
						for (const float plane : { tile.z0, tile.z1 })
						{
							if (std::fabs(a[2] - plane) > 1e-4f || std::fabs(b[2] - plane) > 1e-4f || std::max(a[1], b[1]) > yTop) { continue; }
							const float in = side == 0 ? kLip : -kLip, nz = plane == tile.z0 ? -1.0f : 1.0f;
							const uint32_t base = (uint32_t)(lips.vtx.size() / 8);
							for (const float* v : { a, b })
							{
								lips.vtx.insert(lips.vtx.end(), { v[0], v[1], plane, 0, 0, nz, v[6], v[7] });
								lips.vtx.insert(lips.vtx.end(), { v[0] + in, v[1], plane, 0, 0, nz, v[6], v[7] });
							}
							lips.idx.insert(lips.idx.end(), { base, base + 1, base + 2, base + 2, base + 1, base + 3 });
						}
					}
				}
			}
			if (!lips.idx.empty())
			{
				bounds(lips);
				tile.parts.push_back(std::move(lips));
			}
		}
		if (ends && i == 0) { layer.head = std::move(tile); }
		else if (ends && i + 2 == all.size()) { layer.tail = std::move(tile); }
		else { layer.tiles.push_back(std::move(tile)); }
	}
	return layer;
}

// a small deterministic generator (the same wall every run)
struct Random
{
	uint32_t state;
	uint32_t next() { state = state * 1664525u + 1013904223u; return state >> 8; }
	int below(int n) { return (int)(next() % (uint32_t)n); }
	double between(double a, double b) { return a + (b - a) * (next() % 10000) / 10000.0; }
};

// One part onto the line: a mesh z goes to the distance distanceOf(z). A rigid part keeps its shape and is turned to the line's heading;
// with tilt it also leans with the walkway's slope there (what hangs on a face or lies on the deck), without it stays upright (a post).
template <class DistanceOf>
void lay(const KitPart& part, const BayFrame& f, const Line& line, DistanceOf distanceOf, std::vector<float>& vtx, std::vector<uint32_t>& idx, bool tilt, double lift = 0, const std::function<Level(double)>* level = nullptr)
{
	// the mesh's +z runs along the line when its +x is the line's left; else it is laid backwards (so it is turned, not mirrored)
	const double dir = f.xIsLeft ? 1.0 : -1.0;
	const uint32_t base = (uint32_t)(vtx.size() / 8);
	const double midX = 0.5 * (part.mn[0] + part.mx[0]), midZ = 0.5 * (part.mn[2] + part.mx[2]);
	for (size_t v = 0; v + 7 < part.vtx.size(); v += 8)
	{
		const float* in = &part.vtx[v];
		double centre[3], across[2], along[2], slope = 0;
		double at = distanceOf(part.rigid ? midZ : (double)in[2]);
		// a feature's part: at its feature's height all along
		double h = in[1] - f.yTop, lz = (in[2] - midZ) * f.scale, own = 0;
		bool feature = false;
		if (level && part.level)
		{
			const Level l = (*level)(at);
			feature = l.top > 0;
			own = line.height(l.at);
			if (feature && l.turn)
			{
				// turned about the feature's middle at the walkway's height, in the plane along the wall
				const double c = 1.0 / std::sqrt(1.0 + l.slope * l.slope), u = at + (part.rigid ? dir * lz : 0.0) - l.at, v = h * f.scale, u2 = u * c - v * l.slope * c;
				h = (u * l.slope * c + v * c) / f.scale;
				if (part.rigid) { lz = dir * (l.at + u2 - at); }
				else { at = l.at + u2; }
			}
			else if (feature) { h -= l.drop / f.scale * std::clamp(1.0 - h / l.top, 0.0, 1.0); }	// its foot stretched down to the walkway's low end
		}
		line.frame(at, centre, across, along, &slope);
		if (feature)
		{
			centre[1] = own;
			slope = 0;
		}
		double lean = 0;	// a rigid part's rise along its own length
		// toward the mesh's +x: across, and the same without the mitre's stretch
		const double ax = dir * across[0], az = dir * across[1], al = std::max(1e-9, std::hypot(ax, az)), ux = ax / al, uz = az / al;
		const double zx = dir * along[0], zz = dir * along[1];	// the mesh's +z
		double px, pz;
		if (part.rigid)
		{
			// its middle goes where a bent point would; around it the part is only turned to the line's heading
			const double lx = (in[0] - midX) * f.scale;
			if (tilt) { lean = dir * lz * slope; }	// the mesh's +z runs with the line (dir 1) or against it
			// It faces square to the across direction, which turns smoothly through a corner (the line's own direction jumps at every station).
			px = centre[0] + (midX - f.xMid) * f.scale * ax + lx * ux - lz * uz;
			pz = centre[2] + (midX - f.xMid) * f.scale * az + lx * uz + lz * ux;
		} else {
			px = centre[0] + (in[0] - f.xMid) * f.scale * ax;
			pz = centre[2] + (in[0] - f.xMid) * f.scale * az;
		}
		vtx.insert(vtx.end(), { (float)px, (float)(centre[1] + h * f.scale + lean + lift), (float)pz, (float)(in[3] * ux + in[5] * zx), in[4], (float)(in[3] * uz + in[5] * zz), in[6], in[7] });
	}
	for (const uint32_t i : part.idx) { idx.push_back(base + i); }
}

// A layer along the whole line. With ends, the run starts with the block's own start and finishes with its own end (at their own
// length), so the wall's ends have the outline the end face was made for. Between them: as many tiles as fit, each stretched a
// little so a whole number does; never the same variant twice running.
int lay_layer(const Layer& layer, const BayFrame& f, const Line& line, Random& random, bool ends, std::vector<float>& vtx, std::vector<uint32_t>& idx)
{
	if (layer.tiles.empty()) { return 0; }
	const double total = line.at.back();
	// a tile on the stretch d0 .. d1: the mesh's z runs along the line when its +x is the line's left, else against it
	const auto place = [&](const Tile& tile, double d0, double d1)
	{
		const auto distanceOf = [&](double z)
		{
			const double share = (z - tile.z0) / (tile.z1 - tile.z0);
			return f.xIsLeft ? d0 + share * (d1 - d0) : d1 - share * (d1 - d0);
		};
		for (const KitPart& part : tile.parts) { lay(part, f, line, distanceOf, vtx, idx, true); }
	};
	double head = ends && !layer.head.parts.empty() ? (layer.head.z1 - layer.head.z0) * f.scale : 0.0;
	double tail = ends && !layer.tail.parts.empty() ? (layer.tail.z1 - layer.tail.z0) * f.scale : 0.0;
	if (head + tail > 0.8 * total) { head = tail = 0; }	// a run too short for them
	// the block's start lies where the mesh's z begins on the line
	const double first = f.xIsLeft ? head : tail, last = f.xIsLeft ? tail : head;
	if (head > 0) { place(layer.head, f.xIsLeft ? 0.0 : total - head, f.xIsLeft ? head : total); }
	if (tail > 0) { place(layer.tail, f.xIsLeft ? total - tail : 0.0, f.xIsLeft ? total : tail); }
	const double middle = total - first - last;
	const int count = std::max(1, (int)std::lround(middle / (layer.pitch * f.scale)));
	const double length = middle / count;
	int before = -1;
	for (int k = 0; k < count; k++)
	{
		int pick = random.below((int)layer.tiles.size());
		if (pick == before && layer.tiles.size() > 1) { pick = (pick + 1) % (int)layer.tiles.size(); }
		before = pick;
		place(layer.tiles[(size_t)pick], first + k * length, first + (k + 1) * length);
	}
	return count + (head > 0) + (tail > 0);
}

// The mesh's connected parts sorted into plates, the top layer and the face layer (rigid set; not subdivided).
void sort_parts(const std::vector<float>& vtx, const std::vector<uint32_t>& idx, float yTop, std::vector<KitPart>& plates, std::vector<KitPart>& top, std::vector<KitPart>& face)
{
	// weld by position, then union the three corners of every triangle
	const size_t count = vtx.size() / 8;
	std::map<std::tuple<int, int, int>, uint32_t> welded;
	std::vector<uint32_t> weldOf(count), parent;
	for (size_t v = 0; v < count; v++)
	{
		const auto key = std::make_tuple((int)std::lround(vtx[v * 8] * 100), (int)std::lround(vtx[v * 8 + 1] * 100), (int)std::lround(vtx[v * 8 + 2] * 100));
		const auto [it, fresh] = welded.try_emplace(key, (uint32_t)parent.size());
		if (fresh) { parent.push_back((uint32_t)parent.size()); }
		weldOf[v] = it->second;
	}
	const auto find = [&](uint32_t a)
	{
		while (parent[a] != a) { parent[a] = parent[parent[a]]; a = parent[a]; }
		return a;
	};
	for (size_t t = 0; t + 2 < idx.size(); t += 3)
	{
		const uint32_t root = find(weldOf[idx[t]]);
		parent[find(weldOf[idx[t + 1]])] = root;
		parent[find(weldOf[idx[t + 2]])] = root;
	}
	std::vector<KitPart> parts;
	std::map<uint32_t, size_t> partOf;	// root -> part
	std::vector<std::map<uint32_t, uint32_t>> remap;
	for (size_t t = 0; t + 2 < idx.size(); t += 3)
	{
		const auto [it, fresh] = partOf.try_emplace(find(weldOf[idx[t]]), parts.size());
		if (fresh)
		{
			parts.emplace_back();
			remap.emplace_back();
		}
		KitPart& part = parts[it->second];
		for (int c = 0; c < 3; c++)
		{
			const uint32_t v = idx[t + c];
			const auto [slot, added] = remap[it->second].try_emplace(v, (uint32_t)(part.vtx.size() / 8));
			if (added) { part.vtx.insert(part.vtx.end(), vtx.begin() + (long)v * 8, vtx.begin() + (long)v * 8 + 8); }
			part.idx.push_back(slot->second);
		}
	}
	for (KitPart& part : parts)
	{
		bounds(part);
		part.rigid = part.mx[2] - part.mn[2] < kRigidMaxLength;
		const bool plate = part.mx[1] - part.mn[1] < kPlateMaxHeight && std::fabs(part.mn[1] - yTop) < 1.0f;	// flat, and lying on the walkway (a rail is flat too, but up in the air)
		if (plate) { part.rigid = false; }
		(plate ? plates : part.mn[1] >= yTop - kTopBelow ? top : face).push_back(std::move(part));
	}
}


// Parts straight between two points: the mesh's z0 goes to a, z1 to b (walkway points for the mesh's x = xRef), everything else keeps its
// place relative to that line: across it, and above the walkway.
void lay_chord(const std::vector<KitPart>& parts, float z0, float z1, double xRef, const double a[3], const double b[3], const BayFrame& f, std::vector<float>& vtx, std::vector<uint32_t>& idx)
{
	const double len = std::max(1e-9, std::hypot(b[0] - a[0], b[2] - a[2])), zx = (b[0] - a[0]) / len, zz = (b[2] - a[2]) / len;	// the mesh's +z
	const double ux = zz, uz = -zx;	// the mesh's +x: a turn, not a mirror
	for (const KitPart& part : parts)
	{
		const uint32_t base = (uint32_t)(vtx.size() / 8);
		for (size_t v = 0; v + 7 < part.vtx.size(); v += 8)
		{
			const float* in = &part.vtx[v];
			const double t = (in[2] - z0) / (z1 - z0), side = (in[0] - xRef) * f.scale;
			vtx.insert(vtx.end(), { (float)(a[0] + t * (b[0] - a[0]) + side * ux), (float)(a[1] + t * (b[1] - a[1]) + (in[1] - f.yTop) * f.scale), (float)(a[2] + t * (b[2] - a[2]) + side * uz),
				(float)(in[3] * ux + in[5] * zx), in[4], (float)(in[3] * uz + in[5] * zz), in[6], in[7] });
		}
		for (const uint32_t i : part.idx) { idx.push_back(base + i); }
	}
}

// A sculpted side laid out: which stretch lies where. t counts stretches from the first whole one (the block's head, when the run
// starts with it, is t -1 .. 0; the tail is the last); knots tie t to the distance along the side's edge line, measured in the
// direction the mesh's z runs.
struct SideLayout
{
	struct Laid { const Tile* tile; double t0; };
	std::vector<Laid> tiles;
	std::vector<std::pair<double, double>> knots;	// (t, distance), both rising
	double total = 0;
	bool forward = true;	// the mesh's z runs with the line
	int count = 0;			// whole stretches between head and tail
	int anchors = 0, dropped = 0;
	std::string why;	// per anchor given up: the reason and its place
	double stretch[2] = { 1, 1 };
	double scale = 1;
	std::vector<std::array<double, 2>> before;	// per tile: the stiff and the loose length (placed, unstretched) of all the tiles before it

	// how much stiff and how much loose length lies before the stretch count t
	void lengths(double t, double& stiff, double& loose) const
	{
		const size_t i = (size_t)std::clamp((int)std::floor(t - tiles[0].t0), 0, (int)tiles.size() - 1);
		const Tile& tile = *tiles[i].tile;
		const double z = tile.z0 + std::clamp(t - tiles[i].t0, 0.0, 1.0) * (tile.z1 - tile.z0);
		double in = 0;
		for (const auto& zone : tile.stiff) { in += std::clamp(z, (double)zone[0], (double)zone[1]) - zone[0]; }
		stiff = before[i][0] + in * scale;
		loose = before[i][1] + (z - tile.z0 - in) * scale;
	}

	// The distance along the edge line (from the line's start) of the stretch count t. Between two knots the stiff ranges keep their
	// length and the plain wall between them takes all the stretching (so a shield is not widened and its chain still meets it).
	double d(double t) const
	{
		size_t j = 0;
		while (j + 2 < knots.size() && t > knots[j + 1].first) { j++; }
		double m = knots[j].second + (t - knots[j].first) / std::max(1e-9, knots[j + 1].first - knots[j].first) * (knots[j + 1].second - knots[j].second);
		if (!before.empty())
		{
			double sa, la, sb, lb, st, lt;
			lengths(knots[j].first, sa, la);
			lengths(knots[j + 1].first, sb, lb);
			lengths(t, st, lt);
			const double give = (knots[j + 1].second - knots[j].second - (sb - sa)) / std::max(1e-9, lb - la);
			if (lb - la > 1e-6 && give >= kGiveMin) { m = knots[j].second + (st - sa) + give * (lt - la); }
		}
		return forward ? m : total - m;
	}
};

uint32_t side_seed(uint32_t seed, int side) { return seed * 2654435761u + 977u * (uint32_t)(side + 1); }

// The run starts with the block's head and finishes with its tail (at their own length), like any wallpaper. Between them whole
// stretches, as many as fit; an anchor ties its phase of a stretch to its place, and the stretches between two anchors share what
// is left over. An anchor that would stretch them too far, or sits in the head or the tail, is given up.
SideLayout lay_out(const Layer& layer, const BayFrame& f, double total, uint32_t seed, std::vector<SideAnchor> anchors)
{
	SideLayout out;
	out.total = total;
	out.forward = f.xIsLeft;
	if (layer.tiles.empty()) { return out; }
	const double pitch = layer.pitch * f.scale;
	double head = layer.head.parts.empty() ? 0.0 : (layer.head.z1 - layer.head.z0) * f.scale, tail = layer.tail.parts.empty() ? 0.0 : (layer.tail.z1 - layer.tail.z0) * f.scale;
	if (head + tail > 0.8 * total) { head = tail = 0; }	// a run too short for them
	// The ends at a gates (SideAnchor::gate) are not places: the stretches next to a gate are laid at their own length from it, the
	// slack going to the far end (one gate), or to the middle (two gates: each half laid from its own gate).
	bool gateHead = false, gateTail = false;	// in the mesh's z: the head end, the tail end
	for (const SideAnchor& a : anchors) { if (a.gate) { (((a.gate == 1) == out.forward) ? gateHead : gateTail) = true; } }
	anchors.erase(std::remove_if(anchors.begin(), anchors.end(), [](const SideAnchor& a) { return a.gate != 0; }), anchors.end());
	for (SideAnchor& a : anchors) { if (!out.forward) { a.d = total - a.d; } }
	std::sort(anchors.begin(), anchors.end(), [](const SideAnchor& x, const SideAnchor& y) { return x.d < y.d; });
	out.anchors = (int)anchors.size();
	int nominalHead = 0, nominalTail = 0;	// whole stretches kept at their own length from a gate
	if (gateHead || gateTail)
	{
		const double half = gateHead && gateTail ? 0.5 * total : total;
		if (gateHead) { nominalHead = std::max(0, (int)std::floor((half - head - 0.5 * pitch) / pitch)); nominalHead = gateTail ? nominalHead : std::min(nominalHead, 1); }
		if (gateTail) { nominalTail = std::max(0, (int)std::floor((half - tail - 0.5 * pitch) / pitch)); nominalTail = gateHead ? nominalTail : std::min(nominalTail, 1); }
	}
	const auto fits = [&](const std::pair<double, double>& from, double t, double d)	// the stretches from a knot to the count t at the distance d
	{
		const double stretch = (d - from.second) / std::max(1e-9, (t - from.first) * pitch);
		return t - from.first >= 0.4 && stretch >= kStretchMin && stretch <= kStretchMax;
	};
	// The anchors that must hold (SideAnchor::first) are laid first, the others where they still fit between them. Where one that must
	// hold is lost to the block's head or tail, the run is laid again without that end piece.
	for (int attempt = 0; attempt < 3; attempt++)
	{
		out.knots.clear();
		out.dropped = 0;
		out.why.clear();
		if (head > 0) { out.knots.emplace_back(-1.0, 0.0); }
		out.knots.emplace_back(0.0, head);
		if (nominalHead > 0) { out.knots.emplace_back((double)nominalHead, head + nominalHead * pitch); }
		const size_t own = out.knots.size();
		std::vector<bool> must(own, false);	// per knot: an anchor's that must hold
		bool lostAtHead = false, lostAtTail = false;
		const double far = total - tail - nominalTail * pitch;	// where the stretches that take the slack end
		for (int pass = 0; pass < 2; pass++)
		{
			for (const SideAnchor& a : anchors)
			{
				if (a.first != (pass == 0)) { continue; }
				// beside a gate the first whole stretch is the gate's: an anchor in it is given up (the turret stays where it stands)
				if ((gateHead && a.d < head + pitch) || (gateTail && a.d > total - tail - pitch))
				{
					out.dropped++;
					out.why += " [in the gate's first stretch, d " + std::to_string((int)a.d) + " of " + std::to_string((int)total) + (a.first ? ", RAMP" : "") + "]";
					continue;
				}
				size_t j = own - 1;	// the knot before it
				while (j + 1 < out.knots.size() && out.knots[j + 1].second < a.d) { j++; }
				const double nearest = std::round(out.knots[j].first + (a.d - out.knots[j].second) / pitch - a.phase) + a.phase;
				double t = 0;
				bool found = false;
				for (const double shift : { 0.0, 1.0, -1.0 })	// the nearest count, else one stretch more or fewer
				{
					if (found) { break; }
					t = nearest + shift;
					found = fits(out.knots[j], t, a.d) && (j + 1 == out.knots.size() || fits({ t, a.d }, out.knots[j + 1].first, out.knots[j + 1].second));
				}
				const bool late = a.d > far - 0.4 * pitch;
				if (!found || late)
				{
					out.dropped++;
					out.why += std::string(late ? " [too near the far end" : " [does not fit between the knots") + ", d " + std::to_string((int)a.d) + " of " + std::to_string((int)total) + (a.first ? ", RAMP" : "") + "]";
					lostAtHead = lostAtHead || (a.first && !late && j + 1 == own && head > 0);
					lostAtTail = lostAtTail || (a.first && late && tail > 0);
					continue;
				}
				out.knots.insert(out.knots.begin() + (long)j + 1, { t, a.d });
				must.insert(must.begin() + (long)j + 1, a.first);
			}
		}
		// the end: a whole number of stretches; an anchor too close to the end for that is given up
		for (;;)
		{
			const auto [tc, mc] = out.knots.back();
			const int least = (int)std::ceil(tc + 0.3);
			out.count = std::max(least, (int)std::lround(tc + (far - mc) / pitch));
			const auto stretch_at = [&, tc = tc, mc = mc](int count) { return (far - mc) / std::max(1e-9, (count - tc) * pitch); };
			double stretch = stretch_at(out.count);
			// one stretch more or fewer where the nearest count is out of range (an anchor half a stretch before the end)
			for (const int other : { out.count + 1, out.count - 1 })
			{
				const bool bad = stretch < kStretchMin || stretch > kStretchMax;
				if (bad && other >= least && stretch_at(other) >= kStretchMin && stretch_at(other) <= kStretchMax) { out.count = other; stretch = stretch_at(other); }
			}
			if (out.knots.size() == own || (stretch >= kStretchMin && stretch <= kStretchMax)) { break; }
			lostAtTail = lostAtTail || (must.back() && tail > 0);
			out.knots.pop_back();
			must.pop_back();
			out.dropped++;
			out.why += " [too near the end for a whole count]";
		}
		if (!lostAtHead && !lostAtTail) { break; }
		if (lostAtHead) { head = 0; }
		if (lostAtTail) { tail = 0; }
	}
	out.knots.emplace_back((double)out.count, total - tail - nominalTail * pitch);
	if (nominalTail > 0) { out.knots.emplace_back((double)(out.count + nominalTail), total - tail); out.count += nominalTail; }
	if (tail > 0) { out.knots.emplace_back(out.count + 1.0, total); }
	for (size_t k = head > 0 ? 1 : 0; k + (tail > 0 ? 2 : 1) < out.knots.size(); k++)
	{
		const double stretch = (out.knots[k + 1].second - out.knots[k].second) / std::max(1e-9, (out.knots[k + 1].first - out.knots[k].first) * pitch);
		out.stretch[0] = k == (head > 0 ? 1u : 0u) ? stretch : std::min(out.stretch[0], stretch);
		out.stretch[1] = k == (head > 0 ? 1u : 0u) ? stretch : std::max(out.stretch[1], stretch);
	}
	Random random{ seed };
	if (head > 0) { out.tiles.push_back({ &layer.head, -1.0 }); }
	int before = -1;
	for (int k = 0; k < out.count; k++)
	{
		int pick = random.below((int)layer.tiles.size());
		if (pick == before && layer.tiles.size() > 1) { pick = (pick + 1) % (int)layer.tiles.size(); }
		before = pick;
		out.tiles.push_back({ &layer.tiles[(size_t)pick], (double)k });
	}
	if (tail > 0) { out.tiles.push_back({ &layer.tail, (double)out.count }); }
	out.scale = f.scale;
	double stiff = 0, loose = 0;
	for (const SideLayout::Laid& laid : out.tiles)
	{
		out.before.push_back({ stiff, loose });
		double in = 0;
		for (const auto& zone : laid.tile->stiff) { in += zone[1] - zone[0]; }
		stiff += in * f.scale;
		loose += (laid.tile->z1 - laid.tile->z0 - in) * f.scale;
	}
	return out;
}

// Where a mesh point goes when what it belongs to keeps its shape about (midX, midZ), that middle standing at distance d of the line:
// as lay() puts a rigid part, leaning with the walkway. y = the walkway's height under it.
void rigid_point(const BayFrame& f, const Line& line, double d, double midX, double midZ, double x, double z, double out[3])
{
	const double dir = f.xIsLeft ? 1.0 : -1.0;
	double centre[3], across[2], along[2], slope = 0;
	line.frame(d, centre, across, along, &slope);
	const double ax = dir * across[0], az = dir * across[1], al = std::max(1e-9, std::hypot(ax, az)), ux = ax / al, uz = az / al;
	const double lx = (x - midX) * f.scale, lz = (z - midZ) * f.scale;
	out[0] = centre[0] + (midX - f.xMid) * f.scale * ax + lx * ux - lz * uz;
	out[1] = centre[1] + dir * lz * slope;
	out[2] = centre[2] + (midX - f.xMid) * f.scale * az + lx * uz + lz * ux;
}

// A sculpted side onto its edge line: every stretch with all its parts; and (extras) its collision boxes and its balconies' floors.
void lay_side(const WallKit& kit, int s, const BayFrame& f, const Line& edge, const SideLayout& layout, const std::vector<std::array<double, 2>>& ramps, std::vector<float>& vtx, std::vector<uint32_t>& idx, SideExtras* extras)
{
	// kLevelStiff: the features as distances: from, to; and what becomes of each
	std::vector<std::pair<std::array<double, 2>, Level>> flat;
	for (const SideLayout::Laid& laid : layout.tiles)
	{
		for (const auto& zone : laid.tile->level)
		{
			const double p = layout.d(laid.t0 + (zone[0] - laid.tile->z0) / (laid.tile->z1 - laid.tile->z0)), q = layout.d(laid.t0 + (zone[1] - laid.tile->z0) / (laid.tile->z1 - laid.tile->z0));
			const double a = std::min(p, q), b = std::max(p, q), rise = edge.height(b) - edge.height(a);
			Level l;
			l.at = 0.5 * (a + b);
			l.top = zone[2];
			l.turn = zone[3] > 0;
			if (l.turn)
			{
				l.slope = rise / std::max(1e-9, b - a);
				// not where the walkway bends under it (the user: not at the edges of a slope, where it changes direction), not in a ramp's landing (it must not block stairs)
				for (const double t : { 0.25, 0.5, 0.75 }) { l.gone = l.gone || std::fabs(edge.height(a + t * (b - a)) - edge.height(a) - t * rise) > kTurnFit; }
				for (const auto& ramp : ramps) { l.gone = l.gone || (a < ramp[1] + kClearRamp && b > ramp[0] - kClearRamp); }
			}
			else { l.drop = 0.5 * std::fabs(rise); }
			flat.push_back({ { a, b }, l });
		}
	}
	std::sort(flat.begin(), flat.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
	const std::function<Level(double)> level = [&](double d)
	{
		const auto next = std::upper_bound(flat.begin(), flat.end(), d, [](double at, const auto& one) { return at < one.first[0]; });	// the first feature beginning after d
		if (next == flat.begin() || d > (next - 1)->first[1]) { return Level{ d }; }
		return (next - 1)->second;
	};
	for (const SideLayout::Laid& laid : layout.tiles)
	{
		const Tile& tile = *laid.tile;
		const auto distanceOf = [&](double z) { return layout.d(laid.t0 + (z - tile.z0) / (tile.z1 - tile.z0)); };
		for (const KitPart& part : tile.parts)
		{
			if (kLevelStiff && part.level && level(distanceOf(0.5 * (part.mn[2] + part.mx[2]))).gone) { continue; }
			lay(part, f, edge, distanceOf, vtx, idx, true, 0, kLevelStiff ? &level : nullptr);
		}
		if (!extras) { continue; }
		// a bastion's or a pillar's box: its two ends where the stretch puts them
		for (const KitBox& box : tile.boxes)
		{
			const Level whole = kLevelStiff ? level(distanceOf(0.5 * (box.mn[2] + box.mx[2]))) : Level{};
			if (whole.gone) { continue; }
			std::array<float, 24> prism;
			int k = 0;
			for (const float z : { box.mn[2], box.mx[2] })
			{
				for (const auto& [x, y] : { std::pair{ box.mn[0], box.mn[1] }, std::pair{ box.mx[0], box.mn[1] }, std::pair{ box.mx[0], box.mx[1] }, std::pair{ box.mn[0], box.mx[1] } })
				{
					double p[3];
					edge.point(distanceOf(z), x, f.xMid, f.scale, f.xIsLeft, p);
					if (whole.top > 0 && !whole.turn) { p[1] = edge.height(whole.at); }	// a turned one's box follows the slope as it is
					prism[(size_t)k++] = (float)p[0];
					prism[(size_t)k++] = (float)(p[1] + (y - f.yTop) * f.scale);
					prism[(size_t)k++] = (float)p[2];
				}
			}
			extras->boxes.push_back(prism);
		}
		// A balcony keeps its shape (as what is drawn of it does). Its floor is a walkable patch: the far edge as the balcony has it, the
		// near edge ON the walkway strip's edge line (with a point at every station between), so patch and strip share that edge.
		for (const Patch& patch : tile.patches)
		{
			const double dp = distanceOf(patch.pivot[1]);
			std::array<float, 24> prism;
			int k = 0;
			for (const float z : { patch.box.mn[2], patch.box.mx[2] })
			{
				for (const auto& [x, y] : { std::pair{ patch.box.mn[0], patch.box.mn[1] }, std::pair{ patch.box.mx[0], patch.box.mn[1] }, std::pair{ patch.box.mx[0], patch.box.mx[1] }, std::pair{ patch.box.mn[0], patch.box.mx[1] } })
				{
					double p[3];
					rigid_point(f, edge, dp, patch.pivot[0], patch.pivot[1], x, z, p);
					prism[(size_t)k++] = (float)p[0];
					prism[(size_t)k++] = (float)(p[1] + (y - f.yTop) * f.scale);
					prism[(size_t)k++] = (float)p[2];
				}
			}
			extras->boxes.push_back(prism);
			double nearP[2][3], farP[2][3], da[2];
			for (int e = 0; e < 2; e++)
			{
				const float z = e ? patch.box.mx[2] : patch.box.mn[2];
				rigid_point(f, edge, dp, patch.pivot[0], patch.pivot[1], kit.xEdge[s], z, nearP[e]);
				rigid_point(f, edge, dp, patch.pivot[0], patch.pivot[1], s == 1 ? patch.box.mx[0] : patch.box.mn[0], z, farP[e]);
				const float at[3] = { (float)nearP[e][0], (float)nearP[e][1], (float)nearP[e][2] };
				da[e] = edge_distance(f, edge.stations, s, at);
			}
			const int lo = da[0] <= da[1] ? 0 : 1, hi = 1 - lo;
			if (da[hi] - da[lo] < 1.0) { continue; }
			std::vector<double> ds = { da[lo] };
			for (const double at : edge.at) { if (at > da[lo] + 0.5 && at < da[hi] - 0.5) { ds.push_back(at); } }
			ds.push_back(da[hi]);
			for (size_t i = 0; i + 1 < ds.size(); i++)
			{
				std::array<float, 12> quad;
				// near i, near i + 1, far i + 1, far i; level across, as the strip is
				const double dq[4] = { ds[i], ds[i + 1], ds[i + 1], ds[i] };
				for (int c = 0; c < 4; c++)
				{
					double on[3];
					edge.on_line(dq[c], on);
					const double share = (dq[c] - da[lo]) / (da[hi] - da[lo]);
					const bool far = c >= 2;
					quad[(size_t)c * 3] = (float)(far ? farP[lo][0] + share * (farP[hi][0] - farP[lo][0]) : on[0]);
					quad[(size_t)c * 3 + 1] = (float)on[1];
					quad[(size_t)c * 3 + 2] = (float)(far ? farP[lo][2] + share * (farP[hi][2] - farP[lo][2]) : on[2]);
				}
				extras->patches.push_back(quad);
			}
		}
	}
}

}

WallKit make_kit(const std::vector<float>& vtx, const std::vector<uint32_t>& idx, float yTop, float x0, float x1, const std::vector<KitBox>& col)
{
	WallKit kit;
	kit.xEdge[0] = x0;
	kit.xEdge[1] = x1;
	const float xMid = 0.5f * (x0 + x1);
	std::vector<KitPart> face, top;
	sort_parts(vtx, idx, yTop, kit.plates, top, face);
	kit.parts = (int)(kit.plates.size() + top.size() + face.size());
	for (KitPart& plate : kit.plates) { plate.rigid = true; }	// a plate is laid as it is
	float zMin = 1e30f, zMax = -1e30f;
	for (const KitPart& part : face) { zMin = std::min(zMin, part.mn[2]); zMax = std::max(zMax, part.mx[2]); }
	const auto side = [&](const KitPart& part) { return 0.5f * (part.mn[0] + part.mx[0]) > xMid ? 1 : 0; };

	// the skins: what hangs on a face goes with it; the shell (the part reaching across the wall) is cut into its two faces and its top
	std::vector<KitPart> skin[2], deck;
	for (KitPart& part : face)
	{
		if (part.mx[0] - part.mn[0] < 0.5f * (x1 - x0)) { skin[side(part)].push_back(std::move(part)); continue; }
		KitPart cut[3];	// -x face, +x face, top
		for (size_t t = 0; t + 2 < part.idx.size(); t += 3)
		{
			const float* p[3] = { &part.vtx[(size_t)part.idx[t] * 8], &part.vtx[(size_t)part.idx[t + 1] * 8], &part.vtx[(size_t)part.idx[t + 2] * 8] };
			const float e1[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] }, e2[3] = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
			const float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
			const float nl = std::max(1e-9f, std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]));
			// The block's two end faces are not part of the wallpaper: the one at its start is kept to close a run's ends. (A triangle that
			// faces along the wall elsewhere is the side of a rib, and stays.)
			const bool along = std::fabs(n[2]) / nl > 0.9f;
			if (along && std::max({ p[0][2], p[1][2], p[2][2] }) < part.mn[2] + 0.5f)
			{
				for (const float* v : p)
				{
					kit.cap.idx.push_back((uint32_t)(kit.cap.vtx.size() / 8));
					kit.cap.vtx.insert(kit.cap.vtx.end(), v, v + 8);
				}
				continue;
			}
			if (along && std::min({ p[0][2], p[1][2], p[2][2] }) > part.mx[2] - 0.5f) { continue; }
			// the top: facing up, at the walkway's height (not the top of a parapet or a bastion: that is its face's)
			const bool up = std::fabs(n[1]) / nl > 0.7f && std::min({ p[0][1], p[1][1], p[2][1] }) > yTop - kTopBelow && std::max({ p[0][1], p[1][1], p[2][1] }) < yTop + kTopBelow;
			KitPart& out = cut[up ? 2 : (p[0][0] + p[1][0] + p[2][0]) / 3 > xMid ? 1 : 0];
			for (const float* v : p)
			{
				out.idx.push_back((uint32_t)(out.vtx.size() / 8));
				out.vtx.insert(out.vtx.end(), v, v + 8);
			}
		}
		for (int k = 0; k < 3; k++)
		{
			if (cut[k].idx.empty()) { continue; }
			bounds(cut[k]);
			KitPart& bare = k == 2 ? kit.shellTop : kit.shell[k];
			const uint32_t base = (uint32_t)(bare.vtx.size() / 8);
			bare.vtx.insert(bare.vtx.end(), cut[k].vtx.begin(), cut[k].vtx.end());
			for (const uint32_t i : cut[k].idx) { bare.idx.push_back(base + i); }
			bounds(bare);
			(k == 2 ? deck : skin[k]).push_back(std::move(cut[k]));
		}
	}
	kit.xFace[0] = x0;
	kit.xFace[1] = x1;
	for (const KitPart& part : deck) { kit.xFace[0] = std::min(kit.xFace[0], part.mn[0]); kit.xFace[1] = std::max(kit.xFace[1], part.mx[0]); }
	// The bare shell's top is made, not cut: the block's own top is open where something stands on it (a turret housing, a bastion), and
	// on a bare stretch nothing stands there. One flat sheet at the walkway's height, from face to face (each face's outermost point at
	// that height), carrying the top's texture: its uv as a plane fitted through the cut top's own. It lies a hair under the walkway, so
	// where a bare piece overlaps the decorated wall the deck shows, not this.
	{
		float fx[2] = { kit.xFace[0], kit.xFace[1] };
		for (int s = 0; s < 2; s++)
		{
			for (size_t v = 0; v + 7 < kit.shell[s].vtx.size(); v += 8)
			{
				const float* p = &kit.shell[s].vtx[v];
				if (std::fabs(p[1] - yTop) < kTopBelow) { fx[s] = s ? std::max(fx[s], p[0]) : std::min(fx[s], p[0]); }
			}
		}
		// least squares: uv = c0 + c1 x + c2 z
		double m[3][3] = {}, rhs[2][3] = {}, c[2][3] = {};
		for (size_t v = 0; v + 7 < kit.shellTop.vtx.size(); v += 8)
		{
			const float* p = &kit.shellTop.vtx[v];
			const double row[3] = { 1.0, p[0] - xMid, p[2] - zMin };
			for (int i = 0; i < 3; i++)
			{
				for (int j = 0; j < 3; j++) { m[i][j] += row[i] * row[j]; }
				rhs[0][i] += row[i] * p[6];
				rhs[1][i] += row[i] * p[7];
			}
		}
		const auto det = [](const double a[3][3]) { return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]); };
		const double whole = det(m);
		for (int k = 0; k < 2 && std::fabs(whole) > 1e-9; k++)
		{
			for (int j = 0; j < 3; j++)
			{
				double swapped[3][3];
				for (int i = 0; i < 3; i++) { for (int n = 0; n < 3; n++) { swapped[i][n] = n == j ? rhs[k][i] : m[i][n]; } }
				c[k][j] = det(swapped) / whole;
			}
		}
		const int kAlong = 16;
		kit.shellTop = KitPart();
		for (int i = 0; i <= kAlong; i++)
		{
			const float z = zMin + (zMax - zMin) * (float)i / kAlong;
			for (int s = 0; s < 2; s++)
			{
				const double dx = fx[s] - xMid, dz = z - zMin;
				kit.shellTop.vtx.insert(kit.shellTop.vtx.end(), { fx[s], yTop - 0.3f, z, 0.0f, 1.0f, 0.0f, (float)(c[0][0] + c[0][1] * dx + c[0][2] * dz), (float)(c[1][0] + c[1][1] * dx + c[1][2] * dz) });
			}
			if (i == 0) { continue; }
			const uint32_t b = (uint32_t)(2 * i);
			kit.shellTop.idx.insert(kit.shellTop.idx.end(), { b - 2, b, b - 1, b - 1, b, b + 1 });
		}
		bounds(kit.shellTop);
		// Each bare face gets a backing: one flat sheet from the top's edge to the wall's foot, 1 u inside the face. The shell's own face is
		// open wherever the block covers it with cladding (level 4: most of it), and a bare stretch has no cladding (the user: a gap).
		float foot = yTop;
		for (size_t v = 1; v < vtx.size(); v += 8) { foot = std::min(foot, vtx[v]); }
		for (int s = 0; s < 2; s++)
		{
			float low = fx[s], uv[2] = {};
			const size_t count = kit.shell[s].vtx.size() / 8;
			for (size_t v = 0; v + 7 < kit.shell[s].vtx.size(); v += 8)
			{
				const float* p = &kit.shell[s].vtx[v];
				if (p[1] < foot + 0.1f * (yTop - foot)) { low = s ? std::max(low, p[0]) : std::min(low, p[0]); }
				uv[0] += p[6] / (float)count;
				uv[1] += p[7] / (float)count;
			}
			const float in = s ? -1.0f : 1.0f;
			const uint32_t base = (uint32_t)count;
			for (int i = 0; i <= kAlong; i++)
			{
				const float z = zMin + (zMax - zMin) * (float)i / kAlong;
				kit.shell[s].vtx.insert(kit.shell[s].vtx.end(), { fx[s] + in, yTop, z, -in, 0.0f, 0.0f, uv[0], uv[1] });
				kit.shell[s].vtx.insert(kit.shell[s].vtx.end(), { low + in, foot, z, -in, 0.0f, 0.0f, uv[0], uv[1] });
				if (i == 0) { continue; }
				const uint32_t b = base + (uint32_t)(2 * i);
				if (s) { kit.shell[s].idx.insert(kit.shell[s].idx.end(), { b - 2, b, b - 1, b - 1, b, b + 1 }); }
				else { kit.shell[s].idx.insert(kit.shell[s].idx.end(), { b - 2, b - 1, b, b - 1, b + 1, b }); }
			}
			bounds(kit.shell[s]);
		}
	}
	// What sticks up along an edge of the walkway (a parapet, a rail, a bastion): how far in from that edge it reaches. Taken slice
	// by slice along the wall, and the reach is what kStandAlong of the slices have: a thing standing here and there does not count.
	for (int s = 0; s < 2; s++)
	{
		std::vector<float> reach((size_t)std::max(1.0f, (zMax - zMin) / kStandSlice), 0.0f);
		for (size_t t = 0; t + 2 < idx.size(); t += 3)
		{
			float in = 0, z0 = 1e30f, z1 = -1e30f;
			bool up = true;
			for (int k = 0; k < 3; k++)
			{
				const float* v = &vtx[(size_t)idx[t + (size_t)k] * 8];
				up = up && v[1] > yTop + kCrownAbove;
				in = std::max(in, s == 1 ? x1 - v[0] : v[0] - x0);
				z0 = std::min(z0, v[2]);
				z1 = std::max(z1, v[2]);
			}
			if (!up || in <= 0 || in > kStandShare * (x1 - x0)) { continue; }
			const int a = std::clamp((int)((z0 - zMin) / kStandSlice), 0, (int)reach.size() - 1), b = std::clamp((int)((z1 - zMin) / kStandSlice), 0, (int)reach.size() - 1);
			for (int i = a; i <= b; i++) { reach[(size_t)i] = std::max(reach[(size_t)i], in); }
		}
		std::sort(reach.begin(), reach.end());
		kit.standIn[s] = reach[(size_t)((1.0f - kStandAlong) * (float)(reach.size() - 1))];
	}
	kit.yFoot = yTop;
	for (size_t v = 1; v < vtx.size(); v += 8) { kit.yFoot = std::min(kit.yFoot, vtx[v]); }
	// what stands on the walkway, per side; the kerb goes with its side's skin
	std::vector<KitPart> stand[2];
	for (KitPart& part : top)
	{
		const bool kerb = !part.rigid && part.mn[1] < yTop + 1.0f && part.mx[2] - part.mn[2] > kKerbShare * (zMax - zMin);
		const int at = side(part);
		if (kerb && part.mx[1] < yTop + 1.0f) { part.ground = true; }	// no kerb but the walkway's floor, lying on the shell's top
		if (kerb) { skin[at].push_back(std::move(part)); }
		else { stand[at].push_back(std::move(part)); }
	}
	// A sculpted side (see wallbuild.hpp): the block's collision has, on that side, a kind of short box standing above the walkway
	// at least kMinMarkers times. The side is cut a little before each of them begins (not the one the block begins with: that
	// stretch is the block's head), and everything of the side goes into those stretches.
	for (int s = 0; s < 2; s++)
	{
		std::vector<std::vector<const KitBox*>> boxKinds;
		std::vector<const KitBox*> floors;
		for (const KitBox& box : col)
		{
			if (box.mx[2] - box.mn[2] > 0.5f * (zMax - zMin) || (0.5f * (box.mn[0] + box.mx[0]) > xMid ? 1 : 0) != s) { continue; }
			if (std::fabs(box.mx[1] - yTop) < kTopBelow)
			{
				if ((s == 1 ? box.mx[0] - x1 : x0 - box.mn[0]) > kPatchOut) { floors.push_back(&box); }
				continue;
			}
			if (box.mx[1] < yTop + kTopBelow) { continue; }
			const auto same = std::find_if(boxKinds.begin(), boxKinds.end(), [&](const std::vector<const KitBox*>& kind)
			{
				bool ok = true;
				for (int k = 0; k < 2; k++) { ok = ok && std::fabs(kind[0]->mn[k] - box.mn[k]) < 1.0f && std::fabs(kind[0]->mx[k] - box.mx[k]) < 1.0f; }
				return ok;
			});
			if (same == boxKinds.end()) { boxKinds.push_back({ &box }); }
			else { same->push_back(&box); }
		}
		std::vector<const KitBox*> features;
		const auto section = [](const KitBox* b) { return (b->mx[0] - b->mn[0]) * (b->mx[1] - b->mn[1]); };
		for (const auto& kind : boxKinds)
		{
			if ((int)kind.size() >= kMinMarkers && (features.empty() || section(kind[0]) > section(features[0]))) { features = kind; }
		}
		std::sort(features.begin(), features.end(), [](const KitBox* x, const KitBox* y) { return x->mn[2] < y->mn[2]; });
		std::vector<float> cuts;
		for (const KitBox* b : features) { if (b->mn[2] - kCutBefore - zMin > 1.0f) { cuts.push_back(b->mn[2] - kCutBefore); } }
		if (cuts.size() < 2) { continue; }
		kit.sculpted[s] = true;
		std::vector<KitPart> all = std::move(skin[s]);
		for (KitPart& part : stand[s]) { all.push_back(std::move(part)); }
		skin[s].clear();
		stand[s].clear();
		// its half of the deck
		std::vector<KitPart> rest;
		for (const KitPart& part : deck)
		{
			KitPart mine = clip_x(part, xMid, s == 1), other = clip_x(part, xMid, s != 1);
			mine.ground = true;
			if (!mine.idx.empty()) { all.push_back(std::move(mine)); }
			if (!other.idx.empty()) { rest.push_back(std::move(other)); }
		}
		deck = std::move(rest);
		// What hangs far out over the edge keeps its shape, with everything that touches it, as one piece (a balcony: floor, rails,
		// braces). Bent along a corner it would fold where the corner is tighter than it is wide.
		std::vector<size_t> loose, group;
		for (size_t i = 0; i < all.size(); i++) { if (all[i].mx[2] - all[i].mn[2] < 0.5f * (zMax - zMin)) { loose.push_back(i); } }
		group.resize(loose.size());
		std::iota(group.begin(), group.end(), (size_t)0);
		const auto root = [&](size_t a)
		{
			while (group[a] != a) { group[a] = group[group[a]]; a = group[a]; }
			return a;
		};
		for (size_t a = 0; a < loose.size(); a++)
		{
			for (size_t b = a + 1; b < loose.size(); b++)
			{
				bool touch = true;
				for (int k = 0; k < 3; k++) { touch = touch && all[loose[a]].mn[k] <= all[loose[b]].mx[k] + kTouch && all[loose[b]].mn[k] <= all[loose[a]].mx[k] + kTouch; }
				if (touch) { group[root(a)] = root(b); }
			}
		}
		std::map<size_t, std::vector<size_t>> groups;
		for (size_t a = 0; a < loose.size(); a++) { groups[root(a)].push_back(loose[a]); }
		std::vector<bool> gone(all.size(), false);
		std::vector<KitPart> parts, merged;
		for (const auto& [at, members] : groups)
		{
			float out = -1e30f, from = 1e30f, to = -1e30f;
			for (const size_t m : members)
			{
				out = std::max(out, s == 1 ? all[m].mx[0] - x1 : x0 - all[m].mn[0]);
				from = std::min(from, all[m].mn[2]);
				to = std::max(to, all[m].mx[2]);
			}
			// a group as long as the wall is no balcony but the wall's own cladding (level 4's lattice): it is bent along the wall like the face
			if (out < kOverhang || to - from >= 0.5f * (zMax - zMin)) { continue; }
			KitPart one;
			one.rigid = true;
			for (const size_t m : members)
			{
				const uint32_t base = (uint32_t)(one.vtx.size() / 8);
				one.vtx.insert(one.vtx.end(), all[m].vtx.begin(), all[m].vtx.end());
				for (const uint32_t i : all[m].idx) { one.idx.push_back(base + i); }
				gone[m] = true;
			}
			bounds(one);
			merged.push_back(std::move(one));
		}
		// What stands on a feature and is no longer than it (a bastion's shield, the chain round it) keeps its shape as well, one piece
		// per feature; and the wall keeps its length from that piece's one end to its other (Tile::stiff), so that what is bent along
		// the wall there (the bastion itself) still fits it. The stretching is left to the plain wall between two features.
		std::vector<std::array<float, 2>> stiffOf;
		for (const KitBox* b : features)
		{
			KitPart one;
			one.rigid = true;
			for (size_t i = 0; i < all.size(); i++)
			{
				if (gone[i] || all[i].mn[1] < yTop + kCrownAbove || all[i].mn[2] < b->mn[2] - kCutBefore || all[i].mx[2] > b->mx[2] + kCutBefore) { continue; }
				const uint32_t base = (uint32_t)(one.vtx.size() / 8);
				one.vtx.insert(one.vtx.end(), all[i].vtx.begin(), all[i].vtx.end());
				for (const uint32_t v : all[i].idx) { one.idx.push_back(base + v); }
				gone[i] = true;
			}
			stiffOf.push_back({ b->mn[2], b->mx[2] });
			if (one.idx.empty()) { continue; }
			bounds(one);
			stiffOf.back() = { std::min(b->mn[2], one.mn[2]), std::max(b->mx[2], one.mx[2]) };
			kit.crowns[s]++;
			merged.push_back(std::move(one));
		}
		for (size_t i = 0; i < all.size(); i++) { if (!gone[i]) { parts.push_back(std::move(all[i])); } }
		parts.insert(parts.end(), merged.begin(), merged.end());
		kit.rigidGroups[s] = (int)merged.size() - kit.crowns[s];	// merged: the balconies, then the crowns
		// A feature whole: every part of the side that is there too, reaches above the walkway and does not run on through it (an archer window's arch, legs,
		// horns and stairs with its shield). On a slope it stands level as one object (kLevelStiff).
		std::vector<std::array<float, 4>> levelOf(features.size());	// from z to z, its top above the walkway (none: 0), and 1 when it is turned to the slope
		const float pitch = cuts.size() > 1 ? (cuts.back() - cuts.front()) / (float)(cuts.size() - 1) : 0;
		for (size_t i = 0; i < features.size(); i++)
		{
			float from = stiffOf[i][0], to = stiffOf[i][1], top = 0;
			std::vector<KitPart*> whole;
			for (KitPart& part : parts)
			{
				// not what hangs on the face under the walkway (a trim band): that is the wall's
				const bool inside = part.mn[2] > stiffOf[i][0] - 1.0f && part.mx[2] < stiffOf[i][1] + 1.0f;	// the feature's own piece, however long
				if (part.ground || part.mx[1] < yTop || part.mx[2] < stiffOf[i][0] + 2.0f || part.mn[2] > stiffOf[i][1] - 2.0f || (!inside && part.mx[2] - part.mn[2] > 0.6f * pitch)) { continue; }
				from = std::min(from, part.mn[2]);
				to = std::max(to, part.mx[2]);
				top = std::max(top, part.mx[1] - yTop);
				whole.push_back(&part);
			}
			if (whole.empty()) { continue; }
			for (KitPart* part : whole) { part->level = true; }
			// low and long (its stiff range over twice its height: a railing block) lies along the slope; else (an archer window, a bastion's shield) it stands level
			levelOf[i] = { from, to, top, stiffOf[i][1] - stiffOf[i][0] > 2.0f * top ? 1.0f : 0.0f };
		}
		Layer& layer = kit.skin[s];
		layer = make_layer(parts, &cuts, s, yTop);
		// the collision that rides along: each feature's box, and each balcony's floor (a patch, turning about what is drawn of it)
		const auto tile_at = [&](float z) -> Tile*
		{
			if (!layer.head.parts.empty() && z < layer.head.z1) { return &layer.head; }
			if (!layer.tail.parts.empty() && z >= layer.tail.z0) { return &layer.tail; }
			for (Tile& tile : layer.tiles) { if (z >= tile.z0 && z < tile.z1) { return &tile; } }
			return nullptr;
		};
		for (size_t i = 0; i < features.size(); i++)
		{
			const KitBox* b = features[i];
			Tile* tile = tile_at(0.5f * (b->mn[2] + b->mx[2]));
			if (!tile) { continue; }
			tile->boxes.push_back(*b);
			const float z0 = std::max(stiffOf[i][0], tile->z0), z1 = std::min(stiffOf[i][1], tile->z1);
			if (z1 > z0) { tile->stiff.push_back({ z0, z1 }); }
			if (levelOf[i][2] > 0) { tile->level.push_back(levelOf[i]); }	// it may begin in the stretch before (the stretches are cut a little before each feature's box)
		}
		for (const KitBox* b : floors)
		{
			Patch patch;
			patch.box = *b;
			patch.pivot[0] = 0.5f * (b->mn[0] + b->mx[0]);
			patch.pivot[1] = 0.5f * (b->mn[2] + b->mx[2]);
			float best = 0;
			for (int m = 0; m < kit.rigidGroups[s]; m++)
			{
				const KitPart& g = merged[(size_t)m];
				const float over = (std::min(g.mx[0], b->mx[0]) - std::max(g.mn[0], b->mn[0])) * (std::min(g.mx[2], b->mx[2]) - std::max(g.mn[2], b->mn[2]));
				if (std::min(g.mx[0], b->mx[0]) > std::max(g.mn[0], b->mn[0]) && over > best)
				{
					best = over;
					patch.pivot[0] = 0.5f * (g.mn[0] + g.mx[0]);
					patch.pivot[1] = 0.5f * (g.mn[2] + g.mx[2]);
				}
			}
			if (Tile* tile = tile_at(0.5f * (b->mn[2] + b->mx[2]))) { tile->patches.push_back(patch); }
		}
	}
	for (int s = 0; s < 2; s++) { if (!kit.sculpted[s]) { kit.skin[s] = make_layer(skin[s], nullptr, s, yTop); } }
	kit.deck = make_layer(deck);

	for (int s = 0; s < 2; s++)
	{
		const std::vector<std::vector<const KitPart*>> kinds = kinds_of(stand[s]);
		const std::vector<const KitPart*>* marker = marker_of(kinds);
		if (!marker)
		{
			// no rhythm on this side: one of each kind, put down by its two ends
			for (const auto& kind : kinds) { kit.rails[s].push_back({ *kind[0], (zMax - zMin) / (float)kind.size() }); }
			continue;
		}
		// a fence: posts where the markers are, and from each post to the next a chord
		std::vector<float> posts;
		for (const KitPart* m : *marker) { posts.push_back(0.5f * (m->mn[2] + m->mx[2])); }
		std::sort(posts.begin(), posts.end());
		kit.fencePitch[s] = (posts.back() - posts.front()) / (float)(posts.size() - 1);
		for (size_t k = 0; k + 1 < posts.size(); k++)
		{
			Chord chord;
			chord.z0 = posts[k];
			chord.z1 = posts[k + 1];
			for (const KitPart& part : stand[s])
			{
				const float mid = 0.5f * (part.mn[2] + part.mx[2]);
				const float nearest = *std::min_element(posts.begin(), posts.end(), [&](float x, float y) { return std::fabs(x - mid) < std::fabs(y - mid); });
				if (part.rigid && std::fabs(nearest - mid) < kPostReach)
				{
					// The post at a block's end is drawn turned toward the next block: only the posts inside the block are used. A stretch that
					// starts at the block's first post gets the post of its far end, moved to its start.
					const bool inside = posts.size() < 3 || k > 0;
					if (inside && nearest == chord.z0) { chord.posts.push_back(part); }
					if (!inside && nearest == chord.z1)
					{
						KitPart moved = part;
						for (size_t v = 2; v < moved.vtx.size(); v += 8) { moved.vtx[v] += chord.z0 - chord.z1; }
						bounds(moved);
						chord.posts.push_back(std::move(moved));
					}
				}
				else if (!part.rigid && part.mx[2] - part.mn[2] > kClipShare * kit.fencePitch[s])
				{
					KitPart cut = clip(part, chord.z0, chord.z1);
					if (!cut.idx.empty()) { chord.span.push_back(std::move(cut)); }
				}
				else if (mid >= chord.z0 && mid < chord.z1) { chord.span.push_back(part); }
			}
			for (KitPart& part : chord.span) { subdivide(part); }	// the ribbon follows the line
			kit.fence[s].push_back(std::move(chord));
		}
	}
	return kit;
}

BuildCount build_along_line(const WallKit& kit, const BayFrame& f, const std::vector<PathNode>& stations, uint32_t seed, const std::vector<std::array<float, 3>>& clearOfPosts,
	std::vector<float>& vtx, std::vector<uint32_t>& idx, const std::vector<SideAnchor>* anchors, SideExtras* extras)
{
	const Line centre(stations, f.halfWidth);
	// the edge line of each side of the mesh: its +x side is the line's left when xIsLeft
	const Line edge[2] = { Line(stations, f.halfWidth, f.xIsLeft ? -1 : 1), Line(stations, f.halfWidth, f.xIsLeft ? 1 : -1) };
	Random random{ seed * 2654435761u + 12345u };
	BuildCount count;

	// the two faces, each unrolled along its own edge; the shell's top along the centre
	for (int s = 0; s < 2; s++)
	{
		if (!kit.sculpted[s]) { count.skinTiles += lay_layer(kit.skin[s], f, edge[s], random, true, vtx, idx); continue; }
		// a sculpted side: whole stretches of everything on it
		const SideLayout layout = lay_out(kit.skin[s], f, edge[s].at.back(), side_seed(seed, s), anchors ? anchors[s] : std::vector<SideAnchor>());
		// the ramps' landings along this edge
		std::vector<std::array<double, 2>> ramps;
		for (size_t i = 0, open = stations.size(); i < stations.size(); i++)
		{
			if (stations[i].kind != "ramp") { continue; }
			if (open == stations.size()) { open = i; continue; }	// ramp points come in pairs: the landing's start, its end
			ramps.push_back({ edge[s].at[open], edge[s].at[i] });
			open = stations.size();
		}
		lay_side(kit, s, f, edge[s], layout, ramps, vtx, idx, extras);
		count.skinTiles += (int)layout.tiles.size();
		if (extras)
		{
			const bool first = extras->anchors == 0 && extras->stretch[0] == 1 && extras->stretch[1] == 1;
			extras->stretch[0] = first ? layout.stretch[0] : std::min(extras->stretch[0], layout.stretch[0]);
			extras->stretch[1] = first ? layout.stretch[1] : std::max(extras->stretch[1], layout.stretch[1]);
			extras->anchors += layout.anchors;
			extras->dropped += layout.dropped;
			extras->why += layout.why;
		}
	}
	count.deckTiles = lay_layer(kit.deck, f, centre, random, false, vtx, idx);

	// both ends of the run closed with the block's own end face
	if (!kit.cap.idx.empty())
	{
		for (const double end : { 0.0, centre.at.back() }) { lay(kit.cap, f, centre, [&](double) { return end; }, vtx, idx, false); }
	}

	// A plain base under the plates, so no gap between two plates is a hole: the walkway's whole width, textured like the largest plate
	// (its texture mapping fitted as a plane over x and z), laid end to end.
	if (!kit.plates.empty())
	{
		const KitPart& model = *std::max_element(kit.plates.begin(), kit.plates.end(), [](const KitPart& x, const KitPart& y)
		{
			return (x.mx[0] - x.mn[0]) * (x.mx[2] - x.mn[2]) < (y.mx[0] - y.mn[0]) * (y.mx[2] - y.mn[2]);
		});
		// least squares: u = cu[0] x + cu[1] z + cu[2], the same for v
		double m[3][3] = {}, ru[3] = {}, rv[3] = {};
		for (size_t v = 0; v + 7 < model.vtx.size(); v += 8)
		{
			const double row[3] = { model.vtx[v], model.vtx[v + 2], 1.0 };
			for (int i = 0; i < 3; i++)
			{
				for (int j = 0; j < 3; j++) { m[i][j] += row[i] * row[j]; }
				ru[i] += row[i] * model.vtx[v + 6];
				rv[i] += row[i] * model.vtx[v + 7];
			}
		}
		const auto solve = [&](const double r[3], double out[3])
		{
			const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
			for (int c = 0; c < 3; c++)
			{
				double k[3][3];
				for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) { k[i][j] = j == c ? r[i] : m[i][j]; } }
				out[c] = (k[0][0] * (k[1][1] * k[2][2] - k[1][2] * k[2][1]) - k[0][1] * (k[1][0] * k[2][2] - k[1][2] * k[2][0]) + k[0][2] * (k[1][0] * k[2][1] - k[1][1] * k[2][0])) / (std::fabs(det) < 1e-12 ? 1e-12 : det);
			}
		};
		double cu[3], cv[3];
		solve(ru, cu);
		solve(rv, cv);
		// one tile of base: as wide as the walkway, as long as that plate, its texture the plate's own stretch of it
		Layer base;
		base.pitch = model.mx[2] - model.mn[2];
		Tile tile;
		tile.z0 = model.mn[2];
		tile.z1 = model.mx[2];
		KitPart quad;
		const float y = (float)f.yTop - 0.5f;
		for (const auto& [x, z] : { std::pair{ kit.xEdge[0], tile.z0 }, std::pair{ kit.xEdge[1], tile.z0 }, std::pair{ kit.xEdge[1], tile.z1 }, std::pair{ kit.xEdge[0], tile.z1 } })
		{
			// the texture is read inside the plate's own width, whatever the walkway's
			const double tx = model.mn[0] + (x - kit.xEdge[0]) / (kit.xEdge[1] - kit.xEdge[0]) * (model.mx[0] - model.mn[0]);
			quad.vtx.insert(quad.vtx.end(), { x, y, z, 0, 1, 0, (float)(cu[0] * tx + cu[1] * z + cu[2]), (float)(cv[0] * tx + cv[1] * z + cv[2]) });
		}
		quad.idx = { 0, 1, 2, 0, 2, 3 };
		bounds(quad);
		subdivide(quad);
		tile.parts.push_back(std::move(quad));
		base.tiles.push_back(std::move(tile));
		lay_layer(base, f, centre, random, false, vtx, idx);
	}

	// the plates, like shingles in two lanes (the wall's two halves): the lane that is behind gets the next plate, any of its own, or
	// now and then, when the lanes are level, one that lies over both; each overlaps the one before a little
	std::vector<const KitPart*> lane[2], full;
	for (const KitPart& plate : kit.plates)
	{
		if (plate.mx[0] - plate.mn[0] > kFullPlate * (kit.xEdge[1] - kit.xEdge[0])) { full.push_back(&plate); }
		else { lane[0.5f * (plate.mn[0] + plate.mx[0]) > 0.5f * (kit.xEdge[0] + kit.xEdge[1]) ? 1 : 0].push_back(&plate); }
	}
	double at[2] = { 0, 0 };
	while (std::min(at[0], at[1]) < centre.at.back())
	{
		const int s = at[0] <= at[1] ? 0 : 1;
		const bool level = std::fabs(at[0] - at[1]) < 4.0;
		const bool both = !full.empty() && (lane[s].empty() || (level && random.below(3) == 0));
		if (!both && lane[s].empty()) { break; }
		const KitPart& plate = both ? *full[(size_t)random.below((int)full.size())] : *lane[s][(size_t)random.below((int)lane[s].size())];
		const double start = both ? std::max(at[0], at[1]) : at[s], length = (plate.mx[2] - plate.mn[2]) * f.scale;
		lay(plate, f, centre, [&](double z) { return start + (f.xIsLeft ? z - plate.mn[2] : plate.mx[2] - z) * f.scale; }, vtx, idx, true, 0.05 * (count.plates % 4));
		const double next = start + length - random.between(0.0, 3.0);
		if (both) { at[0] = at[1] = next; }
		else { at[s] = next; }
		count.plates++;
	}

	for (int s = 0; s < 2; s++)
	{
		const double total = edge[s].at.back();
		const auto point = [&](double d, double x, double out[3]) { edge[s].point(d, x, f.xMid, f.scale, f.xIsLeft, out); };
		// The fence: a post every pitch, and from post to post the grill as one ribbon following the edge (each stretch ends where the next
		// begins). No post stands where a turret does: one that would is moved along to the nearer side of it; the ribbon's stretches
		// either side come out a little longer and shorter.
		if (!kit.fence[s].empty())
		{
			const int spans = std::max(1, (int)std::lround(total / (kit.fencePitch[s] * f.scale)));
			std::vector<double> posts;
			for (int k = 0; k <= spans; k++) { posts.push_back(k * total / spans); }
			for (const std::array<float, 3>& keep : clearOfPosts)
			{
				double off = 0;
				const double d = edge_distance(f, stations, s, keep.data(), &off);
				if (off > kPostClearSide) { continue; }	// it stands on the wall's other side, or not on this wall
				for (size_t k = 1; k + 1 < posts.size(); k++)
				{
					if (std::fabs(posts[k] - d) < kPostClear) { posts[k] = d + (posts[k] < d ? -kPostClear : kPostClear); count.postsMoved++; }
				}
			}
			const Chord* chord = nullptr;
			for (size_t k = 0; k + 1 < posts.size(); k++)
			{
				// The mesh's z runs along the line when its +x is the line's left, else against it; the post stands at the stretch's z0.
				chord = &kit.fence[s][(size_t)random.below((int)kit.fence[s].size())];
				const double d0 = posts[k], d1 = posts[k + 1], post = f.xIsLeft ? d0 : d1;
				for (const KitPart& part : chord->posts) { lay(part, f, edge[s], [&](double z) { return post + (f.xIsLeft ? 1.0 : -1.0) * (z - chord->z0) * f.scale; }, vtx, idx, false); }	// posts stand upright
				count.posts++;
				const auto distanceOf = [&](double z)
				{
					const double share = (z - chord->z0) / (chord->z1 - chord->z0);
					return f.xIsLeft ? d0 + share * (d1 - d0) : d1 - share * (d1 - d0);
				};
				for (const KitPart& part : chord->span) { lay(part, f, edge[s], distanceOf, vtx, idx, false); }
			}
			if (chord)
			{
				// the closing post, at the end the stretches leave open
				const double post = f.xIsLeft ? posts.back() : posts.front();
				for (const KitPart& part : chord->posts) { lay(part, f, edge[s], [&](double z) { return post + (f.xIsLeft ? 1.0 : -1.0) * (z - chord->z0) * f.scale; }, vtx, idx, false); }
				count.posts++;
			}
		}
		// The rails: each kind at about its own spacing (put up by hand: a quarter more or less each time), its two ends on the line,
		// straight between them. None stands across a ramp's landing: one that would is moved along past it.
		std::vector<std::pair<double, double>> clear;
		for (size_t i = 0, open = stations.size(); i < stations.size(); i++)
		{
			if (stations[i].kind != "ramp") { continue; }
			if (open == stations.size()) { open = i; continue; }	// ramp pins come in pairs: the landing's start, its end
			clear.emplace_back(edge[s].at[open] - kRampClear, edge[s].at[i] + kRampClear);
			open = stations.size();
		}
		for (const Rail& rail : kit.rails[s])
		{
			const double length = (rail.part.mx[2] - rail.part.mn[2]) * f.scale, every = rail.every * f.scale, x = 0.5 * (rail.part.mn[0] + rail.part.mx[0]);
			for (double d = random.between(0.1, 0.5) * every; d + length < total; d += every * random.between(0.75, 1.25))
			{
				for (const auto& [from, to] : clear)
				{
					if (d < to && d + length > from) { d = to + random.between(0.0, 6.0); }
				}
				if (d + length >= total) { break; }
				double a[3], b[3];
				point(f.xIsLeft ? d : d + length, x, a);
				point(f.xIsLeft ? d + length : d, x, b);
				lay_chord({ rail.part }, rail.part.mn[2], rail.part.mx[2], x, a, b, f, vtx, idx);
				count.rails++;
			}
		}
	}
	return count;
}

void build_plain(const WallKit& kit, const BayFrame& f, const std::vector<PathNode>& stations, std::vector<float>& vtx, std::vector<uint32_t>& idx, bool capFirst, bool capLast)
{
	if (stations.size() < 2) { return; }
	const Line centre(stations, f.halfWidth);
	const Line edge[2] = { Line(stations, f.halfWidth, f.xIsLeft ? -1 : 1), Line(stations, f.halfWidth, f.xIsLeft ? 1 : -1) };
	for (int k = 0; k < 3; k++)
	{
		const KitPart& whole = k == 2 ? kit.shellTop : kit.shell[k];
		const Line& line = k == 2 ? centre : edge[k];
		if (whole.idx.empty() || line.at.back() < 1e-6) { continue; }
		// as much of the block's shell as the stretch is long, from the block's start; a longer stretch takes it several times
		const double total = line.at.back(), block = (whole.mx[2] - whole.mn[2]) * f.scale;
		const int count = std::max(1, (int)std::ceil(total / block));
		const double length = total / count;
		const float z0 = whole.mn[2], z1 = whole.mn[2] + (float)(length / f.scale);
		KitPart piece = clip(whole, z0, z1);
		if (piece.idx.empty()) { continue; }
		bounds(piece);
		for (int i = 0; i < count; i++)
		{
			const double d0 = i * length, d1 = d0 + length;
			lay(piece, f, line, [&](double z)
			{
				const double share = (z - z0) / (z1 - z0);
				return f.xIsLeft ? d0 + share * (d1 - d0) : d1 - share * (d1 - d0);
			}, vtx, idx, true);
		}
	}
	if (!kit.cap.idx.empty())
	{
		if (capFirst) { lay(kit.cap, f, centre, [&](double) { return 0.0; }, vtx, idx, false); }
		if (capLast) { lay(kit.cap, f, centre, [&](double) { return centre.at.back(); }, vtx, idx, false); }
	}
}

int build_stairs(const WallKit& kit, double scale, const std::vector<std::array<double, 3>>& in, const std::vector<std::array<double, 3>>& out, double minSlope, double rise, double pitch, std::vector<float>& vtx,
	std::vector<uint32_t>& idx)
{
	// The steps' texture: a patch of the deck itself. The roundest level triangle of the block's top (the largest circle that fits in
	// one) gives it: inside one triangle the texture is whole, with no seam and nothing stretched. A step wider than the patch takes it
	// several times side by side, every other one mirrored.
	if (kit.shellTop.vtx.size() < 8) { return 0; }
	const float yTop = kit.shellTop.vtx[1];
	double best = 0, centre[2] = {}, map[2][3] = {};	// the circle's radius and middle (mesh x, z); uv = map[k][0] + map[k][1] dx + map[k][2] dz
	const auto look = [&](const KitPart& part)
	{
		for (size_t t = 0; t + 2 < part.idx.size(); t += 3)
		{
			const float* p[3] = { &part.vtx[(size_t)part.idx[t] * 8], &part.vtx[(size_t)part.idx[t + 1] * 8], &part.vtx[(size_t)part.idx[t + 2] * 8] };
			if (std::max({ std::fabs(p[0][1] - yTop), std::fabs(p[1][1] - yTop), std::fabs(p[2][1] - yTop) }) > kTopBelow) { continue; }
			const double ax = p[1][0] - p[0][0], az = p[1][2] - p[0][2], bx = p[2][0] - p[0][0], bz = p[2][2] - p[0][2], twice = ax * bz - az * bx;
			const double la = std::hypot(p[2][0] - p[1][0], p[2][2] - p[1][2]), lb = std::hypot(bx, bz), lc = std::hypot(ax, az);
			const double radius = std::fabs(twice) / std::max(1e-9, la + lb + lc);
			if (radius <= best) { continue; }
			best = radius;
			centre[0] = (la * p[0][0] + lb * p[1][0] + lc * p[2][0]) / (la + lb + lc);
			centre[1] = (la * p[0][2] + lb * p[1][2] + lc * p[2][2]) / (la + lb + lc);
			for (int k = 0; k < 2; k++)
			{
				const double du1 = p[1][6 + k] - p[0][6 + k], du2 = p[2][6 + k] - p[0][6 + k];
				map[k][1] = (du1 * bz - du2 * az) / twice;
				map[k][2] = (du2 * ax - du1 * bx) / twice;
				map[k][0] = p[0][6 + k] + map[k][1] * (centre[0] - p[0][0]) + map[k][2] * (centre[1] - p[0][2]);
			}
		}
	};
	for (const Layer* layer : { &kit.deck, &kit.skin[0], &kit.skin[1] })
	{
		for (const Tile& tile : layer->tiles) { for (const KitPart& part : tile.parts) { look(part); } }
		for (const Tile* tile : { &layer->head, &layer->tail }) { for (const KitPart& part : tile->parts) { look(part); } }
	}
	if (best < 1.0) { return 0; }
	const double half = 0.65 * best * scale;	// half the side of the square patch inside that circle, placed units
	// one flat face: four corners (a triangle: the last two the same) with where each lies on the patch (placed units from its middle)
	const auto face = [&](const double* const p[4], const double on[4][2], const double towards[3])
	{
		const double e1[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] }, e2[3] = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
		const double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
		const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (len < 1e-9) { return; }
		const double sign = n[0] * towards[0] + n[1] * towards[1] + n[2] * towards[2] < 0 ? -1.0 : 1.0;
		const uint32_t base = (uint32_t)(vtx.size() / 8);
		for (int k = 0; k < 4; k++)
		{
			const double dx = on[k][0] / scale, dz = on[k][1] / scale;
			vtx.insert(vtx.end(), { (float)p[k][0], (float)p[k][1], (float)p[k][2], (float)(sign * n[0] / len), (float)(sign * n[1] / len), (float)(sign * n[2] / len),
				(float)(map[0][0] + map[0][1] * dx + map[0][2] * dz), (float)(map[1][0] + map[1][1] * dx + map[1][2] * dz) });
		}
		if (sign < 0) { idx.insert(idx.end(), { base, base + 2, base + 1, base, base + 3, base + 2 }); }
		else { idx.insert(idx.end(), { base, base + 1, base + 2, base, base + 2, base + 3 }); }
	};
	int steps = 0;
	for (size_t i = 0; i + 1 < in.size() && i + 1 < out.size(); i++)
	{
		const double run = 0.5 * (std::hypot(in[i + 1][0] - in[i][0], in[i + 1][2] - in[i][2]) + std::hypot(out[i + 1][0] - out[i][0], out[i + 1][2] - out[i][2]));
		const double climb = in[i + 1][1] - in[i][1];
		if (run < 1e-6 || std::fabs(climb) / run <= minSlope) { continue; }
		const int count = std::max(1, (int)std::lround(std::fabs(climb) / rise));
		const double wide = std::hypot(out[i][0] - in[i][0], out[i][2] - in[i][2]);
		const int lanes = std::clamp((int)std::ceil(wide / (2 * half)), 1, 12);
		// how much of the span one step takes: all of it shared evenly, or less when a flight is steeper than the span
		const double share = (pitch > std::fabs(climb) / run ? std::fabs(climb) / run / pitch : 1.0) / count;
		const double hx = std::min(half, 0.5 * wide / lanes), hz = std::min(half, 0.5 * run * share);
		// a point of the span: t along it, s from the inner edge (0) to the outer (1), at the height y
		const auto at = [&](double t, double s, double y, double to[3])
		{
			for (const int c : { 0, 2 })
			{
				const double a = in[i][c] + t * (in[i + 1][c] - in[i][c]), b = out[i][c] + t * (out[i + 1][c] - out[i][c]);
				to[c] = a + s * (b - a);
			}
			to[1] = y;
		};
		for (int k = 0; k < count; k++)
		{
			// the step's low and high end along the span, whichever way the span climbs
			const double from = k * share, to = k + 1 == count ? 1.0 : (k + 1) * share, bottom = std::min(in[i][1], in[i + 1][1]);
			const double low = climb > 0 ? from : 1.0 - from, high = climb > 0 ? to : 1.0 - to;
			const double yLow = bottom + std::fabs(climb) * k / count, yHigh = bottom + std::fabs(climb) * (k + 1) / count + kStairLift, hy = std::min(half, 0.5 * (yHigh - yLow));
			const double up[3] = { 0, 1, 0 }, downhill[3] = { (low - high) * (in[i + 1][0] - in[i][0]), 0, (low - high) * (in[i + 1][2] - in[i][2]) };
			for (int lane = 0; lane < lanes; lane++)
			{
				const double s0 = (double)lane / lanes, s1 = (double)(lane + 1) / lanes, x0 = lane % 2 ? hx : -hx, x1 = -x0;
				double a[3], b[3], c[3], d[3], e[3], g[3];
				at(low, s0, yHigh, a);
				at(low, s1, yHigh, b);
				at(high, s1, yHigh, c);
				at(high, s0, yHigh, d);
				at(low, s0, yLow, e);
				at(low, s1, yLow, g);
				const double* const tread[4] = { a, b, c, d };
				const double treadOn[4][2] = { { x0, -hz }, { x1, -hz }, { x1, hz }, { x0, hz } };
				face(tread, treadOn, up);
				const double* const riser[4] = { e, g, b, a };
				const double riserOn[4][2] = { { x0, -hy }, { x1, -hy }, { x1, hy }, { x0, hy } };
				face(riser, riserOn, downhill);
			}
			// the two cheeks, down to the sloped deck
			for (const double s : { 0.0, 1.0 })
			{
				double a[3], d[3], e[3], g[3];
				at(low, s, yHigh, a);
				at(high, s, yHigh, d);
				at(low, s, std::min(yLow, in[i][1] + low * climb), e);
				at(high, s, std::min(yHigh, in[i][1] + high * climb), g);
				const double* const cheek[4] = { e, a, d, g };
				const double cheekOn[4][2] = { { -hz, -hy }, { -hz, hy }, { hz, hy }, { hz, -hy } };
				const double sideways[3] = { (s > 0 ? 1 : -1) * (out[i][0] - in[i][0]), 0, (s > 0 ? 1 : -1) * (out[i][2] - in[i][2]) };
				face(cheek, cheekOn, sideways);
			}
			steps++;
		}
	}
	return steps;
}

double edge_distance(const BayFrame& f, const std::vector<PathNode>& stations, int side, const float at[3], double* off)
{
	const int which = (side == 1) == f.xIsLeft ? 1 : -1;
	const Line line(stations, f.halfWidth, which);
	double best = 1e30, d = 0;
	for (size_t i = 0; i + 1 < stations.size(); i++)
	{
		const double* a = which > 0 ? stations[i].left : stations[i].right;
		const double* b = which > 0 ? stations[i + 1].left : stations[i + 1].right;
		const double dx = b[0] - a[0], dz = b[2] - a[2], len2 = std::max(1e-9, dx * dx + dz * dz);
		const double u = std::clamp(((at[0] - a[0]) * dx + (at[2] - a[2]) * dz) / len2, 0.0, 1.0);
		const double away = std::hypot(at[0] - a[0] - u * dx, at[2] - a[2] - u * dz);
		if (away < best) { best = away; d = line.at[i] + u * (line.at[i + 1] - line.at[i]); }
	}
	if (off) { *off = best; }
	return d;
}

double side_phase(const WallKit& kit, int side, float z)
{
	if (!kit.sculpted[side]) { return -1; }
	const Layer& layer = kit.skin[side];
	for (const Tile& tile : layer.tiles) { if (z >= tile.z0 && z < tile.z1) { return (z - tile.z0) / (tile.z1 - tile.z0); } }
	// in the block's head or tail: as far from the cut as in a whole stretch
	if (z < layer.head.z1) { return std::clamp(1.0 - (layer.head.z1 - z) / layer.pitch, 0.0, 1.0); }
	return std::clamp((double)(z - layer.tail.z0) / layer.pitch, 0.0, 1.0);
}

double patch_phase(const WallKit& kit, int side)
{
	double sum = 0;
	int n = 0;
	for (const Tile& tile : kit.skin[side].tiles)
	{
		for (const Patch& patch : tile.patches) { sum += side_phase(kit, side, 0.5f * (patch.box.mn[2] + patch.box.mx[2])); n++; }
	}
	return kit.sculpted[side] && n ? sum / n : -1.0;
}

std::vector<std::array<float, 3>> side_places(const WallKit& kit, const BayFrame& f, const std::vector<PathNode>& stations, int side, uint32_t seed, const std::vector<SideAnchor>& anchors, double phase,
	float x, float y)
{
	std::vector<std::array<float, 3>> places;
	if (!kit.sculpted[side]) { return places; }
	const Line edge(stations, f.halfWidth, (side == 1) == f.xIsLeft ? 1 : -1);
	const Layer& layer = kit.skin[side];
	const SideLayout layout = lay_out(layer, f, edge.at.back(), side_seed(seed, side), anchors);
	for (const SideLayout::Laid& laid : layout.tiles)
	{
		// in the head as far before its end, in the tail as far after its start, as in a whole stretch; when they are that long
		double t = laid.t0 + phase;
		if (laid.tile == &layer.head) { t = -(1 - phase) * layer.pitch / (layer.head.z1 - layer.head.z0); }
		if (laid.tile == &layer.tail) { t = laid.t0 + phase * layer.pitch / (layer.tail.z1 - layer.tail.z0); }
		if (t < laid.t0 || t > laid.t0 + 1) { continue; }
		double p[3];
		edge.point(layout.d(t), x, f.xMid, f.scale, f.xIsLeft, p);
		places.push_back({ (float)p[0], (float)(p[1] + (y - f.yTop) * f.scale), (float)p[2] });
	}
	return places;
}

std::vector<double> skin_seams(const WallKit& kit, const BayFrame& f, const std::vector<PathNode>& stations, int side)
{
	// laid out as lay_layer does
	const Line line(stations, f.halfWidth, (side == 1) == f.xIsLeft ? 1 : -1);
	const Layer& layer = kit.skin[side];
	const double total = line.at.back();
	double head = layer.head.parts.empty() ? 0.0 : (layer.head.z1 - layer.head.z0) * f.scale, tail = layer.tail.parts.empty() ? 0.0 : (layer.tail.z1 - layer.tail.z0) * f.scale;
	if (head + tail > 0.8 * total) { head = tail = 0; }
	const double first = f.xIsLeft ? head : tail, last = f.xIsLeft ? tail : head, middle = total - first - last;
	const int count = std::max(1, (int)std::lround(middle / (layer.pitch * f.scale)));
	std::vector<double> seams;
	for (int k = 0; k <= count; k++) { seams.push_back(first + k * middle / count); }
	return seams;
}

void slide_to(const BayFrame& f, const std::vector<PathNode>& stations, int side, double to, float at[3])
{
	const int which = (side == 1) == f.xIsLeft ? 1 : -1;
	const Line line(stations, f.halfWidth, which);
	// where it is now, against the edge line there: out from it, and above the walkway
	double centre[3], across[2], along[2];
	line.frame(edge_distance(f, stations, side, at), centre, across, along);
	double al = std::max(1e-9, std::hypot(across[0], across[1]));
	const double out = ((at[0] - centre[0]) * across[0] + (at[2] - centre[2]) * across[1]) / al - which * f.halfWidth * al, up = at[1] - centre[1];
	// the same, at the new distance
	line.frame(to, centre, across, along);
	al = std::max(1e-9, std::hypot(across[0], across[1]));
	at[0] = (float)(centre[0] + (which * f.halfWidth + out / al) * across[0]);
	at[1] = (float)(centre[1] + up);
	at[2] = (float)(centre[2] + (which * f.halfWidth + out / al) * across[1]);
}

std::vector<ModelGroup> describe_model(const std::vector<float>& vtx, const std::vector<uint32_t>& idx, float yTop)
{
	std::vector<KitPart> plates, top, face;
	sort_parts(vtx, idx, yTop, plates, top, face);
	std::vector<ModelGroup> groups;
	const auto add = [&](const char* layer, const std::vector<KitPart>& parts, bool oneGroup)
	{
		std::vector<std::vector<const KitPart*>> kinds = kinds_of(parts);
		const std::vector<const KitPart*>* marker = oneGroup ? nullptr : marker_of(kinds);
		const size_t first = groups.size();
		for (const auto& kind : kinds)
		{
			if (!oneGroup || groups.size() == first)
			{
				ModelGroup g;
				g.layer = layer;
				g.rigid = kind[0]->rigid;
				g.marker = &kind == marker;
				g.tris = kind[0]->idx.size() / 3;
				g.length = kind[0]->mx[2] - kind[0]->mn[2];
				std::fill(g.mn, g.mn + 3, 1e30f);
				std::fill(g.mx, g.mx + 3, -1e30f);
				groups.push_back(g);
			}
			ModelGroup& g = groups.back();
			for (const KitPart* part : kind)
			{
				const uint32_t base = (uint32_t)(g.vtx.size() / 8);
				g.vtx.insert(g.vtx.end(), part->vtx.begin(), part->vtx.end());
				for (const uint32_t i : part->idx) { g.idx.push_back(base + i); }
				for (int k = 0; k < 3; k++) { g.mn[k] = std::min(g.mn[k], part->mn[k]); g.mx[k] = std::max(g.mx[k], part->mx[k]); }
				g.count++;
			}
		}
		std::sort(groups.begin() + (long)first, groups.end(), [](const ModelGroup& x, const ModelGroup& y) { return x.tris * (size_t)x.count > y.tris * (size_t)y.count; });
	};
	add("face", face, false);
	add("top", top, false);
	add("plate", plates, true);
	return groups;
}

}	// namespace kwall
