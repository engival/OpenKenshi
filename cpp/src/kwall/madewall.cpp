// The made wall generator's core: a Kenshi site (placed wall pieces) -> wall spec -> the line, the walkway, the collision boxes, the drawn
// wall and the mounts. Ported from the kenshi-lab tool walljoin (commit e262436) with its viewer removed; docs/MADE_WALL.md.
// First step of the port (kenshi-ffmi.90): the lab's code as it is, state in one file-level object, checked byte for byte against the lab's outputs.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cstdarg>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "colxml.hpp"
#include "ogremesh.hpp"
#include "wallbuild.hpp"
#include "wallpath.hpp"
#include "kwall/madewall.hpp"

namespace kwall
{

namespace
{

// The lab tool reports on stdout. As a library the report is text: kept for the caller (kwall::Wall::report), printed only by the file form.
thread_local std::string* reportSink = nullptr;	// per thread, as `app` is: walls are generated in parallel

void put(std::string& text, const char* format, ...)
{
	va_list args, again;
	va_start(args, format);
	va_copy(again, args);
	const int size = vsnprintf(nullptr, 0, format, args);
	va_end(args);
	if (size > 0)
	{
		const size_t at = text.size();
		text.resize(at + (size_t)size + 1);
		vsnprintf(text.data() + at, (size_t)size + 1, format, again);
		text.resize(at + (size_t)size);
	}
	va_end(again);
}

template <typename... Args> void report(const char* format, Args... args)
{
	if (reportSink) { put(*reportSink, format, args...); }
	else { fprintf(stdout, format, args...); }
}
#define printf(...) report(__VA_ARGS__)

constexpr double kPi = 3.14159265358979323846;
constexpr float kKneeHigh = 6.0f, kKneeWide = 3.0f;	// mesh units: the parapet of the built wall's collision, on the outer face
constexpr double kHouseReach = 150.0;	// u: a run's free end with a house this near straight ahead runs on into it
constexpr double kFeatherRun = 3.0;		// wall widths: how long the bare stretch that dies into a house standing over the wall may get
constexpr double kPlugSink = 0.5;		// u: a plug's faces lie this far inside the wall's, so that they do not flicker in them
constexpr double kHouseBury = 8.0;		// u the wall's end goes into the house
constexpr double kPlugBack = 8.0;	// u: the bare wall begins this far inside the decorated wall's end
constexpr double kHouseRim = 15.0, kHouseUnder = 3.0;	// u: the roof's floor lies no further than this under the roof's edge; the wall's top goes this far under that floor
constexpr double kStairSlope = 0.40, kStairRise = 6.0;	// a span of the walkway steeper than this (rise / run) is drawn as a staircase, each step about this high (u)
constexpr double kStairPitch = 0.839;	// rise / run of a flight of steps (40 degrees; the game's own wall staircase, Wall4 Staircase.mesh, is 42); 0 = the steps follow the walkway's slope
constexpr double kPassageBand = 2.0, kPassageArea = 1500.0;	// u, u2: a tower's floors, see derive_path()
constexpr float kGateBand = 8.0f;	// u of a gate's mesh: the height of one band its length is taken in
constexpr double kConnectorGap = 15.0, kConnectorReach = 120.0, kConnectorDown = 60.0;	// u: a connector counts at a run's end when it begins no further ahead than Gap, ends no further than Reach, and its top is no lower under the wall's than Down
constexpr double kHouseDown = 50.0, kHouseUp = 25.0;	// u: the wall's top goes to the house's roof edge when that is no further below or above it (else it keeps its height: a house that stands over the wall)
constexpr double kGateStep = 4.0, kGateOver = 12.0, kGateOverRise = 1.2, kGateClimb = 0.3;	// a gate's staircase lies over the wall's way on: looked for every kGateStep u; its underside no higher above the walkway than kGateOver u + kGateOverRise per u from the wall's end (a stair coming down to the wall's end, not a lintel high above)
constexpr double kGateFill = 120.0, kGateFillIn = 2.0, kGateBody = 40.0;	// u: a gate's body (something at least kGateBody thick) is looked for this far on from a wall's end at it; the bare wall filling the gap goes this far into it
constexpr double kGateOverlap = 8.0;	// u the built wall's collision goes on past a gate's end plane, to overlap the gate's own

// One placed thing of the site file. All geometry is kept on the CPU in zone-local coordinates.
struct Piece
{
	std::string role;		// wall, fence (a wall not walkable on top), connector, wedge, ramp, gate, tower, turret
	int group = -1;			// index into App::groups
	std::string record, meshFile, colFile, texFile;
	double quat[4] = { 1, 0, 0, 0 }, pos[3] = {}, scale = 1;	// quat = w x y z

	std::vector<float> vtx;		// drawn mesh, placed: position 3, normal 3, uv 2
	std::vector<uint32_t> idx;
	std::vector<ColShape> col;	// collision, placed
	std::string materials;
	int colTris = 0, colPlanes = 0;
	float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };	// of the drawn mesh, placed
	float zOwn[2] = { 1e30f, -1e30f };	// the drawn mesh's extent along its own z
	std::map<int, std::array<float, 2>> zBand;	// a gate: the same per band of its height (kGateBand of its mesh each)
	float colMn[3] = { 1e30f, 1e30f, 1e30f }, colMx[3] = { -1e30f, -1e30f, -1e30f };	// of the collision, in the model's own frame
	float breakToMesh = 1e30f, breakToCol = 1e30f;

	// a wall's own walkway top, in the model's frame: x0 .. x1 wide, at height y, from z0 to z1 (derive_walkway)
	bool hasWalk = false;
	float walk[5] = {};		// x0, x1, y, z0, z1
	float outerSign = 1;	// which side of the walkway the parapet (the highest collision box) stands on: +1 = the mesh's +x
	int seg = -1;			// index into App::segs
	int attachment = -1;	// a turret: index into App::attachments

	int colFaceVerts = 0, colEdgeVerts = 0;
};

// The pieces of one record: one legend entry, one colour.
struct Group
{
	char tag = '?';
	std::array<float, 3> colour{};
	std::string role, record, meshFile, colFile;
	int count = 0, first = -1;
};

enum View { kDrawn, kCollision, kBoth, kBuilt };
const char* const kViewNames[] = { "drawn", "collision", "both", "built" };

struct Label
{
	float pos[3];
	std::array<float, 3> colour;
	std::string text;
};

struct App
{
	std::string site, root, screenshot, outDir;
	int width = 1600, height = 900;
	View view = kBoth;
	bool generated = true, reportOnly = false;
	bool tint = true;	// drawn meshes carry their legend colour (T); off = the art as it is

	std::vector<Piece> pieces;
	std::vector<Group> groups;
	bool hasBreak = false;
	float breakPos[3] = {};
	std::string breakSource;

	// generated by walljoin
	std::vector<WallSeg> segs;
	std::vector<Pin> pins;
	WallPath path;
	std::string outFile, wallFile;
	int stripQuads = 0;
	// the built wall: one mesh per texture file
	struct Built { std::vector<float> vtx; std::vector<uint32_t> idx; };
	std::map<std::string, Built> built;
	std::map<std::string, WallKit> kits;	// per mesh file
	int builtTris = 0;
	// the built wall's collision: boxes with 8 corners each (4 at one station, 4 at the next), for what must stop an arrow
	std::vector<std::array<float, 24>> prisms;
	int prismsPastGate = 0;			// boxes that carry the collision past a gate's end plane
	int prismsRiding = 0;			// boxes that ride with a sculpted side's stretches (bastions, pillars, balcony floors)
	// balcony floors beside the walkway (a sculpted side, wallbuild.hpp): walkable quads, 2 points on the strip's edge then the 2 far ones
	struct PatchQuad { int run = 0; std::array<float, 12> at; };
	std::vector<PatchQuad> patches;
	std::string prismFile;
	bool showPrisms = false;		// C, in the built view
	int prismFaceVerts = 0, prismEdgeVerts = 0;
	BuildCount builtCount;
	std::string bayFile;		// the mesh the built wall's art comes from
	std::string artFiles;		// every mesh a run's art comes from, for the legend
	const WallKit* bayKit = nullptr;
	std::vector<Label> labels;
	std::vector<bool> outerLeft;	// per run: the wall's outer side (its parapet) is the path's left
	std::map<size_t, double> stripInset;	// per run: how far in from the walkway's outer edge the walkable strip ends (the parapet's thickness, WallKit::standIn)
	// A wall style: the art a run is built from, and where the walkway is in it (x0 .. x1 wide at height y, z0 .. z1 long, in the
	// mesh's frame; outerSign: which of its x sides the parapet is on).
	// places: where the block itself has a light mount or a turret node (kind as an attachment's), in the mesh's frame.
	struct Place { std::string kind; float at[3] = {}; };
	struct Style { std::string name, meshFile, colFile, texFile; double scale = 1; float walk[5] = {}; float outerSign = 1; std::vector<Place> places; };
	std::vector<Style> styles;
	std::vector<int> runStyle;		// per run
	std::string spec;				// --spec: a wall spec file to build, with no Kenshi site
	std::string name;				// what the output files are called after
	std::string source;				// where the wall comes from, for the legend

	// --model: one mesh alone, in its own frame, its parts switchable
	std::string model;
	struct ModelPart { ModelGroup group; std::string id; bool on = true; std::array<float, 3> colour{}; };
	int picked = -1;				// the part last clicked in the scene
	bool pickAtStart = false;
	float bandPx = 0, downX = 0, downY = 0;	// the legend band's height last frame; where the left button went down
	std::vector<ModelPart> modelParts;
	int gridRow = 0, gridRows = 0;	// --model: the parts' cells in the legend: the first text row, and how many rows a column holds
	// light mounts ("lightmount" rows of the site file): per mesh file, positions in the mesh's frame
	std::map<std::string, std::vector<std::array<float, 3>>> lightMounts;
	// turret nodes ("turretnode" rows): the places of a block where the game lets a turret be built, same frame
	std::map<std::string, std::vector<std::array<float, 3>>> turretNodes;
	int turretNodesPlaced = 0;
	int mountsPlaced = 0;
	double mountSlide = 0, mountSlideSum = 0;	// how far the light mounts slid to their seams: the most, and all together
	std::string mountFile;
	// What sits on the wall at a place of its own (a turret, a light mount): where the game has it, and where that is on the built wall.
	// Its place is three numbers against its run's control line: how far along it, how far to the left of it, how high above it. now and
	// yaw are where that is on the built wall (place_attachment). was / piece: only when it came from a Kenshi site.
	struct Attachment { std::string kind; int run = -1; double along = 0, side = 0, up = 0; int piece = -1; float was[3] = {}, now[3] = {}; float yaw = 0; };
	std::vector<Attachment> attachments;

	// the default view: from the south-east, above
	double yaw = 0, pitch = 80 * kPi / 180, dist = 0, focus[3] = {};	// overhead, north up
	bool cameraGiven = false, viewGiven = false;	// --yaw, --view on the command line
	bool hasFocus = false, dragOrbit = false, dragPan = false;

	int genFaceVerts = 0, genLineVerts = 0;
	int frames = 0;
	bool shotDone = false;
};

// One wall's whole state. Per thread, so that walls can be generated in parallel (kenshi-ffmi.104): a call resets it at its start and its end.
thread_local App app;

// the groups' colours, in site-file order
const std::array<float, 3> kColours[] = { { 1.0f, 0.55f, 0.15f }, { 0.2f, 0.75f, 1.0f }, { 0.55f, 1.0f, 0.3f }, { 0.75f, 0.6f, 1.0f }, { 1.0f, 0.45f, 0.45f }, { 0.3f, 1.0f, 0.8f } };
// generated things
const std::array<float, 3> kStrip = { 1.0f, 0.25f, 0.9f }, kFixed = { 1.0f, 1.0f, 0.1f }, kCentre = { 1.0f, 1.0f, 1.0f }, kInner = { 0.3f, 1.0f, 0.4f }, kOuter = { 1.0f, 0.35f, 0.25f }, kTurretNode = { 0.3f, 0.75f, 1.0f };

// ---------------------------------------------------------------------------------------------- maths


void quat_rotate(const double q[4], const double v[3], double out[3])
{
	const double u[3] = { q[1], q[2], q[3] };
	const double c1[3] = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0] };
	const double c2[3] = { u[1] * c1[2] - u[2] * c1[1], u[2] * c1[0] - u[0] * c1[2], u[0] * c1[1] - u[1] * c1[0] };
	for (int k = 0; k < 3; k++) { out[k] = v[k] + 2 * (q[0] * c1[k] + c2[k]); }
}

// model -> zone-local: position + quat * (scale * p), the game's placement
void place_point(const Piece& p, const float in[3], float out[3])
{
	const double v[3] = { in[0] * p.scale, in[1] * p.scale, in[2] * p.scale };
	double r[3];
	quat_rotate(p.quat, v, r);
	for (int k = 0; k < 3; k++) { out[k] = (float)(r[k] + p.pos[k]); }
}

// distance from p to the triangle a b c (Ericson, Real-Time Collision Detection 5.1.5)
float point_triangle(const float* p, const float* a, const float* b, const float* c)
{
	const auto sub = [](const float* x, const float* y) { return std::array<float, 3>{ x[0] - y[0], x[1] - y[1], x[2] - y[2] }; };
	const auto dot = [](const std::array<float, 3>& x, const std::array<float, 3>& y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
	const auto len = [&](const std::array<float, 3>& x) { return std::sqrt(dot(x, x)); };
	const auto at = [&](const float* o, const std::array<float, 3>& e1, float s, const std::array<float, 3>& e2, float t)
	{
		return len({ p[0] - o[0] - e1[0] * s - e2[0] * t, p[1] - o[1] - e1[1] * s - e2[1] * t, p[2] - o[2] - e1[2] * s - e2[2] * t });
	};
	const std::array<float, 3> ab = sub(b, a), ac = sub(c, a), ap = sub(p, a), bp = sub(p, b), cp = sub(p, c);
	const float d1 = dot(ab, ap), d2 = dot(ac, ap);
	if (d1 <= 0 && d2 <= 0) { return len(ap); }
	const float d3 = dot(ab, bp), d4 = dot(ac, bp);
	if (d3 >= 0 && d4 <= d3) { return len(bp); }
	const float vc = d1 * d4 - d3 * d2;
	if (vc <= 0 && d1 >= 0 && d3 <= 0) { return at(a, ab, d1 / (d1 - d3), ac, 0); }
	const float d5 = dot(ab, cp), d6 = dot(ac, cp);
	if (d6 >= 0 && d5 <= d6) { return len(cp); }
	const float vb = d5 * d2 - d1 * d6;
	if (vb <= 0 && d2 >= 0 && d6 <= 0) { return at(a, ab, 0, ac, d2 / (d2 - d6)); }
	const float va = d3 * d6 - d5 * d4;
	if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0)
	{
		const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
		return at(a, ab, 1 - w, ac, w);
	}
	const float denom = 1.0f / (va + vb + vc);
	return at(a, ab, vb * denom, ac, vc * denom);
}


std::vector<std::string> split_tabs(const std::string& line)
{
	std::vector<std::string> out;
	std::stringstream ss(line);
	for (std::string field; std::getline(ss, field, '\t');) { out.push_back(field); }
	return out;
}

