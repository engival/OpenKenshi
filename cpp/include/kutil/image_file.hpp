#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "kutil/platform/mapped_file.hpp"

namespace kutil {

// A sectioned container for mapped images (docs/formats/NAVMESH_CACHE.md "Linked navmesh image" "Generic building blocks"). Little-endian file:
// header { magic[8], containerVersion u32, sectionCount u32, stamp u64, fileSize u64 }, then sectionCount table entries
// { id[4], pad u32, offset u64, size u64 }, then the sections, each at a multiple of kSectionAlign. It knows nothing about what a
// section holds; the caller owns the stamp (a generator version, a key digest) and the section ids.
class ImageFile
{
public:
	static constexpr std::size_t kSectionAlign = 64 * 1024;
	static constexpr std::uint32_t kContainerVersion = 1;

	// One run of a gathered section.
	struct Piece
	{
		const void* data = nullptr;
		std::uint64_t size = 0;
	};

	struct SectionData
	{
		SectionData(std::string_view sectionId = {}, const void* bytes = nullptr, std::uint64_t byteCount = 0) : id(sectionId), data(bytes), size(byteCount) {}
		std::string_view id; // exactly four characters
		const void* data = nullptr;
		std::uint64_t size = 0;
		// A section gathered from runs that need not be contiguous in memory (the nav image's tile blocks: no 2 GB staging copy): when set, `data`
		// is ignored and `size` must be the sum of the runs.
		std::vector<Piece> pieces;
	};

	// How open() holds the file: a read-only mapping, a copy-on-write mapping (writes stay private), or the whole file read into memory.
	enum class Mode { ReadOnly, CopyOnWrite, Read };

	// Read mode's read size per fread call (tests shrink it to exercise the chunk loop).
	static std::size_t readChunk;

	// Writes `path` through a temp file next to it: fsync, then rename over `path`. False with err set on failure.
	static bool write(const std::string& path, std::uint64_t stamp, const std::vector<SectionData>& sections, std::string& err);

	// Opens and checks `path`: magic, container version, the stamp against `expectedStamp`, and every section inside the file.
	// False with err set to the reason ("bad magic", "container version 2, expected 1", "stamp mismatch ...", "truncated ...").
	bool open(const std::string& path, std::uint64_t expectedStamp, Mode mode, std::string& err);
	void close();

	// A section's bytes, or null (size 0) when the file has none with that id.
	const void* section(std::string_view id, std::uint64_t* size = nullptr) const;
	// Writable bytes of a section: null in ReadOnly mode. In CopyOnWrite mode a write never reaches the file.
	void* mutableSection(std::string_view id);

	std::uint64_t stamp() const { return stamp_; }
	std::size_t sectionCount() const { return table_.size(); }

private:
	struct Entry
	{
		char id[4];
		std::uint64_t offset;
		std::uint64_t size;
	};

	MappedFile map_;
	std::vector<unsigned char> memory_;
	std::vector<Entry> table_;
	std::uint64_t stamp_ = 0;
	Mode mode_ = Mode::ReadOnly;
	const unsigned char* base() const { return map_ ? static_cast<const unsigned char*>(map_.data()) : memory_.data(); }
};

} // namespace kutil
