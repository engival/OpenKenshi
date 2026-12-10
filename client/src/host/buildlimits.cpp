#include "host/buildlimits.hpp"

#include <algorithm>
#include <cmath>

namespace host::buildlimits
{

void rotate(const double q[4], const double v[3], double r[3])
{
	// v' = v + 2w (u x v) + 2 u x (u x v), u = (x, y, z)
	const double w = q[0], ux = q[1], uy = q[2], uz = q[3];
	const double cx = uy * v[2] - uz * v[1], cy = uz * v[0] - ux * v[2], cz = ux * v[1] - uy * v[0];
	r[0] = v[0] + 2 * (w * cx + uy * cz - uz * cy);
	r[1] = v[1] + 2 * (w * cy + uz * cx - ux * cz);
	r[2] = v[2] + 2 * (w * cz + ux * cy - uy * cx);
}

namespace
{
double groundAt(const Ground& g, double x, double z) { return std::max(kSeaFloor, g(x, z)); }

// A footprint's four corners as offsets from the origin in the pose's frame (x / z scaled; the corner's own height is 0, `fv` is added by the caller)
void corners(const Part& p, const Rec& rec, const Pose& pose, double out[4][3])
{
	const double cx[4] = { p.lo[0], p.hi[0], p.hi[0], p.lo[0] }, cz[4] = { p.lo[2], p.lo[2], p.hi[2], p.hi[2] };
	for (int i = 0; i < 4; i++)
	{
		const double v[3] = { cx[i] * rec.scale, 0, cz[i] * rec.scale };
		rotate(pose.q, v, out[i]);
	}
}
}

bool plane(const Ground& ground, const double pos[3], double yaw, const double lo[3], const double hi[3], Plane& out)
{
	const double cx[4] = { lo[0], hi[0], hi[0], lo[0] }, cz[4] = { lo[2], lo[2], hi[2], hi[2] };
	double wx[4], wz[4], h[4];
	const double c = std::cos(yaw), s = std::sin(yaw);
	for (int i = 0; i < 4; i++)
	{
		wx[i] = pos[0] + c * cx[i] + s * cz[i];
		wz[i] = pos[2] - s * cx[i] + c * cz[i];
		h[i] = ground(wx[i], wz[i]);
	}
	const double ax = wx[2] - wx[0], az = wz[2] - wz[0], ay = h[2] - h[0];
	const double bx = wx[3] - wx[1], bz = wz[3] - wz[1], by = h[3] - h[1];
	double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
	if (ny < 0) { nx = -nx; ny = -ny; nz = -nz; }
	const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
	if (len < 1e-9) { return false; }
	out.normal[0] = nx / len; out.normal[1] = ny / len; out.normal[2] = nz / len;
	out.theta = std::acos(std::clamp(out.normal[1], -1.0, 1.0));
	return true;
}

double terrainNormalY(const Ground& ground, double x, double z, double step)
{
	const double dx = ground(x + step, z) - ground(x - step, z), dz = ground(x, z + step) - ground(x, z - step);
	const double nx = -dx / (2 * step), nz = -dz / (2 * step);
	return 1.0 / std::sqrt(nx * nx + 1 + nz * nz);
}

Window window(const std::vector<Part>& parts, const Rec& rec, const Pose& pose, const Ground& ground)
{
	Window w;
	const double up[3] = { 0, 1, 0 };
	double upR[3];
	rotate(pose.q, up, upR);
	double fp0Max = -1e30, fp0Min = 1e30;	// g_c - p_c over footprint 0's corners
	for (size_t k = 0; k < parts.size(); k++)
	{
		const Part& p = parts[k];
		double c[4][3];
		corners(p, rec, pose, c);
		for (int i = 0; i < 4; i++)
		{
			const double gc = groundAt(ground, pose.pos[0] + c[i][0], pose.pos[2] + c[i][2]);
			const double d = gc - (pose.pos[1] + c[i][1]);	// g_c - p_c
			if (k == 0) { fp0Max = std::max(fp0Max, d); fp0Min = std::min(fp0Min, d); }
			const double v = d - p.fv * rec.scale;
			if (p.above) { w.L = std::max(w.L, v); } else { w.U = std::min(w.U, v); }
		}
		(p.above ? w.haveAbove : w.haveBelow) = true;
	}
	// the tolerance fallback, footprint 0 only (a one-kind building); both kinds present: the tolerance is not read
	if (!parts.empty() && std::fabs(rec.tol) > 0)
	{
		const double along = rec.scale * upR[1];	// offset along the tilted up axis, vertical part
		if (!w.haveAbove) { w.L = fp0Max - rec.tol * along; w.fallbackL = true; }	// signed tolerance
		if (!w.haveBelow) { w.U = fp0Min + std::fabs(rec.tol) * along; w.fallbackU = true; }	// -|tol|
	}
	return w;
}

double pull(double A, const Window& w)
{
	if (w.empty()) { return (w.L + w.U) * 0.5; }
	return std::clamp(A, w.L, w.U);
}

void partBox(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, double centre[3], double half[3])
{
	const Part& p = parts[part];
	// FUN_1404d2b40 / Footprint::vf3 (kenshi-rwh.413): the centre is the node position + R * (scale * mesh box centre); the half-extents are half the mesh box, the BUILDING scale
	// NOT applied (the original scales min / max for the centre only; a vanilla record has scale 1, so no vanilla shell shows the difference)
	const double m[3] = { (p.lo[0] + p.hi[0]) * 0.5 * scale, (p.lo[1] + p.hi[1]) * 0.5 * scale, (p.lo[2] + p.hi[2]) * 0.5 * scale };
	double cr[3];
	rotate(pose.q, m, cr);
	for (int i = 0; i < 3; i++) { centre[i] = pose.pos[i] + cr[i]; half[i] = (p.hi[i] - p.lo[i]) * 0.5; }
}

double partBodyGap(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, const double lo[3], const double hi[3])
{
	double ca[3], ha[3];
	partBox(parts, pose, scale, part, ca, ha);	// the part box
	double A[3][3];	// the part's axes (columns of its rotation)
	for (int i = 0; i < 3; i++)
	{
		double e[3] = { 0, 0, 0 };
		e[i] = 1;
		rotate(pose.q, e, A[i]);
	}
	const double cb[3] = { (lo[0] + hi[0]) * 0.5, (lo[1] + hi[1]) * 0.5, (lo[2] + hi[2]) * 0.5 };	// the body box, world axes
	const double hb[3] = { (hi[0] - lo[0]) * 0.5, (hi[1] - lo[1]) * 0.5, (hi[2] - lo[2]) * 0.5 };
	const double d[3] = { cb[0] - ca[0], cb[1] - ca[1], cb[2] - ca[2] };
	double best = -1e30;	// the largest signed separation over the 15 axes: > 0 apart (a lower bound of the distance), <= 0 touching or overlapping
	const auto sep = [&](const double ax[3]) {
		const double l2 = ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2];
		if (l2 < 1e-12) { return; }	// a degenerate cross axis separates nothing
		double ra = 0, rb = 0, dist = 0;
		for (int i = 0; i < 3; i++)
		{
			ra += ha[i] * std::fabs(A[i][0] * ax[0] + A[i][1] * ax[1] + A[i][2] * ax[2]);
			rb += hb[i] * std::fabs(ax[i]);
			dist += d[i] * ax[i];
		}
		best = std::max(best, (std::fabs(dist) - ra - rb) / std::sqrt(l2));
	};
	for (int i = 0; i < 3; i++) { sep(A[i]); }
	for (int i = 0; i < 3; i++) { double e[3] = { 0, 0, 0 }; e[i] = 1; sep(e); }
	for (int i = 0; i < 3; i++)
	{
		for (int j = 0; j < 3; j++)
		{
			double e[3] = { 0, 0, 0 }, c[3];
			e[j] = 1;
			c[0] = A[i][1] * e[2] - A[i][2] * e[1]; c[1] = A[i][2] * e[0] - A[i][0] * e[2]; c[2] = A[i][0] * e[1] - A[i][1] * e[0];
			sep(c);
		}
	}
	return best;
}

