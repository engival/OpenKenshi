// The shipped fixup tables (kenshi-k16.24.32): simdata/fixups/ beside the executable is found before the source tree (an install
// tree with the source absent), and the nav cache key carries the solid features list (an edit changes it, no edit keeps it).
// Run with an argument, the test is its own child: a copy of the binary placed in a fake install tree.

#include "ksim/nav/navigator.hpp"
#include "kutil/executable.hpp"
#include "kworld/collision.hpp"
#include "kworld/roadfixups.hpp"

#include "test_util.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace {

void write(const fs::path& path, const std::string& text)
{
	fs::create_directories(path.parent_path());
	std::ofstream(path) << text;
}

// Portable set / unset (MinGW has neither setenv nor unsetenv; an empty _putenv_s value removes the variable; kenshi-k16.15.106).
void setVar(const char* name, const std::string& value)
{
#ifdef _WIN32
	_putenv_s(name, value.c_str());
#else
	::setenv(name, value.c_str(), 1);
#endif
}

void unsetVar(const char* name)
{
#ifdef _WIN32
	_putenv_s(name, "");
#else
	::unsetenv(name);
#endif
}

std::uint64_t keyWith(const fs::path& list)
{
	setVar("KSIM_SOLID_FEATURES", list.string());
	ksim::NativeCacheOptions cache;
	cache.worldKey = 0x1234;
	return ksim::MeshNavigator::cacheKey(cache);
}

int child()
{
	std::error_code ec;
	const fs::path beside = kutil::executablePath(ec).parent_path() / "simdata" / "fixups";
	test::require(!getenv("KSIM_SOLID_FEATURES") && !getenv("KSIM_ROAD_FIXUPS") && !getenv("KSIM_ROAD_NORMALIZED"), "env var set in the child");
	test::require(kworld::defaultSolidFeaturesPath() == (beside / "solid_features.tsv").string(), "solid list not found beside the exe: " + kworld::defaultSolidFeaturesPath());
	test::require(kworld::defaultRoadFixupsPath() == (beside / "roads.tsv").string(), "roads.tsv not found beside the exe");
	test::require(kworld::defaultRoadNormalizedPath() == (beside / "roads_normalized.tsv").string(), "roads_normalized.tsv not found beside the exe");
	return 0;
}

} // namespace

int main(int argc, char**)
{
	try
	{
		if (argc > 1)
			return child();
		const fs::path scratch = fs::current_path() / "ksim_fixups_ship_scratch";
		fs::remove_all(scratch);
		const std::string header = "# kenshi-solid-features 1\n";
		write(scratch / "a.tsv", header + "ID_B\tx\nID_A\ty\n");
		write(scratch / "a_reordered.tsv", header + "ID_A\tz\nID_B\tq\n");
		write(scratch / "b.tsv", header + "ID_A\ty\nID_B\tx\nID_C\tn\n");
		write(scratch / "empty.tsv", header);
		const std::uint64_t a = keyWith(scratch / "a.tsv");
		test::require(a != 0x1234 && a != 0, "the key does not change the world key");
		test::require(keyWith(scratch / "a.tsv") == a, "an unchanged list changes the key");
		test::require(keyWith(scratch / "a_reordered.tsv") == a, "the order or the notes of the list change the key");
		test::require(keyWith(scratch / "b.tsv") != a, "a list edit keeps the key");
		test::require(keyWith(scratch / "empty.tsv") != a, "an empty list shares the key of a list");
		ksim::NativeCacheOptions off;
		test::require(ksim::MeshNavigator::cacheKey(off) == 0, "a zero world key (cache off) was given a key");

		// The install tree: a copy of this binary with simdata/fixups/ beside it, the source tree's copy not consulted first.
		std::error_code ec;
		const fs::path bin = scratch / "install";
		fs::create_directories(bin);
#ifdef _WIN32
		const fs::path copy = bin / "t.exe";
#else
		const fs::path copy = bin / "t";
#endif
		fs::copy_file(kutil::executablePath(ec), copy, fs::copy_options::overwrite_existing);
		for (const char* name : { "solid_features.tsv", "roads.tsv", "roads_normalized.tsv" })
			write(bin / "simdata" / "fixups" / name, header);
		// The child inherits this environment: clear the overrides here (no `env -u` on Windows).
		for (const char* name : { "KSIM_SOLID_FEATURES", "KSIM_ROAD_FIXUPS", "KSIM_ROAD_NORMALIZED" })
			unsetVar(name);
		const int status = std::system(("\"" + copy.string() + "\" child").c_str());
		test::require(status == 0, "the install-tree child failed");
		fs::remove_all(scratch);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_fixups_ship: FAILED: " << e.what() << "\n";
		return 1;
	}
}
