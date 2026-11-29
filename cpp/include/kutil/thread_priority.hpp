#pragma once

// Thread priority and the usable CPU count (kenshi-k16.24.1): a worker thread (the nav bake pool) runs at the lowest priority, the
// sim thread may ask for a raise (a dedicated server whose operator granted it). Header only; the OS code is in
// kutil/platform/<posix|windows>/thread_priority.hpp. Every call acts on the calling thread. Linux: a thread's nice value is its
// own and a thread it starts inherits it; Windows: priority is per thread, so a thread started by a lowered one is lowered again.
#include <string>

namespace kutil {

enum class ThreadPriority
{
	Lowest, // Linux/macOS: nice 19 (macOS: QOS_CLASS_BACKGROUND); Windows: THREAD_PRIORITY_LOWEST + background mode
	Normal, // back to the default
	Raised, // Linux: nice -5 (needs CAP_SYS_NICE or an RLIMIT_NICE grant); macOS: QOS_CLASS_USER_INTERACTIVE; Windows: THREAD_PRIORITY_HIGHEST
};

} // namespace kutil

#ifdef _WIN32
#include "kutil/platform/windows/thread_priority.hpp"
#else
#include "kutil/platform/posix/thread_priority.hpp"
#endif

namespace kutil {


// false with `error` set when the OS refused (a raise without the privilege); the priority is then unchanged.
inline bool setThreadPriority(ThreadPriority priority, std::string* error = nullptr)
{
	return platform::setThreadPriority(priority, error);
}

// The calling thread's priority as the OS reports it (Linux/macOS: the nice value; Windows: the THREAD_PRIORITY_ value).
inline int threadPriorityValue()
{
	return platform::threadPriorityValue();
}

// The CPUs this process may run on: the affinity mask (sched_getaffinity / GetProcessAffinityMask), else hardware_concurrency; >= 1.
inline unsigned usableCpus()
{
	return platform::usableCpus();
}

} // namespace kutil
