// Storm House, BUILDING record 3384-TwoStorey.mod (Storm_House_01_*.mesh): the world's most placed house with an interior (134 placements).
// Its navmesh given whole (kenshi-ffmi.140; user 2026-12-13: "The main floor should literally be 3 polygons"): one tall room on the ground floor, a
// stair along the back wall up through a hatch to the roof, the roof as three polygons round the hatch, and the outdoor stair down from the door.
// Every number is in the building's own frame, in game units, read from the data:
// - floor y 4.48, its edges x -66.5 .. 66.6, z -65.7 .. 67.7: where surfgen ends the floor under the leaning walls (Storm_House_01_Exterior_COL.xml)
// - the inside stair (Storm_House_01_InteriorStairs.xml): its foot at x -28.8, z -65.7 .. -40.8; its top at x 39.3, z -57.5 .. -41.1, in the hatch
// - under the stair the floor comes back at x -3.1, where the stair's underside clears a standing head (surfgen's cut)
// - the roof (Storm_House_01_Exterior_ROOF_COL.xml, three boxes): y 70.4, inside the parapet x -53.8 .. 57.2, z -57.5 .. 58.8; hatch
//   x 10.8 .. 39.3, z -57.5 .. -41.1
// - the doorway x -40.7 .. -24.7 through the front wall z 67.7 .. 69.7; the outdoor stair (Storm_House_01_Exterior_COL_Steps.xml) from there down to
//   y -57.9 at z 136
// - the interior volume: the inside faces of the walls in Storm_House_01_Interior_MASK.mesh, its four floor corners (y 4.1) and its four top
//   corners (y 66.1, the walls lean in by about 9 u). The roof, at 70.4, is above it: outdoors. (Today's generator puts the roof on the interior
//   side: its mask is the collision box Storm_House_01_Interior_TRIGGER.xml, up to y 75.)
// - the base (kenshi-ffmi.141): the collision shapes under the floor as exported for the navgen lab (helper scratch tilt/storm_0_0/shapes.tsv,
//   shape numbers below), made strict: one flat bottom, the front closed up to the outdoor stair, the stair a wedge under the made ramp, the
//   pillars exact prisms.
#include "../special.hpp"

