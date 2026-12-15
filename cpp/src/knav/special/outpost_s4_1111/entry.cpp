// Outpost s-IV, BUILDING record 1111-gamedata.base (its meshes are named bravo-*.mesh; older comments and logs call it the "bravo tech tower").
// Placed at Heft 46,16 and 47,16 among others; every placement takes this entry, ruins excepted.
#include "../special.hpp"

namespace knav::special
{

extern const SpecialBuilding kOutpostS4;
const SpecialBuilding kOutpostS4 = {
	"1111-gamedata.base", "bravo tech tower",
	// ring wall: 19 wall boxes on an 18-sided layout round a drawn wall of about 50 sides (outer face r 140 .. 142 u, inner 137 .. 138 u), and a
	// floor plate with a 0.12 u bevel under the wall (rings at 138 and 147 u). What the boxes leave of the bevel is slivers either side.
	RingWallSpec{ 8.5, 4.5, 48 },
	// first floor: drawn wall inner face r 84.5 .. 85.8 u, outer skirt out to 106 u (bravo-upper.mesh, 36 sides); the collision floor has a bevel
	// 94 -> 100 u rising 1.5 u and a flat band 100 .. 106 u on it, over the deck. Two sills, each one 10 degree side; the drawn doorway is 9.
	UpperRingSpec{ "bravo tech tower, first floor", 90.0, 0.5, 1.5, 0.7, 36 },
	// made shapes: the ramp's collision crosses the floor plate's plane askew (up to 2.2 u under the plate's edge on one side, a 3 u bump over it);
	// the first floor's deck is an 18-gon out to 140.4 u, the drawn railing's inner face 139.2 u at its nearest (bravo-mid.mesh).
	MadeShapesSpec{ true, 90.0, 1.4, 36, 0.5 },
	nullptr,
};

} // namespace knav::special