std::string base_name(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

bool load_site(std::istream& in, const std::string& path, std::string& err)
{
	int lineNo = 0;
	for (std::string line; std::getline(in, line);)
	{
		lineNo++;
		if (line.empty() || line[0] == '#') { continue; }
		const std::vector<std::string> f = split_tabs(line);
		const std::string where = path + ":" + std::to_string(lineNo) + ": ";
		if (f[0] == "break")
		{
			if (f.size() < 3 || sscanf(f[1].c_str(), "%f %f %f", &app.breakPos[0], &app.breakPos[1], &app.breakPos[2]) != 3) { err = where + "break wants: x y z <tab> source"; return false; }
			app.breakSource = f[2];
			app.hasBreak = true;
		}
		else if (f[0] == "piece")
		{
			Piece p;
			if (f.size() < 9 || sscanf(f[6].c_str(), "%lf %lf %lf %lf", &p.quat[0], &p.quat[1], &p.quat[2], &p.quat[3]) != 4
				|| sscanf(f[7].c_str(), "%lf %lf %lf", &p.pos[0], &p.pos[1], &p.pos[2]) != 3 || sscanf(f[8].c_str(), "%lf", &p.scale) != 1)
			{
				err = where + "piece wants: role, record, mesh, collision, texture, qw qx qy qz, x y z, scale";
				return false;
			}
			p.role = f[1];
			p.record = f[2];
			p.meshFile = f[3];
			p.colFile = f[4];
			p.texFile = f[5];
			const auto found = std::find_if(app.groups.begin(), app.groups.end(), [&](const Group& g) { return g.record == p.record; });
			p.group = (int)(found - app.groups.begin());
			if (found == app.groups.end())
			{
				Group g;
				g.tag = (char)('A' + app.groups.size());
				g.colour = kColours[app.groups.size() % std::size(kColours)];
				g.role = p.role;
				g.record = p.record;
				g.meshFile = p.meshFile;
				g.colFile = p.colFile;
				g.first = (int)app.pieces.size();
				app.groups.push_back(g);
			}
			app.groups[p.group].count++;
			app.pieces.push_back(std::move(p));
		}
		else if (f[0] == "lightmount" || f[0] == "turretnode")
		{
			std::array<float, 3> at;
			if (f.size() < 3 || sscanf(f[2].c_str(), "%f %f %f", &at[0], &at[1], &at[2]) != 3) { err = where + f[0] + " wants: mesh file, x y z (in the mesh's frame)"; return false; }
			(f[0] == "lightmount" ? app.lightMounts : app.turretNodes)[f[1]].push_back(at);
		}
		else { err = where + "unknown row kind " + f[0]; return false; }
	}
	return true;
}

// A wall's own walkway from its collision, in the model's frame: the top of its biggest box, as wide as every long box that ends at
// that height (the body and the flush kerb; not the parapet, which is higher, nor the short lip at one end).
void derive_walkway(Piece& p)
{
	struct Box { float mn[3], mx[3]; };
	std::vector<Box> boxes;
	for (const ColShape& s : p.col)
	{
		Box b = { { 1e30f, 1e30f, 1e30f }, { -1e30f, -1e30f, -1e30f } };
		for (size_t i = 0; i < s.pos.size(); i++) { b.mn[i % 3] = std::min(b.mn[i % 3], s.pos[i]); b.mx[i % 3] = std::max(b.mx[i % 3], s.pos[i]); }
		boxes.push_back(b);
	}
	if (boxes.empty()) { return; }
	const auto volume = [](const Box& b) { return (b.mx[0] - b.mn[0]) * (b.mx[1] - b.mn[1]) * (b.mx[2] - b.mn[2]); };
	const Box body = *std::max_element(boxes.begin(), boxes.end(), [&](const Box& x, const Box& y) { return volume(x) < volume(y); });
	p.walk[0] = body.mn[0];
	p.walk[1] = body.mx[0];
	p.walk[2] = body.mx[1];
	p.walk[3] = body.mn[2];
	p.walk[4] = body.mx[2];
	for (const Box& b : boxes)
	{
		if (std::fabs(b.mx[1] - body.mx[1]) > 1.0f || b.mx[2] - b.mn[2] < 0.5f * (body.mx[2] - body.mn[2])) { continue; }
		p.walk[0] = std::min(p.walk[0], b.mn[0]);
		p.walk[1] = std::max(p.walk[1], b.mx[0]);
	}
	const Box highest = *std::max_element(boxes.begin(), boxes.end(), [](const Box& x, const Box& y) { return x.mx[1] < y.mx[1]; });
	p.outerSign = 0.5f * (highest.mn[0] + highest.mx[0]) > 0.5f * (p.walk[0] + p.walk[1]) ? 1.0f : -1.0f;
	p.hasWalk = true;
}

// Reads the piece's files and places them. No GPU.
bool load_piece(Piece& p, std::string& err)
{
	ogre::Mesh mesh;
	if (!ogre::load(app.root + "/" + p.meshFile, mesh, err)) { return false; }
	for (const ogre::Submesh& sm : mesh.submeshes)
	{
		const ogre::Geometry& g = mesh.geometry(sm);
		const uint32_t base = (uint32_t)(p.vtx.size() / 8);
		for (uint32_t i = 0; i < g.count; i++)
		{
			float pos[3];
			place_point(p, &g.pos[(size_t)i * 3], pos);
			p.zOwn[0] = std::min(p.zOwn[0], g.pos[(size_t)i * 3 + 2]);
			p.zOwn[1] = std::max(p.zOwn[1], g.pos[(size_t)i * 3 + 2]);
			if (p.role == "gate")
			{
				const float z = g.pos[(size_t)i * 3 + 2];
				const auto band = p.zBand.try_emplace((int)std::floor(g.pos[(size_t)i * 3 + 1] / kGateBand), std::array<float, 2>{ z, z }).first;
				band->second = { std::min(band->second[0], z), std::max(band->second[1], z) };
			}
			double n[3] = { 0, 1, 0 };
			if (!g.normal.empty())
			{
				const double in[3] = { g.normal[(size_t)i * 3], g.normal[(size_t)i * 3 + 1], g.normal[(size_t)i * 3 + 2] };
				quat_rotate(p.quat, in, n);
			}
			p.vtx.insert(p.vtx.end(), { pos[0], pos[1], pos[2], (float)n[0], (float)n[1], (float)n[2], g.uv.empty() ? 0 : g.uv[(size_t)i * 2], g.uv.empty() ? 0 : g.uv[(size_t)i * 2 + 1] });
		}
		for (const uint32_t i : sm.triangleList()) { p.idx.push_back(base + i); }
		p.materials += (p.materials.empty() ? "" : ", ") + sm.material;
	}
	for (size_t i = 0; i < p.idx.size(); i++)
	{
		for (int k = 0; k < 3; k++)
		{
			p.mn[k] = std::min(p.mn[k], p.vtx[(size_t)p.idx[i] * 8 + k]);
			p.mx[k] = std::max(p.mx[k], p.vtx[(size_t)p.idx[i] * 8 + k]);
		}
	}
	if (!p.colFile.empty() && !colxml_load(app.root + "/" + p.colFile, p.col, p.colPlanes, err)) { return false; }
	for (const ColShape& s : p.col)
	{
		for (size_t i = 0; i < s.pos.size(); i++) { p.colMn[i % 3] = std::min(p.colMn[i % 3], s.pos[i]); p.colMx[i % 3] = std::max(p.colMx[i % 3], s.pos[i]); }
	}
	// A fence (level 1, the Makeshift Wall: sticks in the ground with plates, nobody walks on it) is left as the game placed it and
	// joins no run (the user, 2026-12-08: the rebuild exists to fix the walkable walls; the game sinks half of these fences into the
	// ground and its navmesh passes over them, which a rebuilt fence would block).
	if (p.role == "wall") { derive_walkway(p); }
	for (ColShape& s : p.col)
	{
		for (size_t i = 0; i + 2 < s.pos.size(); i += 3) { place_point(p, &s.pos[i], &s.pos[i]); }
		p.colTris += (int)(s.idx.size() / 3);
	}
	if (app.hasBreak)
	{
		for (size_t i = 0; i + 2 < p.idx.size(); i += 3)
		{
			p.breakToMesh = std::min(p.breakToMesh, point_triangle(app.breakPos, &p.vtx[(size_t)p.idx[i] * 8], &p.vtx[(size_t)p.idx[i + 1] * 8], &p.vtx[(size_t)p.idx[i + 2] * 8]));
		}
		for (const ColShape& s : p.col)
		{
			for (size_t i = 0; i + 2 < s.idx.size(); i += 3)
			{
				p.breakToCol = std::min(p.breakToCol, point_triangle(app.breakPos, &s.pos[(size_t)s.idx[i] * 3], &s.pos[(size_t)s.idx[i + 1] * 3], &s.pos[(size_t)s.idx[i + 2] * 3]));
			}
		}
	}
	return true;
}

// ---------------------------------------------------------------------------------------------- one wall

// The walls' walkways as segments, the points that must keep their height as pins, then the path.
//   ramp:   a part of a wall (same position); the stretch of the wall it touches is pinned at both ends
//   turret: its centreline point stays a free path point ("-": not fixed, no anchor); the seat follows the wall (WALL_GATE_ENDS step 2)
// A run's two ends are always fixed (wallpath.cpp): there the wall meets the mountain or a gate.
// KENSHI SIDE. Where something the game put on a wall is, against that wall's control line: the wall block it stands beside gives its
// point of the centre line; that point's distance along the run's control line, and how far left of and how high above it the thing
// is, are its place. False when no wall of the site is under it. Needs App::path (the runs' control lines).
bool record_attachment(App::Attachment& at)
{
	// The block: the wall it stands beside (the one whose centre line passes closest among those it is level with, lengthways); only
	// when it is beside none, the one whose end is closest.
	int seg = -1;
	double t = 0, best = 1e30;
	for (const bool beside : { true, false })
	{
		for (size_t i = 0; i < app.segs.size(); i++)
		{
			const WallSeg& w = app.segs[i];
			const double dx = w.b[0] - w.a[0], dz = w.b[2] - w.a[2];
			const double raw = ((at.was[0] - w.a[0]) * dx + (at.was[2] - w.a[2]) * dz) / (dx * dx + dz * dz), u = std::clamp(raw, 0.0, 1.0);
			if (beside && raw != u) { continue; }
			const double off = std::hypot(at.was[0] - w.a[0] - u * dx, at.was[2] - w.a[2] - u * dz);
			if (off < best) { best = off; seg = (int)i; t = u; }
		}
		if (seg >= 0) { break; }
	}
	if (seg < 0 || best > app.segs[seg].halfWidth + 30.0) { return false; }
	const WallSeg& w = app.segs[seg];
	const double base[3] = { w.a[0] + t * (w.b[0] - w.a[0]), w.a[1] + t * (w.b[1] - w.a[1]), w.a[2] + t * (w.b[2] - w.a[2]) };
	// its run, and that point on the run's control line
	for (size_t r = 0; r < app.path.runs.size(); r++)
	{
		const WallRun& run = app.path.runs[r];
		if (std::find(run.segs.begin(), run.segs.end(), seg) == run.segs.end()) { continue; }
		double nearest = 1e30, walked = 0;
		for (size_t i = 0; i + 1 < run.nodes.size(); i++)
		{
			const PathNode& a = run.nodes[i];
			const PathNode& b = run.nodes[i + 1];
			const double dx = b.pos[0] - a.pos[0], dz = b.pos[2] - a.pos[2], len = std::max(1e-9, std::hypot(dx, dz));
			const double u = std::clamp(((base[0] - a.pos[0]) * dx + (base[2] - a.pos[2]) * dz) / (len * len), 0.0, 1.0);
			const double off = std::hypot(base[0] - a.pos[0] - u * dx, base[2] - a.pos[2] - u * dz);
			if (off < nearest)
			{
				nearest = off;
				at.run = (int)r;
				at.along = walked + u * len;
				// left of the direction of travel: (dz, -dx)
				at.side = ((at.was[0] - base[0]) * dz - (at.was[2] - base[2]) * dx) / len;
				at.up = at.was[1] - base[1];
			}
			walked += len;
		}
		return at.run >= 0;
	}
	return false;
}

// KENSHI SIDE: the site's pieces -> App::path (control lines), styles, outer sides, attachments. write_spec() then puts that in a file,
// and the generator is fed the file.
void derive_path()
{
	for (size_t i = 0; i < app.pieces.size(); i++)
	{
		Piece& p = app.pieces[i];
		if (!p.hasWalk) { continue; }
		WallSeg s;
		s.piece = (int)i;
		const float mid = 0.5f * (p.walk[0] + p.walk[1]);
		const float a[3] = { mid, p.walk[2], p.walk[3] }, b[3] = { mid, p.walk[2], p.walk[4] };
		float pa[3], pb[3];
		place_point(p, a, pa);
		place_point(p, b, pb);
		for (int k = 0; k < 3; k++) { s.a[k] = pa[k]; s.b[k] = pb[k]; }
		s.halfWidth = 0.5 * (p.walk[1] - p.walk[0]) * p.scale;
		p.seg = (int)app.segs.size();
		app.segs.push_back(s);
	}
	for (const Piece& p : app.pieces)
	{
		if (p.role == "ramp")
		{
			bool pinned = false;
			for (const Piece& w : app.pieces)
			{
				if (w.seg < 0 || std::fabs(w.pos[0] - p.pos[0]) + std::fabs(w.pos[1] - p.pos[1]) + std::fabs(w.pos[2] - p.pos[2]) > 0.05) { continue; }
				for (const float z : { p.colMn[2], p.colMx[2] })
				{
					app.pins.push_back({ w.seg, std::clamp((double)(z - w.walk[3]) / (w.walk[4] - w.walk[3]), 0.0, 1.0), "ramp" });
				}
				pinned = true;
			}
			// A ramp that stands at no wall block's own origin (Heft, 241 -319: slid 92 u along its wall by hand): its mesh is still made
			// in a wall block's frame, so its own x = 0 lies on its wall's centre line. It belongs to the block that line passes through
			// at the block's own height (the origins level within 10 u), and is pinned there like the others.
			int best = -1;
			double bestOff = 1e30, bestT[2] = {};
			for (const Piece& w : app.pieces)
			{
				if (pinned || w.seg < 0 || std::fabs(w.pos[1] - p.pos[1]) > 10.0) { continue; }
				const WallSeg& seg = app.segs[(size_t)w.seg];
				const double dx = seg.b[0] - seg.a[0], dz = seg.b[2] - seg.a[2], len2 = dx * dx + dz * dz;
				double t[2], off = 0;
				bool on = false;
				for (int k = 0; k < 2; k++)
				{
					const float own[3] = { 0, 0, k ? p.colMx[2] : p.colMn[2] };
					float at[3];
					place_point(p, own, at);
					t[k] = ((at[0] - seg.a[0]) * dx + (at[2] - seg.a[2]) * dz) / len2;
					off = std::max(off, std::hypot(at[0] - seg.a[0] - t[k] * dx, at[2] - seg.a[2] - t[k] * dz));
					on = on || (t[k] >= 0 && t[k] <= 1);
				}
				if (on && off < seg.halfWidth && off < bestOff) { best = w.seg; bestOff = off; bestT[0] = t[0]; bestT[1] = t[1]; }
			}
			for (int k = 0; k < 2 && best >= 0; k++) { app.pins.push_back({ best, std::clamp(bestT[k], 0.0, 1.0), "ramp" }); }
			if (!pinned) { printf("ramp at %.1f %.1f %.1f stands at no wall block's origin: %s\n", p.pos[0], p.pos[1], p.pos[2], best >= 0 ? "pinned to the block its own centre line lies on" : "NOT PINNED, no block lies under its centre line"); }
		}
		if (p.role == "turret")
		{
			// the wall whose centreline passes closest below it
			int best = -1;
			double bestT = 0, bestOff = 1e30;
			for (size_t s = 0; s < app.segs.size(); s++)
			{
				const WallSeg& w = app.segs[s];
				const double dx = w.b[0] - w.a[0], dz = w.b[2] - w.a[2], len2 = dx * dx + dz * dz;
				const double t = ((p.pos[0] - w.a[0]) * dx + (p.pos[2] - w.a[2]) * dz) / len2;
				const double off = std::hypot(p.pos[0] - w.a[0] - t * dx, p.pos[2] - w.a[2] - t * dz);
				if (t >= 0 && t <= 1 && off < bestOff) { best = (int)s; bestT = t; bestOff = off; }
			}
			if (best >= 0 && bestOff < app.segs[best].halfWidth + 30.0) { app.pins.push_back({ best, bestT, "-" }); }
		}
	}
	// A gate's two ends (the planes across its own z axis at the ends of its mesh): a run that ends there butts against them.
	// With them, the same per band of the gate's height: a gate is not as long at every height (Gate4 has an awning out to the rim of
	// its platform where a wall is meant to arrive; Heft's walls come in up to 58 u higher, where only its towers stand, 25 u
	// further in). build_wall_path() leaves an end alone that the game put where the gate stands at the wall's own height.
	std::vector<Butt> butts;
	for (const Piece& p : app.pieces)
	{
		if (p.role != "gate") { continue; }
		const auto planes = [&](float y, float z0, float z1, double yLo, double yHi, bool whole)
		{
			const float lo[3] = { 0, y, z0 }, hi[3] = { 0, y, z1 };
			float a[3], b[3];
			place_point(p, lo, a);
			place_point(p, hi, b);
			const double len = std::max(1e-9, (double)std::hypot(b[0] - a[0], b[2] - a[2]));
			for (const float* at : { a, b }) { butts.push_back({ { at[0], at[1], at[2] }, { (b[0] - a[0]) / len, (b[2] - a[2]) / len }, whole, whole ? -1e30 : a[1] + yLo, whole ? 1e30 : a[1] + yHi }); }
		};
		planes(0, p.zOwn[0], p.zOwn[1], 0, 0, true);
		for (const auto& [band, z] : p.zBand) { planes(band * kGateBand, z[0], z[1], 0, kGateBand * p.scale, false); }
	}
	// A tower's doorways. The wall goes through a tower over a floor of its own: each level face of its mesh of at least
	// kPassageArea, taken per kPassageBand of height, is such a floor, and the two ends of it along the tower's own z axis are its
	// doorways. (Its roof and platforms are floors too: no wall ends near those.)
	for (const Piece& p : app.pieces)
	{
		if (p.role != "tower") { continue; }
		const float zero[3] = {}, unitX[3] = { 1, 0, 0 }, unitZ[3] = { 0, 0, 1 };
		float o[3], px[3], pz[3];
		place_point(p, zero, o);
		place_point(p, unitX, px);
		place_point(p, unitZ, pz);
		const double ax[2] = { (px[0] - o[0]) / p.scale, (px[2] - o[2]) / p.scale }, az[2] = { (pz[0] - o[0]) / p.scale, (pz[2] - o[2]) / p.scale };
		struct Floor { double area = 0, x[2] = { 1e30, -1e30 }, z[2] = { 1e30, -1e30 }; };
		std::map<int, Floor> floors;
		for (size_t t = 0; t + 2 < p.idx.size(); t += 3)
		{
			const float* a = &p.vtx[(size_t)p.idx[t] * 8];
			const float* b = &p.vtx[(size_t)p.idx[t + 1] * 8];
			const float* c = &p.vtx[(size_t)p.idx[t + 2] * 8];
			const double up = 0.5 * ((double)(b[2] - a[2]) * (c[0] - a[0]) - (double)(b[0] - a[0]) * (c[2] - a[2]));	// its area in plan, facing up
			if (up <= 0 || std::max({ a[1], b[1], c[1] }) - std::min({ a[1], b[1], c[1] }) > 1.0f) { continue; }
			Floor& f = floors[(int)std::lround((a[1] + b[1] + c[1]) / 3 / kPassageBand)];
			f.area += up;
			for (const float* q : { a, b, c })
			{
				const double x = (q[0] - o[0]) * ax[0] + (q[2] - o[2]) * ax[1], z = (q[0] - o[0]) * az[0] + (q[2] - o[2]) * az[1];
				f.x[0] = std::min(f.x[0], x); f.x[1] = std::max(f.x[1], x); f.z[0] = std::min(f.z[0], z); f.z[1] = std::max(f.z[1], z);
			}
		}
		for (const auto& [band, f] : floors)
		{
			if (f.area < kPassageArea) { continue; }
			const double mid = 0.5 * (f.x[0] + f.x[1]);
			for (const double z : f.z)
			{
				Butt b;
				b.at[0] = o[0] + mid * ax[0] + z * az[0];
				b.at[1] = band * kPassageBand;
				b.at[2] = o[2] + mid * ax[1] + z * az[1];
				b.normal[0] = az[0];
				b.normal[1] = az[1];
				b.passage = true;
				butts.push_back(b);
			}
			printf("tower at %.1f %.1f %.1f: a floor at %.1f, %.0f u wide and %.0f u long (%.0f u2 of it level)\n", p.pos[0], p.pos[1], p.pos[2], band * kPassageBand, f.x[1] - f.x[0], f.z[1] - f.z[0], f.area);
		}
	}
	app.path = build_wall_path(app.segs, app.pins, butts);

	printf("\nKENSHI -> WALL SPEC: %zu wall pieces -> %zu runs, %zu joints, %zu pins\n", app.segs.size(), app.path.runs.size(), app.path.joints.size(), app.pins.size());
	for (const int seg : app.path.covered)
	{
		const WallSeg& s = app.segs[(size_t)seg];
		printf("one piece laid along other pieces, %.1f %.1f %.1f to %.1f %.1f %.1f: left out\n", s.a[0], s.a[1], s.a[2], s.b[0], s.b[1], s.b[2]);
	}
	for (size_t r = 0; r < app.path.runs.size(); r++)
	{
		const WallRun& run = app.path.runs[r];
		if (run.patch) { printf("one piece laid over another run at %.1f %.1f %.1f (a corner patch): left out\n", run.nodes[0].pos[0], run.nodes[0].pos[1], run.nodes[0].pos[2]); continue; }
		printf("run of %zu pieces, the control line:\n", run.segs.size());
		for (size_t ni = 0; ni < run.nodes.size(); ni++)
		{
			const PathNode& n = run.nodes[ni];
			// the plan distance from the original centreline (the run's own pieces); over 3 u is listed (WALL_GATE_ENDS step 3)
			double dev = 1e30;
			for (const int sg : run.segs)
			{
				const WallSeg& w = app.segs[(size_t)sg];
				const double dx = w.b[0] - w.a[0], dz = w.b[2] - w.a[2];
				const double t = std::clamp(((n.pos[0] - w.a[0]) * dx + (n.pos[2] - w.a[2]) * dz) / std::max(1e-9, dx * dx + dz * dz), 0.0, 1.0);
				dev = std::min(dev, std::hypot(n.pos[0] - w.a[0] - t * dx, n.pos[2] - w.a[2] - t * dz));
			}
			if (dev > 3.0) { printf("DEVIATION run %zu node %zu (%s%s) %.1f u from the original centreline at %.1f %.1f\n", r, ni, n.kind.c_str(), ni == 0 || ni + 1 == run.nodes.size() ? ", end" : "", dev, n.pos[0], n.pos[2]); }
			printf("   %-6s %8.1f %8.1f %8.1f", n.kind.c_str(), n.pos[0], n.pos[1], n.pos[2]);
			if (n.joint >= 0)
			{
				const Joint& j = app.path.joints[n.joint];
				printf("   J%-2d turn %+5.1f deg, ends %4.1f u apart, step %+5.1f u%s", n.joint, j.angle, j.gap, j.step, j.crossed ? "" : "  (node between the ends)");
			}
			printf("\n");
		}
	}
	// a patch is not part of the wall
	app.path.runs.erase(std::remove_if(app.path.runs.begin(), app.path.runs.end(), [](const WallRun& run) { return run.patch; }), app.path.runs.end());

	for (WallRun& run : app.path.runs)
	{
		// a walkway on top only when every piece has one
		run.walkable = std::all_of(run.segs.begin(), run.segs.end(), [](int seg) { return app.pieces[app.segs[seg].piece].role == "wall"; });
		// the style: the longest block the game placed on the run
		const int seg = *std::max_element(run.segs.begin(), run.segs.end(), [](int x, int y)
		{
			const Piece& px = app.pieces[app.segs[x].piece];
			const Piece& py = app.pieces[app.segs[y].piece];
			return px.walk[4] - px.walk[3] < py.walk[4] - py.walk[3];
		});
		const Piece& p = app.pieces[app.segs[seg].piece];
		auto style = std::find_if(app.styles.begin(), app.styles.end(), [&](const App::Style& st) { return st.meshFile == p.meshFile && st.scale == p.scale; });
		if (style == app.styles.end())
		{
			App::Style st;
			st.name = std::filesystem::path(p.meshFile).stem().string();
			st.meshFile = p.meshFile;
			st.colFile = p.colFile;
			st.texFile = p.texFile;
			st.scale = p.scale;
			std::copy(p.walk, p.walk + 5, st.walk);
			st.outerSign = p.outerSign;
			for (const char* kind : { "lightmount", "turretnode" })
			{
				const auto& nodes = kind[0] == 'l' ? app.lightMounts : app.turretNodes;
				const auto found = nodes.find(p.meshFile);
				for (size_t m = 0; found != nodes.end() && m < found->second.size(); m++) { st.places.push_back({ kind, { found->second[m][0], found->second[m][1], found->second[m][2] } }); }
			}
			app.styles.push_back(st);
			style = app.styles.end() - 1;
		}
		app.runStyle.push_back((int)(style - app.styles.begin()));
		// which side is the outside: where the game's placement puts the first piece's parapet
		const Piece& first = app.pieces[app.segs[run.segs[0]].piece];
		const float mid[3] = { 0.5f * (first.walk[0] + first.walk[1]), first.walk[2], 0.5f * (first.walk[3] + first.walk[4]) }, out[3] = { mid[0] + first.outerSign, mid[1], mid[2] };
		float pm[3], po[3];
		place_point(first, mid, pm);
		place_point(first, out, po);
		const PathNode& n = run.nodes[0];
		app.outerLeft.push_back((po[0] - pm[0]) * (n.left[0] - n.right[0]) + (po[2] - pm[2]) * (n.left[2] - n.right[2]) > 0);
	}

	// A run's end with one of the game's connector pieces ahead: the game closed a gap there (Heft: between a wall's end and a
	// gate's tower). No connector is ever built, so the wall itself runs on to where the connector ended, at its own height, and is
	// not cut along a gate's end plane short of that.
	for (WallRun& run : app.path.runs)
	{
		for (int e = 0; e < 2 && run.nodes.size() >= 2; e++)
		{
			PathNode& end = e ? run.nodes.back() : run.nodes.front();
			const PathNode& before = e ? run.nodes[run.nodes.size() - 2] : run.nodes[1];
			const double len = std::hypot(end.pos[0] - before.pos[0], end.pos[2] - before.pos[2]);
			if (len < 1e-6) { continue; }
			const double dir[2] = { (end.pos[0] - before.pos[0]) / len, (end.pos[2] - before.pos[2]) / len };
			double on = 0;
			if (end.butt) { continue; }	// it stands against a gate's end plane already
			for (const Piece& p : app.pieces)
			{
				if (p.role != "connector" || p.mx[1] < end.pos[1] - kConnectorDown || p.mn[1] > end.pos[1]) { continue; }
				double ahead[2] = { 1e30, -1e30 }, side[2] = { 1e30, -1e30 };
				for (size_t v = 0; v + 7 < p.vtx.size(); v += 8)
				{
					const double dx = p.vtx[v] - end.pos[0], dz = p.vtx[v + 2] - end.pos[2];
					ahead[0] = std::min(ahead[0], dx * dir[0] + dz * dir[1]);
					ahead[1] = std::max(ahead[1], dx * dir[0] + dz * dir[1]);
					side[0] = std::min(side[0], dx * dir[1] - dz * dir[0]);
					side[1] = std::max(side[1], dx * dir[1] - dz * dir[0]);
				}
				// it stands across the wall's line and begins at the wall's end
				if (side[0] < 0 && side[1] > 0 && ahead[0] < kConnectorGap && ahead[1] > on && ahead[1] < kConnectorReach) { on = ahead[1]; }
			}
			if (on <= 0) { continue; }
			printf("run end at %.1f %.1f %.1f: a connector of the game stands ahead, the wall runs on %.1f u to its far end\n", end.pos[0], end.pos[1], end.pos[2], on);
			end.pos[0] += on * dir[0];
			end.pos[2] += on * dir[1];
			end.kind = "end";
			end.butt = false;
		}
	}

	// A run's free end with a house straight ahead (site rows "building") runs on into the house, and its top goes to the house's roof
	// edge. The game stops its wall short of the house and leaves it at its own height (Sho-Battai; the user: "crazy ugly"). The
	// point where the game's wall stopped stays on the control line as "walkend": the walkable strip stops there.
	const auto house_top = [](double x, double z, double& y, const Piece** which = nullptr)
	{
		bool any = false;
		for (const Piece& p : app.pieces)
		{
			if (p.role != "building" || x < p.mn[0] || x > p.mx[0] || z < p.mn[2] || z > p.mx[2]) { continue; }
			for (size_t t = 0; t + 2 < p.idx.size(); t += 3)
			{
				const float* a = &p.vtx[(size_t)p.idx[t] * 8];
				const float* b = &p.vtx[(size_t)p.idx[t + 1] * 8];
				const float* c = &p.vtx[(size_t)p.idx[t + 2] * 8];
				const double den = (double)(b[2] - c[2]) * (a[0] - c[0]) + (double)(c[0] - b[0]) * (a[2] - c[2]);
				if (std::fabs(den) < 1e-6) { continue; }
				const double wa = ((b[2] - c[2]) * (x - c[0]) + (c[0] - b[0]) * (z - c[2])) / den, wb = ((c[2] - a[2]) * (x - c[0]) + (a[0] - c[0]) * (z - c[2])) / den;
				if (wa < 0 || wb < 0 || wa + wb > 1) { continue; }
				const double h = wa * a[1] + wb * b[1] + (1 - wa - wb) * c[1];
				if (!any || h > y) { y = h; if (which) { *which = &p; } }
				any = true;
			}
		}
		return any;
	};
	// A house's outline at a height: the hull of where its meshes (the building rows at one place) cross that height.
	typedef std::vector<std::array<double, 2>> Outline;
	const auto outlines_at = [](double h)
	{
		std::vector<std::pair<const Piece*, Outline>> houses;
		for (const Piece& p : app.pieces)
		{
			if (p.role != "building" || h < p.mn[1] || h > p.mx[1]) { continue; }
			size_t at = 0;
			while (at < houses.size() && (houses[at].first->pos[0] != p.pos[0] || houses[at].first->pos[2] != p.pos[2])) { at++; }
			if (at == houses.size()) { houses.push_back({ &p, {} }); }
			for (size_t t = 0; t + 2 < p.idx.size(); t += 3)
			{
				for (int k = 0; k < 3; k++)
				{
					const float* a = &p.vtx[(size_t)p.idx[t + (size_t)k] * 8];
					const float* b = &p.vtx[(size_t)p.idx[t + (size_t)((k + 1) % 3)] * 8];
					if ((a[1] - h) * (b[1] - h) >= 0) { continue; }
					const double u = (h - a[1]) / (b[1] - a[1]);
					houses[at].second.push_back({ a[0] + u * (b[0] - a[0]), a[2] + u * (b[2] - a[2]) });
				}
			}
		}
		std::vector<Outline> hulls;
		const auto turn = [](const std::array<double, 2>& o, const std::array<double, 2>& a, const std::array<double, 2>& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); };
		for (auto& house : houses)
		{
			Outline& pts = house.second;
			std::sort(pts.begin(), pts.end());
			Outline hull;
			for (int pass = 0; pass < 2; pass++)	// the lower chain, then the upper
			{
				const size_t keep = hull.size() + 2;
				for (size_t i = 0; i < pts.size(); i++)
				{
					const auto& q = pass ? pts[pts.size() - 1 - i] : pts[i];
					while (hull.size() >= keep && turn(hull[hull.size() - 2], hull.back(), q) <= 0) { hull.pop_back(); }
					hull.push_back(q);
				}
				hull.pop_back();
			}
			if (hull.size() >= 3) { hulls.push_back(hull); }
		}
		return hulls;
	};
	const auto within = [](const Outline& hull, double x, double z)	// the hull runs anticlockwise
	{
		for (size_t i = 0; i < hull.size(); i++)
		{
			const auto& a = hull[i];
			const auto& b = hull[(i + 1) % hull.size()];
			if ((b[0] - a[0]) * (z - a[1]) - (b[1] - a[1]) * (x - a[0]) < 0) { return false; }
		}
		return true;
	};
	for (WallRun& run : app.path.runs)
	{
		for (int e = 0; e < 2 && run.nodes.size() >= 2; e++)
		{
			const PathNode end = e ? run.nodes.back() : run.nodes.front();
			const PathNode& before = e ? run.nodes[run.nodes.size() - 2] : run.nodes[1];
			if (end.kind != "end") { continue; }
			const double len = std::hypot(end.pos[0] - before.pos[0], end.pos[2] - before.pos[2]);
			if (len < 1e-6) { continue; }
			const double dir[2] = { (end.pos[0] - before.pos[0]) / len, (end.pos[2] - before.pos[2]) / len };
			// what the house has overhead along the wall's way on: across the wall's width, every 2 u
			std::vector<std::array<double, 2>> seen;	// distance ahead, height
			double y = 0;
			for (double d = 0; d <= kHouseReach + 2 * run.halfWidth; d += 2.0)
			{
				for (int k = -2; k <= 2; k++)
				{
					const double side = k * run.halfWidth / 2.0;
					if (house_top(end.pos[0] + d * dir[0] + side * dir[1], end.pos[2] + d * dir[1] - side * dir[0], y)) { seen.push_back({ d, y }); }
				}
			}
			if (seen.empty()) { continue; }
			// the roof's edge: four fifths up the list of heights (steps and awnings lie below it, a tank on the roof above)
			std::vector<double> tops;
			for (const auto& one : seen) { tops.push_back(one[1]); }
			std::sort(tops.begin(), tops.end());
			const double roof = tops[tops.size() * 4 / 5];
			// the roof's floor: the height most of it has, up to kHouseRim under that edge (the edge itself is the rim round the roof)
			double floorY = roof;
			size_t most = 0;
			for (const double from : tops)
			{
				if (from < roof - kHouseRim) { continue; }
				const size_t n = (size_t)(std::upper_bound(tops.begin(), tops.end(), from + 2.0) - std::lower_bound(tops.begin(), tops.end(), from));
				if (n > most) { most = n; floorY = from + 1.0; }
			}
			const double under = floorY - kHouseUnder;	// where the wall's top goes at a low house: under the roof's floor (the user)
			const bool meet = roof - end.pos[1] >= -kHouseDown && roof - end.pos[1] <= kHouseUp;
			// the house's face: where it first stands about as high as the wall will arrive (its steps, a lean-to before that are not it)
			double face = -1;
			for (const auto& one : seen) { if (face < 0 && one[1] >= std::min(roof, end.pos[1]) - 10.0) { face = one[0]; } }
			// A house that stands over the wall. Where it is, at the wall's height: its outline there (what it has overhead will not do:
			// the Watchtower's roof overhangs and its base spreads).
			// (A low house: its outline a little under where the wall's top arrives.)
			const std::vector<Outline> outlines = outlines_at(meet ? under - 10.0 : end.pos[1]);
			const auto in_house = [&](double x, double z)
			{
				for (const Outline& hull : outlines) { if (within(hull, x, z)) { return true; } }
				return false;
			};
			// A wall that stops with a corner of its end face outside the house ends abruptly beside it (the Watchtower is round). So the
			// wall goes on, bare, until the house has all of its end face, turned toward the house by the smallest angle at which that
			// happens within kFeatherRun wall widths: both faces die into the house's wall at a shallow angle (the user: feather it
			// into the tower walls; the minimum angle to intersect the outer wall with the tower wall, not straight in; never cover
			// a door).
			const auto buried = [&](double x, double z, const double* along)
			{
				for (int k = -2; k <= 2; k++)
				{
					const double side = k * run.halfWidth / 2.0;
					if (!in_house(x + side * along[1], z - side * along[0])) { return false; }
				}
				return true;
			};
			const auto covers_door = [&](const double* to)	// the stretch from the end to `to` (x, z) would stand on a door
			{
				for (const Piece& p : app.pieces)
				{
					if (p.role != "door") { continue; }
					const double c[2] = { (p.mn[0] + p.mx[0]) / 2 - end.pos[0], (p.mn[2] + p.mx[2]) / 2 - end.pos[2] }, v[2] = { to[0] - end.pos[0], to[1] - end.pos[2] };
					const double t = std::clamp((c[0] * v[0] + c[1] * v[1]) / std::max(1e-9, v[0] * v[0] + v[1] * v[1]), 0.0, 1.0);
					if (std::hypot(c[0] - t * v[0], c[1] - t * v[1]) < run.halfWidth + std::max(p.mx[0] - p.mn[0], p.mx[2] - p.mn[2]) / 2) { return true; }	// the wall's width and the door's
				}
				return false;
			};
			double doorAt = -1;	// the smallest turn a door stood in the way of
			const auto feather = [&](double* aim, double& on, double& deg)
			{
				double to[2] = {}, reach = 1e30;	// toward the nearest house's middle: the side to turn to
				for (const Outline& hull : outlines)
				{
					double mid[2] = {};
					for (const auto& q : hull) { mid[0] += q[0] / (double)hull.size(); mid[1] += q[1] / (double)hull.size(); }
					const double away = std::hypot(mid[0] - end.pos[0], mid[1] - end.pos[2]);
					if (away < reach) { reach = away; to[0] = mid[0] - end.pos[0]; to[1] = mid[1] - end.pos[2]; }
				}
				if (reach > 2 * kHouseReach) { return false; }
				const double sign = dir[0] * to[1] - dir[1] * to[0] >= 0 ? 1.0 : -1.0;
				for (deg = 0; deg <= 90; deg += 2)
				{
					const double a = sign * deg * kPi / 180, t[2] = { dir[0] * std::cos(a) - dir[1] * std::sin(a), dir[0] * std::sin(a) + dir[1] * std::cos(a) };
					for (double d = 0; d <= kFeatherRun * 2 * run.halfWidth; d += 2.0)
					{
						if (!buried(end.pos[0] + d * t[0], end.pos[2] + d * t[1], t)) { continue; }
						const double far[2] = { end.pos[0] + (d + kHouseBury) * t[0], end.pos[2] + (d + kHouseBury) * t[1] };
						if (covers_door(far)) { if (doorAt < 0) { doorAt = deg; } break; }
						aim[0] = t[0];
						aim[1] = t[1];
						on = d + kHouseBury;
						return true;
					}
				}
				return false;
			};
			// The game's wall is in the house already, most of its end face (the Watchtower, Sho-Battai): nothing runs on and nothing turns.
			// The wall is bare from where it first touches the house, and the walkable strip stops there (the user). An end with less than
			// half of its face in the house is the wall squeezing by: that one turns, below.
			int inside = 0;
			for (int k = -2; k <= 2; k++)
			{
				const double side = k * run.halfWidth / 2.0;
				if (in_house(end.pos[0] + side * dir[1], end.pos[2] - side * dir[0])) { inside++; }
			}
			if (!meet && inside >= 3)
			{
				double enter = 0;
				for (double d = 0; d < std::min(len - 2.0, kHouseReach); d += 2.0)
				{
					bool in = false;
					for (int k = -2; k <= 2 && !in; k++)
					{
						const double side = k * run.halfWidth / 2.0;
						in = in_house(end.pos[0] - d * dir[0] + side * dir[1], end.pos[2] - d * dir[1] - side * dir[0]);
					}
					if (in) { enter = d + 2.0; }
				}
				if (enter >= kHouseBury)
				{
					PathNode stop;
					stop.kind = "walkend";
					for (int k = 0; k < 3; k++) { stop.pos[k] = end.pos[k] + (before.pos[k] - end.pos[k]) * enter / len; }
					run.nodes.insert(e ? run.nodes.end() - 1 : run.nodes.begin() + 1, stop);
				}
				double more = 0, aim[2] = { dir[0], dir[1] }, deg = 0;
				if (inside < 5 && feather(aim, more, deg))
				{
					PathNode far = end;
					far.pos[0] += more * aim[0];
					far.pos[2] += more * aim[1];
					(e ? run.nodes.back() : run.nodes.front()).kind = enter >= kHouseBury ? "" : "walkend";	// the walkway stopped before, or stops where the game's wall did
					run.nodes.insert(e ? run.nodes.end() : run.nodes.begin(), far);
				}
				printf("run end at %.1f %.1f %.1f: the game's wall stands %.1f u inside a house (%d of 5 points of its end face): it runs on %.1f u, turned %.0f deg, until all of its end face is in the house; the wall is bare from where it enters, and the walkable strip stops there\n", end.pos[0], end.pos[1], end.pos[2], enter, inside, more, deg);
				continue;
			}
			if (face < 0 || face > kHouseReach) { continue; }
			// A low house: the top goes to just under the roof's floor. A tall one: the wall keeps its height. Both go well in (the low one by half the
			// wall's width, the tall one by all of it), so no slit is left where it arrives at an angle or at a rounded rim; what is inside the house is cut away by the baker
			// (the user).
			double on = face + kHouseBury + (meet ? 1 : 2) * run.halfWidth, aim[2] = { dir[0], dir[1] };
			// A house that stands over the wall: the stretch that runs on is no walkway, so it need not go straight on (it may pass the house
			// by its side, a sliver of wall squeezing by). It turns where the walkway stops and heads for the middle of the house's outline,
			// the nearest one (the user).
			const Outline* house = nullptr;
			double reach = 1e30;
			for (const Outline& hull : outlines)
			{
				double mid[2] = {};
				for (const auto& q : hull) { mid[0] += q[0] / (double)hull.size(); mid[1] += q[1] / (double)hull.size(); }
				const double away = std::hypot(mid[0] - end.pos[0], mid[1] - end.pos[2]);
				if (!meet && away < 2 * kHouseReach && away < reach) { reach = away; house = &hull; aim[0] = (mid[0] - end.pos[0]) / std::max(1e-9, away); aim[1] = (mid[1] - end.pos[2]) / std::max(1e-9, away); }
			}
			if (house)
			{
				double hit = reach;
				for (double d = reach; d >= 0; d -= 1.0) { if (within(*house, end.pos[0] + d * aim[0], end.pos[2] + d * aim[1])) { hit = d; } }
				on = std::min(reach, hit + kHouseBury + run.halfWidth);
				face = hit;
			}
			double least[2], run_on = 0, deg = 0;	// rather the smallest turn that takes the whole end face in than straight on (a low house) or for the middle
			if (feather(least, run_on, deg)) { aim[0] = least[0]; aim[1] = least[1]; on = run_on; }
			PathNode stop = end, far = end;
			stop.kind = "walkend";
			far.pos[0] += on * aim[0];
			far.pos[2] += on * aim[1];
			if (meet) { stop.pos[1] = far.pos[1] = under; }	// level from the game's end on; the slope lies before it
			(e ? run.nodes.back() : run.nodes.front()) = stop;
			run.nodes.insert(e ? run.nodes.end() : run.nodes.begin(), far);
			const double turned = std::acos(std::clamp(aim[0] * dir[0] + aim[1] * dir[1], -1.0, 1.0)) * 180 / kPi;
			printf("run end at %.1f %.1f %.1f: a house stands %.1f u ahead, its roof edge at %.1f (%+.1f u): the wall runs on %.1f u into it", end.pos[0], end.pos[1], end.pos[2], face, roof, roof - end.pos[1], on);
			if (!meet) { printf(" (%d of 5 points of its end face are in the house)", inside); }
			if (meet) { printf(" and its top goes under the roof's floor, to %.1f (%+.1f u)", under, under - end.pos[1]); }
			printf(", turned %.0f deg toward the house", turned);
			if (!meet) { printf("; it keeps its height (the house stands over it)"); }
			if (doorAt >= 0) { printf("; A DOOR stands in the way from a turn of %.0f deg on", doorAt); }
			printf("; the walkable strip stops where the game's wall did\n");
		}
	}

	// what the game put on the wall: every turret, and every light mount of every block
	for (size_t i = 0; i < app.pieces.size(); i++)
	{
		const Piece& p = app.pieces[i];
		if (p.role == "turret")
		{
			App::Attachment at;
			at.kind = "turret";
			at.piece = (int)i;
			for (int k = 0; k < 3; k++) { at.was[k] = (float)p.pos[k]; }
			if (!record_attachment(at)) { continue; }
			// The game's saved height of a turret is not on its wall (zone 48,30: from 29 u under the walkway to 13 u over it, on
			// blocks whose own tops agree to 1.5 u), so only its place along and across the wall is taken: it stands on the top.
			printf("turret at %.1f %.1f %.1f: saved %+.1f u against the wall top, set on the top\n", at.was[0], at.was[1], at.was[2], at.up);
			at.up = 0;
			app.attachments.push_back(at);
		}
		for (const char* kind : { "lightmount", "turretnode" })
		{
			const auto& nodes = kind[0] == 'l' ? app.lightMounts : app.turretNodes;
			const auto mounts = nodes.find(p.meshFile);
			for (size_t m = 0; mounts != nodes.end() && m < mounts->second.size(); m++)
			{
				App::Attachment at;
				at.kind = kind;
				place_point(p, mounts->second[m].data(), at.was);
				if (record_attachment(at)) { app.attachments.push_back(at); }
			}
		}
	}
}