namespace knav::special
{

namespace
{

using Kind = MadeNavPoly::Kind;

constexpr double kFloor = 4.48, kRoof = 70.4, kFoot = -57.9;
// ground floor
constexpr double kWest = -66.5, kEast = 66.6, kBack = -65.7, kFront = 67.7;
constexpr double kStairSide = -40.8, kStairFoot = -28.8, kHeadroom = -3.1;
constexpr double kDoorW = -40.7, kDoorE = -24.7, kDoorOut = 69.7, kStepsEnd = 136.0;
// roof
constexpr double kRoofW = -53.8, kRoofE = 57.2, kRoofBack = -57.5, kRoofFront = 58.8;
constexpr double kHatchW = 10.8, kHatchE = 39.3, kHatchFront = -41.1;
// the base: its flat bottom (the plinth's, Storm_House_01_Exterior_COL.xml), the front blocks' front face at the bottom and at the floor's level
constexpr double kBaseBottom = -59.4, kBaseFront = 93.52, kBaseFrontTop = 82.40;
// the inside stair's hotspot line: 70 % of its part's box height (the stairs part y -3.867 .. 70.087), as a fraction of the way up the ramp
constexpr double kStairTop = -3.867 + 0.7 * (70.087 - -3.867);
constexpr double kTopT = (kStairTop - kFloor) / (kRoof - kFloor);
constexpr std::array<double, 3> kHotBack = { kStairFoot + kTopT * (kHatchE - kStairFoot), kStairTop, kBack + kTopT * (kRoofBack - kBack) };
constexpr std::array<double, 3> kHotFront = { kStairFoot + kTopT * (kHatchE - kStairFoot), kStairTop, kStairSide + kTopT * (kHatchFront - kStairSide) };

// The tags (special.hpp MadeNavPoly): inside the room is the interior's, floor 0; the inside stair is a stairs part of floor 0, floor 1 and a hotspot
// over its 70 % line. Out of the volume: the outdoor stair (no part under it: outdoors, -1) and the roof (Storm_House_01_Exterior_ROOF, `building
// floor` 1: on the zone's mesh, floor 1). The doorway is the interior's: the way out is its outer edge.
constexpr bool kIn = true, kOut = false;

const MadeNav kNav = {
	{
		// the ground floor: the room in front of the stair, the strip behind it west of the stair's foot, and the strip under the stair's high end
		{ Kind::Floor, kIn, 0, false, { { kWest, kFloor, kStairSide }, { kStairFoot, kFloor, kStairSide }, { kHeadroom, kFloor, kStairSide }, { kEast, kFloor, kStairSide },
			{ kEast, kFloor, kFront }, { kDoorE, kFloor, kFront }, { kDoorW, kFloor, kFront }, { kWest, kFloor, kFront } } },
		{ Kind::Floor, kIn, 0, false, { { kWest, kFloor, kBack }, { kStairFoot, kFloor, kBack }, { kStairFoot, kFloor, kStairSide }, { kWest, kFloor, kStairSide } } },
		{ Kind::Floor, kIn, 0, false, { { kHeadroom, kFloor, kBack }, { kEast, kFloor, kBack }, { kEast, kFloor, kStairSide }, { kHeadroom, kFloor, kStairSide } } },
		// the doorway, flat
		{ Kind::Door, kIn, 0, false, { { kDoorW, kFloor, kFront }, { kDoorE, kFloor, kFront }, { kDoorE, kFloor, kDoorOut }, { kDoorW, kFloor, kDoorOut } } },
		// the inside stair: foot to the 70 % line, then the hotspot to the hatch
		{ Kind::Ramp, kIn, 0, false, { { kStairFoot, kFloor, kBack }, kHotBack, kHotFront, { kStairFoot, kFloor, kStairSide } } },
		{ Kind::Ramp, kIn, 1, true, { kHotBack, { kHatchE, kRoof, kRoofBack }, { kHatchE, kRoof, kHatchFront }, kHotFront } },
		// the outdoor stair, doorway to the ground
		{ Kind::Ramp, kOut, -1, false, { { kDoorW, kFloor, kDoorOut }, { kDoorE, kFloor, kDoorOut }, { kDoorE, kFoot, kStepsEnd }, { kDoorW, kFoot, kStepsEnd } } },
		// the roof: east of the hatch (the stair arrives on its edge), in front of it, west of it
		{ Kind::Floor, kOut, 1, false, { { kHatchE, kRoof, kRoofBack }, { kRoofE, kRoof, kRoofBack }, { kRoofE, kRoof, kRoofFront }, { kHatchE, kRoof, kRoofFront },
			{ kHatchE, kRoof, kHatchFront } } },
		{ Kind::Floor, kOut, 1, false, { { kHatchW, kRoof, kHatchFront }, { kHatchE, kRoof, kHatchFront }, { kHatchE, kRoof, kRoofFront }, { kHatchW, kRoof, kRoofFront } } },
		{ Kind::Floor, kOut, 1, false, { { kRoofW, kRoof, kRoofBack }, { kHatchW, kRoof, kRoofBack }, { kHatchW, kRoof, kHatchFront }, { kHatchW, kRoof, kRoofFront },
			{ kRoofW, kRoof, kRoofFront } } },
	},
	// bottom, top: back west, back east, front east, front west
	{ { { -70.22, 4.14, -68.61 }, { 69.70, 4.14, -68.61 }, { 69.70, 4.09, 69.11 }, { -70.14, 4.08, 69.04 } } },
	{ { { -61.46, 66.11, -59.86 }, { 61.05, 66.11, -59.86 }, { 61.05, 66.06, 64.09 }, { -61.46, 66.05, 64.03 } } },
	// the base (kenshi-ffmi.141): every piece flat at the bottom, kBaseBottom
	{
		// the body (Storm_House_01_Exterior_COL.xml's plinth, shape 7 of the export): the footprint tapering up to the floor's level
		{ { { -89.32, kBaseBottom, -92.08 }, { 93.85, kBaseBottom, -92.08 }, { 93.85, kBaseBottom, 79.66 }, { -89.32, kBaseBottom, 79.66 } },
			{ { -78.52, kFloor, -81.21 }, { 83.46, kFloor, -81.21 }, { 83.46, kFloor, 69.72 }, { -78.52, kFloor, 69.72 } }, -1e300 },
		// the front either side of the outdoor stair (shapes 9 and 8), one front face for both, reaching the stair's sides: no gap beside the stair
		{ { { -89.19, kBaseBottom, 79.32 }, { kDoorW, kBaseBottom, 79.32 }, { kDoorW, kBaseBottom, kBaseFront }, { -89.19, kBaseBottom, kBaseFront } },
			{ { -78.52, kFloor, 69.51 }, { kDoorW, kFloor, 69.51 }, { kDoorW, kFloor, kBaseFrontTop }, { -78.52, kFloor, kBaseFrontTop } }, -1e300 },
		{ { { kDoorE, kBaseBottom, 79.32 }, { 93.86, kBaseBottom, 79.32 }, { 93.86, kBaseBottom, kBaseFront }, { kDoorE, kBaseBottom, kBaseFront } },
			{ { kDoorE, kFloor, 69.51 }, { 83.46, kFloor, 69.51 }, { 83.46, kFloor, kBaseFrontTop }, { kDoorE, kFloor, kBaseFrontTop } }, -1e300 },
		// the outdoor stair as a wedge under the made ramp (shape 17's profile): its top is the ramp polygon, its foot the ramp's foot, so the ground
		// it leaves ends on the ramp's bottom edge. The profile at the stair's west side and again at its east side.
		{ { { kDoorW, kBaseBottom, 57.9 }, { kDoorW, kBaseBottom, kStepsEnd }, { kDoorW, kFoot, kStepsEnd }, { kDoorW, kFloor, kDoorOut }, { kDoorW, kFloor, 57.9 } },
			{ { kDoorE, kBaseBottom, 57.9 }, { kDoorE, kBaseBottom, kStepsEnd }, { kDoorE, kFoot, kStepsEnd }, { kDoorE, kFloor, kDoorOut }, { kDoorE, kFloor, 57.9 } },
			-1e300 },
		// the seven leaning pillars (shapes 0 .. 6) as exact prisms: the profile seen from the side is the data's; its two end faces (twisted by up
		// to 1 u in the data) are flat caps square to the pillar's run, the corners slid along it by at most 1.7 u (helper scratch
		// stormnav/pillars2.py). Cut flat at the base's bottom: no foot sticks out under it.
		{ { { -105.011, -59.707, 20.593 }, { -89.170, -63.616, 20.815 }, { -73.542, 20.384, 15.927 }, { -89.416, 3.274, 16.927 } },
			{ { -105.007, -58.945, 33.706 }, { -89.166, -62.854, 33.929 }, { -73.538, 21.147, 29.041 }, { -89.412, 4.036, 30.040 } }, kBaseBottom },
		{ { { -105.172, -59.970, -35.184 }, { -89.135, -64.247, -34.689 }, { -72.129, 21.578, -29.029 }, { -88.146, 4.391, -30.743 } },
			{ { -105.780, -60.721, -21.974 }, { -89.744, -64.997, -21.479 }, { -72.737, 20.827, -15.819 }, { -88.754, 3.640, -17.533 } }, kBaseBottom },
		{ { { -52.379, -58.408, -109.100 }, { -52.676, -63.301, -93.533 }, { -47.728, 26.255, -73.717 }, { -48.908, 4.592, -89.229 } },
			{ { -37.070, -59.259, -109.075 }, { -37.367, -64.153, -93.509 }, { -32.419, 25.403, -73.692 }, { -33.599, 3.741, -89.205 } }, kBaseBottom },
		{ { { 22.853, -59.893, -107.863 }, { 23.056, -64.512, -92.213 }, { 19.326, 25.204, -73.099 }, { 20.174, 4.617, -88.790 } },
			{ { 35.603, -59.361, -107.872 }, { 35.806, -63.980, -92.222 }, { 32.076, 25.736, -73.108 }, { 32.924, 5.149, -88.799 } }, kBaseBottom },
		{ { { 94.052, -64.719, 21.568 }, { 109.752, -60.281, 21.220 }, { 91.411, 4.231, 16.524 }, { 75.671, 25.089, 15.021 } },
			{ { 94.071, -63.788, 34.292 }, { 109.770, -59.349, 33.944 }, { 91.430, 5.162, 29.249 }, { 75.689, 26.020, 27.745 } }, kBaseBottom },
		{ { { 94.115, -62.936, -35.140 }, { 109.795, -58.428, -34.738 }, { 91.749, 3.927, -30.121 }, { 76.134, 29.596, -28.253 } },
			{ { 94.066, -63.859, -22.873 }, { 109.746, -59.350, -22.471 }, { 91.700, 3.004, -17.853 }, { 76.084, 28.673, -15.986 } }, kBaseBottom },
		{ { { 22.294, -63.682, 93.374 }, { 22.089, -59.162, 109.050 }, { 19.673, 3.362, 90.990 }, { 18.686, 29.482, 71.083 } },
			{ { 35.197, -63.177, 93.397 }, { 34.992, -58.657, 109.073 }, { 32.576, 3.867, 91.014 }, { 31.589, 29.987, 71.107 } }, kBaseBottom },
	},
	{},
};

}

extern const SpecialBuilding kStormHouse;
const SpecialBuilding kStormHouse = {
	"3384-TwoStorey.mod", "storm house",
	std::nullopt, std::nullopt, std::nullopt,
	&kNav,
};

} // namespace knav::special
