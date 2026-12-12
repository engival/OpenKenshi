#include "kutil/image_file.hpp"

#include <cerrno>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace kutil {

std::size_t ImageFile::readChunk = std::size_t(1) << 30;

namespace {

constexpr char kMagic[8] = { 'K', 'I', 'M', 'G', 'F', 'I', 'L', 'E' };
constexpr std::size_t kHeaderSize = 32;
constexpr std::size_t kEntrySize = 24;

void put32(unsigned char* p, std::uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = static_cast<unsigned char>(v >> (8 * i)); }
void put64(unsigned char* p, std::uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = static_cast<unsigned char>(v >> (8 * i)); }
std::uint32_t get32(const unsigned char* p) { std::uint32_t v = 0; for (int i = 3; i >= 0; --i) v = (v << 8) | p[i]; return v; }
std::uint64_t get64(const unsigned char* p) { std::uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }
std::uint64_t alignUp(std::uint64_t v) { return (v + ImageFile::kSectionAlign - 1) / ImageFile::kSectionAlign * ImageFile::kSectionAlign; }

bool putBytes(std::FILE* f, const void* data, std::size_t n) { return n == 0 || std::fwrite(data, 1, n, f) == n; }

bool putZeros(std::FILE* f, std::uint64_t n)
{
	static const unsigned char zeros[4096] = {};
	while (n > 0)
	{
		const std::size_t chunk = n < sizeof zeros ? static_cast<std::size_t>(n) : sizeof zeros;
		if (!putBytes(f, zeros, chunk)) return false;
		n -= chunk;
	}
	return true;
}

bool syncFile(std::FILE* f)
{
	if (std::fflush(f) != 0) return false;
#ifdef _WIN32
	return _commit(_fileno(f)) == 0;
#else
	return ::fsync(::fileno(f)) == 0;
#endif
}

} // namespace

bool ImageFile::write(const std::string& path, std::uint64_t stamp, const std::vector<SectionData>& sections, std::string& err)
{
	std::vector<unsigned char> head(kHeaderSize + kEntrySize * sections.size(), 0);
	std::uint64_t at = alignUp(head.size());
	for (std::size_t i = 0; i < sections.size(); ++i)
	{
		if (sections[i].id.size() != 4)
		{
			err = "section id must be four characters: \"" + std::string(sections[i].id) + "\"";
			return false;
		}
		if (!sections[i].pieces.empty())
		{
			std::uint64_t sum = 0;
			for (const ImageFile::Piece& piece : sections[i].pieces)
				sum += piece.size;
			if (sum != sections[i].size)
			{
				err = "section \"" + std::string(sections[i].id) + "\": its pieces add up to " + std::to_string(sum) + ", not " + std::to_string(sections[i].size);
				return false;
			}
		}
		unsigned char* e = head.data() + kHeaderSize + kEntrySize * i;
		std::memcpy(e, sections[i].id.data(), 4);
		put64(e + 8, at);
		put64(e + 16, sections[i].size);
		at = alignUp(at + sections[i].size);
	}
	std::memcpy(head.data(), kMagic, sizeof kMagic);
	put32(head.data() + 8, kContainerVersion);
	put32(head.data() + 12, static_cast<std::uint32_t>(sections.size()));
	put64(head.data() + 16, stamp);
	put64(head.data() + 24, at); // the file ends on the last section's alignment padding, so a cut file is detected

	const std::string tmp = path + ".tmp";
	std::FILE* f = std::fopen(tmp.c_str(), "wb");
	if (f == nullptr)
	{
		err = "cannot create " + tmp + ": " + std::strerror(errno);
		return false;
	}
	bool ok = putBytes(f, head.data(), head.size());
	std::uint64_t pos = head.size();
	for (std::size_t i = 0; ok && i < sections.size(); ++i)
	{
		const std::uint64_t off = get64(head.data() + kHeaderSize + kEntrySize * i + 8);
		ok = putZeros(f, off - pos);
		if (sections[i].pieces.empty())
			ok = ok && putBytes(f, sections[i].data, static_cast<std::size_t>(sections[i].size));
		for (const ImageFile::Piece& piece : sections[i].pieces)
			ok = ok && putBytes(f, piece.data, static_cast<std::size_t>(piece.size));
		pos = off + sections[i].size;
	}
	ok = ok && putZeros(f, at - pos) && syncFile(f);
	ok = (std::fclose(f) == 0) && ok;
	std::error_code ec;
	if (ok) std::filesystem::rename(tmp, path, ec);
	if (!ok || ec)
	{
		err = "cannot write " + path + ": " + (ok ? ec.message() : std::strerror(errno));
		std::filesystem::remove(tmp, ec);
		return false;
	}
	return true;
}

