// The zone key hashes the heightmap's content, not its file stamp (kenshi-k16.7.388): two copies of one file with different
// mtimes digest the same; one changed byte (or a changed length) digests differently.
#include "ksim/nav/navigator.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#ifndef KSIM_BINARY_DIR
#error KSIM_BINARY_DIR must be defined
#endif

namespace fs = std::filesystem;

static void write(const std::string& path, const std::string& bytes) { std::ofstream(path, std::ios::binary) << bytes; }

int main()
{
	const std::string dir = std::string(KSIM_BINARY_DIR) + "/heightmap_digest_test";
	fs::create_directories(dir);
	std::string bytes(1000003, '\0'); // not a multiple of 8: the tail path runs
	for (std::size_t i = 0; i < bytes.size(); ++i)
		bytes[i] = static_cast<char>((i * 2654435761u) >> 13);
	write(dir + "/a.tif", bytes);
	write(dir + "/b.tif", bytes);
	fs::last_write_time(dir + "/b.tif", fs::last_write_time(dir + "/a.tif") - std::chrono::hours(24 * 400));
	std::string flipped = bytes;
	flipped[bytes.size() - 1] ^= 1; // a tail byte
	write(dir + "/c.tif", flipped);
	std::string longer = bytes + '\0';
	write(dir + "/d.tif", longer);
	const std::uint64_t a = ksim::MeshNavigator::fileContentDigest(dir + "/a.tif");
	int fails = 0;
	if (a == 0 || a != ksim::MeshNavigator::fileContentDigest(dir + "/b.tif")) { std::cerr << "FAIL: same bytes, other mtime differ\n"; ++fails; }
	if (a == ksim::MeshNavigator::fileContentDigest(dir + "/c.tif")) { std::cerr << "FAIL: a changed byte digests the same\n"; ++fails; }
	if (a == ksim::MeshNavigator::fileContentDigest(dir + "/d.tif")) { std::cerr << "FAIL: a longer file digests the same\n"; ++fails; }
	if (ksim::MeshNavigator::fileContentDigest(dir + "/none.tif") != 0) { std::cerr << "FAIL: a missing file is not 0\n"; ++fails; }
	// Pins taken from the code before the per-thread read buffer (kenshi-k16.7.619): the digest of every size class must not move.
	struct Pin { const char* name; std::size_t size; std::uint64_t digest; };
	const Pin pins[] = { { "empty", 0, 0x420858f57ad6fa62ull }, { "small", 13, 0xe3e19969ca38116bull }, { "exact4", 4u << 20, 0xe6e932179ce820b8ull }, { "over4", (4u << 20) + 5, 0xa24ad872b69660acull }, { "twice4", 8u << 20, 0xed98364b04adc431ull } };
	for (const Pin& pin : pins)
	{
		std::string data(pin.size, '\0');
		for (std::size_t i = 0; i < data.size(); ++i)
			data[i] = static_cast<char>(((i + pin.size) * 2654435761u) >> 11);
		write(dir + "/pin.bin", data);
		const std::uint64_t got = ksim::MeshNavigator::fileContentDigest(dir + "/pin.bin");
		if (std::getenv("KSIM_DIGEST_PRINT")) std::cerr << pin.name << " 0x" << std::hex << got << std::dec << "\n";
		else if (got != pin.digest) { std::cerr << "FAIL: pin " << pin.name << " moved\n"; ++fails; }
	}
	fs::remove_all(dir);
	std::cout << (fails ? "ksim_heightmap_digest FAILED\n" : "ksim_heightmap_digest OK\n");
	return fails ? 1 : 0;
}
