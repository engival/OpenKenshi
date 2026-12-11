// kenshi-k16.7.599.7: a --menu server's load_game of a save with a stood player building (its .knavz sidecar beside it) and a town in another version
// loads each zone once (k16.7.599.3's end-to-end path). A save is made as ksim_nav_load_plan makes it (plus a town set to a variant), the cache warmed
// privately, then ksim_server --menu --nav-zones <box> is started and a client sends load_game over the wire. The log must say: 0 tiles loaded then
// replaced, the building's zones from the sidecar, the variant town in force. The same save through --load-save (the old after-load path) is run for
// the game-start times, printed. Runs against the install (KENSHI_DATA); exit 77 without the navtiles.

#include "kutil/platform/socket.hpp"
#include "knav/native.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "kworld/loadorder.hpp"
#include "ksim/core/command.hpp"
#include "build_altitude.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/nav/navigator.hpp"
#include "ksim/net/server_progress.hpp"
#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_saves.hpp"
#include "ksim/net/simlink_scenario.hpp"
#include "ksim/server_main.hpp"
#include "test_env.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace ksim;

void require(bool ok, const std::string& what)
{
	if (!ok)
		throw std::runtime_error(what);
	std::printf("ok  %s\n", what.c_str());
}

struct Run
{
	std::string err;
	int code = -1;
	double seconds = 0; // from the start of the order (menu) or of the process (--load-save) to Ready
};

int freePort()
{
	int port = 0;
	std::string err;
	kutil::net::Socket fd = kutil::net::tcpListen("127.0.0.1", 0, 1, port, err);
	if (fd == kutil::net::kNoSocket)
		throw std::runtime_error("no free port: " + err);
	kutil::net::tcpClose(fd);
	return port;
}

void sendFrame(kutil::net::Socket fd, std::uint16_t type, const std::vector<std::uint8_t>& payload)
{
	std::vector<std::uint8_t> frame(6);
	const std::uint32_t len = static_cast<std::uint32_t>(payload.size() + 2);
	std::memcpy(frame.data(), &len, 4);
	std::memcpy(frame.data() + 4, &type, 2);
	frame.insert(frame.end(), payload.begin(), payload.end());
	kutil::net::tcpSendAll(fd, frame.data(), frame.size());
}

// Reads frames (up to `waitMs`) and returns the server HELLO's dataHash once seen.
bool readHello(kutil::net::Socket fd, std::vector<std::uint8_t>& in, std::uint64_t& hash, int waitMs)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
	while (std::chrono::steady_clock::now() < end)
	{
		kutil::net::PollEntry entry{fd, true, false, false, false};
		std::string pollError;
		if (kutil::net::pollSockets(&entry, 1, 100, pollError) > 0 && entry.readable)
		{
			std::uint8_t buffer[65536];
			std::size_t n = 0;
			std::string err;
			const kutil::net::Io io = kutil::net::tcpRecv(fd, buffer, sizeof buffer, n, err);
			if (io == kutil::net::Io::Closed || io == kutil::net::Io::Error)
				return false;
			in.insert(in.end(), buffer, buffer + n);
		}
		while (in.size() >= 6)
		{
			std::uint32_t len;
			std::uint16_t type;
			std::memcpy(&len, in.data(), 4);
			std::memcpy(&type, in.data() + 4, 2);
			if (in.size() < 4 + len)
				break;
			if (type == simlink::kHello && len >= 2 + 4 + 2 + 1 + 8)
			{
				std::memcpy(&hash, in.data() + 6 + 7, 8);
				return true;
			}
			in.erase(in.begin(), in.begin() + 4 + len);
		}
	}
	return false;
}

