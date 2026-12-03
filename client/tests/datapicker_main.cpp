// Test driver for datapicker_check.sh: datasetting::resolve exactly as main.cpp calls it, built without the dev build's KENSHI_DATA default.
#include <cstdio>
#include "app/helpflag.hpp"
#include <string>
#include "platform/datasetting.hpp"
int main(int argc, char** argv)
{
	if (helpflag::wanted(argc, argv)) { return helpflag::print("datapicker_test: datasetting::resolve exactly as kclient calls it, without the dev build's KENSHI_DATA default (driver of tools/datapicker_check.sh).\nusage: datapicker_test [DATA_DIR]\nPrints data=<resolved dir>; no window. Env: KENSHI_DATA, HOME (the saved setting).\n"); }
	std::string out, why;
	if (!datasetting::resolve(argc > 1 ? argv[1] : "", out, why)) { fprintf(stderr, "kclient: %s", why.c_str()); return 1; }
	printf("data=%s\n", out.c_str());
	return 0;
}
