// RETIRED (kenshi-k16.2.584): the height-band floor model (kUpRungs / kDownRungs / kDeadRises, the stair latch, the cool-down). Not built.
#include "world/floorfollow.hpp"

#include <algorithm>
#include <cmath>

namespace ff
{
namespace
{
constexpr double kOnFlightRises = 1.5;	// "on a flight": within about 1.5 rises of its slope (review section 3)
// The hotspots (user 2026-11-30, kenshi-k16.2.538: "I click on the 4th rung from the top. I expect 4,3,2,1 rungs to auto-flip me to floor 1" and "The only visible
// stairs from this angle is 2 and 1. If I land on either of them, the floor should flip back to 0"; rungs counted from the top, inclusive). Rung n is the tread n - 1
// rises below the top tread (rung 1), its band half a rise either side. The up hotspot (floor 0 -> 1) is rungs 4..1: the feet above top - 3.5 rises. The down hotspot
// (floor 1 -> 0) is rungs 2..1: the feet between top - 1.5 rises and the dead band, which starts kDeadRises above the top tread (the deck's lip sits about 0.8 rise above
// it: user 14:08, "a VERY SMALL distance from the top is a non-activation": grazing the lip does not flip). A hotspot that fired is latched, disabled for that character,
// until it is kClearTreads treads clear of the stairwell's footprint.
constexpr double kUpRungs = 4.0;
constexpr double kDownRungs = 2.0;
constexpr double kDeadRises = 0.3;	// the dead band: half a rise below the deck's lip (the lip is ~0.8 rise over the top tread)
constexpr double kClearTreads = 3.0;	// "a few steps, clearing the stairwell": the feet this many treads outside the footprint re-arm the hotspot
}

const char* reasonName(Reason r)
{
	switch (r)
	{
	case Reason::kPlayer: return "player";
	case Reason::kFlight: return "flight";
	case Reason::kRoof: return "roof";
	case Reason::kIndoors: return "indoors";
	case Reason::kOutdoors: return "outdoors";
	}
	return "?";
}

// The flight the feet are on: beside two adjacent treads (their extent, 0.2 rise wider: the walkable surface runs a little past a drawn tread's edge; half a rise for a winding stair, whose bend carries the feet a hair past the pair's box) and
// within about 1.5 rises of the height interpolated between those two treads' centres. A character under the stairwell stands on the same footprint at a height
// a storey off the slope, and one on the deck beside it is outside the treads: neither is on the flight.
bool FloorFollow::onFlightOne(const Sample& s, const Flight& f)
{
	const double margin = kOnFlightRises * f.rise, edge = (f.winding ? 0.5 : 0.2) * f.rise;
	for (size_t j = 1; j < f.steps.size(); j++)
	{
		const Tread& a = f.steps[j - 1];
		const Tread& b = f.steps[j];
		if (s.pos[1] < std::min(a.y, b.y) - margin || s.pos[1] > std::max(a.y, b.y) + margin) { continue; }
		if (s.pos[0] < std::min(a.mnx, b.mnx) - edge || s.pos[0] > std::max(a.mxx, b.mxx) + edge ||
			s.pos[2] < std::min(a.mnz, b.mnz) - edge || s.pos[2] > std::max(a.mxz, b.mxz) + edge) { continue; }
		const double x = 0.5 * (a.mnx + a.mxx), z = 0.5 * (a.mnz + a.mxz);
		const double dx = 0.5 * (b.mnx + b.mxx) - x, dz = 0.5 * (b.mnz + b.mxz) - z;
		const double len2 = dx * dx + dz * dz;
		const double t = len2 > 1e-9 ? std::clamp(((s.pos[0] - x) * dx + (s.pos[2] - z) * dz) / len2, 0.0, 1.0) : 0.0;
		if (std::fabs(s.pos[1] - (a.y + t * ((double)b.y - a.y))) <= margin) { return true; }
	}
	return false;
}

int FloorFollow::onFlight(const Sample& s)
{
	if (!s.hasPos || !s.flights || s.flightCount <= 0) { return -1; }
	for (int i = 0; i < s.flightCount; i++) { if (onFlightOne(s, s.flights[i])) { return i; } }
	return -1;
}

// The hotspots' edges in the flight's local y (floor 1 is above them). upEdge: the up hotspot covers every height above it; the down hotspot covers downBottom..downTop.
double FloorFollow::upEdge(const Flight& f) { return (double)f.steps.back().y - (kUpRungs - 0.5) * f.rise; }
double FloorFollow::downBottom(const Flight& f) { return (double)f.steps.back().y - (kDownRungs - 0.5) * f.rise; }
double FloorFollow::downTop(const Flight& f) { return (double)f.steps.back().y + kDeadRises * f.rise; }

// A hotspot's fire: the side the feet's height asks for, from `side` (armed). Floor lower, feet on rungs 4..1: upper. Floor upper, feet on rungs 2..1 below the dead band: lower.
int FloorFollow::fireSide(const Flight& f, int side, double y)
{
	if (side == f.lower) { return y > upEdge(f) ? f.upper : side; }
	return y <= downTop(f) && y > downBottom(f) ? f.lower : side;
}

// Past the stairwell: outside the footprint by kClearTreads treads, or inside it at a height a storey off the flight (under the stairwell / over it).
bool FloorFollow::clearOf(const Sample& s, const Flight& f)
{
	float mnx = 1e30f, mxx = -1e30f, mnz = 1e30f, mxz = -1e30f;	// the treads' footprint
	for (const Tread& t : f.steps)
	{
		mnx = std::min(mnx, t.mnx); mxx = std::max(mxx, t.mxx);
		mnz = std::min(mnz, t.mnz); mxz = std::max(mxz, t.mxz);
	}
	const double dx = std::max({ (double)mnx - s.pos[0], 0.0, s.pos[0] - (double)mxx });
	const double dz = std::max({ (double)mnz - s.pos[2], 0.0, s.pos[2] - (double)mxz });
	const double d = std::hypot(dx, dz);
	return d > 0 ? d >= kClearTreads * f.tread : !onFlightOne(s, f);
}

void FloorFollow::resetLatch()
{
	latch_.on = false;
	latch_.building = -1;
	latch_.flight = -1;
	latch_.origin = 0;
	latch_.side = 0;
	latch_.disabled = false;
}

FloorFollow::Resolved FloorFollow::resolve(const Sample& s)
{
	// 1. On a flight of `building`: the stair latch. The building is this one, whatever the wire says.
	if (s.building >= 0)
	{
		// A frame without a position or without the flight's measurement cannot say it left: hold the latch's level.
		if (latch_.on && latch_.building == s.building && (!s.hasPos || !s.flights || s.flightCount <= 0))
		{
			return { latch_.building, latch_.side, Reason::kFlight };
		}
		const int fi = onFlight(s);
		if (fi >= 0)
		{
			const Flight& f = s.flights[fi];
			if (!latch_.on || latch_.building != s.building || latch_.flight != fi)
			{
				// Boarding. The origin is the floor the subject was settled on; first seen mid-flight: the wire floor. A hotspot this character fired and has
				// not walked clear of is still disabled: it boards on its floor and nothing fires.
				const bool fromSettled = settledValid_ && (settled_ == f.lower || settled_ == f.upper);
				const int origin = (fromSettled ? settled_ : s.wireFloor) == f.upper ? f.upper : f.lower;
				const bool cold = cool_.valid && cool_.building == s.building && cool_.flight == fi;
				latch_.on = true;
				latch_.building = s.building;
				latch_.flight = fi;
				latch_.origin = origin;
				latch_.disabled = cold;
				latch_.side = cold ? origin : fireSide(f, origin, s.pos[1]);	// a landing on a rung fires at once
				if (latch_.side != origin) { latch_.disabled = true; }
				if (!cold) { cool_ = Cool(); }
			}
			else if (!latch_.disabled)
			{
				const int side = fireSide(f, latch_.side, s.pos[1]);
				if (side != latch_.side) { latch_.side = side; latch_.disabled = true; }
			}
			else
			{
				// Disabled: no hotspot fires; the flight's ends show the floor they lead to (the deck above the dead band; the foot tread, or a few steps back down from the up hotspot, which walks away from it and re-arms).
				const double y = s.pos[1];
				if (latch_.side == f.lower && y > downTop(f)) { latch_.side = f.upper; }
				else if (latch_.side == f.upper && (y <= (double)f.steps.front().y + 0.1 * f.rise || y <= upEdge(f) - kClearTreads * f.rise))
				{
					latch_.side = f.lower;		// a few steps back down from the up hotspot, or at the flight's foot: walked away, the hotspot is hot again
					latch_.disabled = false;
				}
			}
			settled_ = latch_.side;
			settledValid_ = true;
			info_.on = true; info_.origin = latch_.origin; info_.side = latch_.side; info_.y = s.pos[1];
			info_.upperLine = downTop(f); info_.lowerLine = upEdge(f); info_.downBottom = downBottom(f);
			info_.fired = latch_.disabled;
			return { s.building, latch_.side, Reason::kFlight };
		}
	}
	if (latch_.on)	// it left the flight: the floor it left on is the one it is settled on now
	{
		settled_ = latch_.side;
		settledValid_ = true;
		if (latch_.disabled) { cool_ = { true, latch_.building, latch_.flight }; }	// the hotspot stays disabled until the feet are clear of the stairwell
	}
	resetLatch();
	if (cool_.valid)
	{
		if (s.building != cool_.building || cool_.flight >= s.flightCount) { if (s.hasPos || s.building < 0) { cool_ = Cool(); } }
		else if (s.hasPos && s.flights && clearOf(s, s.flights[cool_.flight])) { cool_ = Cool(); }
	}
	info_ = LatchInfo();
	// 2. On a roof deck: the wire's indoors bit clear and the client's roof test names a building: that building's top floor.
	if (!s.indoors && s.roof >= 0)
	{
		settled_ = s.roofFloor;
		settledValid_ = true;
		return { s.roof, s.roofFloor, Reason::kRoof };
	}
	// 3. Indoors on the wire.
	if (s.indoors && s.building >= 0)
	{
		settled_ = s.wireFloor;
		settledValid_ = true;
		return { s.building, s.wireFloor, Reason::kIndoors };
	}
	// 4. Outdoors.
	settled_ = 0;
	settledValid_ = true;
	return { -1, 0, Reason::kOutdoors };
}

View FloorFollow::update(const Sample& s)
{
	const bool follow = s.following && s.subject != 0 && s.known;
	if (!follow)
	{
		if (following_ || subject_ != 0)	// the follow ended (or the subject was lost): the player keeps the last shown level
		{
			level_ = shown_;	// the follow end keeps the last shown level (L5)
		}
		following_ = false;
		subject_ = 0;
		pairValid_ = false;
		settledValid_ = false;
		resetLatch();
		cool_ = Cool();
		shown_ = level_;
		return { level_, Reason::kPlayer, -1 };
	}
	if (subject_ != s.subject)
	{
		// A subject change: the stair latch belongs to the character that was followed before.
		pairValid_ = false;
		settledValid_ = false;
		resetLatch();
		cool_ = Cool();
		subject_ = s.subject;
	}
	following_ = true;
	const Resolved r = resolve(s);
	pairValid_ = true;
	pairBuilding_ = r.building;
	pairFloor_ = r.floor;
	shown_ = r.floor;
	return { shown_, r.reason, r.building };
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
	pairValid_ = false;
	settledValid_ = false;
	resetLatch();
	cool_ = Cool();
}
}
