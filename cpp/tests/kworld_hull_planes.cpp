// kworld_hull_planes: interiorMaskHull (the pruned triple scan) returns bit-identical planes to the plain brute force over every point triple,
// for every interior mask placed in the world (kenshi-k16.7.620). Args: [x0 z0 x1 z1] cell range, default the whole map.
#include "kworld/collision.hpp"
#include "kworld/collision_area.hpp"
#include "kworld/heightmap.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {

// The canary (kenshi-k16.7.633): the hull scan's output for a fixed point set. A change to hullPlanesScan moves it; bump kHullPlanesVersion
// (collision.hpp) so cached hull files of the old scan are never read as the new one, then update both pins.
constexpr std::uint32_t kPinnedVersion = 1;
constexpr std::uint64_t kPinnedCanary = 0x0ebf9e28a56d4778ull;

// The reference: the original algorithm, every triple, a full support scan each.
std::vector<std::array<float, 4>> referenceHull(const std::vector<kworld::WorldShape>& shapes)
{
	constexpr double kPlaneEps = 1e-4;
	std::vector<std::array<double, 3>> points;
	for (const kworld::WorldShape& shape : shapes)
	{
		for (std::size_t i = 0; i + 2 < shape.vertices.size(); i += 3)
		{
			const std::array<double, 3> p = { shape.vertices[i], shape.vertices[i + 1], shape.vertices[i + 2] };
			if (std::none_of(points.begin(), points.end(), [&](const auto& q)
				{ return std::fabs(q[0] - p[0]) + std::fabs(q[1] - p[1]) + std::fabs(q[2] - p[2]) < 1e-6; }))
				points.push_back(p);
		}
	}
	std::vector<std::array<float, 4>> planes;
	const std::size_t n = points.size();
	if (n < 4)
		return planes;
	std::array<double, 3> centre{};
	for (const auto& p : points)
		for (std::size_t k = 0; k < 3; ++k)
			centre[k] += p[k] / static_cast<double>(n);
	std::vector<std::array<double, 4>> found;
	for (std::size_t i = 0; i < n; ++i)
		for (std::size_t j = i + 1; j < n; ++j)
			for (std::size_t k = j + 1; k < n; ++k)
			{
				const auto& a = points[i];
				const double ux = points[j][0] - a[0], uy = points[j][1] - a[1], uz = points[j][2] - a[2];
				const double vx = points[k][0] - a[0], vy = points[k][1] - a[1], vz = points[k][2] - a[2];
				double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
				const double length = std::sqrt(nx * nx + ny * ny + nz * nz);
				if (length < 1e-9)
					continue;
				nx /= length;
				ny /= length;
				nz /= length;
				double d = nx * a[0] + ny * a[1] + nz * a[2];
				if (nx * centre[0] + ny * centre[1] + nz * centre[2] > d)
				{
					nx = -nx;
					ny = -ny;
					nz = -nz;
					d = -d;
				}
				bool supporting = nx * centre[0] + ny * centre[1] + nz * centre[2] < d - 1e-9;
				for (std::size_t m = 0; m < n && supporting; ++m)
					supporting = nx * points[m][0] + ny * points[m][1] + nz * points[m][2] <= d + kPlaneEps;
				if (!supporting)
					continue;
				const bool duplicate = std::any_of(found.begin(), found.end(), [&](const auto& f)
				{
					return std::fabs(f[0] - nx) + std::fabs(f[1] - ny) + std::fabs(f[2] - nz) < 1e-5 && std::fabs(f[3] - d) < 1e-3;
				});
				if (!duplicate)
					found.push_back({ nx, ny, nz, d });
			}
	for (const auto& f : found)
		planes.push_back({ static_cast<float>(f[0]), static_cast<float>(f[1]), static_cast<float>(f[2]), static_cast<float>(f[3]) });
	return planes;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		if (!std::filesystem::exists(dataDir + "/newland/land/fullmap.tif"))
		{
			std::cerr << "kworld_hull_planes: SKIPPED: no game data in " << dataDir << "\n";
			return 77;
		}
		int range[4] = { 0, 0, kworld::kZoneCellsPerAxis - 1, kworld::kZoneCellsPerAxis - 1 };
		for (int i = 0; i < 4 && i + 1 < argc; ++i)
			range[i] = std::atoi(argv[i + 1]);
		const kworld::Heightmap terrain = kworld::Heightmap::open(dataDir + "/newland/land/fullmap.tif");
		kworld::AreaGatherer gatherer(dataDir, terrain);
		std::size_t masks = 0, planesTotal = 0;
		double fast = 0, slow = 0;
		std::vector<std::vector<kworld::WorldShape>> allMasks;
		std::vector<std::vector<std::array<float, 4>>> scanned;
		for (int z = range[1]; z <= range[3]; ++z)
		{
			const kworld::AreaGeometry area = gatherer.gather({ range[0], z }, { range[2], z });
			for (const kworld::AreaBuilding& b : area.buildings)
			{
				if (!b.mask || b.mask->empty())
					continue;
				const auto t0 = std::chrono::steady_clock::now();
				const auto got = kworld::interiorMaskHull(*b.mask);
				const auto t1 = std::chrono::steady_clock::now();
				const auto want = referenceHull(*b.mask);
				const auto t2 = std::chrono::steady_clock::now();
				fast += std::chrono::duration<double>(t1 - t0).count();
				slow += std::chrono::duration<double>(t2 - t1).count();
				++masks;
				allMasks.push_back(*b.mask);
				scanned.push_back(want);
				planesTotal += want.size();
				test::require(got.size() == want.size() && (got.empty() || std::memcmp(got.data(), want.data(), got.size() * sizeof got[0]) == 0),
					"hull planes differ from the brute force for " + b.id);
			}
		}
		std::cout << "kworld_hull_planes: " << masks << " masks, " << planesTotal << " planes identical; interiorMaskHull " << fast << " s, reference " << slow << " s\n";
		test::require(masks > 0, "no interior mask in the range");

		// The canary.
		const std::uint64_t canary = kworld::hullPlanesCanaryDigest();
		char text[80];
		std::snprintf(text, sizeof text, "hull planes canary 0x%016llxull", static_cast<unsigned long long>(canary));
		std::cout << text << ", kHullPlanesVersion " << kworld::kHullPlanesVersion << "\n";
		test::require(canary == kPinnedCanary && kworld::kHullPlanesVersion == kPinnedVersion,
			std::string("the hull scan changed: bump kHullPlanesVersion (collision.hpp) and update kPinnedVersion / kPinnedCanary here; ") + text);

		// Write the memo, clear it, load it: every mask is served from the file, memcmp-equal to the scan, no scan run.
		const std::string dir = std::filesystem::temp_directory_path().string() + "/kworld_hull_cache_" + std::to_string(::getpid());
		const std::string path = dir + "/hull.img";
		std::filesystem::create_directories(dir);
		kworld::clearHullPlanesMemo();
		for (const auto& mask : allMasks)
			kworld::interiorMaskHull(mask);
		const std::size_t entries = kworld::hullPlanesMemoSize();
		test::require(entries > 0, "no mask reached the memo");
		std::string err;
		test::require(kworld::saveHullPlanesCache(path, 77, err), "save: " + err);
		kworld::clearHullPlanesMemo();
		test::require(kworld::loadHullPlanesCache(path, 77, err) == entries, "load count: " + err);
		for (std::size_t i = 0; i < allMasks.size(); ++i)
		{
			const auto got = kworld::interiorMaskHull(allMasks[i]);
			test::require(got.size() == scanned[i].size() && (got.empty() || std::memcmp(got.data(), scanned[i].data(), got.size() * sizeof got[0]) == 0),
				"cached planes differ from the scan, mask " + std::to_string(i));
		}
		test::require(kworld::hullPlanesScanned() == 0, "a cached mask was scanned");
		// A wrong stamp (another data key) loads nothing; a truncated file loads nothing; neither throws.
		kworld::clearHullPlanesMemo();
		test::require(kworld::loadHullPlanesCache(path, 78, err) == 0 && !err.empty(), "a wrong stamp was read");
		const auto full = std::filesystem::file_size(path);
		for (const std::uintmax_t keep : { full - 1, full / 2, std::uintmax_t(100), std::uintmax_t(0) })
		{
			std::filesystem::copy_file(path, dir + "/cut.img", std::filesystem::copy_options::overwrite_existing);
			std::filesystem::resize_file(dir + "/cut.img", keep);
			test::require(kworld::loadHullPlanesCache(dir + "/cut.img", 77, err) == 0 && kworld::hullPlanesMemoSize() == 0, "a truncated file was read");
		}
		test::require(kworld::loadHullPlanesCache(dir + "/none.img", 77, err) == 0, "a missing file was read");
		std::filesystem::remove_all(dir);
		std::cout << "kworld_hull_planes: cache of " << entries << " entries reloaded identical; wrong stamp, truncated, missing: rescan\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "kworld_hull_planes: FAILED: " << e.what() << "\n";
		return 1;
	}
}