// The wall as a spec file: everything the generator is given, and nothing of Kenshi's placement. See README.md "The wall spec".
std::string spec_text()
{
	std::string f;
	put(f, "# walljoin wall spec. Tab-separated; positions zone-local, y up. This is all the generator reads (walljoin --spec FILE).\n");
	put(f, "# style\tname\tmesh\tcollision\ttexture\tscale\twalkway in the mesh: x0 x1 y z0 z1\touter side: +1 = the mesh's +x\n");
	put(f, "# place\tstyle\tkind: lightmount or turretnode\tx y z in the mesh: where the block itself has one (a wall laid in whole stretches puts one per stretch there)\n");
	put(f, "# run\tstyle\touter side of the line: left|right\thalf the walkway's width\twalkable 1|0\n");
	put(f, "# point\tx y z\tkind: end, gate, ramp, turret, walkend (the walkable strip stops here: the wall runs on into a house) or -\tfixed 1|0 (its height is kept)\t[the plan normal nx nz of the plane the run's end is cut along, and how far past it the game's wall went]\n");
	put(f, "# attach\tkind: turret, turretnode (a place where a turret may be built), lightmount\talong the run's points, u\tto the left of them, u\tabove them, u\t[as Kenshi had it: x y z\tpiece of the site]\n");
	put(f, "# A point and an attach belong to the run before them. Ramp points come in pairs (the landing's start, its end).\n");
	for (const App::Style& st : app.styles)
	{
		put(f, "style\t%s\t%s\t%s\t%s\t%g\t%.3f %.3f %.3f %.3f %.3f\t%+d\n", st.name.c_str(), st.meshFile.c_str(), st.colFile.c_str(), st.texFile.c_str(), st.scale, st.walk[0], st.walk[1], st.walk[2], st.walk[3], st.walk[4],
			st.outerSign > 0 ? 1 : -1);
		for (const App::Place& place : st.places) { put(f, "place\t%s\t%s\t%.3f %.3f %.3f\n", st.name.c_str(), place.kind.c_str(), place.at[0], place.at[1], place.at[2]); }
	}
	for (size_t r = 0; r < app.path.runs.size(); r++)
	{
		const WallRun& run = app.path.runs[r];
		put(f, "run\t%s\t%s\t%.3f\t%d\n", app.styles[(size_t)app.runStyle[r]].name.c_str(), app.outerLeft[r] ? "left" : "right", run.halfWidth, run.walkable ? 1 : 0);
		for (const PathNode& n : run.nodes)
		{
			put(f, "point\t%.3f %.3f %.3f\t%s\t%d", n.pos[0], n.pos[1], n.pos[2], n.kind == "joint" || n.kind.empty() ? "-" : n.kind.c_str(), n.fixed ? 1 : 0);
			if (n.butt) { put(f, "\t%.5f %.5f %.3f", n.buttNormal[0], n.buttNormal[1], n.buttPast); }
			put(f, "\n");
		}
		for (const App::Attachment& at : app.attachments)
		{
			if (at.run == (int)r) { put(f, "attach\t%s\t%.3f\t%.3f\t%.3f\t%.3f %.3f %.3f\t%d\n", at.kind.c_str(), at.along, at.side, at.up, at.was[0], at.was[1], at.was[2], at.piece); }
		}
	}
	return f;
}

