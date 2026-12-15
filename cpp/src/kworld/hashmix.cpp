#include "kworld/hashmix.hpp"

#include <cmath>

namespace kworld {

std::uint32_t comb(std::uint32_t state, std::uint32_t value)
{
	return state ^ (value + 0x9e3779b9u + (state << 6) + (state >> 2));
}

std::uint32_t F(float value)
{
	// The exe reads an f32, subtract-wraps 2^32, then truncates toward zero and xores the deadbeef mask.
	double v = value;
	if (v >= 4294967296.0)
		v = std::fmod(v, 4294967296.0);
	return static_cast<std::uint32_t>(static_cast<std::int64_t>(v)) ^ 0xdeadbeefu;
}

} // namespace kworld
