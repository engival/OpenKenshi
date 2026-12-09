#pragma once
// The zone bake's door step (zone_doors.cpp): private to knav's sources.
#include "knav/zone_gen.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <vector>

namespace knav
{

// The doors, once and last, from their collision slabs: one face per door on the finished zone mesh and its building's interior.
// Returns the keys cut; `noRing` counts the doors whose slab found no four points on the mesh.
std::set<std::uint64_t> cutSlabDoors(native::Mesh& world, std::vector<GeneratedBuilding>& generated, const kworld::AreaGeometry& area, std::size_t& noRing);

// The actions and the entries: docs/reference/GROUND_NAVGEN.md "Special-case actions for named buildings".
// A named building's special case (kenshi-ffmi.77, user 2026-12-07: "Maintain a list of "special case actions" for named buildings"): the wall of a
// round building cut as a ring of its own, with the door across it. In the building's own frame (AreaBuilding::localShapes). The centre is the hub
// of the floor's fan, the ring lies `inner` u inside and `outer` u outside the door part's centre (the table in zone_doors.cpp), and the door is the
// door part's width across it. `door`: inner then outer corners, a convex ring in plan. Empty: no entry for the building, a ruined
// placement (the plain generator stands, kenshi-ffmi.79), or the data it reads is not there.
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

} // namespace knav