bool write_spec(const std::string& path, std::string& err)
{
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	std::ofstream out(path, std::ios::binary);
	out << spec_text();
	if (!out) { err = "cannot write " + path; return false; }
	printf("wrote %s (%zu runs, %zu attachments)\n", path.c_str(), app.path.runs.size(), app.attachments.size());
	return true;
}

// ---------------------------------------------------------------------------------------------- the generator: wall spec -> wall
// Nothing below this line up to the GPU section looks at a Kenshi piece: it works from App::path (the runs' control lines),
// App::styles, App::runStyle, App::outerLeft and App::attachments, which read_spec() fills.

bool read_spec(std::istream& in, const std::string& path, std::string& err)
{
	app.path = {};
	app.styles.clear();
	app.runStyle.clear();
	app.outerLeft.clear();
	app.attachments.clear();
	int lineNo = 0;
	for (std::string line; std::getline(in, line);)
	{
		lineNo++;
		if (line.empty() || line[0] == '#') { continue; }
		const std::vector<std::string> f = split_tabs(line);
		const std::string where = path + ":" + std::to_string(lineNo) + ": ";
		if (f[0] == "style" && f.size() >= 8)
		{
			App::Style st;
			st.name = f[1];
			st.meshFile = f[2];
			st.colFile = f[3];
			st.texFile = f[4];
			st.scale = atof(f[5].c_str());
			if (sscanf(f[6].c_str(), "%f %f %f %f %f", &st.walk[0], &st.walk[1], &st.walk[2], &st.walk[3], &st.walk[4]) != 5) { err = where + "style wants the walkway as x0 x1 y z0 z1"; return false; }
			st.outerSign = (float)atof(f[7].c_str());
			app.styles.push_back(st);
		}
		else if (f[0] == "place" && f.size() >= 4)
		{
			const auto style = std::find_if(app.styles.begin(), app.styles.end(), [&](const App::Style& st) { return st.name == f[1]; });
			if (style == app.styles.end()) { err = where + "no style named " + f[1]; return false; }
			App::Place place;
			place.kind = f[2];
			if (sscanf(f[3].c_str(), "%f %f %f", &place.at[0], &place.at[1], &place.at[2]) != 3) { err = where + "place wants x y z"; return false; }
			style->places.push_back(place);
		}
		else if (f[0] == "run" && f.size() >= 5)
		{
			const auto style = std::find_if(app.styles.begin(), app.styles.end(), [&](const App::Style& st) { return st.name == f[1]; });
			if (style == app.styles.end()) { err = where + "no style named " + f[1]; return false; }
			WallRun run;
			run.halfWidth = atof(f[3].c_str());
			run.walkable = f[4] == "1";
			app.path.runs.push_back(run);
			app.runStyle.push_back((int)(style - app.styles.begin()));
			app.outerLeft.push_back(f[2] == "left");
		}
		else if (f[0] == "point" && f.size() >= 4 && !app.path.runs.empty())
		{
			PathNode n;
			if (sscanf(f[1].c_str(), "%lf %lf %lf", &n.pos[0], &n.pos[1], &n.pos[2]) != 3) { err = where + "point wants x y z"; return false; }
			n.kind = f[2] == "-" ? "" : f[2];
			n.fixed = f[3] == "1";
			n.butt = f.size() >= 5 && sscanf(f[4].c_str(), "%lf %lf %lf", &n.buttNormal[0], &n.buttNormal[1], &n.buttPast) >= 2;
			app.path.runs.back().nodes.push_back(n);
		}
		else if (f[0] == "attach" && f.size() >= 5 && !app.path.runs.empty())
		{
			App::Attachment at;
			at.kind = f[1];
			at.run = (int)app.path.runs.size() - 1;
			at.along = atof(f[2].c_str());
			at.side = atof(f[3].c_str());
			at.up = atof(f[4].c_str());
			if (f.size() >= 6) { sscanf(f[5].c_str(), "%f %f %f", &at.was[0], &at.was[1], &at.was[2]); }
			if (f.size() >= 7) { at.piece = atoi(f[6].c_str()); }
			app.attachments.push_back(at);
		}
		else { err = where + "not a style, place, run, point or attach row"; return false; }
	}
	for (const WallRun& run : app.path.runs)
	{
		if (run.nodes.size() < 2) { err = path + ": a run with fewer than 2 points"; return false; }
	}
	return true;
}