bool ImageFile::open(const std::string& path, std::uint64_t expectedStamp, Mode mode, std::string& err)
{
	close();
	mode_ = mode;
	if (mode == Mode::Read)
	{
		std::FILE* f = std::fopen(path.c_str(), "rb");
		if (f == nullptr)
		{
			err = "cannot open " + path + ": " + std::strerror(errno);
			return false;
		}
		// 64-bit size, and chunked reads: a single fread of more than 2 GB is not safe on every CRT
		std::error_code sizeEc;
		const std::uintmax_t n = std::filesystem::file_size(path, sizeEc);
		bool ok = !sizeEc && n > 0;
		if (ok) memory_.resize(static_cast<std::size_t>(n));
		for (std::size_t done = 0; ok && done < memory_.size();)
		{
			const std::size_t want = std::min<std::size_t>(memory_.size() - done, readChunk);
			ok = std::fread(memory_.data() + done, 1, want, f) == want;
			done += want;
		}
		std::fclose(f);
		if (!ok)
		{
			err = "cannot read " + path;
			close();
			return false;
		}
	} else if (!map_.open(path, err, mode == Mode::CopyOnWrite ? MappedFile::Mode::CopyOnWrite : MappedFile::Mode::ReadOnly)) {
		return false;
	}
	const std::size_t total = map_ ? map_.size() : memory_.size();
	const unsigned char* b = base();
	auto fail = [&](const std::string& why) { err = path + ": " + why; close(); return false; };
	if (total < kHeaderSize || std::memcmp(b, kMagic, sizeof kMagic) != 0) return fail("bad magic");
	if (const std::uint32_t v = get32(b + 8); v != kContainerVersion)
		return fail("container version " + std::to_string(v) + ", expected " + std::to_string(kContainerVersion));
	stamp_ = get64(b + 16);
	if (stamp_ != expectedStamp)
		return fail("stamp mismatch (file " + std::to_string(stamp_) + ", expected " + std::to_string(expectedStamp) + ")");
	const std::uint32_t count = get32(b + 12);
	if (get64(b + 24) != total || total < kHeaderSize + kEntrySize * static_cast<std::uint64_t>(count))
		return fail("truncated (" + std::to_string(total) + " bytes, header says " + std::to_string(get64(b + 24)) + ")");
	table_.resize(count);
	for (std::uint32_t i = 0; i < count; ++i)
	{
		const unsigned char* e = b + kHeaderSize + kEntrySize * i;
		std::memcpy(table_[i].id, e, 4);
		table_[i].offset = get64(e + 8);
		table_[i].size = get64(e + 16);
		if (table_[i].offset > total || table_[i].size > total - table_[i].offset || table_[i].offset % kSectionAlign != 0)
			return fail("section " + std::string(table_[i].id, 4) + " lies outside the file or is misaligned");
	}
	return true;
}

void ImageFile::close()
{
	map_.close();
	memory_ = {};
	table_.clear();
	stamp_ = 0;
}

const void* ImageFile::section(std::string_view id, std::uint64_t* size) const
{
	for (const Entry& e : table_)
	{
		if (id.size() == 4 && std::memcmp(e.id, id.data(), 4) == 0)
		{
			if (size != nullptr) *size = e.size;
			return base() + e.offset;
		}
	}
	if (size != nullptr) *size = 0;
	return nullptr;
}

void* ImageFile::mutableSection(std::string_view id)
{
	if (mode_ == Mode::ReadOnly) return nullptr;
	return const_cast<void*>(section(id));
}

} // namespace kutil