// Starts ksim_server with `extra`, waits for listening, runs `afterListen` (the client), and waits for Ready; returns the log.
Run serve(const std::vector<std::string>& extra, const std::string& saves, bool menu, const std::string& saveName)
{
	const int port = freePort();
	std::vector<std::string> words = {"ksim_server", "--listen", "127.0.0.1:" + std::to_string(port), "--save-dir", saves};
	words.insert(words.end(), extra.begin(), extra.end());
	std::vector<char*> argv;
	for (std::string& word : words)
		argv.push_back(word.data());
	std::ostringstream out, err;
	ServerConfig config;
	config.log = &err;
	config.out = &out;
	require(parseServerArgs(static_cast<int>(argv.size()), argv.data(), config) == -1, "the command line says run: " + err.str());
	config.progress = std::make_shared<ServerProgress>();
	std::atomic<bool> stop{false}, listening{false};
	config.beforeRun = [&]() { listening = true; };
	Run result;
	const auto begun = std::chrono::steady_clock::now();
	std::thread server([&]() { result.code = runServer(config, stop); });
	const auto deadline = begun + std::chrono::seconds(400);
	const auto elapsed = [&]() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count(); };
	while (!listening && result.code == -1 && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	kutil::net::Socket fd = kutil::net::kNoSocket;
	double orderAt = 0;
	// The menu client: connect, answer the HELLO that carries the data hash (the early responder's is 0 or its connection closes at the handover),
	// send load_game; a connection that closes before the game starts (the handover) is made again and the order sent again.
	const auto connectAndOrder = [&]()
	{
		if (fd != kutil::net::kNoSocket)
			kutil::net::tcpClose(fd);
		std::string connectError;
		std::vector<std::uint8_t> in;
		std::uint64_t hash = 0;
		fd = kutil::net::tcpConnect("127.0.0.1", std::to_string(port), connectError);
		if (fd == kutil::net::kNoSocket || !readHello(fd, in, hash, 3000) || hash == 0)
			return;
		std::vector<std::uint8_t> payload;
		simlink::BinaryWriter hello(payload);
		hello.u32("magic", simlink::kMagic);
		hello.u16("protocol", simlink::kProtocol);
		hello.u8("role", 0);
		hello.u64("dataHash", hash);
		hello.str("name", "menuload");
		sendFrame(fd, simlink::kHello, payload);
		payload.clear();
		simlink::BinaryWriter order(payload);
		order.u32("clientSeq", 1);
		order.u16("kind", 81);
		order.str("name", saveName);
		order.u8("resetPositions", 0);
		orderAt = elapsed();
		sendFrame(fd, simlink::kOrder, payload);
	};
	bool closed = menu;
	int connects = 0;
	while (result.code == -1 && config.progress->get().phase != ServerProgress::Phase::Ready && std::chrono::steady_clock::now() < deadline)
	{
		if (menu && listening && closed && config.progress->get().phase != ServerProgress::Phase::StartingGame
			&& config.progress->get().phase != ServerProgress::Phase::LoadingNavmesh)
		{
			connectAndOrder();
			++connects;
			closed = fd == kutil::net::kNoSocket;
		}
		if (fd != kutil::net::kNoSocket)
		{
			kutil::net::PollEntry entry{fd, true, false, false, false};
			std::string pollError;
			if (kutil::net::pollSockets(&entry, 1, 50, pollError) > 0 && entry.readable)
			{
				std::uint8_t buffer[65536];
				std::size_t n = 0;
				std::string e;
				const kutil::net::Io io = kutil::net::tcpRecv(fd, buffer, sizeof buffer, n, e);
				if (io == kutil::net::Io::Closed || io == kutil::net::Io::Error)
					closed = true;
			}
		} else {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}
	std::printf("menu client: %d connection(s)\n", connects);
	result.seconds = elapsed() - orderAt;
	stop = true;
	server.join();
	if (fd != kutil::net::kNoSocket)
		kutil::net::tcpClose(fd);
	result.err = err.str();
	return result;
}

std::string lineWith(const std::string& log, const std::string& needle)
{
	const std::size_t at = log.find(needle);
	if (at == std::string::npos)
		return {};
	const std::size_t from = log.rfind('\n', at);
	const std::size_t to = log.find('\n', at);
	return log.substr(from == std::string::npos ? 0 : from + 1, to == std::string::npos ? std::string::npos : to - (from == std::string::npos ? 0 : from + 1));
}

} // namespace