Tilt tilt(const Plane& p, const Rec& rec, double factor)
{
	Tilt t;
	t.angle = p.theta;
	const double maxRad = rec.maxSlopeDeg * 3.14159265358979323846 / 180.0;
	t.clampRad = maxRad;
	double a = p.theta;
	if (rec.matchSlope) { t.red = p.theta > maxRad; }
	else
	{
		a = factor * std::min(p.theta, maxRad);
		t.clamped = p.theta > maxRad;
	}
	if (a < 1e-9) { return t; }
	double ax = p.normal[2], az = -p.normal[0];	// up x normal
	const double al = std::sqrt(ax * ax + az * az);
	if (al < 1e-9) { return t; }
	ax /= al; az /= al;
	const double half = a / 2;
	t.q[0] = std::cos(half); t.q[1] = ax * std::sin(half); t.q[2] = 0; t.q[3] = az * std::sin(half);
	return t;
}

bool groundValid(const std::vector<Part>& parts, const Rec& rec, const Pose& pose, double A)
{
	for (const Part& p : parts)
	{
		if (p.groundType != 1) { continue; }
		const double c[3] = { (p.lo[0] + p.hi[0]) * 0.5 * rec.scale, (p.lo[1] + p.hi[1]) * 0.5 * rec.scale, (p.lo[2] + p.hi[2]) * 0.5 * rec.scale };
		double r[3];
		rotate(pose.q, c, r);
		if (pose.pos[1] + A + r[1] < kLandMinY) { return false; }
	}
	return true;
}

