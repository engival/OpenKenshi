#pragma once

// Thread priority and the usable CPU count (kenshi-k16.24.1): a worker thread (the nav bake pool) runs at the lowest priority, the
// sim thread may ask for a raise (a dedicated server whose operator granted it). The OS code is in
// src/kutil/platform/<posix|windows>/thread_priority.cpp (the kutil library, so no OS header leaks to the users: windows.h's far / near
// broke ksim's names, kenshi-k16.24.17). Every call acts on the calling thread. Linux: a thread's nice value is its own and a thread it starts inherits it; Windows: priority is per thread, so a thread started by a lowered one is lowered again.
#include <cstdint>
#include <string>

namespace kutil {

enum class ThreadPriority
{
	Lowest, // Linux/macOS: nice 19 (macOS: QOS_CLASS_BACKGROUND); Windows: THREAD_PRIORITY_LOWEST + background mode
	Normal, // back to the default
	Raised, // Linux: nice -5 (needs CAP_SYS_NICE or an RLIMIT_NICE grant); macOS: QOS_CLASS_USER_INTERACTIVE; Windows: THREAD_PRIORITY_HIGHEST
};

// false with `error` set when the OS refused (a raise without the privilege); the priority is then unchanged.
bool setThreadPriority(ThreadPriority priority, std::string* error = nullptr);

// The calling thread's priority as the OS reports it (Linux/macOS: the nice value; Windows: the THREAD_PRIORITY_ value).
int threadPriorityValue();

// The CPUs this process may run on: the affinity mask (sched_getaffinity / GetProcessAffinityMask), else hardware_concurrency; >= 1.
unsigned usableCpus();

// Memory a new allocation can use without swapping, in bytes; 0 = unknown (kenshi-k16.24.24). Linux: MemAvailable; macOS: (free + inactive) pages;
// Windows: GlobalMemoryStatusEx ullAvailPhys.
std::uint64_t availableMemoryBytes();

} // namespace kutil
