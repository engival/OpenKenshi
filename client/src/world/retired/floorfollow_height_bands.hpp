// RETIRED (kenshi-k16.2.584): the height-band floor model (kUpRungs / kDownRungs / kDeadRises, the stair latch, the cool-down). Not built.
#pragma once
#include <cstdint>
#include <vector>

// The floor view's one model (kenshi-k16.2.236.9, fable review section 3; migration step 2, kenshi-k16.2.236.11). The client used to
// show a level written by five edge-triggered rules (WorldBuildings::updateFocus: a snap on engage, an auto threshold, a stair
// hotspot, R / F and a load); each fired once on an event and a missed or misread event was never corrected. This is its
// replacement, pure: no GL, no mesh loading, no globals. Each frame the caller hands a sample (the followed character's wire state,
// its sim position and the flights of the building that position is measured in) and the model returns the level to show. The
// events arrive as calls (R / F, engage, load) or as transitions of the samples (a subject change, the auto pair moving, the follow
// ending).
//
// Shown level while following = the subject's resolved floor, every frame (L3). Not following: the player's level alone (F2: it changes
// only when the player steps it). No rule fires once and is then trusted: a wrong frame of input is corrected by the next one.
// There is no manual level while following (user 2026-11-22, kenshi-k16.2.236.13 L4/L5): a floor step ends the follow, so the caller
// (host floor_step) drops the camera lock first and step() sets the player's level; the next sample is not following.
//
// Events:
//   R / F / the diamond                                                     player's level = the stepped level (the caller has ended follow)
//   subject changes                                                         reset the stair latch
//   follow ends or the subject is lost                                      player's level = the last shown level; no write after
//   load                                                                    player's level = saved
//
// The auto floor (the subject's building and floor), in a fixed order, from the subject's sim position only:
//   1. on a flight of the sample's building: the stair latch (the building is that one, whatever the wire says)
//   2. on a roof deck (the wire's indoors bit clear and the client's roof test names a building): that building's top floor
//   3. indoors on the wire: (building, wire floor)
//   4. outdoors: (none, 0)
//
// The stair latch (review section 3): "on a flight" means the feet are within about 1.5 rises of the height interpolated between the
// two adjacent treads they are beside (so a winding stair is followed around its bends). That one test replaces the old
// footprint test, zone rect and height band: a character under the stairwell or on the deck beside it is not on the flight. When the
// subject boards a flight, origin = the floor it was settled on (first seen mid-flight: the wire floor). The hotspots are the user's rules
// (2026-11-30, kenshi-k16.2.538), rungs counted from the top tread (rung 1), inclusive, rung n = the tread n - 1 rises below the top: from the lower
// floor, a landing on rung 4, 3, 2 or 1 flips the view to the upper floor; from the upper floor, a landing on rung 2 or 1 flips it to the lower, except in
// the dead band at the lip (about half a rise below the deck's edge: grazing the stairwell's top does not flip). The character that fired a hotspot is latched
// to it: it is disabled for that character until it has walked a few treads clear of the stairwell's footprint (on the deck, or off the bottom), also after it
// left the flight. A hotspot disabled shows the floor the feet are on (the deck end of the flight: the upper, its foot: the lower). When the subject leaves
// the flight, the floor it left on becomes settled.
//
// What the model does not take, on purpose: the client's roof box test and its wire-key fallback stay in WorldBuildings (the sample
// says which building, if any, the roof rule names), and the flight measurement stays in WorldBuildings::stairTopStep. The wire's
// floor is used only where the review says: the origin of a character first seen mid-flight, and indoors resolution.
namespace ff
{
	// One full-width tread in the building's local mesh units (the frame WorldBuildings::toLocal gives its measurement): its height and its x/z extent.
	struct Tread
	{
		float y, mnx, mxx, mnz, mxz;
	};
	// One staircase: its full-width treads ordered from the foot to the top (a winding or spiral stair turns between them, so the slope is
	// read tread to tread, not foot to top), one tread's average run and one riser's height, and the floors it joins.
	struct Flight
	{
		std::vector<Tread> steps;
		float tread = 0, rise = 0;			// one tread's run and one riser's height
		int lower = 0, upper = 1;			// the floors the flight joins
		bool winding = false;				// the treads turn through more than a quarter turn (a spiral): the pair boxes of a bend sit a hair off the walked line
		int added = 0;						// treads at the top that came from the interior meshes beside the staircase's own (WorldBuildings::stairTopStep), for the log
	};

