#pragma once
#include <functional>
#include <string>
#include <vector>

// The world nav bake gate of the combined OpenKenshi binary (kenshi-uqidk under kenshi-379.40.4). Since master 403e36766 the whole-world navmesh is
// resident and a server without a shared cache refuses to start, so before the in-process server starts the host (1) points KENSHI_NAV_CACHE_SHARED at
// the user's cache root, (2) surveys the tree for this build's recipe and the player's game data (ksim/nav/world_fill.hpp) and (3) acts on the sim's plan:
//	None / CacheOff: start (CacheOff is logged). Fill (under 10 % missing): bake them with the NavBake screen's progress view, then start.
//	Ask (10 % or more): the NavBake screen's Ask view: Download (the published bake, navfetch/), Bake now (WorldFill, cancellable), Open folder, Exit.
// kclient and its forked server never gate (the server child inherits the environment kclient sets under KCLIENT_DEV_TOOLS on Linux).
namespace navgate
{
	// The root the shared tree lives under: the config key session.navcache, else an environment KENSHI_NAV_CACHE_SHARED already set, else the OS default
	// (plat::navCacheDir()). Every build, every platform; the only place the path is decided.
	std::string cacheRoot();
	// At exit (session.cpp's quit path, before the server stops): cancels and joins a running bake or download. A no-op in kclient.
	void shutdown();

#ifdef KENSHI_EMBED_SERVER
	// start_local_server's gate. args are the server's arguments as start_local_server built them; quit asks the app to exit. True: start the server now.
	// False: the gate began (or still runs) its screen; poll_local_server calls tick() and start_local_server again once it clears.
	bool pass(const std::vector<std::string>& args, const std::function<void()>& quit);
	bool active();
	// Every frame while active(): true when the gate cleared and the server may start.
	bool tick();
#endif
}
