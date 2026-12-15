// The floor view model's traces (floorfollow.hpp; kenshi-k16.2.584, kenshi-ffmi.128): no GL, no data, no window. Each trace is a sequence of navmesh
// samples (floor label + hotspot bit) of one followed character; the shown level of every frame is asserted, and so is the number of changes
// (one shown-floor change per crossing: no flap).
//   kfloor_test   exit 0 and "kfloor_test: ok" when every trace holds
#include "app/helpflag.hpp"
#include <cstdint>
#include <cstdio>
#include <vector>

#include "world/floorfollow.hpp"

namespace
{
int gFails = 0;
void check(bool ok, const char* what)
{
	if (!ok) { fprintf(stderr, "kfloor_test: FAIL %s\n", what); gFails++; }
}

constexpr uint64_t kA = 41188, kB = 41190;

// A following frame on a polygon: label (-1 outdoors), hotspot bit.
ff::Sample poly(int label, bool hot, uint64_t subject = kA, float y = 0)
{
	ff::Sample s;
	s.following = true;
	s.subject = subject;
	s.known = true;
	s.building = 1;
	s.indoors = label >= 0;
	s.wireFloor = label < 0 ? 0 : label;
	s.nav = true;
	s.navFloor = label;
	s.navHot = hot;
	s.feetY = y;
	return s;
}
ff::Sample noPoly(bool indoors, int wireFloor)
{
	ff::Sample s = poly(0, false);
	s.nav = false;
	s.indoors = indoors;
	s.wireFloor = wireFloor;
	return s;
}

struct Frame { ff::Sample s; int expect; };

// Runs the frames through one model; returns the number of shown-level changes.
int run(const char* name, const std::vector<Frame>& frames, int = 0)
{
	ff::FloorFollow m;
	m.setDebounce(false);	// the rule alone; the debounce has its own traces below
	int last = frames.empty() ? 0 : frames[0].expect, changes = 0, i = 0;
	for (const Frame& f : frames)
	{
		const ff::View v = m.update(f.s);
		char b[160];
		snprintf(b, sizeof b, "%s frame %d: shown %d, want %d", name, i, v.level, f.expect);
		check(v.level == f.expect, b);
		if (v.level != last) { changes++; last = v.level; }
		i++;
	}
	return changes;
}
}

