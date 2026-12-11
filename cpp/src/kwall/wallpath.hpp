#pragma once
#include <string>
#include <vector>

// Everything of the generator is in namespace kwall: the client has its own ogre:: mesh reader and kworld its own PathNode.
namespace kwall
{

// One wall = one line. Two separate steps, with the control line between them as the whole interface:
//
//   build_wall_path()   KENSHI -> CONTROL LINE. Takes every wall piece's own walkway (a straight centreline at the top of its
//                       collision), the points whose height must not change and the gates' end planes, and gives back the runs of
//                       connected pieces, each as its control line: WallRun::nodes (and halfWidth).
//   make_line()         CONTROL LINE -> THE LINE. Knows nothing of pieces: from a run's nodes and halfWidth alone it makes the
//                       stations (corners cut, heights smoothed) and the two edge lines. A wall that never was Kenshi pieces (a
//                       player's wall, laid out as waypoints) enters here.
//
// No GPU, no files: main.cpp feeds both and draws / writes the result.

// A wall piece's own walkway top, placed: centreline a -> b (the piece's model z axis) and half its width.
struct WallSeg
{
	int piece = -1;
	double a[3] = {}, b[3] = {};
	double halfWidth = 0;
};

// A point of a piece's centreline that keeps its original position and height: t along a -> b, 0 .. 1.
struct Pin
{
	int seg = -1;
	double t = 0;
	std::string why;	// "ramp"; "-" a turret point, free
};

struct PathNode
{
	double pos[3] = {};
	std::string kind;	// "end" (a run's free end), "gate" (a run's end cut square to a gate's end plane), "tower" (the same at a tower's doorway, at its floor's height), "joint", "ramp", "turret"; stations also: "corner" (an angled join's points), "" (in between)
	bool fixed = false;	// position and height are the original's
	int joint = -1;		// index into WallPath::joints (stations: only on a cut corner's first point)
	double left[3] = {}, right[3] = {};	// the strip's edges at this node (mitred)
	bool butt = false;	// a run's end that stands against a plane (a gate's end): the wall is cut along the plane there
	double buttNormal[2] = {};	// that plane's plan normal (unit)
	double buttPast = 0;	// how far past that plane the game's own wall went, on along the run (0: it stopped at it or short of it)
};

// Where two pieces meet, as the game placed them.
struct Joint
{
	int segA = -1, segB = -1;
	double angle = 0;	// plan angle between the two centrelines, degrees
	double gap = 0;		// plan distance between the two centreline ends
	double step = 0;	// height of B's end minus A's end
	bool crossed = false;	// node = where the two centrelines cross in plan; else the midpoint of the two ends
};

struct WallRun
{
	std::vector<int> segs;		// in path order
	std::vector<bool> flipped;	// the piece runs b -> a along the path
	std::vector<PathNode> nodes;	// the control line: ends, joints, pins. With halfWidth, all make_line() needs.
	double halfWidth = 0;			// half the walkway's width
	// The wall as one line: the control line with its sharp corners cut into angled joins, a point at least every kStationStep
	// (wallpath.cpp), heights smoothed between the fixed points. left / right of each = the walkway's two edges.
	std::vector<PathNode> stations;
	int corners = 0;			// joints cut into an angled join
	double maxSmooth = 0;		// largest height change the smoothing made
	double length = 0;			// plan length along the stations
	double maxSlope = 0;		// steepest span between stations, rise / run
	double maxShift = 0;		// largest height change of a piece's end against the original
	bool patch = false;			// one piece laid over another run (a corner patch): no strip, not built
	bool walkable = true;		// the top is a walkway (false: a fence, a wall nobody stands on)
};

struct WallPath
{
	std::vector<WallRun> runs;
	std::vector<Joint> joints;
	std::vector<int> covered;	// pieces left out: laid over other pieces along the same line
};

// A plane a run's end butts against: a gate's end. at = a point of it, normal = its plan normal (unit).
// whole = false: not a plane to butt against, but where the gate ends at the heights yLo .. yHi (a gate is not as long at every
// height): an end at such a height that already stands there is left where it is.
struct Butt
{
	double at[3] = {};
	double normal[2] = {};
	bool whole = true;
	double yLo = -1e30, yHi = 1e30;
	bool passage = false;	// a tower's doorway: at = the middle of its floor's edge. A run's end near it goes there, to the floor's height.
};

WallPath build_wall_path(const std::vector<WallSeg>& segs, const std::vector<Pin>& pins, const std::vector<Butt>& butts);

// Fills the run's stations, their edges, and its length, corners, maxSlope, maxSmooth from its nodes and halfWidth.
void make_line(WallRun& run);

}	// namespace kwall