bool nodesValid(const std::vector<std::array<double, 3>>& nodes, const Rec& rec, const Pose& pose, double A, const Ground& ground, double halfY, int* passing)
{
	int ok = 0;
	for (const auto& n : nodes)
	{
		const double v[3] = { n[0] * rec.scale, n[1] * rec.scale, n[2] * rec.scale };
		double r[3];
		rotate(pose.q, v, r);
		const double x = pose.pos[0] + r[0], y = pose.pos[1] + A + r[1], z = pose.pos[2] + r[2];
		if (std::fabs(groundAt(ground, x, z) - (y - halfY)) <= kNodeReach) { ok++; }
	}
	if (passing) { *passing = ok; }
	return nodes.empty() || ok > 0;
}

namespace
{
struct Obb { double c[3], a[3][3], h[3]; };	// centre, axes (rows), half extents

Obb obbOf(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part)
{
	Obb o;
	partBox(parts, pose, scale, part, o.c, o.h);
	for (int i = 0; i < 3; i++) { double e[3] = { 0, 0, 0 }; e[i] = 1; rotate(pose.q, e, o.a[i]); }
	return o;
}

double dot3(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void cross3(const double a[3], const double b[3], double r[3]) { r[0] = a[1] * b[2] - a[2] * b[1]; r[1] = a[2] * b[0] - a[0] * b[2]; r[2] = a[0] * b[1] - a[1] * b[0]; }
}

void partAabb(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, double lo[3], double hi[3])
{
	const Obb o = obbOf(parts, pose, scale, part);
	for (int k = 0; k < 3; k++)
	{
		const double r = o.h[0] * std::fabs(o.a[0][k]) + o.h[1] * std::fabs(o.a[1][k]) + o.h[2] * std::fabs(o.a[2][k]);
		lo[k] = o.c[k] - r;
		hi[k] = o.c[k] + r;
	}
}

bool partsTouch(const std::vector<Part>& a, const Pose& pa, double scaleA, const std::vector<Part>& b, const Pose& pb, double scaleB)
{
	for (size_t i = 0; i < a.size(); i++)
	{
		const Obb A = obbOf(a, pa, scaleA, i);
		for (size_t j = 0; j < b.size(); j++)
		{
			const Obb B = obbOf(b, pb, scaleB, j);
			double d[3] = { B.c[0] - A.c[0], B.c[1] - A.c[1], B.c[2] - A.c[2] };
			bool apart = false;
			const auto sep = [&](const double ax[3]) {
				if (apart || dot3(ax, ax) < 1e-12) { return; }
				double ra = 0, rb = 0;
				for (int k = 0; k < 3; k++) { ra += A.h[k] * std::fabs(dot3(A.a[k], ax)); rb += B.h[k] * std::fabs(dot3(B.a[k], ax)); }
				if (std::fabs(dot3(d, ax)) > ra + rb) { apart = true; }
			};
			for (int k = 0; k < 3 && !apart; k++) { sep(A.a[k]); sep(B.a[k]); }
			for (int k = 0; k < 3 && !apart; k++) { for (int m = 0; m < 3 && !apart; m++) { double c[3]; cross3(A.a[k], B.a[m], c); sep(c); } }
			if (!apart) { return true; }
		}
	}
	return false;
}

bool partTouchesTriangle(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, const double v0[3], const double v1[3], const double v2[3])
{
	const Obb o = obbOf(parts, pose, scale, part);
	const double* v[3] = { v0, v1, v2 };
	double p[3][3];	// the triangle in the box's centre frame (world axes)
	for (int i = 0; i < 3; i++) { for (int k = 0; k < 3; k++) { p[i][k] = v[i][k] - o.c[k]; } }
	double e[3][3];
	for (int i = 0; i < 3; i++) { for (int k = 0; k < 3; k++) { e[i][k] = p[(i + 1) % 3][k] - p[i][k]; } }
	bool apart = false;
	const auto sep = [&](const double ax[3]) {
		if (apart || dot3(ax, ax) < 1e-12) { return; }
		double lo = 1e300, hi = -1e300;
		for (int i = 0; i < 3; i++) { const double t = dot3(p[i], ax); lo = std::min(lo, t); hi = std::max(hi, t); }
		const double r = o.h[0] * std::fabs(dot3(o.a[0], ax)) + o.h[1] * std::fabs(dot3(o.a[1], ax)) + o.h[2] * std::fabs(dot3(o.a[2], ax));
		if (lo > r || hi < -r) { apart = true; }
	};
	double n[3];
	cross3(e[0], e[1], n);
	sep(n);
	for (int k = 0; k < 3; k++) { sep(o.a[k]); }
	for (int i = 0; i < 3 && !apart; i++) { for (int k = 0; k < 3 && !apart; k++) { double c[3]; cross3(e[i], o.a[k], c); sep(c); } }
	return !apart;
}

}
