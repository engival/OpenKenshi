#pragma once

#include "kdata/format.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace test {

struct Failure : std::runtime_error
{
	using std::runtime_error::runtime_error;
};

inline void require(bool condition, const std::string& message)
{
	if (!condition)
		throw Failure(message);
}

inline std::vector<std::byte> readFile(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	if (!in)
		throw Failure("cannot open " + path);
	in.seekg(0, std::ios::end);
	auto size = in.tellg();
	in.seekg(0, std::ios::beg);
	std::vector<std::byte> bytes(static_cast<std::size_t>(size));
	if (!bytes.empty())
		in.read(reinterpret_cast<char*>(bytes.data()),
			static_cast<std::streamsize>(bytes.size()));
	if (!in)
		throw Failure("cannot read " + path);
	return bytes;
}

// A whole server frame (u32 len, u16 type, payload) as the client decoder (client/src/net/simlink.cpp, which rejects trailing bytes) still
// reads it: without the 2026-11-02 tails (CHAR_DYNAMIC actionFlags u8; the kind 4 INTERACTABLE progress f32, rate f32, progressTick u64)
// the 2026-11-13 INTERACTABLE kind 3 tail (building u64, piece u16) and the 2026-11-04 INTERACTABLE ownership tail (14 bytes) and CHAR_DYNAMIC pose tail (20 bytes, flag 15 or 16).
// Delete this when the client decoder learns them.
inline std::vector<std::uint8_t> clientFrame(const std::uint8_t* frame, std::size_t size)
{
	std::uint16_t type = 0;
	std::memcpy(&type, frame + 4, 2);
	std::size_t cut = 0;
	if (type == 21)
	{
		std::uint32_t flags = 0;
		std::memcpy(&flags, frame + 6 + 40, 4);
		cut = 1 + ((flags & ((1u << 15) | (1u << 16))) != 0 ? 20 : 0); // + the 2026-11-04 pose tail of a seated / asleep character
	}
	else if (type == 24 && size > 6 + 16)
		cut = frame[6 + 16] == 5 ? 0 : (frame[6 + 16] == 4 ? 16 : frame[6 + 16] == 3 ? 10 : 0) + 14; // + the 2026-11-04 ownership tail; a bed (kind 5) the client decodes whole (188febfb); a container's 2026-11-13 building + piece tail (u64, u16)
	std::vector<std::uint8_t> out(frame, frame + size - cut);
	const std::uint32_t len = static_cast<std::uint32_t>(size - cut - 4);
	std::memcpy(out.data(), &len, 4);
	return out;
}

// A test split into named parts for ctest (kenshi-k16.5.21): the part names in `parts` (argv[from..]) pick which cases run; no names = all.
inline bool wantPart(int argc, char** argv, int from, std::string_view name)
{
	if (argc <= from)
		return true;
	for (int i = from; i < argc; ++i)
		if (name == argv[i])
			return true;
	return false;
}

// The CI test watchdog lease (kenshi-vyr.265, docs/RUNBOOK.md "Test watchdog"): an alarm to ksim, never a kill. Arms
// $KSIM_WATCHDOG/<pid>.<label> = "<seconds> <starttime>" on construction; the deadline is the file's mtime + seconds, so pet() at a
// phase boundary pushes it, and the destructor removes the lease. Does nothing when KSIM_WATCHDOG is unset (worker lanes, queue,
// shell) or off Linux. The label is the test's name; the budget is the longest quiet stretch, not the whole run.
class Watchdog
{
public:
	Watchdog(const std::string& label, unsigned seconds)
	{
		current() = this;
#ifdef __linux__
		const char* dir = std::getenv("KSIM_WATCHDOG");
		if (dir == nullptr || *dir == '\0')
			return;
		try
		{
			std::string stat;
			{
				std::ifstream in("/proc/self/stat");
				std::getline(in, stat);
			}
			std::string start; // field 22: the fields after the last ')' start at field 3
			if (const auto close = stat.rfind(')'); close != std::string::npos)
			{
				std::size_t at = close + 1;
				for (int field = 3; field < 22 && at != std::string::npos; ++field)
					at = stat.find(' ', at + 1);
				if (at != std::string::npos)
					start = stat.substr(at + 1, stat.find(' ', at + 1) - at - 1);
			}
			std::filesystem::create_directories(dir);
			const std::string name = std::to_string(getpid()) + "." + label;
			const std::filesystem::path hidden = std::filesystem::path(dir) / ("." + name); // dot-files are ignored by the daemon
			{
				std::ofstream out(hidden);
				out << seconds << (start.empty() ? "" : " " + start) << "\n";
			}
			path_ = std::filesystem::path(dir) / name;
			std::filesystem::rename(hidden, path_);
		}
		catch (const std::exception&) { path_.clear(); } // the watchdog is opt-in help; never fail a test over it
#else
		(void)label;
		(void)seconds;
#endif
	}
	Watchdog(const Watchdog&) = delete;
	Watchdog& operator=(const Watchdog&) = delete;
	~Watchdog()
	{
		if (current() == this)
			current() = nullptr;
		std::error_code ec;
		if (!path_.empty())
			std::filesystem::remove(path_, ec);
	}
	// Progress: push the deadline to now + seconds.
	void pet()
	{
		std::error_code ec;
		if (!path_.empty())
			std::filesystem::last_write_time(path_, std::filesystem::file_time_type::clock::now(), ec);
	}

	// The armed one of this process (the last constructed): lets a helper deep in a test pet without a reference.
	static Watchdog*& current() { static Watchdog* armed = nullptr; return armed; }

private:
	std::filesystem::path path_;
};

inline void petWatchdog()
{
	if (Watchdog* armed = Watchdog::current())
		armed->pet();
}

} // namespace test
