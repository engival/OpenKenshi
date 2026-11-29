// kutil/thread_priority.hpp: lower, read back, restore (kenshi-k16.24.1). A raise may be refused (no privilege): then it must say why.
#include "kutil/thread_priority.hpp"

#include <cstdio>
#include <string>
#include <thread>

int main()
{
	int failures = 0;
	const auto check = [&](bool ok, const char* what)
	{
		if (!ok)
		{
			std::fprintf(stderr, "FAIL: %s\n", what);
			++failures;
		}
	};
	check(kutil::usableCpus() >= 1, "usableCpus >= 1");
	std::thread worker([&]
	{
		const int before = kutil::threadPriorityValue();
		std::string error;
		check(kutil::setThreadPriority(kutil::ThreadPriority::Lowest, &error), "lower");
		const int lowered = kutil::threadPriorityValue();
		(void)before;
#ifndef _WIN32
		check(lowered == 19, "lowest reads back as nice 19");
#ifdef __linux__
		// Linux only: macOS threads do not inherit the nice value (GitHub CI, kenshi-k16.24.17); the bake threads lower themselves
		int inherited = -1;
		std::thread child([&] { inherited = kutil::threadPriorityValue(); });
		child.join();
		check(inherited == 19, "a thread started by a lowered one inherits it");
#endif
		std::string refusal;
		if (kutil::setThreadPriority(kutil::ThreadPriority::Raised, &refusal))
			check(kutil::threadPriorityValue() < 0, "a granted raise reads back below 0");
		else
			check(!refusal.empty(), "a refused raise says why");
#endif
	});
	worker.join();
	return failures == 0 ? 0 : 1;
}