	// A frame's sample. building is the building pos and flights are measured in: the caller's pick, the model's latched flight
	// building while it is on a flight (latchBuilding()), else the wire's building, else the roof's. -1 = none. pos is the
	// subject's sim position in that building's local mesh units, never its drawn (interpolated) one: x, z are the wire's, y is the standing
	// ray's ground under them since kenshi-k16.2.344 (SimView::simPos stores it), so the rule compares the drawn feet height.
	struct Sample
	{
		bool following = false;				// the camera follows a character this frame
		uint64_t subject = 0;				// the camera subject
		bool known = false;					// the wire knows the subject (it is in the decoder)
		bool hasPos = false;				// its sim position is known this frame
		int building = -1;					// the building pos and flights are measured in, -1 none
		int wireFloor = 0;					// the wire's floor for the subject
		bool indoors = false;				// the wire's indoors bit (in an interior and under a ceiling)
		int roof = -1;						// the client's roof deck test: the building whose deck the subject is on, -1 none
		int roofFloor = 0;					// that building's top floor
		double pos[3] = {};					// the subject's sim position, building-local mesh units
		const Flight* flights = nullptr;	// building's flights (from WorldBuildings::stairTopStep), null = none measured
		int flightCount = 0;
	};

	enum class Reason : uint8_t
	{
		kPlayer,	// not following: the player's level
		kFlight,	// following, on a staircase: the stair latch
		kRoof,		// following, on a roof deck
		kIndoors,	// following, indoors on the wire
		kOutdoors,	// following, outdoors
	};
	const char* reasonName(Reason r);	// "player", "flight", "roof", "indoors", "outdoors"

	struct View
	{
		int level = 0;			// the level to show
		Reason reason = Reason::kPlayer;
		int building = -1;		// the building the level belongs to, -1 none (outdoors, or not following)
	};

	class FloorFollow
	{
	public:
		// One frame: the shown level and why. Subject changes, the auto pair moving and the follow ending are read from the samples.
		View update(const Sample& s);
		// R / F / the diamond: the player's level = the shown one stepped, clamped to [0, top] (the caller's FloorStatus::top, 3 when
		// nothing is sliced or peeked). While following, the caller ends the follow with it: the next update is the free level.
		void step(int dir, int top);
		// A save load or a scene reset: the saved level becomes the player's; a restored subject is followed again from the next sample.
		void load(int level, uint64_t subject);

		int shown() const { return shown_; }			// the last level update returned
		int playerLevel() const { return level_; }		// the player's own level (what the view keeps when the follow ends)
		int autoFloor() const { return following_ && pairValid_ ? pairFloor_ : -1; }	// the subject's resolved floor (-1: not following)
		uint64_t subject() const { return subject_; }	// the subject the latch belongs to (0: none)
		int latchBuilding() const { return latch_.building; }	// the building whose flight the subject is on, -1 none (the next sample's frame)

		// The latch as of the last update, for the trace and the F12 sidecar's floor line (kenshi-k16.2.236.8.4.3).
		struct LatchInfo
		{
			bool on = false, fired = false;	// on a flight; fired: the hotspot fired (or is still cold from a walk that did not clear the stairwell): disabled for this character
			int origin = 0, side = 0;
			double y = 0, upperLine = 0, lowerLine = 0, downBottom = 0;	// the feet's local y; the down hotspot's top (the dead band's edge) and bottom; the up hotspot's lower edge
		};
		const LatchInfo& latchInfo() const { return info_; }

	private:
		struct Resolved
		{
			int building = -1, floor = 0;
			Reason reason = Reason::kOutdoors;
		};
		Resolved resolve(const Sample& s);
		static int onFlight(const Sample& s);		// the flight the feet are on, -1 none
		static bool onFlightOne(const Sample& s, const Flight& f);
		static double upEdge(const Flight& f);		// the up hotspot (rungs 4..1): feet above this
		static double downBottom(const Flight& f);	// the down hotspot (rungs 2..1): feet above this ...
		static double downTop(const Flight& f);		// ... and at or below this (above it is the dead band at the lip)
		static int fireSide(const Flight& f, int side, double y);	// the level an armed hotspot gives the feet
		static bool clearOf(const Sample& s, const Flight& f);		// the feet are a few steps clear of the stairwell
		void resetLatch();

		int level_ = 3;			// the player's level (visible_'s start)
		int shown_ = 3;			// the last level returned
		bool following_ = false;			// the last sample followed
		uint64_t subject_ = 0;				// the last followed subject
		bool pairValid_ = false;			// pair{,_Building,_Floor} holds the last frame's auto pair
		int pairBuilding_ = -1, pairFloor_ = 0;
		bool settledValid_ = false;			// settled_ is the floor the subject was settled on (the next flight's origin)
		int settled_ = 0;
		LatchInfo info_;
		struct Latch
		{
			bool on = false;
			int building = -1, flight = -1;
			int origin = 0, side = 0;	// the floor it boarded from, and the level the latch shows now
			bool disabled = false;		// the hotspot fired for this character: no more flips on this flight
		} latch_;
		struct Cool	// a fired hotspot's flight, disabled until the character walks clear of it (after it left the flight)
		{
			bool valid = false;
			int building = -1, flight = -1;
		} cool_;
	};
}
