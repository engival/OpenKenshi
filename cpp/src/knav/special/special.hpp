#pragma once
// Special-case actions for named buildings (kenshi-ffmi.77, kenshi-ffmi.135): private to knav's sources.
// The actions (generic code, one file each beside this header) and the buildings that ask for them (one directory each, `<record-slug>/`,
// listed in registry.cpp). Spec: docs/reference/GROUND_NAVGEN.md "Special-case actions for named buildings".
#include "knav/zone_gen.hpp"
#include "convex_solid.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace knav
{

// --- what a building's entry may ask for (the parameters of each action) ---

// ring wall (ring_wall.cpp): the round wall cut as a ring `inner` u inside and `outer` u outside the door part's centre; `sides`: how many edges a
// full circle of the ring gets.
struct RingWallSpec
{
	double inner, outer;
	int sides;
};

// first floor ring (upper_ring.cpp): the floor is the upper-floor fan with the lowest hub; a floor triangle crossed by the circle of radius `probe`
// round the hub is a doorway sill. The sills' nearest and farthest points are the wall's two faces; the ring is those plus `inner` / `outer`, open
// across each sill less `jamb` either side.
struct UpperRingSpec
{
	const char* what;	// for the debug output
	double probe, inner, outer, jamb;
	int sides;
};

// made shapes (made_shapes.cpp): `ramp` the ground floor's one solid walkable shape as one open sheet; the first floor's deck beyond the circle of
// `probe` u as a flat ring of `sides`, out to the data's farthest point less `deckInset`; the ground floor's deck ends `railInset` u inside its
// railings' boxes (0: the deck stays the data's).
struct MadeShapesSpec
{
	bool ramp;
	double probe, deckInset;
	int sides;
	double railInset;
};

// made navmesh (made_nav.cpp, kenshi-ffmi.140): the building's walkable surface given whole as data, in its own frame (AreaBuilding::localShapes),
// and its interior as a volume in code, not as a mask mesh. Data only for now: the bake does not read it yet.
struct MadeNavPoly
{
	enum class Kind { Floor, Door, Ramp };
	Kind kind;
	bool interior;	// on the building's interior mesh (indoors); false: on the zone's (outdoors)
	// The tags a baked face carries (docs/formats/NAVMESH_CACHE.md "Floor label"): `floor` -1 outdoors, else the floor 0 .. 4; `stairTop` a hotspot,
	// stairs over their part's 70 % line (floor is then the stairs' floor + 1). A door is never a hotspot.
	int floor;
	bool stairTop;
	// x, y, z; convex in plan, counter-clockwise from above (positive x/z area). Two polygons that meet share both corners of the edge: a corner
	// on a neighbour's edge is listed in this polygon too, in line with its edge.
	std::vector<std::array<double, 3>> corners;
};
// One convex solid as data (convex_solid.hpp between): two rings of the same count, a[i] joined to b[i], cut flat at `floor` (-1e300: not cut).
struct MadeSolid
{
	std::vector<std::array<double, 3>> a, b;
	double floor;
};
// One more convex prism of the interior volume (a mask of several boxes): the same four floor corners and four top corners as MadeNav's own.
struct MadeVolume
{
	std::array<std::array<double, 3>, 4> bottom, top;
};
struct MadeNav
{
	std::vector<MadeNavPoly> polys;
	// The interior volume: the floor's four corners, and the four inside top corners above them in the same order (the walls may lean in).
	std::array<std::array<double, 3>, 4> bottom, top;
	// The base (kenshi-ffmi.141): what of the building eats the ground, as convex solids. The ground a ground triangle keeps is what of it lies
	// outside all of them (convex_solid.hpp clip), in place of a cut by the building's collision shapes.
	std::vector<MadeSolid> base;
	// More prisms of the interior volume (kenshi-k16.7.669): the interior is `bottom`/`top` and all of these, their union.
	std::vector<MadeVolume> volumes;
};

// One building's entry: keyed by BUILDING record id (PlacedInstance::buildingID), so every placement of the record gets it.
struct SpecialBuilding
{
	const char* building;	// record id, e.g. "1111-gamedata.base"
	const char* what;	// for the debug output
	std::optional<RingWallSpec> ring;
	std::optional<UpperRingSpec> upper;
	std::optional<MadeShapesSpec> shapes;
	const MadeNav* nav;	// null: none
};

// The entry for a building record, or nullptr (registry.cpp).
const SpecialBuilding* findSpecial(const std::string& buildingID);
// Debug output switch (a dev build's KSIM_NAV_SPECIAL_LOG).
bool specialLog();

// --- the actions ---

// The wall of a round building cut as a ring of its own, with the door across it (user 2026-12-07: "Maintain a list of "special case actions" for
// named buildings"). In the building's own frame (AreaBuilding::localShapes). The centre is the hub of the floor's fan, the ring lies
// RingWallSpec::inner u inside and ::outer u outside the door part's centre, and the door is the door part's width across it. `door`: inner then outer
// corners, a convex ring in plan. Empty: no entry for the building, a ruined placement (the plain generator stands, kenshi-ffmi.79), or the data
// it reads is not there.
struct RingWall
{
	std::vector<std::array<double, 2>> outer, inner; // x, z
	std::array<std::array<double, 2>, 4> door{};
	std::array<double, 2> at{}; // the door's centre in plan
	double yLo = 0, yHi = 0; // the floor's height band at the door
};
std::optional<RingWall> specialRingWall(const kworld::AreaBuilding& building);

// The same building's ring walls on its upper floors, which have no door part: a wall between two circles round the floor's own fan hub, open at
// each doorway sill (the floor triangles that cross the wall's line). `inner` and `opening` together are the floor's inside.
struct UpperRing
{
	std::vector<std::array<double, 2>> outer, inner;
	std::vector<std::vector<std::array<double, 2>>> opening;
	double yLo = 0, yHi = 0;
};
std::vector<UpperRing> specialUpperRings(const kworld::AreaBuilding& building);

// A special-case building's local shapes with some replaced by made ones (its ramp as one sheet, its first floor's deck as a plain ring); empty:
// no replacement, the building's own shapes stand.
std::vector<kworld::WorldShape> specialShapes(const kworld::AreaBuilding& building, std::size_t* madeRamp = nullptr);
// The building's placed shapes for the ground's cutters, the ramp replaced by the made one as a solid (`madeRamp`: its index). Empty: no replacement.
std::vector<kworld::WorldShape> specialGroundShapes(const kworld::AreaBuilding& building);

// The made navmesh of a building record, or nullptr (made_nav.cpp).
const MadeNav* specialMadeNav(const std::string& buildingID);
// The interior volume and the base as solids to clip with (convex_solid.hpp), in the building's own frame.
std::vector<solid::Solid> madeNavInteriorSolids(const MadeNav& nav);
std::vector<solid::Solid> madeNavBaseSolids(const MadeNav& nav);
// A made solid's faces (its two rings and its sides), for a viewer.
std::vector<solid::Poly> madeSolidFaces(const MadeSolid& s);
// True when `local` (the building's own frame) lies in the made interior volume: under its top, over its floor, inside its four walls.
bool madeNavInterior(const MadeNav& nav, const std::array<double, 3>& local);
// The polygons' shared edges: polygon a's edge i (corner i to i + 1) is polygon b's edge j, the same two corners the other way round.
struct MadeNavLink
{
	std::size_t a, edgeA, b, edgeB;
};
std::vector<MadeNavLink> madeNavLinks(const MadeNav& nav);

} // namespace knav
