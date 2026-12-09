// kwall_gen: the made wall generator from files (docs/MADE_WALL.md). kwall_gen --root KENSHI --out DIR (--site FILE | --spec FILE)
#include <cstdio>
#include <string>

#include "kwall/madewall.hpp"
#include "tool_args.hpp"

int main(int argc, char* argv[])
{
	tool_args(argc, argv, "kwall_gen --root KENSHI_INSTALL --out DIR (--site FILE | --spec FILE)", { "--site", "--spec", "--root", "--out" });
	std::string site, spec, root, out;
	for (int i = 1; i + 1 < argc; i += 2)
	{
		const std::string a = argv[i];
		if (a == "--site") { site = argv[i + 1]; }
		else if (a == "--spec") { spec = argv[i + 1]; }
		else if (a == "--root") { root = argv[i + 1]; }
		else if (a == "--out") { out = argv[i + 1]; }
		else { root.clear(); break; }
	}
	if (root.empty() || out.empty() || site.empty() == spec.empty())
	{
		std::fprintf(stderr, "usage: kwall_gen --root KENSHI_INSTALL --out DIR (--site FILE | --spec FILE)\n");
		return 2;
	}
	std::string err;
	if (!kwall::generateFiles(site, spec, root, out, err))
	{
		std::fprintf(stderr, "kwall_gen: %s\n", err.c_str());
		return 1;
	}
	return 0;
}