int main(int argc, char** argv)
{
	if (helpflag::wanted(argc, argv)) { return helpflag::print("kfloor_test: table-driven traces of the floor view model (world/floorfollow): navmesh label + hotspot direction rule. No GL, no data, no window.\nusage: kfloor_test [--help]\nEnv: none.\n"); }
	// A two-storey stair: foot below the 70 % line (label 0), the hotspot over it (label 1, hot), the landing (label 1).
	// Climb: from below, the hotspot shows the label (the upper floor) from its first polygon.
	check(run("climb", { {poly(0, false), 0}, {poly(0, false), 0}, {poly(1, true), 1}, {poly(1, true), 1}, {poly(1, false), 1}, {poly(1, false), 1} }) == 1, "climb: one change");
	// Descent from the landing: entering the hotspot shows label - 1 and keeps it across hotspot polygons; the polygons below keep the lower floor.
	// The hotspot is entered at y 100; number - 1 shows once the feet are kHotspotDrop (6 u) below that.
	auto P = [](int l, bool h, float y) { return poly(l, h, kA, y); };
	check(run("descent", { {P(1, false, 100), 1}, {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 98), 1}, {P(1, true, 95), 1}, {P(1, true, 93.9f), 0}, {P(1, true, 92), 0}, {P(0, false, 90), 0} }) == 1, "descent: one change, after 6 u");
	// The corner: landing -> hotspot at the same height -> landing: nothing fires.
	check(run("corner", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 99.5f), 1}, {P(1, false, 100), 1}, {P(1, false, 100), 1} }) == 0, "corner: no change");
	// The corner dip (kenshi-k16.2.584 round 7): the path to the west landing dips 3.5 u onto the hotspot and climbs back onto the landing: no change.
	check(run("dip 3.5", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 96.5f), 1}, {P(1, true, 99), 1}, {P(1, false, 100), 1} }) == 0, "3.5 u dip on the hotspot and back: no change");
	// A turn-back before 6 u: down 2 u, back to the landing: no change.
	check(run("turnback early", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 98), 1}, {P(1, true, 100), 1}, {P(1, false, 100), 1} }) == 0, "turn-back before 6 u: no change");
	// Past 6 u the decision holds, and a turn-back to the landing follows the label.
	check(run("turnback late", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 93), 0}, {P(1, true, 99), 0}, {P(1, false, 100), 1} }) == 2, "turn-back after 6 u: two changes");
	// Turn-back mid-flight, going down: into the hotspot (lower floor), back up to the landing (upper floor): one change per crossing.
	check(run("turnback down", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 93), 0}, {P(1, false, 100), 1}, {P(1, false, 100), 1} }) == 2, "turn-back down: two changes");
	// Turn-back mid-flight, going up: onto the hotspot (upper), back below the line (lower), up again (upper).
	check(run("turnback up", { {poly(0, false), 0}, {poly(1, true), 1}, {poly(0, false), 0}, {poly(1, true), 1}, {poly(1, false), 1} }) == 3, "turn-back up: three changes");
	// Re-entering the hotspot from the landing decides again: down, up to the landing, down.
	check(run("re-entry", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 93), 0}, {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 93), 0} }) == 3, "re-entry: three changes");
	// The first polygon the model sees is a hotspot (no previous polygon): the label.
	check(run("first poly", { {poly(1, true), 1}, {poly(1, true), 1} }, 1) == 0, "first polygon: label");
	// A hotspot polygon next to a hotspot of the same label through no landing: from a hotspot, no re-decision (stays down).
	check(run("inside", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 93), 0}, {P(1, true, 92), 0} }) == 1, "inside the region: no re-decision");
	// A second storey: the 1 -> 2 stair's polygons below the line are label 1, its hotspot label 2.
	check(run("storey 2", { {poly(2, false), 2}, {P(2, true, 100), 2}, {P(2, true, 93), 1}, {poly(1, false), 1}, {poly(2, true), 2}, {poly(2, false), 2} }, 2) == 2, "second storey");

	// The number is compared with the shown floor (user 2026-12-13): down the hotspot to floor 0, off it below the line, then up onto the hotspot (number 1, shown 0): the number.
	check(run("shown compare", { {P(1, false, 100), 1}, {P(1, true, 100), 1}, {P(1, true, 93), 0}, {poly(0, false), 0}, {poly(1, true), 1}, {poly(1, false), 1} }) == 2, "stepping onto a hotspot: number - 1 only when it equals the shown floor");


	// The debounce (kenshi-k16.2.596): a candidate shows after kFloorSettle (3 u) of feet travel from where it started, or when the feet stop for 0.5 s.
	{
		auto at = [](int label, float x, double t, bool hot = false) { ff::Sample s = poly(label, hot, kA, 0); s.feetX = x; s.time = t; return s; };
		// Jitter across a border shorter than 3 u: no change, and a return to the shown level drops the candidate.
		{
			ff::FloorFollow m;
			check(m.update(at(0, 0, 1)).level == 0, "db: start");
			check(m.update(at(0, 1, 1.1)).level == 0, "db: walking");
			int shownChanges = 0, last = 0;
			const int labels[] = { 1, 0, 1, 0, 1, 0 };
			for (int i = 0; i < 6; i++) { const int l = m.update(at(labels[i], 2 + 0.4f * i, 1.2 + 0.1 * i)).level; if (l != last) { shownChanges++; last = l; } }
			check(shownChanges == 0, "db: jitter across a border shorter than 3 u shows nothing");
		}
		// A real crossing: the candidate starts at x 2, shows at x >= 5 (3 u on).
		{
			ff::FloorFollow m;
			m.update(at(0, 0, 1)); m.update(at(0, 1, 1.1));
			check(m.update(at(1, 2, 1.2)).level == 0, "db: crossing, candidate starts");
			check(m.update(at(1, 4.9f, 1.3)).level == 0, "db: 2.9 u: not yet");
			check(m.update(at(1, 5.1f, 1.4)).level == 1, "db: 3.1 u: the new floor");
			check(m.update(at(1, 6, 1.5)).level == 1, "db: holds");
		}
		// A different candidate restarts the start point.
		{
			ff::FloorFollow m;
			m.update(at(0, 0, 1)); m.update(at(0, 1, 1.1));
			m.update(at(1, 2, 1.2));
			check(m.update(at(2, 4, 1.3)).level == 0, "db: another candidate restarts");
			check(m.update(at(2, 6.5f, 1.4)).level == 0, "db: 2.5 u from the restart: not yet");
			check(m.update(at(2, 7.1f, 1.5)).level == 2, "db: 3.1 u from the restart");
		}
		// A stop at 2 u past the line: the candidate shows once the feet have been still 0.5 s.
		{
			ff::FloorFollow m;
			m.update(at(0, 0, 1)); m.update(at(0, 1, 1.1));
			m.update(at(1, 2, 1.2));
			check(m.update(at(1, 4, 1.3)).level == 0, "db: 2 u past the line, moving");
			check(m.update(at(1, 4, 1.5)).level == 0, "db: just stopped");
			check(m.update(at(1, 4, 1.9)).level == 0, "db: still 0.4 s");
			check(m.update(at(1, 4, 2.0)).level == 1, "db: still 0.5 s: commits");
		}
		// A sim stall: the feet frozen and the sim time not advancing (the same time every frame) never commits, however many frames pass.
		{
			ff::FloorFollow m;
			m.update(at(0, 0, 1)); m.update(at(0, 1, 1.1));
			m.update(at(1, 2, 1.2));
			int shown = 0;
			for (int i = 0; i < 200; i++) { shown = m.update(at(1, 4, 1.3)).level; }
			check(shown == 0, "db: a stalled sim (time frozen) does not commit a still candidate");
			check(m.update(at(1, 4, 1.9)).level == 1, "db: the sim moves on, still 0.6 s of sim time: commits");
		}
		// The stop rule cuts the hotspot drop (kenshi-k16.2.584 round 8): landing, onto the hotspot at y 100, then a stop at a given y for 0.6 s of sim time.
		{
			auto atY = [](int label, bool hot, float y, double t) { ff::Sample s = poly(label, hot, kA, y); s.feetX = 0; s.feetZ = 0; s.time = t; return s; };
			auto stopAt = [&](float y, bool moveFirst) {
				ff::FloorFollow m;
				m.update(atY(1, false, 100, 1.0)); m.update(atY(1, false, 100, 1.1));
				m.update(atY(1, true, 100, 1.2));
				if (moveFirst) { m.update(atY(1, true, 98, 1.3)); }
				int lv = 1;
				for (int i = 0; i < 40; i++) { lv = m.update(atY(1, true, y, 1.4 + 0.05 * i)).level; }	// 2 s of sim time still at y
				return lv;
			};
			check(stopAt(96.4f, true) == 0, "stop: 3.6 u under the entry, stopped: the lower floor");
			check(stopAt(99.5f, true) == 1, "stop: 0.5 u under the entry, stopped: nothing");
			check(stopAt(98.9f, false) == 0, "stop: just over 1 u under the entry, stopped: the lower floor");
			// While moving, 3.5 u down and back is still nothing (the 6 u drop).
			ff::FloorFollow m;
			m.update(atY(1, false, 100, 1.0)); m.update(atY(1, true, 100, 1.1));
			bool changed = false;
			const float ys[] = { 99, 98, 97, 96.5f, 97, 98, 99, 100 };
			for (int i = 0; i < 8; i++) { ff::Sample q = atY(1, true, ys[i], 1.2 + 0.05 * i); q.feetX = (float)i * 0.4f; changed |= m.update(q).level != 1; }
			check(!changed, "moving: a 3.5 u dip on the hotspot: no change");
		}
		// A subject change and a gap show at once (no previous polygon).
		{
			ff::FloorFollow m;
			m.update(at(0, 0, 1)); m.update(at(0, 1, 1.1));
			ff::Sample b = at(1, 1, 1.2); b.subject = kB;
			check(m.update(b).level == 1, "db: a camera change shows at once");
		}
	}
	// Camera change mid-stairs: the new subject starts with no previous polygon, so a hotspot polygon shows its label.
	{
		ff::FloorFollow m;
		m.setDebounce(false);
		check(m.update(poly(1, false, kA)).level == 1, "camera: A on the landing");
		check(m.update(poly(1, true, kA, 0)).level == 1, "camera: A enters the hotspot");
		check(m.update(poly(1, true, kA, -7)).level == 0, "camera: A down the hotspot");
		check(m.update(poly(1, true, kB)).level == 1, "camera: B first sees the hotspot: label");
		check(m.update(poly(1, true, kB)).level == 1, "camera: B stays");
		check(m.update(poly(1, true, kA)).level == 1, "camera: back to A: reset, label");
	}
	// No polygon near: the wire's floor, and the previous polygon is forgotten.
	{
		ff::FloorFollow m;
		m.setDebounce(false);
		check(m.update(poly(1, false)).level == 1, "gap: landing");
		check(m.update(noPoly(true, 1)).level == 1, "gap: wire floor");
		check(m.update(poly(1, true)).level == 1, "gap: the hotspot after a gap shows its label");
		check(m.update(noPoly(false, 0)).level == 0, "gap: wire outdoors");
	}
	// Outdoors label: level 0; a roof deck: the building's top floor.
	{
		ff::FloorFollow m;
		m.setDebounce(false);
		check(m.update(poly(-1, false)).level == 0, "outdoors");
		ff::Sample roof = poly(-1, false);
		roof.roof = 1; roof.roofFloor = 2; roof.indoors = false;
		const ff::View v = m.update(roof);
		check(v.level == 2 && v.reason == ff::Reason::kRoof, "roof deck");
	}
	// Not following: the player's level; a step sets it; the follow end keeps the last shown level.
	{
		ff::FloorFollow m;
		m.setDebounce(false);
		ff::Sample s;
		check(m.update(s).level == 3, "free: the start level");
		check(m.update(poly(1, false)).level == 1, "follow starts");
		s.following = false;
		check(m.update(s).level == 1, "follow ends: keeps the shown level");
		m.step(1, 3);
		check(m.update(s).level == 2, "step up");
		m.load(0, 0);
		check(m.update(s).level == 0, "load");
	}
	if (gFails == 0) { puts("kfloor_test: ok"); }
	return gFails ? 1 : 0;
}
