// RETIRED (kenshi-k16.2.584): the height-band floor model (kUpRungs / kDownRungs / kDeadRises, the stair latch, the cool-down). Not built.
// The floor view model's table-driven traces (floorfollow.hpp, fable review kenshi-k16.2.236.9 section 5; kenshi-k16.2.236.11):
// no GL, no data, no window. Each trace is a short script of frames and events; every act's shown level (and a frame's reason) is
// asserted. The positions are the captures' own: the Storm House staircase's foot and top (the feet heights 1098-1100 and 1140.2
// from stairs_top_hotspot_timing/), its flight fitted to the measured tread 4.1 u and rise 3.9 u (11 treads over 44.5 u of run).
//   kfloor_test   exit 0 and "kfloor_test: ok" when every trace holds
#include "app/helpflag.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "world/floorfollow.hpp"

namespace
{
int gFails = 0;

void check(bool ok, const char* what)
{
	if (!ok) { fprintf(stderr, "kfloor_test: FAIL %s\n", what); gFails++; }
}

constexpr int kB = 1;		// the Storm House instance
constexpr int kH2 = 2;		// a second floorable building (no staircase)
constexpr uint64_t kSubjA = 41188;	// the shot's Wanderer
constexpr uint64_t kSubjB = 41190;	// a second followed character
constexpr float kMid = 1120.35f;	// the flight's middle: where the wire's floor turns over (WorldBuildings::stairMid)

// The Storm House staircase in the building's local mesh units (the trace frame: the instance is taken at the origin, scale 1).
// The footprint is the flight's own; the run is x, the foot at -50587.5 and the top at -50543.0, z -1276 through its 16 u width.
const ff::Flight kStairs = []
{
	ff::Flight f;
	f.tread = 4.45f; f.rise = 3.9f;
	for (int i = 0; i <= 10; i++)	// 11 treads, 4.45 u apart in x, 17 u wide in z
	{
		const float x = -50587.5f + i * 4.45f;
		f.steps.push_back({ 1100.5f + i * 3.97f, x - 2.2f, x + 2.2f, -1284.0f, -1268.0f });
	}
	return f;
}();

// A winding stair (a U turn): 6 treads east along z 0..4, then 6 back west along z 8..12 above them, 4 u wide, 4 u a riser. Floors 0 -> 1.
const ff::Flight kWinding = []
{
	ff::Flight f;
	f.tread = 4; f.rise = 4;
	for (int i = 0; i < 12; i++)
	{
		const float x = i < 6 ? 2.0f + 4 * i : 2.0f + 4 * (11 - i);
		const float z = i < 6 ? 0.0f : 8.0f;
		f.steps.push_back({ 4.0f * i, x - 2, x + 2, z, z + 4 });
	}
	return f;
}();

struct Act
{
	enum Kind { kFrame, kStep, kLoad } kind = kFrame;
	ff::Sample s;
	int dir = 0, top = 3;
	int level = 0;			// kLoad
	uint64_t subject = 0;	// kLoad
	int expect = 0;			// the level the act leaves shown
	ff::Reason reason = ff::Reason::kPlayer;	// kFrame: why
	const char* note = "";
};

// A following sample on the stairs (building-local metres): indoors, the wire's floor turning over at the flight's middle.
ff::Sample on(double x, double y, double z)
{
	ff::Sample s;
	s.following = true;
	s.subject = kSubjA;
	s.known = true;
	s.hasPos = true;
	s.building = kB;
	s.wireFloor = y > kMid ? 1 : 0;
	s.indoors = true;
	s.pos[0] = x;
	s.pos[1] = y;
	s.pos[2] = z;
	s.flights = &kStairs;
	s.flightCount = 1;
	return s;
}

// On the building's roof deck (the wire's indoors bit clear; the client's roof test names the building): the deck is beside the flight.
ff::Sample onDeck(double x, double y, double z)
{
	ff::Sample s = on(x, y, z);
	s.indoors = false;
	s.roof = kB;
	s.roofFloor = 1;
	s.wireFloor = 1;
	return s;
}

ff::Sample outdoors()
{
	ff::Sample s;
	s.following = true;
	s.subject = kSubjA;
	s.known = true;
	s.hasPos = true;
	s.building = -1;
	s.indoors = false;
	return s;
}

ff::Sample inOther()
{
	ff::Sample s = on(0, 1140.2, 0);
	s.building = kH2;
	s.wireFloor = 1;
	s.flights = nullptr;
	s.flightCount = 0;
	return s;
}

Act F(ff::Sample s, int expect, ff::Reason r, const char* note = "") { Act a; a.kind = Act::kFrame; a.s = s; a.expect = expect; a.reason = r; a.note = note; return a; }

Act FreeCam(int expect, const char* note = "")
{
	ff::Sample s;
	s.following = false;
	s.subject = 0;
	s.known = false;
	s.building = -1;
	return F(s, expect, ff::Reason::kPlayer, note);
}

Act Step(int dir, int top, int expect)
{
	Act a;
	a.kind = Act::kStep;
	a.dir = dir;
	a.top = top;
	a.expect = expect;
	a.note = "step";
	return a;
}

Act Load(int level, uint64_t subject, int expect)
{
	Act a;
	a.kind = Act::kLoad;
	a.level = level;
	a.subject = subject;
	a.expect = expect;
	a.note = "load";
	return a;
}

struct Trace
{
	const char* name;
	std::vector<Act> acts;
};

// The feet on the flight `u` rises below the top tread (rung n is u = n - 1; a negative u is beyond the top tread, toward the lip): the run is x, one tread 4.45 u
// per rise 3.9 u. The deck's lip sits 0.8 rise over the top tread, inside the footprint.
ff::Sample at(double u) { return on(-50543.0 - 4.45 * u, 1140.2 - 3.9 * u, -1276); }
ff::Sample lip(double x = -50541.5) { return on(x, 1143.3, -1276); }	// the deck's edge over the top tread: in the dead band
ff::Sample deckNear() { return onDeck(-50546, 1143.3, -1260); }		// on the deck 8 u from the footprint: not a few steps clear (3 treads = 13.35 u)
ff::Sample deckFar() { return onDeck(-50546, 1143.3, -1250); }		// 18 u: clear of the stairwell
ff::Sample door() { return on(-50580, 1098.3, -1276); }

std::vector<Trace> traces()
{
	std::vector<Trace> t;
	const ff::Reason kF = ff::Reason::kFlight, kR = ff::Reason::kRoof, kI = ff::Reason::kIndoors, kO = ff::Reason::kOutdoors;
	// The user's rules (2026-11-30, kenshi-k16.2.538), rungs counted from the top tread, inclusive: from floor 0 a landing on rung 4, 3, 2 or 1 flips up; from floor 1
	// a landing on rung 2 or 1 flips down, but not in the dead band at the lip; the fired hotspot is disabled for that character until it is a few steps clear.
	// Storm House numbers: the up hotspot is above 1126.55 (rung 5 is 1124.6, rung 4 1128.5), the down hotspot 1134.35..1141.37 (rung 3 is 1132.4, rung 2 1136.3,
	// rung 1 1140.2), the dead band above 1141.37.

	// Each rung from floor 0 flips up: rungs 4, 3, 2, 1 (landing straight on it from the door).
	static std::string upNames[4], downNames[2];
	for (int rung = 1; rung <= 4; rung++)
	{
		upNames[rung - 1] = "up_rung_" + std::to_string(rung);
		t.push_back({ upNames[rung - 1].c_str(), {
			F(door(), 0, kI, "floor 0"),
			F(at(9), 0, kF, "the foot of the flight"),
			F(at(rung - 1), 1, kF, "a landing on the rung: floor 1"),
			F(at(rung - 1), 1, kF, "a stand on it: one flip"),
		} });
	}
	t.push_back({ "up_rung_5_no_flip", {
		F(door(), 0, kI),
		F(at(9), 0, kF),
		F(at(4), 0, kF, "rung 5 (4 rises below the top) is not on the up hotspot"),
		F(at(3.6), 0, kF, "still below its edge (3.5 rises)"),
		F(at(3.4), 1, kF, "the edge: rung 4's band"),
	} });
	// The order_sounds climb (follow V / Z): a door, then rungs.
	for (const char* route : { "order_sounds_V", "order_sounds_Z" })
	{
		t.push_back({ route, {
			FreeCam(3, "free camera, the player's level 3"),
			F(outdoors(), 0, kO, "engage outdoors: the subject's floor 0"),
			F(door(), 0, kI, "in through the door, floor 0"),
			F(at(8), 0, kF), F(at(5), 0, kF), F(at(4), 0, kF, "rung 5"),
			F(at(3), 1, kF, "rung 4: floor 1"),
			F(at(1), 1, kF), F(at(0), 1, kF, "the top tread"),
			F(onDeck(-50546, 1143.3, -1260), 1, kR, "the deck: the building's top floor"),
			FreeCam(1, "the follow ends: the player keeps the last shown level"),
		} });
	}
	// bar_lure_hostile: a loose walk in and out: 0 at least once, 1 at most once.
	for (const char* route : { "bar_lure_hostile_V", "bar_lure_hostile_Z" })
	{
		t.push_back({ route, {
			FreeCam(3),
			F(outdoors(), 0, kO, "engage outdoors"),
			F(door(), 0, kI, "the door"),
			F(at(5), 0, kF, "up the flight"),
			F(at(3), 1, kF, "rung 4"),
			F(at(0), 1, kF, "the top tread"),
			F(at(2), 1, kF, "back down without clearing the stairwell: the hotspot is disabled, 1"),
			F(at(7), 0, kF, "a few steps back down from the hotspot: walked away, 0"),
			F(door(), 0, kI, "back through the door"),
		} });
	}
	// snap_{V,Z,double}_{3,0}: following takes the subject's floor at once: a free camera at 3 or 0, then the subject's floor.
	static std::string snapNames[6];	// stable storage: Trace::name points into these
	int sn = 0;
	for (const char* route : { "snap_V", "snap_Z", "snap_double" })
	{
		for (int start : { 3, 0 })
		{
			snapNames[sn] = std::string(route) + "_" + (start == 3 ? "3" : "0");
			t.push_back({ snapNames[sn].c_str(), {
				Load(start, 0, start),
				FreeCam(start, "free camera"),
				F(on(-50560, 1140.2, -1276), 1, kI, "following takes the subject's floor 1"),
			} });
			sn++;
		}
	}
	// step_ends_follow (L4/L5): a floor step while following ends the follow; the stepped level is the free one and stays whatever the subject does.
	t.push_back({ "step_ends_follow", {
		F(on(-50560, 1140.2, -1276), 1, kI, "following, the subject on floor 1"),
		Step(-1, 1, 0),
		FreeCam(0, "the follow ended with the step: the stepped level is the player's"),
		FreeCam(0, "the subject moves on; nothing writes"),
		F(on(-50560, 1140.2, -1276), 1, kI, "a new follow shows the subject's floor again (L2/L3)"),
	} });
	t.push_back({ "start_engage_snap", {
		FreeCam(3),
		F(door(), 0, kI, "the camera starts centred: following sets floor 0"),
	} });

	// The latch: after the flip up it is disabled; the roof a few steps clear re-arms it; then rungs 2 and 1 flip down.
	t.push_back({ "latch_and_rearm_on_the_roof", {
		F(door(), 0, kI),
		F(at(3), 1, kF, "rung 4: up, the hotspot is latched"),
		F(at(0), 1, kF, "the top tread"),
		F(deckNear(), 1, kR, "out on the deck, 8 u from the stairwell: not yet a few steps"),
		F(at(1), 1, kF, "back on rung 2 before clearing: the hotspot is still disabled"),
		F(at(0), 1, kF, "rung 1: still"),
		F(deckFar(), 1, kR, "18 u clear of the stairwell: re-enabled"),
		F(at(1), 0, kF, "rung 2 from floor 1: down"),
		F(at(0), 0, kF, "rung 1: the hotspot is disabled again, no flicker"),
		F(at(3), 0, kF, "down the flight: 0"),
		F(door(), 0, kI),
	} });
	// Down from floor 1, each landing rung.
	for (int rung = 1; rung <= 2; rung++)
	{
		downNames[rung - 1] = "down_rung_" + std::to_string(rung);
		t.push_back({ downNames[rung - 1].c_str(), {
			F(deckFar(), 1, kR, "on the deck, floor 1"),
			F(at(rung - 1 + (rung == 1 ? 0.2 : 0)), 0, kF, "a landing on the rung (past the dead band): floor 0"),
			F(at(rung), 0, kF),
			F(door(), 0, kI),
		} });
	}
	t.push_back({ "down_rung_3_no_flip", {
		F(deckFar(), 1, kR),
		F(at(2), 1, kF, "rung 3 from floor 1: not on the down hotspot"),
		F(at(1.6), 1, kF, "still above rung 2's band (1.5 rises)"),
		F(at(1.4), 0, kF, "rung 2: down"),
	} });
	// The lip: grazing the top of the stairwell does not flip; the top tread itself does.
	t.push_back({ "lip_graze_no_flip", {
		F(deckFar(), 1, kR),
		F(lip(-50540.9), 1, kF, "on the lip, in the footprint: the dead band"),
		F(lip(-50541.5), 1, kF),
		F(lip(-50542.5), 1, kF, "along the lip"),
		F(on(-50543.0, 1141.5, -1276), 1, kF, "just over the dead band's edge (top + 0.3 rise: 1141.37)"),
		F(on(-50543.0, 1141.2, -1276), 0, kF, "the top tread's own band: rung 1"),
	} });
	t.push_back({ "lip_graze_then_rung_1", {
		F(deckFar(), 1, kR),
		F(lip(), 1, kF, "grazing the lip"),
		F(deckFar(), 1, kR, "away again"),
		F(at(0), 0, kF, "landing on rung 1"),
	} });
	// A disabled down hotspot: a walk back up to the lip shows the deck's floor, no flicker.
	t.push_back({ "down_then_back_up_to_the_lip", {
		F(deckFar(), 1, kR),
		F(at(1), 0, kF, "rung 2: down"),
		F(at(0), 0, kF),
		F(lip(), 1, kF, "up on the lip, above the dead band's edge: the deck's floor"),
		F(at(0), 1, kF, "back on rung 1: still disabled, no flicker"),
		F(at(1), 1, kF),
	} });
	// First seen mid-flight: the wire floor is the origin; a landing then is read the same way.
	t.push_back({ "first_seen_on_rung_2_wire_1", { F(at(1), 0, kF, "wire floor 1, on rung 2: floor 0") } });
	t.push_back({ "first_seen_on_rung_3_wire_1", { F(at(2), 1, kF, "wire floor 1, on rung 3: stays 1") } });
	// A free camera: the player's level is not written; the follow's own samples (the RTS camera centred on the lead) run the same rules.
	t.push_back({ "free_camera_then_follow", {
		FreeCam(3),
		F(at(3), 1, kF, "followed on rung 4: 1"),
		FreeCam(1, "free: kept"),
		F(at(1), 0, kF, "followed again on rung 2 (wire floor 1): 0"),
	} });
	// The 395.2 miss (kenshi-k16.2.538): feet 1 rise below the top (rung 2), wire floor 1: the view is 0 and the body is not hidden (the model's floor is not above the view).
	t.push_back({ "rung_2_with_wire_floor_1", {
		F(deckFar(), 1, kR),
		F(at(0.6), 0, kF, "on rung 2 (feet y 1137.9): 0"),
		F(at(1.0), 0, kF, "y 1136.3: 0 (the old line at 2 rises below the top kept 1)"),
		F(at(1.2), 0, kF),
	} });

	// roof_open_ground: a character on the roof of a one-floor building: unchanged; the model's roof floor is the building's top.
	t.push_back({ "roof_open_ground", {
		F(onDeck(-50540, 1140.5, -1240), 1, kR),
		F(onDeck(-50530, 1140.5, -1240), 1, kR),
	} });
	t.push_back({ "deck_click_222316", {
		F(onDeck(-50545.1, 1139.4, -1266.3), 1, kR, "the stand on the deck (the 222310 hidden body)"),
		F(onDeck(-50549.2, 1140.2, -1263.4), 1, kR, "the shot's stand: beside the flight, not on it"),
		F(onDeck(-50550, 1140, -1266), 1, kR, "the move goal, still the deck"),
	} });
	t.push_back({ "deck_edge", {
		F(onDeck(-50550, 1140.2, -1267), 1, kR, "just beside the flight's footprint"),
		F(onDeck(-50556, 1140.2, -1267), 1, kR),
		F(onDeck(-50543, 1143.3, -1270), 1, kF, "just inside the top tread, on the lip: the upper floor, no flip"),
		F(onDeck(-50545, 1140.2, -1266), 1, kR),
	} });
	// two_subjects: the subject change resets the latch.
	t.push_back({ "two_subjects", {
		F([&] { ff::Sample s = on(-50580, 1098.3, -1280); s.subject = kSubjB; return s; }(), 0, kI, "B on the ground"),
		F(onDeck(-50546, 1140.2, -1260), 1, kR, "A on the deck"),
		F([&] { ff::Sample s = on(-50580, 1098.3, -1280); s.subject = kSubjB; return s; }(), 0, kI, "back to B: the subject change resets the latch"),
	} });
	t.push_back({ "follow_lost", {
		F(on(-50560, 1140.2, -1276), 1, kI),
		FreeCam(1, "the follow ends on floor 1"),
		FreeCam(1, "the lead walks down; nothing writes"),
		FreeCam(1),
	} });
	t.push_back({ "other_building", {
		F(on(-50560, 1140.2, -1276), 1, kI),
		F(outdoors(), 0, kO, "out: 0"),
		F(inOther(), 1, kI, "into the second building's floor 1: 1"),
	} });
	t.push_back({ "step_up_ends_follow", {
		F(door(), 0, kI),
		Step(1, 1, 1),
		FreeCam(1, "ended: the free level 1"),
		F(at(9), 0, kF, "followed again: the subject's own floor, no manual hold"),
	} });
	return t;
}

void directChecks()
{
	// A stand at the rung's band edge: one flip, no flicker as the samples jitter a tenth of a rise either side.
	{
		ff::FloorFollow m;
		m.update(door());
		check(m.update(at(3.4)).level == 1, "the up edge crossed: 1");
		check(m.update(at(3.6)).level == 1, "jitter below it: still 1 (the hotspot is disabled)");
		check(m.update(at(3.4)).level == 1, "again: still 1");
		check(m.update(at(5.0)).level == 1, "a rise and more below: still 1");
	}
	// The latch info: disabled after the fire, the hotspots' edges in local y.
	{
		ff::FloorFollow m;
		m.update(door());
		m.update(at(5));
		check(!m.latchInfo().fired, "armed on rung 6");
		m.update(at(3));
		const auto& li = m.latchInfo();
		check(li.on && li.fired && li.side == 1 && li.origin == 0, "fired on rung 4");
		check(std::fabs(li.lowerLine - 1126.55) < 0.01 && std::fabs(li.downBottom - 1134.35) < 0.01 && std::fabs(li.upperLine - 1141.37) < 0.01, "the hotspots' edges");
	}
	// The follow ends while on the flight: the player keeps the level, and no later sample writes.
	{
		ff::FloorFollow m;
		m.update(door());
		m.update(at(3));
		ff::Sample free;
		check(m.update(free).level == 1, "the follow ends on the flight: 1 kept");
		ff::Sample free2;
		free2.following = false;
		check(m.update(free2).level == 1, "a later free-camera frame writes nothing");
	}
	{
		ff::FloorFollow m;
		m.update(on(-50560, 1140.2, -1276));
		ff::Sample lost = on(-50560, 1140.2, -1276);
		lost.known = false;
		check(m.update(lost).level == 1, "the subject lost: the last shown level");
	}
	{
		ff::FloorFollow m;
		m.load(0, kSubjA);
		check(m.update(on(-50560, 1140.2, -1276)).level == 1, "load: the followed restored subject shows its floor");
		ff::FloorFollow n;
		n.load(0, 0);
		check(n.update(FreeCam(0).s).level == 0, "load: the free camera keeps the saved level");
	}
	// A winding stair is followed tread to tread: the feet on the second leg are on the flight, though a straight slope from the foot to the top would put them
	// a storey off it; the climb flips at the up hotspot (rungs 4..1) on the second leg; the feet under the first leg are not on the flight.
	{
		auto wind = [&](double x, double y, double z, int wire) {
			ff::Sample s;
			s.following = true; s.subject = kSubjA; s.known = true; s.hasPos = true;
			s.building = kB; s.wireFloor = wire; s.indoors = true;
			s.pos[0] = x; s.pos[1] = y; s.pos[2] = z;
			s.flights = &kWinding; s.flightCount = 1;
			return s;
		};
		ff::FloorFollow m;
		check(m.update(wind(2, 0, 2, 0)).reason == ff::Reason::kFlight, "winding: the foot tread is on the flight");
		check(m.update(wind(22, 20, 2, 0)).level == 0, "winding: the end of the first leg, below the up hotspot");
		check(m.update(wind(22, 24, 6, 0)).reason == ff::Reason::kFlight, "winding: round the bend");
		check(m.update(wind(18, 28, 10, 0)).level == 0, "winding: the second leg, still below the up hotspot");
		const ff::View top = m.update(wind(10, 36, 10, 0));
		check(top.reason == ff::Reason::kFlight && top.level == 1, "winding: the upper rungs of the second leg flip to floor 1");
		ff::FloorFollow n;
		check(n.update(wind(10, 36 - 40, 2, 0)).reason != ff::Reason::kFlight, "winding: under the stairwell is not on the flight");
		check(n.update(wind(10, 8, 10, 0)).reason != ff::Reason::kFlight, "winding: the second leg's footprint a storey under its treads is not on the flight");
	}
	// Under the stairwell the feet are a storey off the slope and the flight is not entered.
	{
		ff::FloorFollow m;
		const ff::View v = m.update(door());
		check(v.level == 0 && v.reason == ff::Reason::kIndoors, "under the stairwell: not on the flight");
	}
	// A hotspot disabled by a fire clears by walking off the bottom of the flight, too: up to rung 4, back down off the foot, up again: rung 4 fires again.
	{
		ff::FloorFollow m;
		m.update(door());
		m.update(at(3));
		check(m.update(at(9)).level == 0, "back at the foot: 0");
		check(m.update(door()).level == 0, "off the bottom");
		m.update(at(9));
		check(m.update(at(3)).level == 1, "up again: the hotspot is hot");
	}
	// Re-entering the stairwell before clearing it boards disabled; the deck 18 u away clears it.
	{
		ff::FloorFollow m;
		m.update(door());
		m.update(at(3));
		m.update(deckNear());
		check(m.update(at(1)).level == 1, "not yet clear: no flip on rung 2");
		m.update(deckFar());
		check(m.update(at(1)).level == 0, "clear: rung 2 flips");
	}
}

void run()
{
	for (const Trace& tr : traces())
	{
		ff::FloorFollow m;
		for (size_t i = 0; i < tr.acts.size(); i++)
		{
			const Act& a = tr.acts[i];
			ff::View v;
			switch (a.kind)
			{
			case Act::kFrame: v = m.update(a.s); break;
			case Act::kStep: m.step(a.dir, a.top); v.level = m.shown(); v.reason = a.reason; break;
			case Act::kLoad: m.load(a.level, a.subject); v.level = m.shown(); v.reason = a.reason; break;
			}
			if (v.level != a.expect)
			{
				fprintf(stderr, "kfloor_test: FAIL %s act %zu (%s): view %d, expected %d\n", tr.name, i, a.note, v.level, a.expect);
				gFails++;
			}
			if (a.kind == Act::kFrame && v.reason != a.reason)
			{
				fprintf(stderr, "kfloor_test: FAIL %s act %zu (%s): reason %s, expected %s\n", tr.name, i, a.note, ff::reasonName(v.reason),
					ff::reasonName(a.reason));
				gFails++;
			}
		}
	}
	directChecks();
}

// Every reason has a name (the log line's `floor: view A -> B (reason)`).
void reasonNames()
{
	for (ff::Reason r : { ff::Reason::kPlayer, ff::Reason::kFlight, ff::Reason::kRoof, ff::Reason::kIndoors, ff::Reason::kOutdoors })
	{
		check(ff::reasonName(r) && ff::reasonName(r)[0] != '?', "every reason has a name");
	}
}
}

int main(int argc, char** argv)
{
	if (helpflag::wanted(argc, argv)) { return helpflag::print("kfloor_test: table-driven traces of the floor view model (world/floorfollow). No GL, no data, no window.\nusage: kfloor_test [--help]\nEnv: none.\n"); }
	run();
	reasonNames();
	if (gFails) { fprintf(stderr, "kfloor_test: %d failed\n", gFails); return 1; }
	printf("kfloor_test: ok\n");
	return 0;
}
