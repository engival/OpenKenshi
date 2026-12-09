#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

// The made wall (docs/MADE_WALL.md): a town wall generated as one wall along a line derived from the game's placed wall blocks.
namespace kwall
{

// One generated wall, in its site's own frame (add the site's origin for the world). y up.
struct Wall
{
	// A placed block the wall stands in for (site roles wall, connector, wedge): its building record's id and where the game put it.
	struct Replaced { std::string record; std::array<double, 3> at; };
	// The walkable strip: one quad per pair of consecutive stations of a run (inner0, outer0, outer1, inner1).
	struct Station { int run = 0; std::array<double, 3> inner{}, outer{}; };
	// A balcony floor beside the strip, walkable: near a, near b (both on its run's inner line), far b, far a.
	struct Patch { int run = 0; std::array<std::array<double, 3>, 4> at{}; };
	// A turret, a turretnode (where one may be built) or a lightmount at its place on the made wall. fromGame: the game placed it at `was`.
	struct Mount { std::string kind; std::array<double, 3> at{}; double yaw = 0; int run = -1; bool fromGame = false; std::array<double, 3> was{}; };
	// The drawn wall, one mesh per texture file: 8 floats a vertex (position, normal, uv), triangles.
	struct Art { std::string texture; std::vector<float> vtx; std::vector<std::uint32_t> idx; };

	std::vector<Replaced> replaced;
	std::vector<Station> stations;
	std::vector<Patch> patches;
	std::vector<std::array<std::array<double, 3>, 8>> boxes;	// collision: 4 corners at one station, the same 4 at the next
	std::vector<Mount> mounts;
	std::vector<Art> art;	// only when asked for
	std::string report;		// what the lab tool printed
};

// A site (the text of a site file: placed wall pieces and the houses near them, kworld::wallSites writes it) -> the wall. root = the Kenshi
// install (the parent of data/): the pieces' meshes and collision files are read from it. Calls may run at once on several threads (the state is per thread).
// False with err set when a file cannot be read. A site with no walkable run gives an empty wall.
bool generate(const std::string& siteText, const std::string& name, const std::string& root, bool wantArt, Wall& out, std::string& err);

// File form of the generator, as the kenshi-lab tool ran it: a site file (placed wall pieces, zone-local) or a wall spec file in, and
// spec_ / walkway_ / collision_ / wall_ (.obj) / mounts_ files out into outDir. Give site or spec, the other empty.
bool generateFiles(const std::string& site, const std::string& spec, const std::string& root, const std::string& outDir, std::string& err);

}
