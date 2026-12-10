#pragma once

// The nav cache's whole-tree manifest (docs/formats/NAVMESH_CACHE.md "Manifest"; kenshi-k16.7.599.1): one key over every input the
// zone gather and the bake read, plus each zone's own cache key. A start that finds the key unchanged loads every zone from the cache
// with no gather; the per-zone keys are then checked in the background.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ksim {

struct NavManifest
{
	std::uint64_t key = 0; // navManifestKey of the inputs the bake read
	std::vector<std::string> models; // the model files the gather read, relative to the data dir, sorted
	std::vector<std::uint64_t> zones; // each zone's cache key by zone index; 0 = not known (that zone takes the per-zone path)
};

// The key: the recipe, the world key (load order content), the content of newland/leveldata (every file, by relative name), the
// land maps (heightmap, biome map, features), the shipped navtiles' seeds file, and the listed model files. Content only, never a
// stamp, so a copy of the data on another host keys the same. `models` must be sorted.
std::uint64_t navManifestKey(const std::string& dataDir, std::uint32_t recipe, std::uint64_t worldKey, const std::vector<std::string>& models);

// A temp file and a rename. False (never throws) when the tree is not writable.
bool writeNavManifest(const std::string& path, const NavManifest& manifest);
// nullopt when the file is absent or malformed.
std::optional<NavManifest> readNavManifest(const std::string& path);

} // namespace ksim
