// setThreadPriority / threadPriorityValue / usableCpus, POSIX (see kutil/thread_priority.hpp; compiled here so the OS headers stay out of its users, kenshi-k16.24.17). One header for Linux and macOS: they
// differ in two spots (the thread id for setpriority, the affinity mask), both behind #ifdef __APPLE__ / __linux__.
#include "kutil/thread_priority.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <sys/resource.h>
#include <unistd.h>
#ifdef __linux__
#include <sched.h>
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <pthread.h>
#include <pthread/qos.h>
#endif

namespace kutil {

#ifdef __linux__
static id_t threadId() { return static_cast<id_t>(::syscall(SYS_gettid)); }
#endif

bool setThreadPriority(ThreadPriority priority, std::string* error)
{
#ifdef __APPLE__
	const qos_class_t qos = priority == ThreadPriority::Lowest ? QOS_CLASS_BACKGROUND
		: priority == ThreadPriority::Raised ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_DEFAULT;
	if (const int code = ::pthread_set_qos_class_self_np(qos, 0))
	{
		if (error)
			*error = std::strerror(code);
		return false;
	}
	return true;
#else
	const int nice = priority == ThreadPriority::Lowest ? 19 : priority == ThreadPriority::Raised ? -5 : 0;
	if (::setpriority(PRIO_PROCESS, threadId(), nice) != 0)
	{
		if (error)
			*error = std::strerror(errno);
		return false;
	}
	return true;
#endif
}

int threadPriorityValue()
{
#ifdef __APPLE__
	// macOS sets a thread's QoS class, not its nice value (getpriority reads the process): report the class on the nice scale setThreadPriority
	// uses elsewhere (Lowest 19, Raised -5, default 0; GitHub CI macOS, kenshi-k16.24.17)
	qos_class_t qos = QOS_CLASS_UNSPECIFIED;
	int relative = 0;
	if (::pthread_get_qos_class_np(::pthread_self(), &qos, &relative) != 0)
		return 0;
	return qos == QOS_CLASS_BACKGROUND || qos == QOS_CLASS_UTILITY ? 19 : qos == QOS_CLASS_USER_INTERACTIVE ? -5 : 0;
#else
	errno = 0;
	return ::getpriority(PRIO_PROCESS, threadId());
#endif
}

unsigned usableCpus()
{
#ifdef __linux__
	cpu_set_t set;
	CPU_ZERO(&set);
	if (::sched_getaffinity(0, sizeof set, &set) == 0 && CPU_COUNT(&set) > 0)
		return static_cast<unsigned>(CPU_COUNT(&set));
#endif
	return std::max(1u, std::thread::hardware_concurrency());
}

std::uint64_t availableMemoryBytes()
{
#ifdef __APPLE__
	vm_statistics64_data_t stats;
	mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
	if (::host_statistics64(::mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count) != KERN_SUCCESS)
		return 0;
	vm_size_t page = 0;
	if (::host_page_size(::mach_host_self(), &page) != KERN_SUCCESS)
		return 0;
	return (static_cast<std::uint64_t>(stats.free_count) + stats.inactive_count) * page;
#else
	std::ifstream info("/proc/meminfo");
	std::string key, unit;
	std::uint64_t kb = 0;
	while (info >> key >> kb >> unit)
		if (key == "MemAvailable:")
			return kb * 1024;
	return 0;
#endif
}

} // namespace kutil
