#include "kworld/navhash.hpp"

namespace kworld {

std::uint32_t buildingHash(double x, double z, bool destroyed)
{
	// The engine's positions are f32; the hash sees the truncated int64 of that f32.
	std::uint32_t state = comb(0, F(static_cast<float>(x)));
	state = comb(state, F(static_cast<float>(z)));
	for (int orientation = 0; orientation < 4; ++orientation)
		state = comb(state, F(0.0f)); // all shipped orientation words truncate to 0 (navhash.md section 7)
	if (destroyed)
		state = comb(state, 1);
	return state;
}

std::uint32_t interiorHash(double x, double z, bool destroyed, bool destroyedGate, std::span<const std::uint32_t> children)
{
	std::uint32_t state = buildingHash(x, z, destroyedGate);
	for (const std::uint32_t child : children)
		state = comb(state, child);
	if (destroyed)
		state = comb(state, 0x100);
	return state;
}

std::uint32_t zoneHash(std::span<const std::uint32_t> buildingHashes, bool hasVegetation, std::uint32_t vegetation)
{
	std::uint32_t state = 0;
	for (const std::uint32_t hash : buildingHashes)
		state = comb(state, hash);
	if (hasVegetation)
		state = comb(state, vegetation);
	return state;
}

std::uint32_t vegetationWord(std::span<const FoliageInstance> trees)
{
	// `1406d2050` in the tree spawner, in spawn order: per instance that passes the mesh gate, the horizontal
	// position and the HEIGHT (world y, not z), as f32 truncated toward zero. The positions are the raw scatter
	// positions, before the loader's u16 page encoding (kinspect findings/navhash.md section 11).
	std::uint32_t state = 0;
	for (const FoliageInstance& tree : trees)
	{
		if (!tree.navFold)
			continue;
		state = comb(state, F(static_cast<float>(tree.x)));
		state = comb(state, F(static_cast<float>(tree.y)));
	}
	return state;
}

} // namespace kworld
