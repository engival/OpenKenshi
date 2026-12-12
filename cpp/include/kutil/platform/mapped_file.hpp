#pragma once
#include <cstddef>
#include <string>

namespace kutil {

// A private mapping of a whole file (kworld::Heightmap's TIFF): mmap on POSIX, CreateFileMapping + MapViewOfFile on Windows
// (src/kutil/platform/<os>/mapped_file.cpp). Only the touched pages are read (never MAP_POPULATE). Read-only by default; CopyOnWrite
// maps the same pages writable, a write copies its page and never reaches the file. Move-only.
class MappedFile
{
public:
	MappedFile() = default;
	MappedFile(MappedFile&& other) noexcept : data_(other.data_), size_(other.size_), handle_(other.handle_), writable_(other.writable_) { other.release(); }
	MappedFile& operator=(MappedFile&& other) noexcept;
	MappedFile(const MappedFile&) = delete;
	MappedFile& operator=(const MappedFile&) = delete;
	~MappedFile() { close(); }

	enum class Mode { ReadOnly, CopyOnWrite };

	// Maps `path`. False with err set ("cannot open ...: reason", "empty file") on failure.
	bool open(const std::string& path, std::string& err, Mode mode = Mode::ReadOnly);
	void close();

	const void* data() const { return data_; }
	// The view for writing: null unless opened CopyOnWrite.
	void* mutableData() const { return writable_ ? const_cast<void*>(data_) : nullptr; }
	std::size_t size() const { return size_; }
	explicit operator bool() const { return data_ != nullptr; }

private:
	void release() { data_ = nullptr; size_ = 0; handle_ = nullptr; writable_ = false; }

	const void* data_ = nullptr;
	std::size_t size_ = 0;
	void* handle_ = nullptr; // Windows: the file-mapping handle; unused on POSIX
	bool writable_ = false;
};

inline MappedFile& MappedFile::operator=(MappedFile&& other) noexcept
{
	if (this != &other)
	{
		close();
		data_ = other.data_;
		size_ = other.size_;
		handle_ = other.handle_;
		writable_ = other.writable_;
		other.release();
	}
	return *this;
}

} // namespace kutil
