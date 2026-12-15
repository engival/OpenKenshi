#pragma once
#include <cstdint>

// The floor view's one model (kenshi-k16.2.584 / kenshi-ffmi.128, user 2026-12-12 "Floor label = the original game's floor data"; the height-band
// model it replaces is in world/retired/floorfollow_height_bands.*). Pure: no GL, no mesh loading, no globals. Each frame the caller hands a sample
// (the followed character's wire state and the navmesh's floor label under its feet) and the model returns the level to show.
//
// Shown level while following = the label of the navmesh polygon under the feet (knav floorAt: floor 0.., -1 outdoors, plus the stair-top hotspot
// bit). The hotspot is the stairs pieces over the 70 % line, up to the landing; its polygons carry the UPPER floor's label. The direction rule,
// for the one followed character:
//   - stepping onto a hotspot polygon (from a non-hotspot one) whose floor number differs from the shown floor shows the number. The comparison is
//     against the floor the UI shows, not the previous polygon (user 2026-12-13). When the number equals the shown floor (coming down from the
//     landing), the feet's y is remembered and number - 1 shows only once the feet are kHotspotDrop (6 u) below it while still on hotspot polygons: a path
//     rounding the corner where the landing and the top hotspot polygon meet (landing -> hotspot -> landing at one height) fires nothing
//     (kenshi-k16.7.647, lead 2026-12-13). When the character has stopped (kStillSeconds) the drop needed is only kHotspotStopDrop (1 u): one tread
//     down and standing there shows the lower floor (kenshi-k16.2.584 round 8). The decision holds while the feet stay on hotspot polygons. With no previous polygon known: show the label;
//   - off the hotspot: show the label. Turning back mid-flight just follows the labels: no timers, no distances.
//   - debounce (user decision kenshi-k16.2.596, lead 2026-12-13): the rule above gives a candidate level each sample. A candidate that differs from the
//     shown level shows only once the feet are kFloorSettle from the point where that candidate started (3D straight line) with the candidate unchanged
//     all the way, or as soon as the character stops (feet still for kStillSeconds). A different candidate restarts the point; a return to the shown level
//     drops it. Not debounced: the follow start, a camera change, a gap in the navmesh (the wire's floor), anything without a previous polygon.
//   - a camera subject change resets the state (no previous polygon). No polygon near / tile not streamed: the wire's floor (indoors / roof / outdoors),
//     and the previous polygon is forgotten.
// Outdoors (label -1) is the outdoors view (level 0, or the roof deck's top floor when the wire says the subject is on one).
//
// Not following: the player's level alone (F2: it changes only when the player steps it). There is no manual level while following (user 2026-11-22,
// kenshi-k16.2.236.13 L4/L5): a floor step ends the follow, so the caller (host floor_step) drops the camera lock first and step() sets the player's level.
//   R / F / the diamond                    player's level = the stepped level (the caller has ended follow)
//   subject changes                        reset the hotspot state
//   follow ends or the subject is lost     player's level = the last shown level
//   load                                   player's level = saved
namespace ff
{
	// How far (u) the feet must go down inside a hotspot entered from the landing before number - 1 shows. 6 u: the Hub bar path to the west landing dips 3.2 u onto the top hotspot polygon and back (kenshi-k16.2.584 round 7); real descents drop 5+ u within a few samples. Playtest-tunable (MINE; lead default 2026-12-13).
	constexpr float kHotspotDrop = 6.0f;
	// The same drop (u) when the character has stopped (the 0.5 s sim-time stop below): a character that walks one tread down from the landing and stands there must see the
	// lower floor (user's rule, kenshi-k16.2.236.8.4.2; lead round 8 of kenshi-k16.2.584). A stop on the landing-level corner, under 1 u, still does nothing. MINE, playtest-tunable.
	constexpr float kHotspotStopDrop = 1.0f;

	// How far (u) the feet must go from where a new candidate level started before it shows (kenshi-k16.2.596, user decision option 1; MINE, playtest-tunable).
	constexpr float kFloorSettle = 3.0f;
	// A candidate commits at once when the feet have been still this long (s): a character that stops 2 u past a line must not keep the old floor.
	constexpr double kStillSeconds = 0.5;

