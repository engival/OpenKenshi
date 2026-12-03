#pragma once
// --help / -h for the hand-run tools (kenshi-k16.15.98): usage to stdout and exit 0, before any work; an unknown --option is
// usage on stderr and exit 2, never taken as a path. Call first in main(). `known` lists the --options the tool parses
// (compared up to an '='); an argument after a bare "--" is not looked at.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

inline void tool_args(int argc, char** argv, const char* usage, std::initializer_list<const char*> known = {})
{
	for (int i = 1; i < argc; ++i)
		if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
		{
			std::fprintf(stdout, "usage: %s\n", usage);
			std::exit(0);
		}
	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--") == 0)
			break;
		if (argv[i][0] != '-' || argv[i][1] != '-')
			continue;
		bool ok = false;
		for (const char* name : known)
		{
			const std::size_t n = std::strlen(name);
			ok = ok || (std::strncmp(argv[i], name, n) == 0 && (argv[i][n] == '\0' || argv[i][n] == '='));
		}
		if (!ok)
		{
			std::fprintf(stderr, "%s: unknown option %s\nusage: %s\n", argv[0], argv[i], usage);
			std::exit(2);
		}
	}
}
