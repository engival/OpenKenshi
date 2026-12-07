#include "host/buildmode.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>

#include "host/buildlimits.hpp"
#include "host/pick.hpp"
#include "ui/keys.hpp"
#include "ui/ui.hpp"

namespace host::buildmode
{
namespace
{
constexpr double kPi = 3.14159265358979323846;
// The original's rates (kinspect build_mode_static.md; the dispatch of kenshi-oatsn): rotation 80 deg/s, height 60 u/s (6 with Shift), slope factor 1/s.
constexpr double kRotateRate = 80.0 * kPi / 180.0, kHeightRate = 60, kHeightSlow = 6, kSlopeRate = 1;
// build_check at most this often while the ghost moves (the dispatch)
constexpr double kCheckEvery = 0.1;
// The ghost / turret spacing test of the Snapping class (the default; build20_static.md Q4 message 9): ghost centres closer than this are refused.
constexpr double kGhostSpacing = 20.0;
// The altitude offset's own bound where no footprint window limits it (the footprints' meshes not loaded, or a record without any): a runaway guard only
constexpr double kHeightGuard = 300;
// UNSURE: half the use-node box's height for the 40 u node test (the exe takes the node footprint's AABB x scale; the node mesh's size is not read here)
constexpr double kNodeHalfY = 0;
constexpr uint64_t kGhostIdBase = 1ull << 62;	// Prop ids of the ghosts: far above any wire id

enum State { kGreen = 0, kBlue = 1, kRed = 2 };

struct Ghost
{
	std::string sid;
	double pos[3] = {};
	float quat[4] = { 1, 0, 0, 0 };	// w x y z
	int floor = 0;
	double yaw = 0;
	State state = kGreen;
};

bool on = false;		// the window was shown last frame
bool paused = false;		// we paused the sim at open (and so unpause at close)
bool placingOn = false;
bool wantStart = false;
std::string shownSid;		// the building the window shows now
std::string forcedSid;		// dev: `build force SID` ghosts a record the window does not list (locked); Confirm would still be refused by the sim
std::string cursorSid;		// the record the cursor ghost is of
double yaw = 0, heightOffset = 0, slope = 1;	// the last yaw is kept for the next ghost (the dispatch); slope resets to 1 at open
bool cursorValid = false;	// the ray found a place for the cursor ghost
Ghost cursor;
std::vector<Ghost> placed;
uint32_t ghostSerial = 1;
bool lmbDown = false, rmbDown = false;

// the validity of the cursor ghost
struct Check
{
	uint32_t seq = 0;		// the newest build_check sent
	double sentAt = -1;
	uint64_t sentSig = 0;		// the pose it asked about
	bool answered = false;
	uint64_t answeredSig = 0;
	bool valid = false;
	std::string reason;		// the sim's word
} check;
std::string refusal;		// the cursor ghost's current refusal reason (local or the sim's); empty valid
State shownState = kGreen;
bool angleRed = false;

// lo / hi: the box over the footprint parts (else the whole shell) in the record's frame; parts: the footprints (BUILDING_PART `affects footprint`), nodes: its use nodes
struct Footprint { double lo[3] = {}, hi[3] = {}; bool ok = false; std::vector<buildlimits::Part> parts; std::vector<std::array<double, 3>> nodes; };
std::map<std::string, Footprint> footprints;

// The BUILDING's placement fields from the merged data (a mod changes the data, never a code path)
buildlimits::Rec recOf(const std::string& sid)
{
	buildlimits::Rec r;
	const auto b = app.buildRecs.find(sid);
	if (b == app.buildRecs.end()) { return r; }	// the schema defaults
	r.maxSlopeDeg = b->second.maxSlope; r.matchSlope = b->second.matchSlope || b->second.insideClass; r.tol = b->second.tolerance; r.scale = b->second.scale;
	return r;
}

const Footprint& footprint(const std::string& sid)
{
	Footprint& f = footprints[sid];
	if (f.ok) { return f; }
	std::vector<WorldBuildings::ShellPart> sp;
	if (!app.buildings.shellFootprint(sid, f.lo, f.hi) || !app.buildings.shellFootprintParts(sid, sp)) { return f; }
	f.parts.clear();
	for (const auto& p : sp)
	{
		buildlimits::Part q;
		for (int a = 0; a < 3; a++) { q.lo[a] = p.lo[a]; q.hi[a] = p.hi[a]; }
		q.above = p.above; q.fv = p.fv; q.groundType = p.groundType; q.mesh = p.mesh;
		f.parts.push_back(q);
	}
	if (!f.parts.empty())	// the tilt's four corners and the characters' footprint: the footprint parts' box
	{
		for (int a = 0; a < 3; a++) { f.lo[a] = 1e30; f.hi[a] = -1e30; }
		for (const auto& p : f.parts) { for (int a = 0; a < 3; a++) { f.lo[a] = std::min(f.lo[a], p.lo[a]); f.hi[a] = std::max(f.hi[a], p.hi[a]); } }
	}
	f.nodes = app.buildings.shellNodes(sid);
	f.ok = true;
	return f;
}

// q = about +y by `a`
void yawQuat(double a, double q[4]) { q[0] = std::cos(a / 2); q[1] = 0; q[2] = std::sin(a / 2); q[3] = 0; }
void mul(const double a[4], const double b[4], double r[4])
{
	r[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
	r[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
	r[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
	r[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
}

uint64_t poseSig(const Ghost& g)
{
	uint64_t h = 1469598103934665603ull;
	const auto mix = [&](const void* p, size_t n) { const unsigned char* c = (const unsigned char*)p; for (size_t i = 0; i < n; i++) { h = (h ^ c[i]) * 1099511628211ull; } };
	for (int i = 0; i < 3; i++) { const float f = (float)g.pos[i]; mix(&f, 4); }
	mix(g.quat, 16);
	mix(&g.floor, 4);
	mix(g.sid.data(), g.sid.size());
	return h;
}

// The original's refusal texts (kinspect build20_static.md Q4, numbered as its table), by the sim's wire reason. The sim has its own words for what the
// original's table has no row for: those are OURS.
const char* reasonText(const std::string& r)
{
	if (r == "too_close_town") { return "Can't build too close to another town."; }	// #1
	if (r == "not_your_building") { return "Can't place in a building you don't own."; }	// #2
	if (r == "no_resource") { return "No resources at this location, mining would be pointless."; }	// #3
	if (r == "wont_grow") { return "This crop will not grow in this environment."; }	// #4
	if (r == "must_be_inside") { return "Must be placed inside a building."; }	// #5
	if (r == "must_be_outside") { return "Must be placed outside or on a roof."; }	// #6
	if (r == "incomplete_building") { return "Cannot build inside incomplete buildings."; }	// #7
	if (r == "needs_node") { return "Can only be placed on certain locations (marked by blue nodes)."; }	// #8
	if (r == "too_close_building" || r == "overlap") { return "Too close to another building."; }	// #9
	if (r == "no_usage_nodes") { return "No valid usage nodes."; }	// #10
	if (r == "characters_in_way") { return "There are characters in the way."; }	// #11
	if (r == "blocks_nodes") { return "The building blocks another building use nodes."; }	// #12
	if (r == "invalid_ground") { return "The building has one or more parts on invalid ground."; }	// #13
	if (r == "bad_floor") { return "Invalid placing floor number. Change to the correct floor to place it in that position."; }	// #14
	if (r == "not_level") { return "Ground needs to be more level."; }	// #15
	if (r == "unsupported_site" || r == "unsupported") { return "This building cannot be placed yet."; }	// OURS: the sim does not place this record yet
	if (r == "locked") { return "This building is not unlocked yet."; }	// OURS
	if (r == "no_faction") { return "You have no faction to build for."; }	// OURS
	if (r == "bad_value") { return "That placement is out of range."; }	// OURS
	return "That cannot be built here.";	// OURS
}

// The ghost constructor (rwh416_build_location_rule_static.md section 1): a piece the location rule is active for (`is interior furniture` / `is node`) starts with
// the altitude offset zeroed (and `match slope` forced, recOf); the keys can still move it afterwards
void newGhost(const std::string& sid)
{
	cursorSid = sid;
	check = {};
	const auto b = app.buildRecs.find(sid);
	if (b != app.buildRecs.end() && b->second.insideClass) { heightOffset = 0; }
}

bool softReason(const std::string& r) { return r == "too_close_town" || r == "not_your_building" || r == "must_be_inside" || r == "must_be_outside" || r == "incomplete_building"; }	// build20 Q6: rows 5 / 7 blue (6 as the same branch), 14 red

void bump() { ghostSerial++; }

double terrainY(double x, double z) { return app.hm ? app.hm->height(x, z) : 0.0; }

// The cursor ghost's numbers of the last pose (build_place_tests_static.md; one function per test in buildlimits.cpp): printed by `build dump` so the sim's checker can be compared
struct Limits
{
	buildlimits::Window w;
	buildlimits::Plane plane;
	buildlimits::Tilt tilt;
	buildlimits::Rec rec;
	double normalY = 1, A = 0;
	bool havePlane = false, hasParts = false, hostless = false, s1Red = false, windowRed = false, groundOk = true, nodesOk = true;
	int nodesPass = 0;
	size_t nodeCount = 0, partCount = 0;
	std::string chars;
} lim;

buildlimits::Pose limitPose(const double hit[3], const double q[4])
{
	buildlimits::Pose p;
	for (int i = 0; i < 3; i++) { p.pos[i] = hit[i]; }
	for (int i = 0; i < 4; i++) { p.q[i] = q[i]; }
	return p;
}

// The cursor ghost on the ray's hit: yaw about +y, the tilt Slerp(upright, the plane of the footprint's four ground corners, factor) clamped by the record's max
// slope (`match slope`: aligned fully, red above it), the altitude offset pulled into the footprint window [L, U] (an empty one: the middle value, red), S1.
void poseCursor(const double hit[3], bool onBuilding)
{
	cursor.sid = cursorSid;
	cursor.yaw = yaw;
	cursor.pos[0] = hit[0];
	cursor.pos[2] = hit[2];
	cursor.floor = std::clamp(app.buildings.level(), 0, 3);
	double q[4];
	yawQuat(yaw, q);
	angleRed = false;
	lim = {};
	lim.hostless = !onBuilding;
	const buildlimits::Ground ground = [](double x, double z) { return terrainY(x, z); };
	const Footprint& f = footprint(cursorSid);
	lim.rec = recOf(cursorSid);
	if (f.ok && !onBuilding)
	{
		if (buildlimits::plane(ground, hit, yaw, f.lo, f.hi, lim.plane))
		{
			lim.havePlane = true;
			lim.tilt = buildlimits::tilt(lim.plane, lim.rec, slope);
			double qt[4] = { lim.tilt.q[0], lim.tilt.q[1], lim.tilt.q[2], lim.tilt.q[3] }, qy[4] = { q[0], q[1], q[2], q[3] };
			mul(qt, qy, q);
		}
		lim.normalY = buildlimits::terrainNormalY(ground, hit[0], hit[2]);
		lim.s1Red = lim.normalY < buildlimits::kMinNormalY;	// S1
	}
	if (f.ok && !onBuilding && !f.parts.empty())	// the altitude window (a ghost on a building has no ground to be fitted to: UNSURE, the original uses the hit object's surface)
	{
		lim.hasParts = true;
		lim.w = buildlimits::window(f.parts, lim.rec, limitPose(hit, q), ground);
		heightOffset = buildlimits::pull(heightOffset, lim.w);	// 1404d1680, every frame
		lim.windowRed = lim.w.empty();
	}
	lim.A = heightOffset;
	lim.partCount = f.parts.size();
	lim.nodeCount = f.nodes.size();
	cursor.pos[1] = hit[1] + heightOffset;
	for (int i = 0; i < 4; i++) { cursor.quat[i] = (float)q[i]; }
	if (f.ok && !onBuilding)
	{
		const buildlimits::Pose pose = limitPose(hit, q);
		lim.groundOk = buildlimits::groundValid(f.parts, lim.rec, pose, heightOffset);
		lim.nodesOk = buildlimits::nodesValid(f.nodes, lim.rec, pose, heightOffset, ground, kNodeHalfY, &lim.nodesPass);
	}
	angleRed = lim.tilt.red || lim.windowRed || lim.s1Red;
}

// The characters-in-the-way test (kenshi-rwh.412, build_chars_in_way_static.md): per footprint part the part's oriented box (the ghost's pose: yaw, tilt, scale; half the
// part's box, no margin) against the body box of every character (rwh214_melee_box_axes_static.md 4), the carried and the knocked-out / dead excepted (the wire's carriedBy
// and kKO / kDead flags). Touching boxes block. lim.chars records the blocker for the dump.
bool charsInWay(const Footprint& f)
{
	lim.chars = "none";
	if (!f.ok || f.parts.empty() || !cursorValid) { return false; }
	buildlimits::Pose pose;
	for (int i = 0; i < 3; i++) { pose.pos[i] = cursor.pos[i]; }
	for (int i = 0; i < 4; i++) { pose.q[i] = cursor.quat[i]; }
	// where the parts are: world centre (and its height over the ghost origin) and half extents (the scale is not on the half)
	std::string suffix;
	{
		char g[80];
		snprintf(g, sizeof g, " | ghost y %.2f scale %.2f", pose.pos[1], lim.rec.scale);
		suffix = g;
		for (size_t k = 0; k < f.parts.size() && k < 4; k++)
		{
			double c[3], h[3];
			buildlimits::partBox(f.parts, pose, lim.rec.scale, k, c, h);
			char pb[240];
			snprintf(pb, sizeof pb, " | part %zu %s c %.1f %.1f %.1f (+%.2f) half %.2f %.2f %.2f", k, f.parts[k].mesh.c_str(), c[0], c[1], c[2], c[1] - pose.pos[1], h[0], h[1], h[2]);
			suffix += pb;
		}
	}
	int tested = 0, skipped = 0, skippedOver = 0;
	double nearest = 1e30, nlo[3] = {}, nhi[3] = {};
	uint64_t nid = 0;
	for (const auto& [id, ch] : app.sim.decoder().chars)
	{
		double lo[3], hi[3];
		if (!app.sim.bodyBox(id, lo, hi)) { continue; }
		if (ch.cur.carriedBy != 0 || (ch.cur.flags & (simlink::kKO | simlink::kDead)))	// carried, ragdoll: skipped (FUN_1407d1440)
		{
			skipped++;
			for (size_t k = 0; k < f.parts.size(); k++) { if (buildlimits::partBodyGap(f.parts, pose, lim.rec.scale, k, lo, hi) <= 0) { skippedOver++; break; } }
			continue;
		}
		tested++;
		for (size_t k = 0; k < f.parts.size(); k++)
		{
			const double gap = buildlimits::partBodyGap(f.parts, pose, lim.rec.scale, k, lo, hi);
			if (gap < nearest) { nearest = gap; nid = id; for (int a = 0; a < 3; a++) { nlo[a] = lo[a]; nhi[a] = hi[a]; } }
			if (gap > 0) { continue; }
			char b[200];
			snprintf(b, sizeof b, "blocked by %llu part %zu gap %.2f body %.1f %.1f %.1f .. %.1f %.1f %.1f", (unsigned long long)id, k, gap, lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
			lim.chars = b + suffix;
			return true;
		}
	}
	char b[260];
	snprintf(b, sizeof b, "none bodies %d skipped(carried/KO/dead) %d of which overlapping %d parts %zu nearest gap %.2f (%llu body %.1f %.1f %.1f .. %.1f %.1f %.1f)", tested, skipped, skippedOver, f.parts.size(), nearest > 1e29 ? -1.0 : nearest, (unsigned long long)nid, nlo[0], nlo[1], nlo[2], nhi[0], nhi[1], nhi[2]);
	lim.chars = b;
	lim.chars += suffix;
	return false;
}

// The original's message order (build20_static.md Q5, kenshi-rwh.412 4): the number of a wire reason's row, the lowest failing row names the refusal
int row(const std::string& r)
{
	static const std::map<std::string, int> rows = { { "too_close_town", 1 }, { "not_your_building", 2 }, { "no_resource", 3 }, { "wont_grow", 4 }, { "must_be_inside", 5 },
		{ "must_be_outside", 6 }, { "incomplete_building", 7 }, { "needs_node", 8 }, { "too_close_building", 9 }, { "overlap", 9 }, { "no_usage_nodes", 10 },
		{ "characters_in_way", 11 }, { "invalid_ground", 13 }, { "bad_floor", 14 }, { "not_level", 15 }, { "blocks_nodes", 16 } };	// 12 (use nodes blocked) comes after floor / level
	const auto it = rows.find(r);
	return it == rows.end() ? 99 : it->second;
}

// the tests that need no server (the dispatch; the sim's own test answers at check and place): every local failure in the original's order, the first named
std::string localReason()
{
	const Footprint& f = footprint(cursorSid);
	for (const Ghost& g : placed)
	{
		if (std::hypot(g.pos[0] - cursor.pos[0], g.pos[2] - cursor.pos[2]) < kGhostSpacing && std::abs(g.pos[1] - cursor.pos[1]) < kGhostSpacing) { return "too_close_building"; }
	}
	if (!lim.nodesOk) { return "no_usage_nodes"; }	// row 10: the host-less node 40 u test
	if (charsInWay(f)) { return "characters_in_way"; }	// row 11
	if (!lim.groundOk) { return "invalid_ground"; }	// row 13
	return "";
}

void settle()	// the cursor ghost's state from the local tests, the slope and the sim's newest answer for this pose
{
	const std::string local = localReason();
	const uint64_t sig = poseSig(cursor);
	const bool answeredNow = check.answered && check.answeredSig == sig;
	std::string why = local;
	State st = kGreen;
	// The message is the lowest-numbered failing row of the original's table, whoever found it: the local tests (9, 10, 11, 13), the slope (15) and the sim's answer
	const auto consider = [&](const std::string& r) { if (r.empty()) { return; } if (why.empty() || row(r) < row(why)) { why = r; } };
	if (angleRed) { consider("not_level"); }
	if (answeredNow && !check.valid) { consider(check.reason); }
	if (!why.empty())
	{
		const bool localFail = !local.empty() || angleRed;
		st = (!localFail && softReason(why)) ? kBlue : kRed;
	}
	else if (!answeredNow) { st = shownState; why = refusal; if (st == kGreen) { why.clear(); } }	// no answer for this pose yet: the last verdict stays
	shownState = st;
	refusal = why;
	cursor.state = st;
}

void sendCheck(double now)
{
	if (!app.sim.active() || cursorSid.empty()) { return; }
	const uint64_t sig = poseSig(cursor);
	if (sig == check.sentSig && check.sentAt >= 0) { return; }
	if (now - check.sentAt < kCheckEvery && check.sentAt >= 0) { return; }
	const float pos[3] = { (float)cursor.pos[0], (float)cursor.pos[1], (float)cursor.pos[2] };
	const uint32_t seq = app.sim.buildCheck(cursorSid, pos, cursor.quat, cursor.floor);
	if (seq) { check.seq = seq; check.sentAt = now; check.sentSig = sig; }
}

void clearAll()
{
	placed.clear();
	cursorValid = false;
	placingOn = false;
	wantStart = false;
	cursorSid.clear();
	forcedSid.clear();
	check = {};
	refusal.clear();
	shownState = kGreen;
	bump();
}

void restorePause()
{
	if (paused) { app.sim.pause(false); app.quietPauseTo = 0; paused = false; }
}

bool inFootprint(const Ghost& g, double x, double z)
{
	const Footprint& f = footprint(g.sid);
	const double dx = x - g.pos[0], dz = z - g.pos[2];
	if (!f.ok) { return std::hypot(dx, dz) < 10; }
	const double c = std::cos(g.yaw), s = std::sin(g.yaw);
	const double lx = c * dx - s * dz, lz = s * dx + c * dz;
	return lx >= f.lo[0] && lx <= f.hi[0] && lz >= f.lo[2] && lz <= f.hi[2];
}

bool leftPlace()
{
	if (!placingOn || !cursorValid) { return false; }
	if (check.answered && check.answeredSig == poseSig(cursor)) { settle(); }
	else if (!localReason().empty() || angleRed) { settle(); }
	else { printf("build: place waits for the sim's check of this pose\n"); return true; }
	if (cursor.state != kGreen)
	{
		const std::string why = refusal;
		ui::message("");	// the roller shows one message at a time in order: clear what is up ("Discovered ...") so the refusal shows now
		ui::message(reasonText(why));	// the original's refusal, in the HUD message box (build20_static.md Q4)
		printf("build: place refused: %s\n", why.c_str());
		return true;
	}
	placed.push_back(cursor);
	printf("build: placed %s at %.1f %.1f %.1f yaw %.1f floor %d (%zu placed)\n", cursor.sid.c_str(), cursor.pos[0], cursor.pos[1], cursor.pos[2], yaw * 180 / kPi, cursor.floor, placed.size());
	check = {};	// the new ghost on the cursor is checked afresh
	bump();
	return true;
}

void rightClear()
{
	if (!cursorValid) { return; }
	int best = -1;
	for (int i = (int)placed.size() - 1; i >= 0; i--) { if (inFootprint(placed[i], cursor.pos[0], cursor.pos[2])) { best = i; break; } }
	if (best < 0) { return; }
	printf("build: cleared placed ghost %d (%zu left)\n", best, placed.size() - 1);
	placed.erase(placed.begin() + best);
	bump();
}
}

void want() { wantStart = true; }

void shown(const std::string& sid) { shownSid = sid; }

void fill(ui::BuildState& s)
{
	s.placing = placingOn;
	s.canUndo = !placed.empty();
	if (placingOn)
	{
		s.commands = "{BuildLabel}Place Building:\t{BuildKey}Left-Click\n{BuildLabel}Clear Building:\t{BuildKey}Right-Click\n{BuildLabel}Rotate:\t{BuildKey}<> or ,. keys\n"
			"{BuildLabel}Change Height:\t{BuildKey}+ and -\n{BuildLabel}Change Slope:\t{BuildKey}[ and ]\n{BuildLabel}Undo:\t{BuildKey}Backspace\n"
			"{BuildLabel}Cancel All:\t{BuildKey}Esc\n\n{BuildLabel}Press [Confirm] when finished";
	}
}

void confirm()
{
	if (!on) { return; }
	// The original then orders BUILD for the selected characters on the last placed site (build_mode_static.md Q4): order 97 mode 0 building 0 follows the 91s
	// in the same send; the sim resolves the 0 to the newest accepted 91 (kenshi-00zbd.6). No player character selected: no 97.
	std::vector<SimView::BuildPlacement> batch;
	for (const Ghost& g : placed) { batch.push_back({ g.sid, { (float)g.pos[0], (float)g.pos[1], (float)g.pos[2] }, { g.quat[0], g.quat[1], g.quat[2], g.quat[3] }, g.floor }); }
	bool work = false;
	const int sent = app.sim.buildConfirm(batch, &work);
	printf("build: confirm: %d build_place sent of %zu placed, build_work %s\n", sent, placed.size(), work ? "sent (mode 0, building 0)" : "not sent");
	clearAll();
	app.build->show(false);	// the next update() restores the pause the window found
}

void undo()
{
	if (placed.empty()) { return; }
	placed.pop_back();
	check = {};
	bump();
	printf("build: undo (%zu placed)\n", placed.size());
}

void cancel()
{
	if (!placed.empty()) { printf("build: cancel all (%zu placed dropped)\n", placed.size()); }
	clearAll();
	app.build->show(false);
}

uint32_t serial() { return ghostSerial; }

void appendProps(std::vector<WorldBuildings::Prop>& props)
{
	uint64_t n = 0;
	const auto add = [&](const Ghost& g)
	{
		WorldBuildings::Prop p;
		p.id = kGhostIdBase + n++;
		p.sid = g.sid;
		p.building = true;
		for (int k = 0; k < 3; k++) { p.pos[k] = g.pos[k]; }
		for (int k = 0; k < 4; k++) { p.rot[k] = g.quat[k]; }
		p.progress = 1;
		p.tint = (int)g.state;
		props.push_back(std::move(p));
	};
	for (const Ghost& g : placed) { add(g); }
	if (on && placingOn && cursorValid) { add(cursor); }
}

void update(double dt)
{
	const bool nowOn = app.build && app.build->shown();
	const double now = ui::now();
	if (nowOn && !on)	// opened: pause (the state the player had is restored on close), the slope factor back to 1
	{
		on = true;
		slope = 1;
		heightOffset = 0;
		if (app.sim.active() && !(app.sim.clock().pauseBits & 1)) { app.sim.pause(true); app.quietPauseTo = 1; paused = true; }
		printf("build: window open (paused by us: %d)\n", paused ? 1 : 0);
	}
	if (!nowOn && on)	// closed by any route: nothing stays placed unless Confirm sent it; the pause state comes back
	{
		on = false;
		clearAll();
		restorePause();
		printf("build: window closed\n");
	}
	if (!on) { return; }
	for (const auto& a : app.sim.takeBuildChecks())
	{
		if (a.seq != check.seq) { continue; }
		check.answered = true;
		check.answeredSig = check.sentSig;
		check.valid = a.valid;
		check.reason = a.reason;
		if (!a.valid) { printf("build: check refused: %s\n", a.reason.c_str()); }
	}
	if (!forcedSid.empty()) { shownSid = forcedSid; }
	if (wantStart && !shownSid.empty())
	{
		placingOn = true;
		wantStart = false;
		if (cursorSid != shownSid) { newGhost(shownSid); }
	}
	if (placingOn && shownSid != cursorSid && !shownSid.empty()) { newGhost(shownSid); }	// the < > arrows or another pick: the ghost follows
	if (!placingOn) { return; }
	const bool shift = app.keys[SAPP_KEYCODE_LEFT_SHIFT] || app.keys[SAPP_KEYCODE_RIGHT_SHIFT];
	double turn = 0;
	if (ui::keys::held("build_rotate_left")) { turn += 1; }
	if (ui::keys::held("build_rotate_right")) { turn -= 1; }
	yaw += turn * kRotateRate * dt;	// continuous, no snap; the yaw is kept for the next ghost
	double lift = 0;
	if (ui::keys::held("build_move_up")) { lift += 1; }
	if (ui::keys::held("build_move_down")) { lift -= 1; }
	heightOffset = std::clamp(heightOffset + lift * (shift ? kHeightSlow : kHeightRate) * dt, -kHeightGuard, kHeightGuard);
	if (ui::keys::held("build_tilt_increase")) { slope += kSlopeRate * dt; }
	if (ui::keys::held("build_tilt_decrease")) { slope -= kSlopeRate * dt; }
	slope = std::clamp(slope, 0.0, 1.0);
	// the cursor ray: the drawn surface (a building wins over the terrain behind it) or the terrain, the exact hit point, no x / z snap
	if (!ui::wantsMouse() && app.hm)
	{
		double dir[3];
		mouse_ray(app.mouseX, app.mouseY, dir);
		const double near = camera_near();
		const double origin[3] = { app.pos[0] + dir[0] * near, app.pos[1] + dir[1] * near, app.pos[2] + dir[2] * near };
		double hit[3];
		bool onBuilding = false;
		cursorValid = ray_hit(origin, dir, hit, &onBuilding, app.pos);
		if (cursorValid) { poseCursor(hit, onBuilding); }
	}
	if (cursorValid)
	{
		sendCheck(now);
		settle();
	}
	// the ghost list changes whenever the cursor ghost does
	static uint64_t lastSig = 0;
	static int lastState = -1;
	const uint64_t sig = cursorValid ? poseSig(cursor) : 0;
	if (sig != lastSig || lastState != (int)cursor.state) { lastSig = sig; lastState = (int)cursor.state; bump(); }
}

bool event(const sapp_event& e)
{
	if (!on || !app.build || !app.build->shown()) { return false; }
	if (e.type == SAPP_EVENTTYPE_KEY_DOWN)
	{
		const auto own = [&](const char* action) { return ui::keys::pressed(e, action); };
		const bool esc = e.key_code == SAPP_KEYCODE_ESCAPE;
		const bool back = e.key_code == SAPP_KEYCODE_BACKSPACE && !(e.modifiers & ~SAPP_MODIFIER_SHIFT);
		bool take = esc || back || own("build_apply") || own("build_undo") || own("pause") || own("speed_1") || own("speed_2") || own("speed_3") || own("stop_movement") || own("character_prev") || own("character_next");
		for (const char* a : { "build_rotate_left", "build_rotate_right", "build_tilt_decrease", "build_tilt_increase", "build_move_up", "build_move_down" }) { if (own(a)) { take = true; } }
		const bool toggle = own("toggle_build");
		if (!take && !toggle) { return false; }
		if ((int)e.key_code > 0 && (int)e.key_code < SAPP_MAX_KEYCODES) { app.keys[e.key_code] = true; }
		ui::keys::track(e);	// the held ones (rotate, height, slope) read the tracked keys
		if (e.key_repeat) { return true; }
		if (esc) { cancel(); return true; }	// Cancel All
		if (toggle) { if (!placed.empty()) { confirm(); } else { cancel(); } return true; }	// B while the window is up: Confirm (the original's), nothing placed just closes
		if (own("build_apply")) { if (placingOn) { confirm(); } return true; }
		if (back || own("build_undo")) { if (placingOn) { undo(); } return true; }
		return true;	// pause, speed, stop, the character keys: not while building
	}
	if (e.type == SAPP_EVENTTYPE_KEY_UP) { return false; }
	if (!placingOn) { return false; }
	if (e.type == SAPP_EVENTTYPE_MOUSE_DOWN && (e.mouse_button == SAPP_MOUSEBUTTON_LEFT || e.mouse_button == SAPP_MOUSEBUTTON_RIGHT) && !ui::wantsMouse())
	{
		(e.mouse_button == SAPP_MOUSEBUTTON_LEFT ? lmbDown : rmbDown) = true;
		return true;
	}
	if (e.type == SAPP_EVENTTYPE_MOUSE_UP && e.mouse_button == SAPP_MOUSEBUTTON_LEFT && lmbDown) { lmbDown = false; leftPlace(); return true; }
	if (e.type == SAPP_EVENTTYPE_MOUSE_UP && e.mouse_button == SAPP_MOUSEBUTTON_RIGHT && rmbDown) { rmbDown = false; rightClear(); return true; }
	return false;
}

Probe probe()
{
	Probe p;
	p.open = on;
	p.placing = placingOn;
	p.cursorValid = cursorValid;
	p.sid = cursor.sid;
	p.state = (int)cursor.state;
	p.reason = refusal;
	for (int i = 0; i < 3; i++) { p.pos[i] = cursor.pos[i]; }
	for (int i = 0; i < 4; i++) { p.quat[i] = cursor.quat[i]; }
	p.yawDeg = yaw * 180 / kPi;
	p.slope = slope;
	p.height = heightOffset;
	p.placed = placed.size();
	p.pausedByUs = paused;
	const double d2r = 180 / kPi;
	Probe::Limits& l = p.lim;
	l.parts = lim.partCount; l.haveAbove = lim.w.haveAbove; l.haveBelow = lim.w.haveBelow; l.fallbackL = lim.w.fallbackL; l.fallbackU = lim.w.fallbackU; l.hasParts = lim.hasParts;
	l.L = lim.w.L; l.U = lim.w.U; l.A = lim.A;
	l.thetaDeg = lim.plane.theta * d2r; l.clampDeg = lim.tilt.clampRad * d2r; l.clamped = lim.tilt.clamped; l.tiltDeg = 2 * std::acos(std::clamp(lim.tilt.q[0], -1.0, 1.0)) * d2r;
	l.matchSlope = lim.rec.matchSlope; l.tiltRed = lim.tilt.red; l.normalY = lim.normalY; l.s1Red = lim.s1Red;
	l.groundOk = lim.groundOk; l.nodesPass = lim.nodesPass; l.nodeCount = lim.nodeCount; l.nodesOk = lim.nodesOk;
	l.maxSlopeDeg = lim.rec.maxSlopeDeg; l.tol = lim.rec.tol; l.scale = lim.rec.scale;
	l.chars = lim.chars;
	l.verdict = angleRed ? "red:not_level" : refusal.empty() ? "ok" : refusal;
	return p;
}

Probe::Flat flat()
{
	Probe::Flat o;
	const Footprint& f = footprint(cursorSid);
	const buildlimits::Rec r = recOf(cursorSid);
	buildlimits::Pose p;
	p.pos[1] = 1000;
	const buildlimits::Window w = buildlimits::window(f.parts, r, p, [](double, double) { return 1000.0; });	// a perfectly flat plane at y 1000
	for (size_t k = 0; k < f.parts.size(); k++)
	{
		const auto& q = f.parts[k];
		char b[320];
		snprintf(b, sizeof b, "%zu %s lo %.2f %.2f %.2f hi %.2f %.2f %.2f above %d fv %.2f", k, q.mesh.c_str(), q.lo[0], q.lo[1], q.lo[2], q.hi[0], q.hi[1], q.hi[2], q.above ? 1 : 0, q.fv);
		o.list.push_back(b);
	}
	o.sid = cursorSid; o.parts = f.parts.size(); o.L = w.L; o.U = w.U; o.tol = r.tol; o.scale = r.scale;
	return o;
}

void force(const std::string& sid) { forcedSid = sid; want(); }
void setHeight(double h) { heightOffset = h; }

void setYaw(double deg) { yaw = deg * kPi / 180; }
void setSlope(double f) { slope = std::clamp(f, 0.0, 1.0); }

}
