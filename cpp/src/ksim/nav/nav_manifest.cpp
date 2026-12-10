#include "ksim/nav/nav_manifest.hpp"

#include "knav/native.hpp"
#include "ksim/nav/navigator.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

namespace ksim {

namespace {

std::uint64_t mix(std::uint64_t hash, std::uint64_t value)
{
	hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
	return hash ^ (hash >> 29);
}

std::uint64_t mixText(std::uint64_t hash, const std::string& text)
{
	for (const char c : text)
		hash = mix(hash, static_cast<unsigned char>(c));
	return mix(hash, 0xff);
}

constexpr const char* kMagic = "knav-manifest 1";

} // namespace

std::uint64_t navManifestKey(const std::string& dataDir, std::uint32_t recipe, std::uint64_t worldKey, const std::vector<std::string>& models)
{
	namespace fs = std::filesystem;
	const fs::path root(dataDir);
	std::vector<std::string> files; // relative names, sorted: what is hashed and in which order
	std::error_code error;
	const fs::path level = root / "newland" / "leveldata";
	for (fs::recursive_directory_iterator it(level, error), end; !error && it != end; it.increment(error))
		if (it->is_regular_file(error))
			files.push_back(it->path().lexically_relative(root).generic_string());
	for (const char* name : { "fullmap.tif", "biomemap.png", "features.dat" })
		files.push_back(std::string("newland/land/") + name);
	files.push_back(fs::path(knav::native::navtilesDir(dataDir)).lexically_relative(root).generic_string() + "/seeds.def");
	files.insert(files.end(), models.begin(), models.end());
	std::sort(files.begin(), files.end());
	files.erase(std::unique(files.begin(), files.end()), files.end());
	std::vector<std::uint64_t> digests(files.size());
	std::atomic<std::size_t> next{ 0 };
	const auto work = [&]
	{
		for (std::size_t i; (i = next++) < files.size();)
			digests[i] = MeshNavigator::fileContentDigest((root / files[i]).string());
	};
	std::vector<std::thread> threads;
	const unsigned count = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
	for (unsigned t = 1; t < count; ++t)
		threads.emplace_back(work);
	work();
	for (std::thread& thread : threads)
		thread.join();
	std::uint64_t hash = mix(mix(0x6b6e61766d616e69ull, recipe), worldKey);
	for (std::size_t i = 0; i < files.size(); ++i)
		hash = mix(mixText(hash, files[i]), digests[i]);
	return hash;
}

bool writeNavManifest(const std::string& path, const NavManifest& manifest)
{
	const std::string temp = path + ".tmp." + std::to_string(static_cast<long long>(::getpid()));
	{
		std::ofstream out(temp, std::ios::binary | std::ios::trunc);
		if (!out)
			return false;
		char line[64];
		out << kMagic << '\n';
		std::snprintf(line, sizeof line, "key %016llx\n", static_cast<unsigned long long>(manifest.key));
		out << line << "models " << manifest.models.size() << '\n';
		for (const std::string& model : manifest.models)
			out << model << '\n';
		out << "zones " << manifest.zones.size() << '\n';
		for (const std::uint64_t zone : manifest.zones)
		{
			std::snprintf(line, sizeof line, "%016llx\n", static_cast<unsigned long long>(zone));
			out << line;
		}
		out.flush();
		if (!out)
		{
			std::error_code ignored;
			std::filesystem::remove(temp, ignored);
			return false;
		}
	}
	std::error_code error;
	std::filesystem::rename(temp, path, error);
	if (error)
		std::filesystem::remove(temp, error);
	return !error;
}

std::optional<NavManifest> readNavManifest(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	std::string line;
	if (!in || !std::getline(in, line) || line != kMagic)
		return std::nullopt;
	NavManifest manifest;
	unsigned long long value = 0;
	std::size_t count = 0;
	if (!std::getline(in, line) || std::sscanf(line.c_str(), "key %llx", &value) != 1)
		return std::nullopt;
	manifest.key = value;
	if (!std::getline(in, line) || std::sscanf(line.c_str(), "models %zu", &count) != 1 || count > (1u << 24))
		return std::nullopt;
	for (std::size_t i = 0; i < count; ++i)
	{
		if (!std::getline(in, line))
			return std::nullopt;
		manifest.models.push_back(line);
	}
	if (!std::getline(in, line) || std::sscanf(line.c_str(), "zones %zu", &count) != 1 || count > (1u << 20))
		return std::nullopt;
	for (std::size_t i = 0; i < count; ++i)
	{
		if (!std::getline(in, line) || std::sscanf(line.c_str(), "%llx", &value) != 1)
			return std::nullopt;
		manifest.zones.push_back(value);
	}
	return manifest;
}

} // namespace ksim
