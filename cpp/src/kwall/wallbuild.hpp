#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "wallpath.hpp"

namespace kwall
{

// The drawn wall, built along the line (WallRun::stations). The art comes from one wall mesh of the level, its longest block, taken
// apart into its connected parts (make_kit); the blocks the game placed play no part. Nothing here names a part: each rule looks
// at where a part sits and how long it is. No GPU.
//
//   skins        The wall's two faces with what hangs on them (trims, lights, the kerb). Wallpaper: each face is unrolled along
//                its own edge line by that line's length, so neither is stretched round a corner; stripes, pockets and lights
//                land where they land.
//   deck         The shell's top, unrolled along the centre line, and on it the flat patch plates: rigid, laid like shingles in
//                two lanes, any plate after any, overlapping a little.
//   fence        What stands on a side in a rhythm (posts, grill): the grill is one ribbon following that side's edge line, the
//                posts are single items put down every pitch along it.
//   caps         The block's own end face, put on both ends of every run.
//   rails        What stands on a side without a rhythm (a hand rail): one of each kind, its two ends put on the line, straight
//                between them.
//
// A SCULPTED side (level 3: bastions outside, pillars and balconies on the town side) is laid differently. The block's collision
// says so: a kind of short box standing above the walkway at least 3 times on that side (the bastions, the pillars). Such a side
// is cut a little before each of those begins, and EVERYTHING of that side rides with its stretch: the face, its half of the deck,
// whatever stands or hangs there, the collision boxes. No fence, no rails, no marker. What hangs far out over the edge (a balcony
// with its rails and braces) keeps its shape as one piece, and its floor is a walkable patch beside the walkway. Stretches are
// anchored where something that may not move needs them (a balcony at each ramp, a turret place under each built turret) and
// stretched a little between two anchors.

struct KitPart
{
	bool rigid = false;			// short along the wall: keeps its shape, upright
	bool ground = false;		// the walkway's own surface on a sculpted side: never part of a feature
	bool level = false;			// a sculpted side: part of a feature that keeps its shape on a slope as one object (an archer window, a railing block: Tile::level)
	float mn[3] = {}, mx[3] = {};	// in the mesh's own frame
	std::vector<float> vtx;		// position 3, normal 3, uv 2, in the mesh's own frame
	std::vector<uint32_t> idx;
};

// A box of the block's collision, in the mesh's own frame.
struct KitBox
{
	float mn[3] = {}, mx[3] = {};
};

// A floor beside the walkway that people stand on (a balcony): a collision box whose top is at the walkway's height.
struct Patch
{
	KitBox box;
	float pivot[2] = {};		// the x and z it keeps its shape about: the middle of what is drawn of it
};

struct Tile
{
	float z0 = 0, z1 = 0;		// the slab of the mesh it was cut from
	std::vector<KitPart> parts;
	std::vector<KitBox> boxes;	// a sculpted side: the collision that rides with it (a bastion, a pillar)
	std::vector<Patch> patches;	// a sculpted side: its balconies
	std::vector<std::array<float, 4>> level;	// a sculpted side: the features that keep their shape on a slope (kLevelStiff), each from z to z, how high it reaches above the walkway, and 1 when it is turned to the slope instead of standing level (a low long one: a railing block): its stiff piece with all that stands or hangs there and is short (an archer window's arch, legs and stairs: KitPart::level). The wall under and between them follows the slope.
	std::vector<std::array<float, 2>> stiff;	// a sculpted side: the z ranges that keep their length when the stretch is stretched (a bastion with its shield, a pillar)
};

struct Layer
{
	float pitch = 0;			// mean tile length, mesh units
	int markers = 0;			// how often the block holds the marker
	size_t markerTris = 0;		// the marker's triangle count (its kind)
	std::vector<Tile> tiles;
	Tile head, tail;			// the block's own two ends, before the first cut and after the last: a run starts and finishes with them
};

// A stretch of fence between two posts, as cut from the mesh.
struct Chord
{
	float z0 = 0, z1 = 0;			// the two posts' places in the mesh
	std::vector<KitPart> posts;		// what stands at z0 (rigid)
	std::vector<KitPart> span;		// what runs from z0 to z1
};

// A part that is put down by its two ends.
struct Rail
{
	KitPart part;
	float every = 0;				// mesh units between two of them
};

// Sides: 0 = the mesh's -x, 1 = its +x.
struct WallKit
{
	Layer skin[2], deck;
	std::vector<KitPart> plates;
	std::vector<Chord> fence[2];
	float fencePitch[2] = {};
	std::vector<Rail> rails[2];
	bool sculpted[2] = {};			// that side is laid in whole stretches (skin[s] holds everything of the side); see the top of this file
	int rigidGroups[2] = {};		// a sculpted side: how many overhanging groups keep their shape (balconies)
	int crowns[2] = {};				// a sculpted side: how many features carry a piece that keeps its shape (a bastion's shield with its chain)
	KitPart cap;					// the block's own end face: closes a run's end
	KitPart shell[2], shellTop;		// the block's bare shell: its two faces and its top, with nothing that hangs or stands on them (build_plain)
	float xEdge[2] = {};			// the walkway's two edges in the mesh
	float xFace[2] = {};			// the wall's two faces at the walkway's height: how wide the shell's top is (the walkway's edges when it has none)
	float yFoot = 0;				// the lowest point of the art
	float standIn[2] = {};			// how far in from each edge of the walkway the art sticks up above it (parapet, rail, bastion): nobody walks there
	int parts = 0;
};

// vtx: position 3, normal 3, uv 2 per vertex. The walkway in the mesh: at height yTop, from x0 to x1.
// col: the block's collision as boxes (each shape's extent), for finding a sculpted side; none = no side is.
WallKit make_kit(const std::vector<float>& vtx, const std::vector<uint32_t>& idx, float yTop, float x0, float x1, const std::vector<KitBox>& col = {});

// For looking at one mesh (walljoin --model): its parts grouped by kind, each group named by what the builder takes it for.
struct ModelGroup
{
	std::string layer;			// "face", "top", "plate"
	bool rigid = false;
	bool marker = false;		// the kind that sets its layer's rhythm
	int count = 0;				// parts of this kind in the mesh
	size_t tris = 0;			// triangles of one
	float mn[3] = {}, mx[3] = {};	// of all of them
	float length = 0;			// of one, along the wall
	std::vector<float> vtx;		// all of them: position 3, normal 3, uv 2
	std::vector<uint32_t> idx;
};

std::vector<ModelGroup> describe_model(const std::vector<float>& vtx, const std::vector<uint32_t>& idx, float yTop);

// How the mesh sits on the line.
struct BayFrame
{
	double xMid = 0, yTop = 0;	// the walkway in the mesh: centre x, height
	double halfWidth = 1;		// placed half width of the walkway
	double scale = 1;			// the game's placement scale
	bool xIsLeft = true;		// the mesh's +x is the line's left
};

struct BuildCount
{
	int skinTiles = 0, deckTiles = 0, plates = 0, posts = 0, postsMoved = 0, rails = 0;
};

// A sculpted side: at the distance d along that side's edge line the stretch laid there must be at this phase (0 = where a
// stretch begins, 1 = where it ends). `first`: laid before the others, which are given up where they do not fit beside it (a ramp's
// balcony is the way up onto the wall; a turret off its place is only a turret off its place).
struct SideAnchor
{
	double d = 0, phase = 0;
	bool first = false;
	int gate = 0;	// not a place but a run end at a gate: 1 = the line's start, 2 = its end (d, phase ignored). The stretches are laid from there.
};

// What a sculpted side gives besides the drawn wall.
struct SideExtras
{
	std::vector<std::array<float, 12>> patches;	// walkable quads beside the walkway: 2 points on the strip's edge, then the 2 far corners
	std::vector<std::array<float, 24>> boxes;	// collision, 8 corners each (4 at one end, 4 at the other)
	std::string why;								// the reasons, one per anchor given up
	int anchors = 0, dropped = 0;				// anchors given; those given up (too close to another, or to an end)
	double stretch[2] = { 1, 1 };				// the least and the most a stretch was stretched
};

// Appends the run's wall (position 3, normal 3, uv 2; zone-local). seed picks the tile order and the plates.
// clearOfPosts: points no fence post may stand at (turrets): a post that would is moved along the wall, the turret never.
// anchors: null, or two lists (side 0, side 1) for the sculpted sides. extras: null, or where a sculpted side's patches and boxes go.
BuildCount build_along_line(const WallKit& kit, const BayFrame& frame, const std::vector<PathNode>& stations, uint32_t seed, const std::vector<std::array<float, 3>>& clearOfPosts,
	std::vector<float>& vtx, std::vector<uint32_t>& idx, const std::vector<SideAnchor>* anchors = nullptr, SideExtras* extras = nullptr);

// A stretch of bare wall along the stations: the shell's two faces and its top, closed at both ends, nothing hanging or standing on
// it. For where a wall runs on into a house (main.cpp): no shields or turret housings to stand through the house's roof.
// capFirst, capLast: whether that end gets the block's end face. Not where the stretch carries on from the decorated wall: that
// wall's own end face stands there already, and two in one plane flicker.
void build_plain(const WallKit& kit, const BayFrame& frame, const std::vector<PathNode>& stations, std::vector<float>& vtx, std::vector<uint32_t>& idx, bool capFirst = true, bool capLast = true);

// Steps on the walkway where it is steep: the walkable strip stays the slope it is, the drawn top becomes a staircase lying on it.
// in, out: the strip's two edges at every station. A span between two stations steeper than minSlope (rise / run) gets steps of about
// `rise` u each: a level tread from edge to edge, no lower than the slope anywhere (the sloped deck stays, under it), a riser, and
// the two cheeks. They carry a patch of the deck's own texture. scale: the game's placement scale. Returns the number of steps.
// pitch: 0 = the steps follow the span's own slope, evenly. Else the rise / run of a flight: on a span less steep than that the
// steps stand together at its low end as one flight of that pitch, and the last tread goes on level to the span's high end (a landing).
int build_stairs(const WallKit& kit, double scale, const std::vector<std::array<double, 3>>& in, const std::vector<std::array<double, 3>>& out, double minSlope, double rise, double pitch, std::vector<float>& vtx,
	std::vector<uint32_t>& idx);

// A sculpted side: the phase (0 .. 1) of a mesh z within its stretch; -1 when the side is not sculpted.
double side_phase(const WallKit& kit, int side, float z);
// The mean phase of the middle of that side's balconies; -1 when it has none.
double patch_phase(const WallKit& kit, int side);
// The places along a sculpted side that come once per stretch: the mesh point (x, y) at that phase of every stretch laid (anchors
// and seed as given to build_along_line).
std::vector<std::array<float, 3>> side_places(const WallKit& kit, const BayFrame& frame, const std::vector<PathNode>& stations, int side, uint32_t seed, const std::vector<SideAnchor>& anchors, double phase,
	float x, float y);

// The wallpaper's seams on the mesh's side `side` (0 = -x, 1 = +x): where two tiles meet (halfway between two of the face's markers),
// as distances along that side's edge line.
std::vector<double> skin_seams(const WallKit& kit, const BayFrame& frame, const std::vector<PathNode>& stations, int side);

// A point on or near that side's face: its distance along that side's edge line (off, when given: how far it is from that line in plan).
double edge_distance(const BayFrame& frame, const std::vector<PathNode>& stations, int side, const float at[3], double* off = nullptr);

// The same point slid along the wall to another distance, keeping how far it stands out from the edge line and how high it is above
// the walkway.
void slide_to(const BayFrame& frame, const std::vector<PathNode>& stations, int side, double to, float at[3]);

}	// namespace kwall
