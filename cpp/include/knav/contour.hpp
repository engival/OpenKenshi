#pragma once
// The contour ground (kenshi-ffmi.143 / .144, helper docs CONTOUR_MESH.md "v2"): the walkable ground of a window read from the heightmap alone,
// as convex polygons on the nav tile squares. A tile square with no steep ground is one quad; a square with steep ground is its walkable part in
// one piece, the steep holes' outlines straightened to `tol` u between the points where they meet the square's edge. The polygons carry no height:
// the caller gives every corner the terrain's height there (the client projects onto the real surface).
#include <array>
#include <cstddef>
#include <vector>

namespace knav::contour
{

using P2 = std::array<double, 2>;	// x, z

// Terrain samples on a regular grid, row-major in z, the sea already clamped by the caller. The mask's slope at a sample is its central
// difference: a window's samples need one sample around them so two windows agree on their shared line.
struct Heights
{
	int nx = 0, nz = 0;
	double x0 = 0, z0 = 0, step = 18;
	const double* y = nullptr;
	double at(int i, int j) const { return y[static_cast<std::size_t>(j) * nx + i]; }
};

struct Params
{
	double slopeDeg = 40.5;	// steep where the slope line (the samples' slope, linear inside each triangle) is over this
	double tol = 4;	// the straightening's reach either way (user 2026-12-13: "4 u won't be noticed in game")
	double tile = 256;	// the square: the nav tile
	double tileX0 = 0, tileZ0 = 0;	// a point on the tile lines
	double lattice = 1.0 / 64;	// every corner is put on this grid once, before the polygons are cut (the tile writer's own cell)
};

struct Stats
{
	std::size_t squares = 0, clean = 0, mixed = 0, polygons = 0;
	std::size_t tolReduced = 0;	// mixed squares whose straightened lines crossed at tol: straightened again at tol / 2, / 4, / 8, 0
	std::size_t bridgeFailed = 0, forcedEars = 0, brokenLoops = 0;	// should stay 0
	std::size_t pinches = 0;	// rings split where the lattice made them visit a corner twice (last straightening only)
	std::size_t cornersAdded = 0;	// corners put into another polygon's edge (the conforming pass)
	double eaten = 0;	// walkable area the straightening gave up, u2 (negative: steep area it took in)
};

// The walkable ground of the box x0..x1, z0..z1 (the tile squares over it, clipped to it) as convex polygons, counter-clockwise in xz (x right, z up), corners on the
// lattice. The mesh conforms: a corner of one polygon that lies inside another's edge is a corner of that one too.
std::vector<std::vector<P2>> walkable(const Heights& h, double x0, double z0, double x1, double z1, const Params& params, Stats* stats = nullptr);

// The mask at a point: steep, or outside the samples.
bool steepAt(const Heights& h, const Params& params, double x, double z);

}	// namespace knav::contour
