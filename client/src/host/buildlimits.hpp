#pragma once

// Build mode's placement limits as the original's (kenshi-v6h1f; kinspect ~/git/kenshi/desktop-findings/build_place_tests_static.md, kenshi-l40al): the altitude
// window [L, U] from the footprint corners, the tilt and max slope, the S1 normal test, invalid ground and the host-less node 40 u test. One function per test, no
// globals: host/buildmode.cpp feeds them the record's merged data (BUILDING for slope / tolerance / scale, BUILDING_PART for the footprint fields) and the
// terrain, and its dev dump prints the same numbers, so the sim's own checker can be compared with them.

#include <array>
#include <functional>
#include <string>
#include <vector>

namespace host::buildlimits
{

// One footprint (a BUILDING_PART with `affects footprint`): its mesh box in the record's frame, upright, scale 1
struct Part { double lo[3], hi[3]; bool above; double fv; int groundType; std::string mesh; };
// The BUILDING's own fields
struct Rec { double maxSlopeDeg = 45, tol = 20, scale = 1; bool matchSlope = false; };
using Ground = std::function<double(double x, double z)>;	// the terrain's height

// The pose with the altitude offset not applied: origin (the ray's hit), rotation q (w x y z) = tilt * yaw
struct Pose { double pos[3] = {}; double q[4] = { 1, 0, 0, 0 }; };

// The terrain floored at the sea plane (1409b2a40: max(terrain, 100))
constexpr double kSeaFloor = 100.0;
// LAND parts need the box centre's world Y at or above this (DAT_1416dfaf0)
constexpr double kLandMinY = 98.0;
// S1: the terrain normal's y under which the ghost is red (DAT_1416885d8, 78.5 deg)
constexpr double kMinNormalY = 0.2;
// The node test's reach (DAT_141685344)
constexpr double kNodeReach = 40.0;

void rotate(const double q[4], const double v[3], double r[3]);

// A footprint part's oriented box in the world (kenshi-rwh.413): centre = pos + q * (box middle x scale), half = half the mesh box, the scale NOT applied
void partBox(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, double centre[3], double half[3]);

// The characters-in-the-way test (kenshi-rwh.412, build_chars_in_way_static.md 2): the footprint part's oriented box (partBox, no margin) against a character's axis-aligned body box lo..hi. Separating-axis test over the 15 axes. Returns the largest signed separation (u): > 0 the boxes are apart, <= 0 they touch or overlap (touching blocks).
double partBodyGap(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, const double lo[3], const double hi[3]);

// Row 9, "Too close to another building." (build_place_tests_static.md section 4: Footprint::vf2 1404d48f0 tests the part boxes against the other previews and the world buildings).
// A part's oriented box (partBox, no margin) against another part's box (a placed ghost) or a collision triangle (a world building's shape): true when they touch or overlap.
bool partsTouch(const std::vector<Part>& a, const Pose& pa, double scaleA, const std::vector<Part>& b, const Pose& pb, double scaleB);
bool partTouchesTriangle(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, const double v0[3], const double v1[3], const double v2[3]);
// The world AABB of a part's oriented box (lo / hi), to skip shapes far from it
void partAabb(const std::vector<Part>& parts, const Pose& pose, double scale, size_t part, double lo[3], double hi[3]);

// theta (radians) and the unit normal of the plane through the four ground heights under the box lo..hi turned by yaw about `pos` (the diagonal cross product
// (c3-c1) x (c2-c0)); false when the box is degenerate
struct Plane { double theta = 0; double normal[3] = { 0, 1, 0 }; };
bool plane(const Ground& ground, const double pos[3], double yaw, const double lo[3], const double hi[3], Plane& out);

// S1: the terrain's own normal.y at (x, z) (a finite difference over `step`)
double terrainNormalY(const Ground& ground, double x, double z, double step = 2.0);

// The altitude window of a pose (section 1). L > U: empty. A is the offset on top of pose.pos[1]; the ghost is feasible iff L <= A <= U.
struct Window { double L = -1e30, U = 1e30; bool haveAbove = false, haveBelow = false; bool fallbackL = false, fallbackU = false; bool empty() const { return L > U; } };
Window window(const std::vector<Part>& parts, const Rec& rec, const Pose& pose, const Ground& ground);
// 1404d1680: A pulled into the window; an empty window gives the middle value (and stays red)
double pull(double A, const Window& w);

// The tilt the ghost takes (section 3): rotation about the up x normal axis by f * min(theta, maxSlope) (match slope: theta, f ignored); `red` is match slope with
// theta above max slope. q is multiplied onto yawQ (w x y z).
struct Tilt { double angle = 0; double q[4] = { 1, 0, 0, 0 }; bool red = false; double clampRad = 0; bool clamped = false; };
Tilt tilt(const Plane& p, const Rec& rec, double factor);

// Section 4 invalid ground: a LAND part (groundType 1) whose box-centre world Y (with A applied) is under 98. True: valid.
bool groundValid(const std::vector<Part>& parts, const Rec& rec, const Pose& pose, double A);
// The host-less node test: node positions in the record's frame; true when no node exists or at least one is within 40 u of the terrain under it.
// `halfY` is half the node box's height (UNSURE: the node box mesh's size is not read yet, 0).
bool nodesValid(const std::vector<std::array<double, 3>>& nodes, const Rec& rec, const Pose& pose, double A, const Ground& ground, double halfY, int* passing = nullptr);

}