// Where an attachment is on the built wall: the point `along` its run's control line is found on the line (the nearest point of the
// stations), and from there it stands `side` to the left and `up` above; it is turned by as much as the line's heading differs from
// the control line's there.
void place_attachment(App::Attachment& at)
{
	const WallRun& run = app.path.runs[(size_t)at.run];
	// the point of the control line, and its heading there
	double base[3] = {}, heading[2] = { 1, 0 }, walked = 0;
	for (size_t i = 0; i + 1 < run.nodes.size(); i++)
	{
		const PathNode& a = run.nodes[i];
		const PathNode& b = run.nodes[i + 1];
		const double len = std::max(1e-9, std::hypot(b.pos[0] - a.pos[0], b.pos[2] - a.pos[2]));
		if (at.along <= walked + len || i + 2 == run.nodes.size())
		{
			const double u = (at.along - walked) / len;
			for (int k = 0; k < 3; k++) { base[k] = a.pos[k] + u * (b.pos[k] - a.pos[k]); }
			heading[0] = (b.pos[0] - a.pos[0]) / len;
			heading[1] = (b.pos[2] - a.pos[2]) / len;
			break;
		}
		walked += len;
	}
	double nearest = 1e30, centre[3] = {}, across[2] = {}, along[2] = { 1, 0 };
	for (size_t i = 0; i + 1 < run.stations.size(); i++)
	{
		const PathNode& a = run.stations[i];
		const PathNode& b = run.stations[i + 1];
		const double dx = b.pos[0] - a.pos[0], dz = b.pos[2] - a.pos[2], len = std::max(1e-9, std::hypot(dx, dz));
		const double u = std::clamp(((base[0] - a.pos[0]) * dx + (base[2] - a.pos[2]) * dz) / (len * len), 0.0, 1.0);
		const double off = std::hypot(base[0] - a.pos[0] - u * dx, base[2] - a.pos[2] - u * dz);
		if (off >= nearest) { continue; }
		nearest = off;
		for (int k = 0; k < 3; k++) { centre[k] = a.pos[k] + u * (b.pos[k] - a.pos[k]); }
		for (int k = 0; k < 2; k++)
		{
			const int c = k * 2;
			const double wa = (a.left[c] - a.right[c]) / (2 * run.halfWidth), wb = (b.left[c] - b.right[c]) / (2 * run.halfWidth);
			across[k] = wa + u * (wb - wa);	// per u toward the line's left, longer inside a mitre
		}
		along[0] = dx / len;
		along[1] = dz / len;
	}
	at.now[0] = (float)(centre[0] + at.side * across[0]);
	at.now[1] = (float)(centre[1] + at.up);
	at.now[2] = (float)(centre[2] + at.side * across[1]);
	at.yaw = (float)std::atan2(heading[0] * along[1] - heading[1] * along[0], heading[0] * along[0] + heading[1] * along[1]);
}

// A run gets a walkway strip unless nobody can stand on it (a fence).
bool run_has_strip(const WallRun& run) { return run.walkable; }

// The stations the walkable strip covers, first and last: all of them, less an end stretch that runs on into a house (the control
// line's point "walkend" is where the game's wall stopped, and the strip with it).
std::array<size_t, 2> strip_span(const WallRun& run)
{
	std::array<size_t, 2> span = { 0, run.stations.empty() ? 0 : run.stations.size() - 1 };
	const auto walkend = [](const PathNode& n) { return n.kind == "walkend"; };
	// (the stop is the point before the end, or the one before that when the bare stretch turns once more on its way into the house)
	const size_t n = run.nodes.size();
	if (n > 2 && (walkend(run.nodes[1]) || (n > 3 && walkend(run.nodes[2])))) { span[0] = (size_t)(std::find_if(run.stations.begin(), run.stations.end(), walkend) - run.stations.begin()); }
	if (n > 2 && (walkend(run.nodes[n - 2]) || (n > 3 && walkend(run.nodes[n - 3])))) { span[1] = run.stations.size() - 1 - (size_t)(std::find_if(run.stations.rbegin(), run.stations.rend(), walkend) - run.stations.rbegin()); }
	if (span[0] >= run.stations.size() || span[1] >= run.stations.size()) { span = { 0, run.stations.empty() ? 0 : run.stations.size() - 1 }; }
	return span;
}

// KENSHI SIDE: what the site file gave.
void print_site_report()
{
	printf("site %s\n", app.site.c_str());
	if (app.hasBreak) { printf("break  %.1f %.1f %.1f  (%s)\n", app.breakPos[0], app.breakPos[1], app.breakPos[2], app.breakSource.c_str()); }
	printf("\nGAME DATA as placed\n");
	for (const Group& g : app.groups)
	{
		const Piece& p = app.pieces[g.first];
		printf("%c  %d x %s  [%s]\n", g.tag, g.count, g.record.c_str(), g.role.c_str());
		printf("     drawn      %s: %zu tris, materials: %s\n", base_name(p.meshFile).c_str(), p.idx.size() / 3, p.materials.c_str());
		printf("     collision  %s: %zu shapes, %d tris\n", p.colFile.empty() ? "(none)" : base_name(p.colFile).c_str(), p.col.size(), p.colTris);
		if (p.hasWalk) { printf("     walkway    model x %.1f .. %.1f (%.1f wide), y %.1f, z %.1f .. %.1f (%.1f long); placed x %.2f\n", p.walk[0], p.walk[1], p.walk[1] - p.walk[0], p.walk[2], p.walk[3], p.walk[4], p.walk[4] - p.walk[3], p.scale); }
	}
	if (app.hasBreak)
	{
		for (const Piece& p : app.pieces) { printf("break is %.1f u from the drawn mesh, %.1f u from the collision of %c at %.2f %.2f %.2f\n", p.breakToMesh, p.breakToCol, app.groups[p.group].tag, p.pos[0], p.pos[1], p.pos[2]); }
	}
}

// The line each run became.
void print_line_report()
{
	printf("\nTHE WALL, generated from %s\n", app.source.c_str());
	for (size_t r = 0; r < app.path.runs.size(); r++)
	{
		const WallRun& run = app.path.runs[r];
		printf("run %zu%s: %zu points -> %zu stations, %.0f u long, %d corners cut; steepest span %.0f %% (%.1f deg); smoothing moved a height by at most %.1f u; outer side = %s; style %s\n", r,
			run_has_strip(run) ? "" : " (not walkable: no walkway)", run.nodes.size(), run.stations.size(), run.length, run.corners, run.maxSlope * 100, std::atan(run.maxSlope) * 180 / kPi, run.maxSmooth,
			app.outerLeft[r] ? "left" : "right", app.styles[(size_t)app.runStyle[r]].name.c_str());
	}
}

// The block's collision as boxes: each shape's extent, in the mesh's own frame.
std::vector<KitBox> block_boxes(const App::Style& p)
{
	std::vector<KitBox> boxes;
	std::vector<ColShape> shapes;
	int planes = 0;
	std::string err;
	if (p.colFile.empty() || !colxml_load(app.root + "/" + p.colFile, shapes, planes, err)) { return boxes; }
	for (const ColShape& shape : shapes)
	{
		if (shape.pos.size() < 3) { continue; }
		KitBox box;
		for (int k = 0; k < 3; k++) { box.mn[k] = 1e30f; box.mx[k] = -1e30f; }
		for (size_t i = 0; i < shape.pos.size(); i++) { box.mn[i % 3] = std::min(box.mn[i % 3], shape.pos[i]); box.mx[i % 3] = std::max(box.mx[i % 3], shape.pos[i]); }
		boxes.push_back(box);
	}
	return boxes;
}