	struct Sample
	{
		bool following = false;				// the camera follows a character this frame
		uint64_t subject = 0;				// the camera subject
		bool known = false;					// the wire knows the subject (it is in the decoder)
		int building = -1;					// the building the wire (or the roof test) names, -1 none: reported back in the View
		int wireFloor = 0;					// the wire's floor for the subject
		bool indoors = false;				// the wire's indoors bit
		int roof = -1;						// the client's roof deck test: the building whose deck the subject is on, -1 none
		int roofFloor = 0;					// that building's top floor
		bool nav = false;					// the navmesh has a polygon under the feet this frame (navFloor / navHot valid)
		int navFloor = -1;					// its floor label: 0.. a floor, -1 outdoors
		bool navHot = false;				// it is a stair-top hotspot polygon
		float feetX = 0, feetZ = 0;			// the feet's world x / z, for the settle distance
		double time = 0;					// SIM seconds (the render tick / 20; it does not advance while the sim stalls), for the stillness rule (0 = unknown: the stop rule never fires)
		float feetY = 0;					// the feet's height (world y), for the hotspot drop confirmation
	};

	enum class Reason : uint8_t
	{
		kPlayer,	// not following: the player's level
		kLabel,		// following: the polygon's label
		kHotspot,	// following, on a hotspot entered from its landing: label - 1
		kRoof,		// following, the navmesh says outdoors and the wire a roof deck
		kWire,		// following, no polygon: the wire's floor (indoors)
		kOutdoors,	// following, outdoors
	};
	const char* reasonName(Reason r);	// "player", "label", "hotspot", "roof", "wire", "outdoors"

	struct View
	{
		int level = 0;			// the level to show
		Reason reason = Reason::kPlayer;
		int building = -1;		// the building the level belongs to, -1 none (outdoors, or not following)
	};

	class FloorFollow
	{
	public:
		View update(const Sample& s);
		View decide(const Sample& s);
		void setDebounce(bool on) { debounce_ = on; }	// off: the rule alone (kfloor_test's rule traces)	// the rule alone, before the debounce
		// R / F / the diamond: the player's level = the shown one stepped, clamped to [0, top]. While following, the caller ends the follow with it.
		void step(int dir, int top);
		// A save load or a scene reset: the saved level becomes the player's; a restored subject is followed again from the next sample.
		void load(int level, uint64_t subject);

		int shown() const { return shown_; }			// the last level update returned
		int playerLevel() const { return level_; }		// the player's own level (what the view keeps when the follow ends)
		int autoFloor() const { return following_ ? shown_ : -1; }	// the subject's resolved floor (-1: not following)
		uint64_t subject() const { return subject_; }

		// The last frame's navmesh reading and decision, for the trace and the F12 sidecar's floor line.
		struct Info
		{
			bool valid = false;				// a polygon was under the feet
			int label = -1;					// its floor label (-1 outdoors)
			bool hot = false;				// it is a hotspot polygon
			bool down = false;				// inside a hotspot entered from its landing (shows label - 1)
		};
		const Info& info() const { return info_; }

	private:
		int level_ = 3;			// the player's level (visible_'s start)
		int shown_ = 3;			// the last level returned
		bool following_ = false;
		uint64_t subject_ = 0;
		bool prevValid_ = false;	// the previous frame had a polygon
		bool prevHot_ = false;
		bool down_ = false;		// inside a hotspot, entered from its landing and confirmed (shows label - 1)
		bool debounce_ = true;
		int pendCand_ = -1;		// the debounce: the candidate level being waited on (-1 none)
		float pendPos_[3] = {};	// where it started
		float lastPos_[3] = {};	// the feet last sample, for stillness
		double stillSince_ = -1;	// time the feet stopped moving (-1 moving)
		bool stopped_ = false;		// still for kStillSeconds (read before the rule; the hotspot confirms at kHotspotStopDrop then)
		bool pending_ = false;	// inside a hotspot entered from its landing, the drop not yet confirmed
		float entryY_ = 0;		// the feet's y on entering it
		Info info_;
		void forget();
	};
}
