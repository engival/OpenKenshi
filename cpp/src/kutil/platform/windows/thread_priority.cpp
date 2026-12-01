// setThreadPriority / threadPriorityValue / usableCpus, Windows (see kutil/thread_priority.hpp; compiled here so the OS headers stay out of its users, kenshi-k16.24.17).
#include "kutil/thread_priority.hpp"

#include <algorithm>
#include <string>
#include <thread>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace kutil {

bool setThreadPriority(ThreadPriority priority, std::string* error)
{
	const HANDLE thread = ::GetCurrentThread();
	bool ok = true;
	if (priority == ThreadPriority::Lowest)
	{
		ok = ::SetThreadPriority(thread, THREAD_PRIORITY_LOWEST) != 0;
		::SetThreadPriority(thread, THREAD_MODE_BACKGROUND_BEGIN); // I/O and memory priority too; best effort
	} else {
		::SetThreadPriority(thread, THREAD_MODE_BACKGROUND_END);
		ok = ::SetThreadPriority(thread, priority == ThreadPriority::Raised ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_NORMAL) != 0;
	}
	if (!ok && error)
		*error = "SetThreadPriority failed, error " + std::to_string(::GetLastError());
	return ok;
}

int threadPriorityValue()
{
	return ::GetThreadPriority(::GetCurrentThread());
}

unsigned usableCpus()
{
	DWORD_PTR process = 0, system = 0;
	if (::GetProcessAffinityMask(::GetCurrentProcess(), &process, &system) && process != 0)
	{
		unsigned count = 0;
		for (; process != 0; process &= process - 1)
			++count;
		return count;
	}
	return std::max(1u, std::thread::hardware_concurrency());
}

std::uint64_t availableMemoryBytes()
{
	MEMORYSTATUSEX status = {};
	status.dwLength = sizeof status;
	return ::GlobalMemoryStatusEx(&status) ? static_cast<std::uint64_t>(status.ullAvailPhys) : 0;
}

} // namespace kutil
