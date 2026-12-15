#include "world/floorfollow.hpp"

#include <algorithm>
#include <cmath>

namespace ff
{
const char* reasonName(Reason r)
{
	switch (r)
	{
	case Reason::kPlayer: return "player";
	case Reason::kLabel: return "label";
	case Reason::kHotspot: return "hotspot";
	case Reason::kRoof: return "roof";
	case Reason::kWire: return "wire";
	case Reason::kOutdoors: return "outdoors";
	}
	return "?";
}

void FloorFollow::forget()
{
	prevValid_ = false;
	prevHot_ = false;
	down_ = false;
	pending_ = false;
	pendCand_ = -1;
	stillSince_ = -1;
	stopped_ = false;
	info_ = Info();
}

// The debounce (kenshi-k16.2.596): wraps the rule. A candidate differing from the shown level waits for kFloorSettle of feet travel or a stop.
View FloorFollow::update(const Sample& s)
{
	const bool wasFollowing = following_ && subject_ == s.subject;
	const bool hadPoly = prevValid_;
	const int before = shown_;
	// The stop (feet still for kStillSeconds of sim time) is read before the rule: a hotspot entered from the landing confirms at kHotspotStopDrop on a stop.
	{
		const float q[3] = { s.feetX, s.feetY, s.feetZ };
		const float mv0 = std::hypot(std::hypot(q[0] - lastPos_[0], q[1] - lastPos_[1]), q[2] - lastPos_[2]);
		if (!s.nav || mv0 > 0.05f) { stillSince_ = -1; } else if (stillSince_ < 0) { stillSince_ = s.time; }
		stopped_ = debounce_ && s.time > 0 && stillSince_ >= 0 && s.time - stillSince_ >= kStillSeconds;
		for (int i = 0; i < 3; i++) { lastPos_[i] = q[i]; }
	}
	View v = decide(s);
	if (!debounce_) { return v; }
	if (v.reason == Reason::kPlayer || !wasFollowing || !hadPoly || !s.nav) { pendCand_ = -1; stillSince_ = -1; lastPos_[0] = s.feetX; lastPos_[1] = s.feetY; lastPos_[2] = s.feetZ; return v; }
	const float p[3] = { s.feetX, s.feetY, s.feetZ };
	if (v.level == before) { pendCand_ = -1; return v; }
	if (pendCand_ != v.level) { pendCand_ = v.level; for (int i = 0; i < 3; i++) { pendPos_[i] = p[i]; } }
	const float d = std::hypot(std::hypot(p[0] - pendPos_[0], p[1] - pendPos_[1]), p[2] - pendPos_[2]);
	if (d >= kFloorSettle || stopped_) { pendCand_ = -1; return v; }
	shown_ = before;	// keep the old level
	v.level = before;
	return v;
}

View FloorFollow::decide(const Sample& s)
{
	const bool follow = s.following && s.subject != 0 && s.known;
	if (!follow)
	{
		if (following_ || subject_ != 0) { level_ = shown_; }	// the follow end keeps the last shown level (L5)
		following_ = false;
		subject_ = 0;
		forget();
		shown_ = level_;
		return { level_, Reason::kPlayer, -1 };
	}
	if (subject_ != s.subject)
	{
		forget();	// a camera change: no previous polygon
		subject_ = s.subject;
	}
	following_ = true;

	if (!s.nav)	// outside the streamed tiles / no polygon near: the wire's floor, and nothing remembered of the polygons
	{
		forget();
		if (!s.indoors && s.roof >= 0) { shown_ = s.roofFloor; return { shown_, Reason::kRoof, s.roof }; }
		if (s.indoors && s.building >= 0) { shown_ = s.wireFloor; return { shown_, Reason::kWire, s.building }; }
		shown_ = 0;
		return { 0, Reason::kOutdoors, -1 };
	}

	// The direction rule. Entering a hotspot polygon decides once; the decision holds while the feet stay on hotspot polygons.
	if (s.navHot)
	{
		if (!prevHot_)	// entering: a number equal to the floor the UI shows waits for the drop; any other number shows itself
		{
			down_ = false;
			pending_ = prevValid_ && s.navFloor >= 0 && shown_ == s.navFloor;
			entryY_ = s.feetY;
		}
		if (pending_ && entryY_ - s.feetY >= (stopped_ ? kHotspotStopDrop : kHotspotDrop)) { pending_ = false; down_ = true; }
	}
	else { down_ = false; pending_ = false; }
	prevValid_ = true;
	prevHot_ = s.navHot;
	info_ = { true, s.navFloor, s.navHot, down_ };

	if (s.navFloor < 0)	// the navmesh says outdoors: the existing outdoors view (a roof deck is the building's top floor)
	{
		if (!s.indoors && s.roof >= 0) { shown_ = s.roofFloor; return { shown_, Reason::kRoof, s.roof }; }
		shown_ = 0;
		return { 0, Reason::kOutdoors, -1 };
	}
	shown_ = down_ ? s.navFloor - 1 : s.navFloor;
	return { shown_, down_ ? Reason::kHotspot : Reason::kLabel, s.building };
}

void FloorFollow::step(int dir, int top)
{
	// From the floor the player sees, clamped to the building's top (the old stepFloor's rule). A following caller has ended the follow (L4/L5):
	// the stepped level is the player's, and the next sample, not following, keeps it.
	top = std::max(top, 0);
	level_ = std::clamp(std::min(shown_, top) + dir, 0, top);
	shown_ = level_;
}

void FloorFollow::load(int level, uint64_t subject)
{
	level_ = std::clamp(level, 0, 3);
	shown_ = level_;
	subject_ = subject;
	forget();
}
}