// Where a sculpted side's stretch has a place for a kind of thing (a light mount, a turret node): the style's places of that kind on
// that side (0 = the mesh's -x), those at about the same phase of their stretch as one (their mean phase, x and y). The one the
// block has most often comes first. Empty when the block has none there.
struct StretchPlace { double phase = 0; float x = 0, y = 0; int count = 0; };
std::vector<StretchPlace> style_places(const App::Style& p, const WallKit& kit, int side, const std::string& kind)
{
	std::vector<StretchPlace> out;
	for (const App::Place& place : p.places)
	{
		if (place.kind != kind || (place.at[0] > 0.5f * (p.walk[0] + p.walk[1])) != (side == 1)) { continue; }
		const double phase = side_phase(kit, side, place.at[2]);
		if (phase < 0) { continue; }
		// phases go round: 0.98 and 0.02 are neighbours
		const auto same = std::find_if(out.begin(), out.end(), [&](const StretchPlace& o) { return std::fabs(std::remainder(phase - o.phase, 1.0)) < 0.12; });
		if (same == out.end()) { out.push_back({ phase, place.at[0], place.at[1], 1 }); continue; }
		same->phase += std::remainder(phase - same->phase, 1.0) / (same->count + 1);
		same->phase -= std::floor(same->phase);
		same->x += (place.at[0] - same->x) / (float)(same->count + 1);
		same->y += (place.at[1] - same->y) / (float)(same->count + 1);
		same->count++;
	}
	std::stable_sort(out.begin(), out.end(), [](const StretchPlace& x, const StretchPlace& y) { return x.count > y.count; });
	return out;
}

// The drawn wall, built along each run's line (wallbuild.cpp) from the run's style.
std::array<double, 3> strip_outer(size_t r, const PathNode& n);

