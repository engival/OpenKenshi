#include "platform/openfolder.hpp"

#include <filesystem>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace plat {

bool openFolder(const std::string& path, std::string& err)
{
	std::error_code ec;
	std::filesystem::create_directories(path, ec);
#ifdef __APPLE__
	const char* opener = "open";
#else
	const char* opener = "xdg-open";
#endif
	const pid_t pid = fork();
	if (pid < 0) { err = "cannot start " + std::string(opener); return false; }
	if (pid == 0)
	{
		// Detached from our terminal output; the manager outlives a short wait. execvp failing exits 127.
		if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) { _exit(126); }
		execlp(opener, opener, path.c_str(), static_cast<char*>(nullptr));
		_exit(127);
	}
	// xdg-open returns once it has handed the folder over; reap it without blocking the frame for long.
	for (int i = 0; i < 50; ++i)
	{
		int st = 0;
		const pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid)
		{
			if (WIFEXITED(st) && WEXITSTATUS(st) != 0) { err = std::string(opener) + " failed (exit " + std::to_string(WEXITSTATUS(st)) + "); open " + path + " by hand"; return false; }
			return true;
		}
		usleep(20000);
	}
	return true;	// still running (a manager that stays in the foreground): not an error; it is reaped when we exit
}

}
