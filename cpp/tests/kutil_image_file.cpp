// kutil::ImageFile: round trip, refusals, alignment, copy-on-write isolation, read-into-memory mode.
#include "kutil/image_file.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace
{
int failures = 0;
void check(bool ok, const char* what)
{
	if (!ok) { std::cerr << "FAIL: " << what << "\n"; ++failures; }
}
bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
std::string slurp(const std::string& p)
{
	std::ifstream f(p, std::ios::binary);
	return { std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
}
}

int main()
{
	using kutil::ImageFile;
	const std::string path = "kutil_image_file.test.img";
	std::string err;
	const std::string a = "alpha section";
	std::string b(100000, 'b'); // spans more than one alignment unit
	const std::vector<ImageFile::SectionData> secs = { { "AAAA", a.data(), a.size() }, { "BBBB", b.data(), b.size() }, { "EMTY", nullptr, 0 } };
	check(ImageFile::write(path, 42, secs, err), "write");
	check(!ImageFile::write(path, 42, { { "LONGID", a.data(), 1 } }, err) && has(err, "four"), "bad id refused");
	check(!std::filesystem::exists(path + ".tmp"), "no temp left");
	const std::string original = slurp(path);

	auto checkSections = [&](ImageFile& img, const char* mode)
	{
		std::uint64_t n = 0;
		const void* p = img.section("AAAA", &n);
		check(p && n == a.size() && std::memcmp(p, a.data(), n) == 0, mode);
		p = img.section("BBBB", &n);
		check(p && n == b.size() && std::memcmp(p, b.data(), n) == 0, mode);
		check(img.section("EMTY", &n) != nullptr && n == 0, mode);
		check(img.section("NONE", &n) == nullptr && n == 0, mode);
		check(img.sectionCount() == 3 && img.stamp() == 42, mode);
		for (const char* id : { "AAAA", "BBBB" })
			check((static_cast<const unsigned char*>(img.section(id)) - static_cast<const unsigned char*>(img.section("AAAA"))) % ImageFile::kSectionAlign == 0, "64 KiB aligned");
	};
	{
		ImageFile img;
		check(img.open(path, 42, ImageFile::Mode::ReadOnly, err), "open read-only");
		checkSections(img, "read-only sections");
		check(img.mutableSection("AAAA") == nullptr, "read-only is not writable");
	}
	{
		ImageFile img;
		check(img.open(path, 42, ImageFile::Mode::Read, err), "open read-into-memory");
		checkSections(img, "memory sections");
	}
	{
		ImageFile img;
		ImageFile::readChunk = 1000; // many chunks, the last one short
		check(img.open(path, 42, ImageFile::Mode::Read, err), "open read-into-memory, small chunks");
		ImageFile::readChunk = std::size_t(1) << 30;
		checkSections(img, "chunked memory sections");
	}
	{
		ImageFile img;
		check(img.open(path, 42, ImageFile::Mode::CopyOnWrite, err), "open copy-on-write");
		checkSections(img, "cow sections");
		char* w = static_cast<char*>(img.mutableSection("AAAA"));
		check(w != nullptr, "cow is writable");
		if (w) { w[0] = 'X'; check(static_cast<const char*>(img.section("AAAA"))[0] == 'X', "cow view sees its write"); }
	}
	check(slurp(path) == original, "a cow write does not reach the file");
	{
		ImageFile img;
		check(!img.open(path, 43, ImageFile::Mode::ReadOnly, err) && has(err, "stamp mismatch"), "wrong stamp refused");
	}

	auto patched = [&](size_t at, char v)
	{
		std::string s = original;
		s[at] = v;
		std::ofstream(path + ".bad", std::ios::binary) << s;
	};
	ImageFile img;
	patched(0, 'Z');
	check(!img.open(path + ".bad", 42, ImageFile::Mode::ReadOnly, err) && has(err, "bad magic"), "wrong magic refused");
	patched(8, 9);
	check(!img.open(path + ".bad", 42, ImageFile::Mode::ReadOnly, err) && has(err, "container version 9"), "wrong container version refused");
	std::ofstream(path + ".bad", std::ios::binary) << original.substr(0, original.size() - 70000);
	check(!img.open(path + ".bad", 42, ImageFile::Mode::ReadOnly, err) && has(err, "truncated"), "truncated file refused");
	std::ofstream(path + ".bad", std::ios::binary) << original.substr(0, 10);
	check(!img.open(path + ".bad", 42, ImageFile::Mode::Read, err), "tiny file refused");
	check(!img.open("no_such_image_file", 42, ImageFile::Mode::ReadOnly, err), "missing file refused");

	std::remove(path.c_str());
	std::remove((path + ".bad").c_str());
	if (failures == 0) std::cout << "kutil_image_file: ok\n";
	return failures == 0 ? 0 : 1;
}