void build_wall()
{
	for (size_t r = 0; r < app.path.runs.size(); r++)
	{
		const WallRun& run = app.path.runs[r];
		const App::Style& p = app.styles[(size_t)app.runStyle[r]];	// the art, and the walkway in it
		auto kit = app.kits.find(p.meshFile);
		if (kit == app.kits.end())
		{
			// the mesh in its own frame
			ogre::Mesh mesh;
			std::string err;
			std::vector<float> vtx;
			std::vector<uint32_t> idx;
			if (!ogre::load(app.root + "/" + p.meshFile, mesh, err)) { continue; }
			for (const ogre::Submesh& sm : mesh.submeshes)
			{
				const ogre::Geometry& g = mesh.geometry(sm);
				const uint32_t base = (uint32_t)(vtx.size() / 8);
				for (uint32_t i = 0; i < g.count; i++)
				{
					for (int c = 0; c < 3; c++) { vtx.push_back(g.pos[(size_t)i * 3 + c]); }
					for (int c = 0; c < 3; c++) { vtx.push_back(g.normal.empty() ? (c == 1 ? 1.0f : 0.0f) : g.normal[(size_t)i * 3 + c]); }
					for (int c = 0; c < 2; c++) { vtx.push_back(g.uv.empty() ? 0.0f : g.uv[(size_t)i * 2 + c]); }
				}
				for (const uint32_t i : sm.triangleList()) { idx.push_back(base + i); }
			}
			kit = app.kits.emplace(p.meshFile, make_kit(vtx, idx, p.walk[2], p.walk[0], p.walk[1], block_boxes(p))).first;
			const WallKit& k = kit->second;
			printf("art %s: %d parts\n", base_name(p.meshFile).c_str(), k.parts);
			for (int s = 0; s < 2; s++)
			{
				const char* name = (s == 1) == (p.outerSign > 0) ? "outer" : "inner";
				printf("  %s side: the art sticks up above the walkway as far as %.1f u in from its edge\n", name, k.standIn[s] * p.scale);
				if (k.sculpted[s])
				{
					size_t boxes = k.skin[s].head.boxes.size() + k.skin[s].tail.boxes.size(), floors = k.skin[s].head.patches.size() + k.skin[s].tail.patches.size();
					for (const Tile& tile : k.skin[s].tiles) { boxes += tile.boxes.size(); floors += tile.patches.size(); }
					printf("  %s side: SCULPTED (its collision has %zu boxes of one kind standing on it): laid in whole stretches, %zu kinds of %.1f u between the block's head (%.1f u) and tail (%.1f u); "
						"the face, its half of the deck and all that stands there ride along; %d overhanging groups keep their shape; %zu balcony floors (walkable patches)\n",
						name, boxes, k.skin[s].tiles.size(), k.skin[s].pitch, k.skin[s].head.z1 - k.skin[s].head.z0, k.skin[s].tail.z1 - k.skin[s].tail.z0, k.rigidGroups[s], floors);
					continue;
				}
				printf("  %s face: wallpaper in %zu tiles of %.1f u (one %zu-tri light each)\n", name, k.skin[s].tiles.size(), k.skin[s].pitch, k.skin[s].markerTris);
				if (!k.fence[s].empty()) { printf("  %s side: fence, a post every %.1f u, %zu post-to-post variants\n", name, k.fencePitch[s], k.fence[s].size()); }
				for (const Rail& rail : k.rails[s]) { printf("  %s side: a %zu-tri part %.1f u long, put down by its two ends every %.1f u\n", name, rail.part.idx.size() / 3, rail.part.mx[2] - rail.part.mn[2], rail.every); }
			}
			printf("  deck: the shell's top (%zu tris) and %zu plates, shingled\n", k.deck.tiles.empty() ? (size_t)0 : k.deck.tiles[0].parts.empty() ? (size_t)0 : k.deck.tiles[0].parts[0].idx.size() / 3, k.plates.size());
		}
		BayFrame f;
		f.xMid = 0.5 * (p.walk[0] + p.walk[1]);
		f.yTop = p.walk[2];
		f.halfWidth = run.halfWidth;
		f.scale = p.scale;
		f.xIsLeft = (p.outerSign > 0) == app.outerLeft[r];
		app.stripInset[r] = kit->second.standIn[p.outerSign > 0 ? 1 : 0] * p.scale;
		App::Built& out = app.built[p.texFile];
		// A wall's end at a gate stands in the plane where the gate begins AT THE WALKWAY'S HEIGHT, and Gate4 begins there with a
		// staircase down from its tower: under the stairs, between the wall's end and the tower, nothing (the user: a hole; the stairs
		// don't count as a landing zone, the attachment point is the face UNDER the stairs). Where the gate's own staircase lies over
		// the way on from the wall's end (looked for straight up from the walkway's height, every kGateStep, at the middle and both
		// sides; rising from the wall's end), the wall goes on under it to the gate's body: three lines along the wall's middle, at a quarter, half and three
		// quarters of its height; on each, the first thing at least kGateBody thick (in at one crossing of the gate's mesh, out at
		// the next: a pier under the stairs is thinner), or else the first thing at all; the furthest of the three. 0 = nothing to
		// fill. A gate with nothing hanging over the wall's end is touched where the wall ends, and that is all it needs (the user,
		// level 2: touching the gate's two outer leaves closes the navmesh).
		// where a line from `from` along `dir` crosses the gates' meshes, sorted
		const auto gate_crossings = [&](const double from[3], const double dir[3])
		{
			std::vector<double> crossings;
			for (const Piece& g : app.pieces)
			{
				if (g.role != "gate") { continue; }
				for (size_t t = 0; t + 2 < g.idx.size(); t += 3)
				{
					const float* a = &g.vtx[(size_t)g.idx[t] * 8];
					const float* b = &g.vtx[(size_t)g.idx[t + 1] * 8];
					const float* c = &g.vtx[(size_t)g.idx[t + 2] * 8];
					const double e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
					const double h[3] = { dir[1] * e2[2] - dir[2] * e2[1], dir[2] * e2[0] - dir[0] * e2[2], dir[0] * e2[1] - dir[1] * e2[0] };
					const double det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
					if (std::fabs(det) < 1e-9) { continue; }
					const double s[3] = { from[0] - a[0], from[1] - a[1], from[2] - a[2] };
					const double u = (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]) / det;
					if (u < 0 || u > 1) { continue; }
					const double q[3] = { s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0] };
					const double v = (dir[0] * q[0] + dir[1] * q[1] + dir[2] * q[2]) / det;
					if (v < 0 || u + v > 1) { continue; }
					const double along = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
					if (along > 0) { crossings.push_back(along); }
				}
			}
			std::sort(crossings.begin(), crossings.end());
			return crossings;
		};
		const auto gate_gap = [&](const PathNode& end, const PathNode& before) -> double
		{
			if (!end.butt || end.kind != "gate") { return 0; }
			const double sign = (end.pos[0] - before.pos[0]) * end.buttNormal[0] + (end.pos[2] - before.pos[2]) * end.buttNormal[1] > 0 ? 1.0 : -1.0;
			const double dir[3] = { sign * end.buttNormal[0], 0, sign * end.buttNormal[1] }, height = (f.yTop - kit->second.yFoot) * f.scale;
			double gap = 0;
			for (const double share : { 0.25, 0.5, 0.75 })
			{
				const double from[3] = { end.pos[0], end.pos[1] - share * height, end.pos[2] };
				const std::vector<double> crossings = gate_crossings(from, dir);
				if (crossings.empty() || crossings[0] >= kGateFill) { continue; }
				if (crossings[0] < 2 * kGateStep) { return 0; }	// the gate stands at the wall's end: they touch
				double body = crossings[0];
				for (size_t k = 0; k + 1 < crossings.size() && crossings[k] < kGateFill; k += 2)
				{
					if (crossings[k + 1] - crossings[k] >= kGateBody) { body = crossings[k]; break; }
				}
				gap = std::max(gap, body);
			}
			if (gap < kGateStep) { return 0; }
			// the gate hangs over the whole way there, and what hangs there climbs away from the wall's end: a staircase (a level floor
			// of the gate at the walkway's height, level 3's wings, is none)
			const double up[3] = { 0, 1, 0 }, sides[3] = { 0.0, -0.6, 0.6 };
			double first[3] = { -1, -1, -1 };	// per side: the underside's height at the first place looked at
			bool climbs = false;
			for (double d = 0.5 * kGateStep; d < gap - kGateStep; d += kGateStep)
			{
				bool over = false;
				for (int k = 0; k < 3; k++)
				{
					const double from[3] = { end.pos[0] + d * dir[0] + sides[k] * f.halfWidth * dir[2], end.pos[1] + 1.0, end.pos[2] + d * dir[2] - sides[k] * f.halfWidth * dir[0] };
					const std::vector<double> above = gate_crossings(from, up);
					if (above.empty() || above[0] >= kGateOver + kGateOverRise * d) { continue; }
					over = true;
					if (d < kGateStep) { first[k] = above[0]; }
					else if (first[k] >= 0 && d < 5 * kGateStep && above[0] - first[k] > kGateClimb * (d - 0.5 * kGateStep)) { climbs = true; }
				}
				if (!over) { return 0; }
			}
			if (!climbs) { return 0; }
			return gap;
		};
		// the same end moved on along the gate's normal by d (its two edge points too)
		const auto moved_on = [&](const PathNode& end, const PathNode& before, double d)
		{
			const double sign = (end.pos[0] - before.pos[0]) * end.buttNormal[0] + (end.pos[2] - before.pos[2]) * end.buttNormal[1] > 0 ? 1.0 : -1.0;
			PathNode n = end;
			for (double* at : { n.pos, n.left, n.right })
			{
				at[0] += sign * d * end.buttNormal[0];
				at[2] += sign * d * end.buttNormal[1];
			}
			return n;
		};
		std::vector<std::array<float, 3>> turrets;
		for (const App::Attachment& at : app.attachments)
		{
			if (at.kind == "turretnode" && at.run == (int)r) { turrets.push_back({ at.now[0], at.now[1], at.now[2] }); }
		}
		// A sculpted side's anchors: under every built turret one of the block's turret places (the turret never moves, the stretches
		// do), and at every ramp a balcony (in the game the stairs go up to one).
		// Where the run goes on into a house (the control line's "walkend": strip_span) the wall is bare: the shell alone. The wall with
		// all that stands and hangs on it is built along the stations between.
		const std::array<size_t, 2> span = strip_span(run);
		const std::vector<PathNode> fancy(run.stations.begin() + (long)span[0], run.stations.begin() + (long)span[1] + 1);
		if (span[0] > 0) { build_plain(kit->second, f, std::vector<PathNode>(run.stations.begin(), run.stations.begin() + (long)span[0] + 1), out.vtx, out.idx, true, false); }
		// Super steep (the user, Heft's hill): the strip stays one slope, the drawn top gets a staircase, from the strip's inner edge to its
		// outer one.
		if (run.walkable)
		{
			std::vector<std::array<double, 3>> in, outer;
			for (size_t i = span[0]; i <= span[1]; i++)
			{
				const PathNode& n = run.stations[i];
				const double* inner = app.outerLeft[r] ? n.right : n.left;
				in.push_back({ inner[0], inner[1], inner[2] });
				outer.push_back(strip_outer(r, n));
			}
			const int steps = build_stairs(kit->second, f.scale, in, outer, kStairSlope, kStairRise, kStairPitch, out.vtx, out.idx);
			if (steps > 0) { printf("  run %zu: %d steps drawn on the spans steeper than %.0f %% (the strip stays a slope)\n", r, steps, 100 * kStairSlope); }
		}
		if (span[1] + 1 < run.stations.size()) { build_plain(kit->second, f, std::vector<PathNode>(run.stations.begin() + (long)span[1], run.stations.end()), out.vtx, out.idx, false, true); }
		// Where the decorated wall stops and the bare one begins, the two only touch, and where the bare one turns away it begins on the
		// corner's mitre while the decorated one ends square: a slit, a wedge. A plug closes both: a piece of bare wall from a little
		// inside the decorated wall's end straight on as far as the mitre reaches (the user: gaps at the Bughouse).
		// A plug or a gate fill lies partly inside the decorated wall and the bare stretch, with the same shell: its faces would lie in
		// theirs and flicker (the user saw a square of the outer face flickering at the Watchtower, Sho-Battai). So it is a little
		// smaller than the wall: its faces kPlugSink in from the wall's, its top 2 kPlugSink under it. Inside a wall it is hidden; in the gap
		// it closes, nobody sees the difference.
		const auto sunk = [&](std::vector<PathNode> two)
		{
			for (PathNode& n : two)
			{
				for (double* edge : { n.left, n.right })
				{
					const double away = std::max(1e-9, std::hypot(edge[0] - n.pos[0], edge[2] - n.pos[2]));
					edge[0] -= kPlugSink * (edge[0] - n.pos[0]) / away;
					edge[2] -= kPlugSink * (edge[2] - n.pos[2]) / away;
					edge[1] -= 2 * kPlugSink;
				}
				n.pos[1] -= 2 * kPlugSink;
			}
			return two;
		};
		const auto plug = [&](size_t at, size_t before, size_t after)
		{
			const PathNode& n = run.stations[at];
			const double in[2] = { n.pos[0] - run.stations[before].pos[0], n.pos[2] - run.stations[before].pos[2] }, go[2] = { run.stations[after].pos[0] - n.pos[0], run.stations[after].pos[2] - n.pos[2] };
			const double il = std::hypot(in[0], in[1]), gl = std::hypot(go[0], go[1]);
			if (il < 1e-6 || gl < 1e-6) { return; }
			const double turn = std::acos(std::clamp((in[0] * go[0] + in[1] * go[1]) / (il * gl), -1.0, 1.0));
			const double length = std::min(2.0, std::tan(turn / 2)) * run.halfWidth;
			double across[2] = { -in[1] / il * run.halfWidth, in[0] / il * run.halfWidth };
			if (across[0] * (n.left[0] - n.right[0]) + across[1] * (n.left[2] - n.right[2]) < 0) { across[0] = -across[0]; across[1] = -across[1]; }
			std::vector<PathNode> two(2, n);
			for (int k = 0; k < 2; k++)
			{
				// it begins kPlugBack inside the decorated wall: the two overlap, they do not just touch (the user: a slit down to the foot)
				const double d = k ? length : -std::min(kPlugBack, 0.5 * il);
				two[(size_t)k].pos[0] = n.pos[0] + d * in[0] / il;
				two[(size_t)k].pos[2] = n.pos[2] + d * in[1] / il;
				for (int c = 0; c < 3; c++)
				{
					const double off = c == 1 ? 0.0 : across[c / 2];
					two[(size_t)k].left[c] = two[(size_t)k].pos[c] + off;
					two[(size_t)k].right[c] = two[(size_t)k].pos[c] - off;
				}
			}
			if (at < before) { std::swap(two[0], two[1]); }	// the stations run the way the run does
			build_plain(kit->second, f, sunk(two), out.vtx, out.idx);
		};
		if (span[0] > 0 && span[0] + 1 < run.stations.size()) { plug(span[0], span[0] + 1, span[0] - 1); }
		// the gap at a gate: bare wall from a little inside the wall's end on into the gate's body, its top at the walkway's height
		for (const bool last : { false, true })
		{
			if (run.stations.size() < 2) { continue; }
			const PathNode& end = last ? run.stations.back() : run.stations.front();
			const PathNode& before = last ? run.stations[run.stations.size() - 2] : run.stations[1];
			const double gap = gate_gap(end, before);
			if (gap < 1.0) { continue; }
			std::vector<PathNode> two = { moved_on(end, before, -kPlugBack), moved_on(end, before, gap + kGateFillIn) };
			if (!last) { std::swap(two[0], two[1]); }	// the stations run the way the run does
			build_plain(kit->second, f, sunk(two), out.vtx, out.idx);
			printf("  run %zu: its %s end stands %.1f u before the gate's body: bare wall fills the gap, under the gate's own stairs\n", r, last ? "last" : "first", gap);
		}
		if (span[1] + 1 < run.stations.size() && span[1] > 0) { plug(span[1], span[1] - 1, span[1] + 1); }
		std::vector<SideAnchor> anchors[2];
		const auto edge_point = [&](const PathNode& n, int side) { return (side == 1) == f.xIsLeft ? n.left : n.right; };
		for (int side = 0; side < 2; side++)
		{
			// a run end at a gate: the stretches are laid from it (WALL_GATE_ENDS step 1)
			if (span[0] == 0 && run.stations.front().butt && run.stations.front().kind == "gate") { anchors[side].push_back({ 0, 0, false, 1 }); }
			if (span[1] + 1 == run.stations.size() && run.stations.back().butt && run.stations.back().kind == "gate") { anchors[side].push_back({ 0, 0, false, 2 }); }
			if (patch_phase(kit->second, side) < 0) { continue; }
			for (size_t i = 0, open = fancy.size(); i < fancy.size(); i++)
			{
				if (fancy[i].kind != "ramp") { continue; }
				if (open == fancy.size()) { open = i; continue; }	// ramp points come in pairs: the landing's start, its end
				const double* a = edge_point(fancy[open], side);
				const double* b = edge_point(fancy[i], side);
				const float mid[3] = { (float)(0.5 * (a[0] + b[0])), (float)(0.5 * (a[1] + b[1])), (float)(0.5 * (a[2] + b[2])) };
				anchors[side].push_back({ edge_distance(f, fancy, side, mid), patch_phase(kit->second, side), true });
				open = fancy.size();
			}
		}
		SideExtras extras;
		const BuildCount n = build_along_line(kit->second, f, fancy, (uint32_t)r + 1, turrets, out.vtx, out.idx, anchors, &extras);
		for (const auto& quad : extras.patches) { app.patches.push_back({ (int)r, quad }); }
		if (kit->second.sculpted[0] || kit->second.sculpted[1])
		{
			if (extras.dropped > 0) { printf("run %zu: anchors given up:%s\n", r, extras.why.c_str()); }
			printf("run %zu: %d stretches on its sculpted sides, stretched %.2f .. %.2f between anchors; %d anchors (all at gates and ramps), %d given up; %zu collision boxes ride along; %zu patch quads\n", r, n.skinTiles,
				extras.stretch[0], extras.stretch[1], extras.anchors, extras.dropped, extras.boxes.size(), extras.patches.size());
		}
		app.builtCount.postsMoved += n.postsMoved;
		app.builtCount.skinTiles += n.skinTiles;
		app.builtCount.deckTiles += n.deckTiles;
		app.builtCount.plates += n.plates;
		app.builtCount.posts += n.posts;
		app.builtCount.rails += n.rails;
		app.bayFile = p.meshFile;
		app.bayKit = &kit->second;
		if (app.artFiles.find(base_name(p.meshFile)) == std::string::npos) { app.artFiles += (app.artFiles.empty() ? "" : " and ") + base_name(p.meshFile); }

		// The light mounts of this run slide along their face to the nearest seam of the wallpaper (in the game's block a mount sits about
		// there: on the plain panel halfway between two grille boxes). Every mount keeps a seam of its own: the count stays the game's.
		// On a sculpted side a light mount and a turret node go to the nearest of the places the stretches have for their kind (one per
		// stretch, where the block has its own): a turret node belongs between two bastions, wherever the game's block had put it.
		double nodeFromGate[2][2] = { { -1, -1 }, { -1, -1 } };	// [first, last end][side]: the plane to the nearest turret node place (WALL_GATE_ENDS step 1's measure)
		for (int side = 0; side < 2; side++)
		{
			for (const std::string kind : { "lightmount", "turretnode", "turret" })
			{
				// a placed turret goes to the nearest turret node place of its face (WALL_GATE_ENDS step 2)
				const std::string placeKind = kind == "turret" ? "turretnode" : kind;
				const bool sculpted = kit->second.sculpted[side];
				std::vector<std::array<float, 3>> places;
				std::vector<double> where;	// the places, as distances along that side's edge
				for (const StretchPlace& sp : sculpted ? style_places(p, kit->second, side, placeKind) : std::vector<StretchPlace>())
				{
					for (const auto& place : side_places(kit->second, f, fancy, side, (uint32_t)r + 1, anchors[side], sp.phase, sp.x, sp.y))
					{
						places.push_back(place);
						where.push_back(edge_distance(f, fancy, side, place.data()));
					}
				}
				if (kind == "turretnode" && !where.empty())
				{
					// along the side's edge from each run end: the nearest place
					const double* tip = edge_point(fancy.back(), side);
					const float tipAt[3] = { (float)tip[0], (float)tip[1], (float)tip[2] };
					const double total = edge_distance(f, fancy, side, tipAt);
					for (int e = 0; e < 2; e++)
					{
						for (const double w : where)
						{
							const double d = e ? total - w : w;
							if (nodeFromGate[e][side] < 0 || d < nodeFromGate[e][side]) { nodeFromGate[e][side] = d; }
						}
					}
				}
				if (!sculpted && kind == "lightmount") { where = skin_seams(kit->second, f, fancy, side); }
				std::vector<bool> taken(where.size(), false);
				for (App::Attachment& at : app.attachments)
				{
					if (at.kind != kind || at.run != (int)r) { continue; }
					double off[2];
					for (int k = 0; k < 2; k++) { edge_distance(f, fancy, k, at.now, &off[k]); }
					if ((off[1] < off[0]) != (side == 1)) { continue; }	// on the other face
					const double d = edge_distance(f, fancy, side, at.now);
					int best = -1;
					for (size_t k = 0; k < where.size(); k++)
					{
						if (!taken[k] && (best < 0 || std::fabs(where[k] - d) < std::fabs(where[(size_t)best] - d))) { best = (int)k; }
					}
					if (best < 0) { continue; }
					if (kind == "turret")
					{
						// over one stretch to the nearest node: the seat stays (the pitch is the median gap between the places)
						std::vector<double> gaps;
						std::vector<double> sorted = where;
						std::sort(sorted.begin(), sorted.end());
						for (size_t k = 1; k < sorted.size(); k++) { gaps.push_back(sorted[k] - sorted[k - 1]); }
						std::sort(gaps.begin(), gaps.end());
						const double pitch = gaps.empty() ? 1e30 : gaps[gaps.size() / 2];
						const double moved = std::fabs(where[(size_t)best] - d);
						const double seatFromGame = std::hypot(at.now[0] - at.was[0], at.now[2] - at.was[2]);
						if (moved > pitch) { printf("turret at %.1f %.1f %.1f: nearest node %.1f u along, over one stretch (%.1f u): seat kept\n", at.was[0], at.was[1], at.was[2], moved, pitch); continue; }
						const float seat[3] = { at.now[0], at.now[1], at.now[2] };
						taken[(size_t)best] = true;
						slide_to(f, fancy, side, where[(size_t)best], at.now);	// along the wall only: the seat keeps its place across and its height
						bool onPatch = false;	// stands on one of the walkable patches beside the strip
						for (const auto& pq : app.patches)
						{
							if (pq.run != (int)r) { continue; }
							double cx = 0, cz = 0;
							for (int k = 0; k < 4; k++) { cx += pq.at[(size_t)k * 3] / 4; cz += pq.at[(size_t)k * 3 + 2] / 4; }
							std::array<int, 4> order = { 0, 1, 2, 3 };
							std::sort(order.begin(), order.end(), [&](int a, int b) { return std::atan2(pq.at[(size_t)a * 3 + 2] - cz, pq.at[(size_t)a * 3] - cx) < std::atan2(pq.at[(size_t)b * 3 + 2] - cz, pq.at[(size_t)b * 3] - cx); });
							bool in = true;
							for (int k = 0; k < 4 && in; k++)
							{
								const int a = order[(size_t)k], b = order[(size_t)(k + 1) % 4];
								in = (pq.at[(size_t)b * 3] - pq.at[(size_t)a * 3]) * (at.now[2] - pq.at[(size_t)a * 3 + 2]) - (pq.at[(size_t)b * 3 + 2] - pq.at[(size_t)a * 3 + 2]) * (at.now[0] - pq.at[(size_t)a * 3]) >= -0.01;
							}
							onPatch = onPatch || in;
						}
						printf("turret at %.1f %.1f %.1f: seat %s a walkable patch beside the strip\n", at.was[0], at.was[1], at.was[2], onPatch ? "stands on" : "is not on");
						printf("turret at %.1f %.1f %.1f: seat %.1f u from the game's spot, seat plus node %.1f u, node move %.1f u\n", at.was[0], at.was[1], at.was[2], seatFromGame, std::hypot(at.now[0] - at.was[0], at.now[2] - at.was[2]), std::hypot(at.now[0] - seat[0], at.now[2] - seat[2]));
						continue;
					}
					taken[(size_t)best] = true;
					if (kind == "lightmount")
					{
						app.mountSlide = std::max(app.mountSlide, std::fabs(where[(size_t)best] - d));
						app.mountSlideSum += std::fabs(where[(size_t)best] - d);
					}
					if (sculpted) { std::copy(places[(size_t)best].begin(), places[(size_t)best].end(), at.now); }
					else { slide_to(f, fancy, side, where[(size_t)best], at.now); }
				}
			}
		}

		for (int e = 0; e < 2; e++)
		{
			const PathNode& end = e ? run.stations.back() : run.stations.front();
			if (end.butt && end.kind == "gate") { printf("  run %zu: gate end %s (mesh %s) at %.1f %.1f: nearest turret node place along the edge from the end %.1f u (side 0), %.1f u (side 1)\n", r, e ? "last" : "first", (e == 0) == f.xIsLeft ? "head" : "tail", end.pos[0], end.pos[2], nodeFromGate[e][0], nodeFromGate[e][1]); }
		}

		// Collision, walljoin's own (the user, 2026-12-08: skip the game's shipped collision): the wall as drawn, simplified. One solid
		// from face to face (as wide as the shell's top), its top at the walkway, straight down to the art's foot, so nothing hangs over
		// the ground beside the wall; and on it, flush with the outer face, a knee-high parapet. Swept along the stations, one box per
		// pair. Not for walking on (the walkway strip is that): for stopping arrows and bodies.
		const WallKit& k = kit->second;
		const int outer = p.outerSign > 0 ? 1 : 0;
		const float inward = outer == 1 ? -kKneeWide : kKneeWide;
		const KitBox sections[2] = {
			{ { k.xFace[0], k.yFoot, 0 }, { k.xFace[1], p.walk[2], 0 } },
			{ { std::min(k.xFace[outer], k.xFace[outer] + inward), p.walk[2], 0 }, { std::max(k.xFace[outer], k.xFace[outer] + inward), p.walk[2] + kKneeHigh, 0 } } };
		for (const KitBox& box : sections)
		{
			const float* mn = box.mn;
			const float* mx = box.mx;
			const auto corners = [&](const PathNode& n, float* out)
			{
				int k = 0;
				for (const auto& [x, y] : { std::pair{ mn[0], mn[1] }, std::pair{ mx[0], mn[1] }, std::pair{ mx[0], mx[1] }, std::pair{ mn[0], mx[1] } })
				{
					const double side = (x - f.xMid) * f.scale * (f.xIsLeft ? 1.0 : -1.0) / (2 * f.halfWidth);
					out[k++] = (float)(n.pos[0] + side * (n.left[0] - n.right[0]));
					out[k++] = (float)(n.pos[1] + (y - f.yTop) * f.scale);
					out[k++] = (float)(n.pos[2] + side * (n.left[2] - n.right[2]));
				}
			};
			for (size_t i = 0; i + 1 < run.stations.size(); i++)
			{
				std::array<float, 24> prism;
				corners(run.stations[i], prism.data());
				corners(run.stations[i + 1], prism.data() + 12);
				app.prisms.push_back(prism);
			}
			// At a gate the wall ends exactly in the gate's end plane, and the gate's own collision begins a little further on: the ground
			// between stayed open (ksim-helper's bake, 2026-12-08: a slot 1 to 2 u wide round the gate). So there the collision goes on
			// kGateOverlap past the plane, into the gate. (The art and the walkway end in the plane.)
			for (const bool last : { false, true })
			{
				const PathNode& end = last ? run.stations.back() : run.stations.front();
				if (!end.butt || run.stations.size() < 2) { continue; }
				const PathNode& before = last ? run.stations[run.stations.size() - 2] : run.stations[1];
				const double sign = (end.pos[0] - before.pos[0]) * end.buttNormal[0] + (end.pos[2] - before.pos[2]) * end.buttNormal[1] > 0 ? 1.0 : -1.0;
				// (and where the gate's body is further on than that, as far as the bare wall filling the gap goes)
				PathNode past = end;
				// And as far as the game's own wall went into the gate: at Squin's east gate it stands 30 u in, across the gate's platform,
				// and the platform was a way round the gate's door without it (kenshi-ffmi.103).
				const double on = std::max({ kGateOverlap, end.buttPast + kGateOverlap, gate_gap(end, before) + kGateFillIn });
				for (double* at : { past.pos, past.left, past.right })
				{
					at[0] += sign * on * end.buttNormal[0];
					at[2] += sign * on * end.buttNormal[1];
				}
				std::array<float, 24> prism;
				corners(end, prism.data());
				corners(past, prism.data() + 12);
				app.prisms.push_back(prism);
				app.prismsPastGate++;
			}
		}
		app.prisms.insert(app.prisms.end(), extras.boxes.begin(), extras.boxes.end());
		app.prismsRiding += (int)extras.boxes.size();
	}
	if (!app.prisms.empty() && !app.outDir.empty())
	{
		app.prismFile = (std::filesystem::path(app.outDir) / ("collision_" + app.name + ".tsv")).string();
		if (FILE* f = fopen(app.prismFile.c_str(), "w"))
		{
			fprintf(f, "# walljoin: collision of the built wall of %s, zone-local. One box per row: 8 corners x y z,\n", app.name.c_str());
			fprintf(f, "# 4 at one station (low inner, low outer, high outer, high inner in the block's own x order) then the same 4 at the next.\n# box\tcorners\n");
			for (const auto& prism : app.prisms)
			{
				fprintf(f, "box");
				for (int c = 0; c < 8; c++) { fprintf(f, "\t%.3f %.3f %.3f", prism[(size_t)c * 3], prism[(size_t)c * 3 + 1], prism[(size_t)c * 3 + 2]); }
				fprintf(f, "\n");
			}
			fclose(f);
			printf("wrote %s (%zu boxes: the wall from face to face under the walkway down to its foot, and a parapet %.0f u high on the outer face; %d of them carry it %.0f u past a gate's end plane)\n", app.prismFile.c_str(), app.prisms.size(), kKneeHigh, app.prismsPastGate, kGateOverlap);
			if (app.prismsRiding) { printf("   %d of the boxes are bastions, pillars and balcony floors, each where its stretch of a sculpted side put it (these are still the game's own boxes)\n", app.prismsRiding); }
		}
	}
	// the drawn half of the result, as a Wavefront .obj (one object per texture file)
	if (app.built.empty() || app.outDir.empty()) { return; }
	app.wallFile = (std::filesystem::path(app.outDir) / ("wall_" + app.name + ".obj")).string();
	FILE* f = fopen(app.wallFile.c_str(), "w");
	if (!f) { fprintf(stderr, "walljoin: cannot write %s\n", app.wallFile.c_str()); app.wallFile.clear(); return; }
	fprintf(f, "# walljoin built wall of %s, zone-local coordinates\n", app.name.c_str());
	size_t base = 1;
	for (const auto& [tex, b] : app.built)
	{
		fprintf(f, "o wall\n# texture %s\n", tex.c_str());
		for (size_t v = 0; v + 7 < b.vtx.size(); v += 8) { fprintf(f, "v %.3f %.3f %.3f\nvn %.3f %.3f %.3f\nvt %.5f %.5f\n", b.vtx[v], b.vtx[v + 1], b.vtx[v + 2], b.vtx[v + 3], b.vtx[v + 4], b.vtx[v + 5], b.vtx[v + 6], 1.0f - b.vtx[v + 7]); }
		for (size_t t = 0; t + 2 < b.idx.size(); t += 3)
		{
			const size_t i0 = base + b.idx[t], i1 = base + b.idx[t + 1], i2 = base + b.idx[t + 2];
			fprintf(f, "f %zu/%zu/%zu %zu/%zu/%zu %zu/%zu/%zu\n", i0, i0, i0, i1, i1, i1, i2, i2, i2);
		}
		base += b.vtx.size() / 8;
		app.builtTris += (int)(b.idx.size() / 3);
	}
	fclose(f);
	printf("wrote %s (%d wallpaper tiles, %d plates, %d posts, %d rails, %d tris)\n", app.wallFile.c_str(), app.builtCount.skinTiles, app.builtCount.plates, app.builtCount.posts, app.builtCount.rails, app.builtTris);
}

