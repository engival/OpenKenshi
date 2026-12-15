#pragma once

// The MATERIAL a building part draws with (kenshi-ffmi.134): part.material, else its `material match`, else the base BUILDING's
// `material`, a MATERIAL_SPEC collection resolved by one weighted pick (val1 = weight, 0 -> 100). Part of korig. The rolls are
// ours, not the game's (deterministic in a seed and a salt): the client's world/buildings.cpp rules, moved here so the client and
// the lab tools pick the same material for a placement. The client seeds a placement with materialSeed(instanceID).

#include <cstdint>
#include <string>

namespace kdata {
class GameData;
struct Record;
}

namespace kworld {

// FNV-1a 64 of a string: the seed of a placement's rolls (materialSeed(instanceID)).
std::uint64_t materialSeed(const std::string& s);
// Uniform 0..100, deterministic in (seed, salt).
double materialRoll(std::uint64_t seed, const std::string& salt);

// A MATERIAL_SPEC (or a collection of them, followed up to 4 deep) -> the record that holds the maps, or null.
const kdata::Record* materialSpec(const kdata::GameData& gd, const std::string& sid, std::uint64_t seed);
// The material spec a part uses (BUILDING_MATERIALS.md), or null.
const kdata::Record* partMaterial(const kdata::GameData& gd, const kdata::Record& part, const kdata::Record& building, std::uint64_t seed);

} // namespace kworld
