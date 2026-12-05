// knavfetch_test: installs the published nav bake from a local HTTP folder into a root given on the command line (a non-ASCII folder name:
// navfetch paths are UTF-8, kenshi-glhwg). Run through tools/navfetch_utf8_check.sh. Exit 0 and "knavfetch_test ok".
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "navfetch/navfetch.hpp"

int main(int argc, char** argv)
{
	const char* usage = "usage: knavfetch_test <base-url> <root>\n  installs the published nav bake from <base-url> (navmesh-manifest.txt and its zip) into <root>; run by tools/navfetch_utf8_check.sh\n";
	if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) { fputs(usage, stdout); return 0; }
	if (argc < 3) { fputs(usage, stderr); return 2; }
	const std::string base = argv[1], root = argv[2];
	navfetch::Manifest m;
	std::string err;
	if (!navfetch::fetchManifest(base, m, err)) { fprintf(stderr, "knavfetch_test FAIL: manifest: %s\n", err.c_str()); return 1; }
	const int64_t free0 = navfetch::freeBytes(root + "/not/yet/there");
	if (free0 <= 0) { fprintf(stderr, "knavfetch_test FAIL: freeBytes %lld\n", (long long)free0); return 1; }
	if (navfetch::installNeeds(m, root) != m.assetSize + m.bytes) { fprintf(stderr, "knavfetch_test FAIL: installNeeds\n"); return 1; }
	navfetch::Install in(m, base, root);
	in.start();
	while (!in.finished()) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
	const navfetch::Progress p = in.progress();
	if (p.phase != navfetch::Progress::Phase::kDone) { fprintf(stderr, "knavfetch_test FAIL: install ended %d: %s\n", (int)p.phase, p.error.c_str()); return 1; }
	int n = 0;
	std::error_code ec;
	const std::u8string r8(reinterpret_cast<const char8_t*>(root.data()), root.size());
	for (const auto& e : std::filesystem::directory_iterator(std::filesystem::path(r8) / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(m.tree.data()), m.tree.size())), ec)) { if (e.is_regular_file()) { ++n; } }
	if (n != m.files) { fprintf(stderr, "knavfetch_test FAIL: %d files in the tree, manifest says %lld\n", n, (long long)m.files); return 1; }
	printf("knavfetch_test ok: %d files under %s/%s\n", n, root.c_str(), m.tree.c_str());
	return 0;
}