// The turrets and light mounts at their places on the built wall, as a file.
void write_mounts()
{
	if (app.attachments.empty()) { return; }
	app.mountFile = (std::filesystem::path(app.outDir) / ("mounts_" + app.name + ".tsv")).string();
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(app.mountFile).parent_path(), ec);
	FILE* out = fopen(app.mountFile.c_str(), "w");
	if (!out) { return; }
	fprintf(out, "# walljoin: the attachments of the wall %s (turrets, turret nodes = where one may be built, light mount nodes), at their places on the built wall. Zone-local.\n", app.name.c_str());
	fprintf(out, "# kind\tx y z (on the built wall)\tturn about y, degrees\trun\talong the run's points\tx y z (as the spec had it from Kenshi, else 0 0 0)\tmoved\tdx dy dz (add to the Kenshi place to get the place on the built wall)\n");
	fprintf(out, "# A turret the game placed is found by its Kenshi x y z (the export has no instance id); move it by dx dy dz and turn it by the angle.\n");
	double most = 0;
	for (const App::Attachment& at : app.attachments)
	{
		const bool had = at.was[0] != 0 || at.was[1] != 0 || at.was[2] != 0;
		const double moved = had ? std::sqrt(std::pow(at.now[0] - at.was[0], 2) + std::pow(at.now[1] - at.was[1], 2) + std::pow(at.now[2] - at.was[2], 2)) : 0.0;
		most = std::max(most, moved);
		fprintf(out, "%s\t%.3f %.3f %.3f\t%.2f\t%d\t%.2f\t%.3f %.3f %.3f\t%.2f\t%.3f %.3f %.3f\n", at.kind.c_str(), at.now[0], at.now[1], at.now[2], at.yaw * 180 / kPi, at.run, at.along, at.was[0], at.was[1], at.was[2], moved,
			had ? at.now[0] - at.was[0] : 0.0f, had ? at.now[1] - at.was[1] : 0.0f, had ? at.now[2] - at.was[2] : 0.0f);
	}
	fclose(out);
	printf("wrote %s (%zu: %d light mounts, %d turret nodes, %zu turrets; moved by at most %.1f u)\n", app.mountFile.c_str(), app.attachments.size(), app.mountsPlaced, app.turretNodesPlaced, app.attachments.size() - (size_t)app.mountsPlaced - (size_t)app.turretNodesPlaced, most);
	for (const App::Attachment& at : app.attachments)
	{
		if (at.kind != "turret") { continue; }
		double nearest = 1e30;
		for (const App::Attachment& node : app.attachments)
		{
			if (node.kind == "turretnode") { nearest = std::min(nearest, (double)std::hypot(node.now[0] - at.now[0], node.now[2] - at.now[2])); }
		}
		if (nearest < 1e29) { printf("turret at %.1f %.1f %.1f: %.1f u from the nearest turret node\n", at.now[0], at.now[1], at.now[2], nearest); }
	}
	printf("light mounts slid along the wall to a wallpaper seam: %.1f u on average, %.1f u at most; fence posts moved off a turret or turret node: %d\n", app.mountsPlaced ? app.mountSlideSum / app.mountsPlaced : 0.0, app.mountSlide, app.builtCount.postsMoved);
}

// The walkable strip's outer edge at a station: the walkway's outer edge, moved in by what the art stands on there.
std::array<double, 3> strip_outer(size_t r, const PathNode& n)
{
	const double* inner = app.outerLeft[r] ? n.right : n.left;
	const double* outer = app.outerLeft[r] ? n.left : n.right;
	const auto inset = app.stripInset.find(r);
	const double share = inset == app.stripInset.end() ? 0.0 : std::min(0.4, inset->second / std::max(1e-9, 2 * app.path.runs[r].halfWidth));
	return { outer[0] + share * (inner[0] - outer[0]), outer[1] + share * (inner[1] - outer[1]), outer[2] + share * (inner[2] - outer[2]) };
}

// The walkway strip as a text file: the navmesh half of the result.
void write_output()
{
	const std::filesystem::path dir = std::filesystem::path(app.outDir);
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	app.outFile = (dir / ("walkway_" + app.name + ".tsv")).string();
	FILE* f = fopen(app.outFile.c_str(), "w");
	if (!f) { fprintf(stderr, "walljoin: cannot write %s\n", app.outFile.c_str()); app.outFile.clear(); return; }
	fprintf(f, "# walljoin: the wall of %s as one line per run, zone-local coordinates. The walkway is the area between the inner and the outer line:\n", app.name.c_str());
	fprintf(f, "# one quad per pair of stations (inner0, outer0, outer1, inner1). kind: end, ramp, turret (fixed heights), corner (an angled join), joint, or empty.\n");
	fprintf(f, "# The outer line is where people can still stand: the wall's outer edge less the thickness of the parapet standing on it.\n");
	fprintf(f, "# station\trun\tindex\tkind\tfixed\tcentre x y z\tinner x y z\touter x y z\n");
	for (size_t r = 0; r < app.path.runs.size(); r++)
	{
		const WallRun& run = app.path.runs[r];
		if (!run_has_strip(run)) { continue; }
		const std::array<size_t, 2> span = strip_span(run);	// the wall may go on into a house at an end: the strip does not
		for (size_t i = span[0]; i <= span[1]; i++)
		{
			const PathNode& n = run.stations[i];
			const double* inner = app.outerLeft[r] ? n.right : n.left;
			const std::array<double, 3> outer = strip_outer(r, n);
			fprintf(f, "station\t%zu\t%zu\t%s\t%d\t%.3f %.3f %.3f\t%.3f %.3f %.3f\t%.3f %.3f %.3f\n", r, i - span[0], n.kind == "walkend" ? "end" : n.kind.c_str(), n.fixed ? 1 : 0, n.pos[0], n.pos[1], n.pos[2], inner[0], inner[1], inner[2], outer[0], outer[1], outer[2]);
		}
		app.stripQuads += (int)(span[1] - span[0]);
	}
	if (!app.patches.empty())
	{
		fprintf(f, "# patch: a balcony floor beside the walkway, walkable, one quad per row. Its first two points lie ON the inner line of its run (the strip's edge:\n");
		fprintf(f, "# join them there), the other two are the balcony's far edge. Order: near a, near b, far b, far a.\n# patch\trun\tx y z\tx y z\tx y z\tx y z\n");
		for (const App::PatchQuad& q : app.patches)
		{
			fprintf(f, "patch\t%d", q.run);
			for (int c = 0; c < 4; c++) { fprintf(f, "\t%.3f %.3f %.3f", q.at[(size_t)c * 3], q.at[(size_t)c * 3 + 1], q.at[(size_t)c * 3 + 2]); }
			fprintf(f, "\n");
		}
	}
	fclose(f);
	if (app.patches.empty()) { printf("wrote %s (%d quads)\n", app.outFile.c_str(), app.stripQuads); }
	else { printf("wrote %s (%d quads, and %zu quads of balcony floor beside them)\n", app.outFile.c_str(), app.stripQuads, app.patches.size()); }
}

// ---------------------------------------------------------------------------------------------- GPU


}	// namespace

namespace
{

// site (or spec) -> the built wall in `app`. The spec always goes through its text form, as between the lab tool's two halves.
bool run(std::istream* site, std::istream* spec, std::string& err)
{
	const bool fromSpec = spec != nullptr;
	if (!fromSpec && !load_site(*site, app.site, err)) { return false; }
	if (!fromSpec && app.pieces.empty()) { err = app.site + " lists no piece"; return false; }
	for (Piece& p : app.pieces)
	{
		if (!load_piece(p, err)) { return false; }
	}
	std::string derived;
	if (!fromSpec)
	{
		print_site_report();
		derive_path();
		if (app.path.runs.empty()) { return true; }
		derived = spec_text();
		if (!app.outDir.empty())
		{
			app.spec = (std::filesystem::path(app.outDir) / ("spec_" + app.name + ".tsv")).string();
			if (!write_spec(app.spec, err)) { return false; }
		}
		else { app.spec = "spec of " + app.name; }
		app.source = base_name(app.site) + " (" + std::to_string(app.segs.size()) + " Kenshi wall pieces) through " + base_name(app.spec);
	}
	std::istringstream derivedIn(derived);
	if (!read_spec(fromSpec ? *spec : derivedIn, app.spec, err)) { return false; }
	for (WallRun& run : app.path.runs) { make_line(run); }
	for (App::Attachment& at : app.attachments)
	{
		place_attachment(at);
		app.mountsPlaced += at.kind == "lightmount";
		app.turretNodesPlaced += at.kind == "turretnode";
		if (at.piece >= 0 && at.piece < (int)app.pieces.size() && app.pieces[(size_t)at.piece].role == "turret") { app.pieces[(size_t)at.piece].attachment = (int)(&at - app.attachments.data()); }
	}
	build_wall();
	return true;
}

}	// namespace

// The lab tool's start-up sequence without its window: site -> spec file -> the wall's files, all into outDir.
bool generateFiles(const std::string& site, const std::string& spec, const std::string& root, const std::string& outDir, std::string& err)
{
	app = App{};
	reportSink = nullptr;
	app.site = site;
	app.spec = spec;
	app.root = root;
	app.outDir = outDir;
	app.reportOnly = true;
	const bool fromSpec = !app.spec.empty();
	app.name = std::filesystem::path(fromSpec ? app.spec : app.site).stem().string();
	std::ifstream in(fromSpec ? app.spec : app.site);
	if (!in) { err = "cannot open " + (fromSpec ? app.spec : app.site); return false; }
	if (!run(fromSpec ? nullptr : &in, fromSpec ? &in : nullptr, err)) { return false; }
	if (!app.spec.empty())
	{
		write_output();
		write_mounts();
		print_line_report();
	}
	return true;
}

bool generate(const std::string& siteText, const std::string& name, const std::string& root, bool wantArt, Wall& out, std::string& err)
{
	app = App{};
	out = Wall{};
	reportSink = &out.report;
	app.site = name;
	app.name = name;
	app.root = root;
	app.reportOnly = true;
	std::istringstream in(siteText);
	const bool ok = run(&in, nullptr, err);
	if (ok)
	{
		for (const Piece& p : app.pieces)
		{
			if (p.role == "wall" || p.role == "connector" || p.role == "wedge") { out.replaced.push_back({ p.record.substr(0, p.record.find(' ')), { p.pos[0], p.pos[1], p.pos[2] } }); }
		}
		for (size_t r = 0; r < app.path.runs.size(); r++)
		{
			const WallRun& run = app.path.runs[r];
			if (!run_has_strip(run)) { continue; }
			const std::array<size_t, 2> span = strip_span(run);	// the wall may go on into a house at an end: the strip does not
			for (size_t i = span[0]; i <= span[1]; i++)
			{
				const PathNode& n = run.stations[i];
				const double* inner = app.outerLeft[r] ? n.right : n.left;
				out.stations.push_back({ (int)r, { inner[0], inner[1], inner[2] }, strip_outer(r, n) });
			}
		}
		for (const App::PatchQuad& q : app.patches)
		{
			Wall::Patch patch;
			patch.run = q.run;
			for (size_t c = 0; c < 4; c++) { patch.at[c] = { q.at[c * 3], q.at[c * 3 + 1], q.at[c * 3 + 2] }; }
			out.patches.push_back(patch);
		}
		for (const auto& prism : app.prisms)
		{
			std::array<std::array<double, 3>, 8> box;
			for (size_t c = 0; c < 8; c++) { box[c] = { prism[c * 3], prism[c * 3 + 1], prism[c * 3 + 2] }; }
			out.boxes.push_back(box);
		}
		for (const App::Attachment& at : app.attachments)
		{
			out.mounts.push_back({ at.kind, { at.now[0], at.now[1], at.now[2] }, at.yaw, at.run, at.was[0] != 0 || at.was[1] != 0 || at.was[2] != 0, { at.was[0], at.was[1], at.was[2] } });
		}
		for (auto& [texture, built] : app.built)
		{
			if (wantArt) { out.art.push_back({ texture, std::move(built.vtx), std::move(built.idx) }); }
		}
	}
	reportSink = nullptr;
	app = App{};
	return ok;
}

}	// namespace kwall