int main()
{
	try
	{
		if (!std::filesystem::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_server_menu_load: SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		setenv("KSIM_NAV_BAKE_WORLD", "1", 1); // a ctest server; --nav-zones below still makes the resident load run over a box
		const std::string base = std::filesystem::absolute("ksim_server_menu_load_work").string();
		std::filesystem::remove_all(base);
		const std::string saves = base + "/saves", cacheDir = base + "/navcache";
		std::filesystem::create_directories(saves);
		setenv("KENSHI_NAV_CACHE", cacheDir.c_str(), 1);
		setenv("KENSHI_NAV_CACHE_SHARED", "", 1);

		const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA, {});
		SpawnOptions spawn;
		spawn.seed = 1;
		const double bx = 29990.818, bz = -83488.695;
		const kworld::ZoneCell home = kworld::zoneCellOf(bx, bz);
		const std::string path = simlink::savePath(saves, "menuload");

		Simulation game = Simulation::newGame(KENSHI_DATA, order, spawn);
		const auto gameData = game.gameData();
		game.setGameData(gameData);
		const kdata::Record* faction = nullptr;
		for (const kdata::Record* record : gameData->byType(kworld::itemTypeByName("FACTION")))
			if (record->name == "Nameless")
				faction = record;
		require(faction != nullptr, "the Nameless faction record");
		game.createPlayerFaction(faction->stringID);
		NativeCacheOptions cache;
		cache.dir = cacheDir;
		cache.sharedDir.clear();
		cache.worldKey = simlink::dataHash(order); // the server's key (context.dataHash), so its cache tree is this one
		cache.keepTrees = 1;
		const auto quiet = [](const std::string&) {};
		const auto probe = MeshNavigator::openNative(KENSHI_DATA, {}, quiet, gameData.get(), cache);
		game.enableNavigation(probe);

		// The town variant nearest the building (by the box that holds both).
		const kworld::TownVariant* variant = nullptr;
		int best = 1 << 30;
		const auto boxOf = [&](const kworld::TownVariant& one)
		{
			int x0 = home.x, x1 = home.x, z0 = home.z, z1 = home.z;
			for (const kworld::ZoneCell zone : one.zones)
				x0 = std::min(x0, zone.x), x1 = std::max(x1, zone.x), z0 = std::min(z0, zone.z), z1 = std::max(z1, zone.z);
			return std::array<int, 4>{x0 - 1, z0 - 1, x1 + 1, z1 + 1};
		};
		for (const kworld::TownVariant& one : probe->townVariants())
		{
			bool near = one.zones.empty(); // a variant within a cell of the building is swapped after the load (its key moves with the placement)
			for (const kworld::ZoneCell zone : one.zones)
				near = near || (std::abs(zone.x - home.x) <= 1 && std::abs(zone.z - home.z) <= 1);
			if (near)
				continue;
			const auto box = boxOf(one);
			const int area = (box[2] - box[0] + 1) * (box[3] - box[1] + 1);
			if (area < best)
				best = area, variant = &one;
		}
		require(variant != nullptr && best <= 400, "a variant town near the building (box of " + std::to_string(best) + " zones)");
		const auto box = boxOf(*variant);
		const std::string zoneBox = std::to_string(box[0]) + "," + std::to_string(box[1]) + "," + std::to_string(box[2]) + "," + std::to_string(box[3]);
		std::vector<kworld::ZoneCell> zones;
		for (int z = box[1]; z <= box[3]; ++z)
			for (int x = box[0]; x <= box[2]; ++x)
				zones.push_back({x, z});

		BuildOrder build;
		for (const std::string& sid : game.unlockedBuildings(game.completedResearch()))
		{
			const kdata::Record* record = gameData->find(sid);
			if (record != nullptr && record->findRefs("doors") != nullptr && !record->findRefs("doors")->entries.empty())
			{
				build.record = sid;
				break;
			}
		}
		require(!build.record.empty(), "an unlocked building with doors");
		build.x = bx;
		build.z = bz;
		build.y = game.groundHeight(bx, bz).value_or(0.0);
		require(test::settleBuildAltitude(game, build).empty(), "the order is placeable at an altitude inside the window");
		game.enqueue(Command::buildPlace(build));
		game.run(3);
		require(test::waitStandBake(game), "the construction's zone bake landed");
		bool varied = false;
		const_cast<flecs::world&>(game.world().ecs()).each([&](state::TownState& town)
		{
			if (town.rootSid == variant->root)
				town.activeSid = variant->sid, varied = true;
		});
		require(varied, "the variant's town is in the world (" + variant->root + " -> " + variant->sid + ")");
		game.saveGame(path);
		require(std::filesystem::exists(path + ".knavz"), "the save has its .knavz sidecar");
		// Warm the private cache over the box (a cold bake is not what is timed).
		std::vector<kworld::ZoneCell> warm = zones;
		for (int dz = -1; dz <= 1; ++dz) // the server's hub zones are resident too
			for (int dx = -1; dx <= 1; ++dx)
				warm.push_back({simlink::kHubZoneX + dx, simlink::kHubZoneZ + dz});
		// A navigator that never saw the building: the base keys it writes are the ones a player's cache holds (the probe's keys moved with the placement).
		const auto warmer = MeshNavigator::openNative(KENSHI_DATA, {}, quiet, gameData.get(), cache);
		warmer->makeResident(warm);
		require(warmer->swapTownVariant(variant->root, variant->sid), "the variant's zone entries are cached");

		// --menu, then load_game over the wire.
		const Run menu = serve({"--menu", "--nav-zones", zoneBox}, saves, true, "menuload");
		require(menu.code == 0 || menu.code == -1, "the --menu run ended cleanly: " + menu.err);
		const std::string loaded = lineWith(menu.err, "resident load:");
		require(!loaded.empty(), "the menu game start printed the resident load line:\n" + menu.err);
		std::printf("%s\n%s\n", lineWith(menu.err, "ksim_server: save plan:").c_str(), loaded.c_str());
		require(loaded.find(" 0 tiles loaded then replaced") != std::string::npos, "no tile was loaded then replaced: " + loaded);
		require(loaded.find("town versions in force: 1") != std::string::npos, "the variant town is in force at the load: " + loaded);
		require(loaded.find(" 1 planned buildings") != std::string::npos, "the saved building was planned: " + loaded);
		const std::string plan = lineWith(menu.err, "nav plan:");
		require(!plan.empty() && plan.find(" 0 zones from the sidecar") == std::string::npos, "the building's zones come from the sidecar: " + plan);
		require(menu.err.find("game start: navmesh and AI ready") != std::string::npos, "the game start finished");

		// The same save through --load-save: the old after-load path, for the time.
		const Run old = serve({"--load-save", "menuload", "--nav-zones", zoneBox}, saves, false, "");
		require(old.code == 0 || old.code == -1, "the --load-save run ended cleanly: " + old.err);
		const std::string oldLoad = lineWith(old.err, "resident load:");
		std::printf("--load-save: %s\n", oldLoad.c_str());
		std::printf("TIMING menu load_game order -> Ready %.1f s; --load-save process start -> Ready %.1f s (includes the world build)\n", menu.seconds, old.seconds);
		std::printf("%s\n%s\n", lineWith(menu.err, "game start:").c_str(), lineWith(old.err, "load-save menuload:").c_str());
		std::filesystem::remove_all(base);
		std::printf("PASS\n");
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_server_menu_load: " << e.what() << "\n";
		return 1;
	}
}
