// --help / -h for every client binary (kenshi-veb4t, user 2026-12-03: "Every single utility in our repo should support --help"): the tool prints
// its usage on stdout and exits 0 before it opens a window, a file or a socket. tools/help_check.sh runs each binary with both flags.
#pragma once
#include <cstdio>
#include <cstring>

namespace helpflag
{
	// anyArg: look at every argument (the tools with options); else only the first (the test drivers, whose argument is a path).
	inline bool wanted(int argc, char** argv, bool anyArg = false)
	{
		for (int i = 1; i < argc; i++)
		{
			if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { return true; }
			if (!anyArg) { break; }
		}
		return false;
	}
	// The help text to stdout; the return value is main's exit status.
	inline int print(const char* text) { fputs(text, stdout); fflush(stdout); return 0; }
}
