#pragma once

// The game's 32-bit hash words (kinspect findings/navhash.md section 1): the boost-style combine and the float word. Part of
// korig: the building part pick seeds from them (buildingparts.hpp partsSeed) as the navtile hashes do (navhash.hpp).

#include <cstdint>

namespace kworld {

// The mix the game folds with: state ^ (value + 0x9e3779b9 + (state << 6) + (state >> 2)), all 32 bits. Order matters.
std::uint32_t comb(std::uint32_t state, std::uint32_t value);

// A float's hash word: (uint)(int64)value ^ 0xdeadbeef (truncate toward zero), after values >= 2^32 subtract 2^32 first.
std::uint32_t F(float value);

} // namespace kworld
