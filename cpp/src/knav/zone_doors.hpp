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

} // namespace knav

// The named buildings' special cases (ring walls, made shapes): special/special.hpp, one directory per building under special/.
#include "special/special.hpp"
