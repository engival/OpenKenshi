// kenshi-k16.7.599.2: the server listens before its world loads, and starts its game after. A connect right after the process starts
// succeeds while the world is still building (the `accepting` line, ServerProgress in a loading phase, `listening` not yet printed);
// --load-save NAME starts a KSAV save of --save-dir as the game; --menu starts none: no navmesh and no AI are loaded, the tick holds, and
// ServerProgress says Menu. A missing save fails before the world is built. The navigator is the library one (KSIM_NAV_BAKE_WORLD=1 as
// every ctest server), so the test pays the world build (about 6 s) twice, not the whole-world navmesh.

#include "kutil/platform/socket.hpp"
#include "kworld/loadorder.hpp"
#include "ksim/core/simulation.hpp"
#include "ksim/net/server_progress.hpp"
#include "ksim/net/simlink_saves.hpp"
#include "ksim/net/simlink_status.hpp"
#include "ksim/server_main.hpp"
#include "test_env.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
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
}

int freePort()
{
	int port = 0;
	std::string err;
	kutil::net::Socket fd = kutil::net::tcpListen("127.0.0.1", 0, 1, port, err);
	require(fd != kutil::net::kNoSocket, "no free port: " + err);
	kutil::net::tcpClose(fd);
	return port;
}

struct Run
{
	std::string out, err;
	int code = -1;
	bool connectedEarly = false; // a client connected before the server announced `listening`
	ServerProgress::Snapshot atListen;
	// What the early client read (kenshi-k16.7.599.10): the server HELLO's dataHash and every SERVER_STATUS, in order; whether the server closed it.
	std::uint64_t helloDataHash = ~0ull;
	std::vector<simlink::ServerStatus> statuses;
	bool closedByServer = false;
};

// The early client's side of the wire, by hand: HELLO out, frames in, START_ABORT out.
struct EarlyClient
{
	kutil::net::Socket fd = kutil::net::kNoSocket;
	std::vector<std::uint8_t> in;
	bool abortSent = false;

	void sendFrame(std::uint16_t type, const std::vector<std::uint8_t>& payload)
	{
		std::vector<std::uint8_t> frame(6);
		const std::uint32_t len = static_cast<std::uint32_t>(payload.size() + 2);
		std::memcpy(frame.data(), &len, 4);
		std::memcpy(frame.data() + 4, &type, 2);
		frame.insert(frame.end(), payload.begin(), payload.end());
		kutil::net::tcpSendAll(fd, frame.data(), frame.size());
	}
	void hello()
	{
		std::vector<std::uint8_t> payload;
		simlink::BinaryWriter writer(payload);
		writer.u32("magic", simlink::kMagic);
		writer.u16("protocol", simlink::kProtocol);
		writer.u8("role", 0);
		writer.u64("dataHash", 0);
		writer.str("name", "early");
		sendFrame(simlink::kHello, payload);
	}
	// Reads what is there (up to `waitMs`); false once the server closed the connection.
	bool read(Run& result, int waitMs)
	{
		kutil::net::PollEntry entry{fd, true, false, false, false};
		std::string pollError;
		if (kutil::net::pollSockets(&entry, 1, waitMs, pollError) <= 0 || !entry.readable)
			return true;
		std::uint8_t buffer[8192];
		std::size_t n = 0;
		std::string err;
		const kutil::net::Io io = kutil::net::tcpRecv(fd, buffer, sizeof buffer, n, err);
		if (io == kutil::net::Io::Closed || io == kutil::net::Io::Error)
			return false;
		in.insert(in.end(), buffer, buffer + n);
		while (in.size() >= 6)
		{
			std::uint32_t len;
			std::uint16_t type;
			std::memcpy(&len, in.data(), 4);
			std::memcpy(&type, in.data() + 4, 2);
			if (in.size() < 4 + len)
				break;
			const std::uint8_t* payload = in.data() + 6;
			if (type == simlink::kHello && len >= 2 + 4 + 2 + 1 + 8)
				std::memcpy(&result.helloDataHash, payload + 7, 8);
			else if (type == simlink::kServerStatus)
			{
				simlink::ServerStatus status;
				require(simlink::decodeServerStatus(payload, len - 2, status), "an early SERVER_STATUS does not decode");
				result.statuses.push_back(status);
			}
			in.erase(in.begin(), in.begin() + 4 + len);
		}
		return true;
	}
};

// Runs the server with `extra` words until it listens, connecting to it from the start; then stops it.
// `abortWhenAllowed`: the early client sends START_ABORT at the first status that allows it. `tweak` edits the config before the run. A run that ends by itself
// (a failed start) is read to its close.
Run run(std::vector<std::string> extra, const std::string& saves, bool abortWhenAllowed = false, const std::function<void(ServerConfig&)>& tweak = {})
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
	require(parseServerArgs(static_cast<int>(argv.size()), argv.data(), config) == -1, "the command line did not say run: " + err.str());
	config.progress = std::make_shared<ServerProgress>();
	if (tweak)
		tweak(config);
	std::atomic<bool> stop{false};
	std::atomic<bool> listening{false};
	config.beforeRun = [&]() { listening = true; };
	Run result;
	std::thread server([&]() { result.code = runServer(config, stop); });
	EarlyClient early;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(240);
	while (early.fd == kutil::net::kNoSocket && std::chrono::steady_clock::now() < deadline && !listening)
	{
		std::string connectError;
		early.fd = kutil::net::tcpConnect("127.0.0.1", std::to_string(port), connectError);
		if (early.fd == kutil::net::kNoSocket)
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	result.connectedEarly = early.fd != kutil::net::kNoSocket && !listening;
	bool open = early.fd != kutil::net::kNoSocket;
	if (open)
		early.hello();
	while (!listening && result.code == -1 && std::chrono::steady_clock::now() < deadline)
	{
		if (open)
			open = early.read(result, 50);
		else
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		if (abortWhenAllowed && !early.abortSent && !result.statuses.empty() && (result.statuses.back().flags & simlink::kStatusAbortAllowed) != 0)
		{
			early.sendFrame(simlink::kStartAbort, {1, 0, 0, 0});
			early.abortSent = true;
		}
	}
	// The responder's last status and its close (a failed start, or the full server taking the socket over).
	for (const auto drainEnd = std::chrono::steady_clock::now() + std::chrono::seconds(5); open && std::chrono::steady_clock::now() < drainEnd;)
		open = early.read(result, 100);
	result.closedByServer = early.fd != kutil::net::kNoSocket && !open;
	result.atListen = config.progress->get();
	stop = true;
	server.join();
	kutil::net::tcpClose(early.fd);
	result.out = out.str();
	result.err = err.str();
	return result;
}

} // namespace

int main()
{
	try
	{
		setenv("KSIM_NAV_BAKE_WORLD", "1", 1); // a ctest server: the library navigator, no whole-world navmesh
		const std::string saves = "ksim_server_early_listen_saves";
		std::filesystem::remove_all(saves);
		std::filesystem::create_directories(saves);

		// A missing save fails before the world is built (no data load, no 6 s).
		{
			const Run missing = run({"--load-save", "nothere"}, saves);
			require(missing.code == 1 && missing.err.find("--load-save: no save 'nothere'") != std::string::npos, "a missing save: " + missing.err);
			require(missing.err.find("world ready") == std::string::npos, "a missing save built the world first");
		}

		std::uint64_t savedTick = 0;
		{
			const kworld::LoadOrder order = kworld::resolveLoadOrder(KENSHI_DATA);
			SpawnOptions settleOff;
			settleOff.settleSeconds = 0;
			Simulation sim = Simulation::newGame(KENSHI_DATA, order, settleOff);
			sim.run(5);
			savedTick = sim.clockTick();
			sim.saveGame(simlink::savePath(saves, "early"));
		}

		// A cold nav cache (kenshi-k16.7.599.5, .10): a private empty tree, no shared one, the whole-world navmesh on (not the ctest server's).
		const auto coldCache = [&](const std::function<void(const std::string& cold)>& body)
		{
			const char* oldCache = std::getenv("KENSHI_NAV_CACHE");
			const char* oldShared = std::getenv("KENSHI_NAV_CACHE_SHARED");
			const std::string keepCache = oldCache != nullptr ? oldCache : "", keepShared = oldShared != nullptr ? oldShared : "";
			setenv("KSIM_NAV_BAKE_WORLD", "0", 1);
			const std::string cold = std::filesystem::absolute("ksim_server_early_listen_cold").string();
			std::filesystem::remove_all(cold);
			setenv("KENSHI_NAV_CACHE", cold.c_str(), 1);
			setenv("KENSHI_NAV_CACHE_SHARED", "", 1);
			body(cold);
			std::filesystem::remove_all(cold);
			setenv("KSIM_NAV_BAKE_WORLD", "1", 1);
			if (oldCache != nullptr) setenv("KENSHI_NAV_CACHE", keepCache.c_str(), 1); else unsetenv("KENSHI_NAV_CACHE");
			if (oldShared != nullptr) setenv("KENSHI_NAV_CACHE_SHARED", keepShared.c_str(), 1); else unsetenv("KENSHI_NAV_CACHE_SHARED");
		};
		const auto lastStatus = [](const Run& r) -> const simlink::ServerStatus&
		{
			require(!r.statuses.empty(), "the early client read no SERVER_STATUS: " + r.err);
			return r.statuses.back();
		};

		// --nav-cold-bake no (kenshi-k16.7.599.5): a cold nav cache fails the game start fast, with the missing-zone count, and bakes nothing. The early
		// client is told (SERVER_STATUS state 5, reasonKind 2) before the process exits and the connection closes.
		coldCache([&](const std::string&)
		{
			const Run noBake = run({"--load-save", "early", "--nav-cold-bake", "no"}, saves);
			require(noBake.code == 1 && noBake.err.find("--nav-cold-bake no: the navmesh cache is missing 4096 of 4096 zones") != std::string::npos, "--nav-cold-bake no on a cold cache: " + noBake.err);
			require(noBake.err.find("nav fill:") == std::string::npos, "--nav-cold-bake no started a fill");
			require(lastStatus(noBake).state == simlink::kStatusFailed && lastStatus(noBake).reasonKind == ServerProgress::kReasonColdNoBake
				&& lastStatus(noBake).reason.find("missing 4096 of 4096 zones") != std::string::npos && lastStatus(noBake).dataHash != 0, "--nav-cold-bake no: the early client's last status is Failed kind 2 with the reason");
			require(noBake.closedByServer, "--nav-cold-bake no: the failed start leaves the early connection open");
		});

		// Not enough free space for the cache (a fake free figure): Failed kind 1, no bake.
		coldCache([&](const std::string&)
		{
			const Run noSpace = run({"--load-save", "early"}, saves, false, [](ServerConfig& config) { config.fillFreeBytes = 1000; });
			require(noSpace.code == 1 && noSpace.err.find("not enough disk space") != std::string::npos, "a cache that does not fit: " + noSpace.err);
			require(lastStatus(noSpace).state == simlink::kStatusFailed && lastStatus(noSpace).reasonKind == ServerProgress::kReasonNoSpace
				&& lastStatus(noSpace).reason.find("not enough disk space") != std::string::npos, "no space: the early client's last status is Failed kind 1");
		});

		// START_ABORT during a cold fill: the client sends it at the first status with the abort flag; the bake stops, the start fails (kind 3), the
		// zones already written stay and no manifest is written. States on the way never go backwards in serial; the bar counted zones.
		coldCache([&](const std::string& cold)
		{
			const Run aborted = run({"--load-save", "early"}, saves, true, [](ServerConfig& config) { config.fillFreeBytes = 1ull << 50; });
			require(aborted.code == 1 && aborted.err.find("the navmesh bake was aborted") != std::string::npos, "the abort did not stop the bake: " + aborted.err);
			require(lastStatus(aborted).state == simlink::kStatusFailed && lastStatus(aborted).reasonKind == ServerProgress::kReasonAborted, "abort: the last status is Failed kind 3");
			bool sawBaking = false, allowed = false;
			std::uint32_t serial = 0;
			for (const simlink::ServerStatus& status : aborted.statuses)
			{
				require(status.serial >= serial, "status serials went backwards");
				serial = status.serial;
				sawBaking = sawBaking || (status.state == simlink::kStatusLoadingGame && status.total > 0 && !status.cachePath.empty());
				allowed = allowed || (status.flags & simlink::kStatusAbortAllowed) != 0;
			}
			require(allowed && sawBaking, "abort: the early client saw the bake's count and cache path and the abort flag");
			bool manifest = false;
			std::error_code ec;
			for (const auto& entry : std::filesystem::recursive_directory_iterator(cold, ec))
				manifest = manifest || entry.path().filename() == "manifest.knm";
			require(!manifest, "abort: a manifest was written for a partial tree");
		});

		const Run load = run({"--load-save", "early"}, saves);
		require(load.code == 0, "--load-save run failed: " + load.err);
		require(load.connectedEarly, "no client could connect before the world was built (the server listened late)");
		require(load.out.rfind("accepting ", 0) == 0 && load.out.find("\nlistening ") != std::string::npos, "the accepting line comes first, then listening: " + load.out);
		require(load.atListen.phase == ServerProgress::Phase::Ready, "--load-save: the progress is not Ready at listening");
		// The early client (kenshi-k16.7.599.10): the server HELLO had no data hash yet (0), the statuses start before the data is loaded and run to Ready
		// with the hash, serials increase, and the server closes the connection when the full server takes the socket.
		require(load.helloDataHash == 0, "an early HELLO carries dataHash 0 (not known yet)");
		require(!load.statuses.empty() && load.statuses.front().state <= simlink::kStatusLoadingData && load.statuses.front().dataHash == 0, "the first early status is before the data");
		require(lastStatus(load).state == simlink::kStatusReady && lastStatus(load).dataHash != 0, "the last early status is Ready with the data hash");
		for (std::size_t i = 1; i < load.statuses.size(); ++i)
			require(load.statuses[i].serial > load.statuses[i - 1].serial, "early status serials do not increase");
		require(load.closedByServer, "the early connection stays open past the handover to the full server");
		require(load.err.find("load-save early: clock tick " + std::to_string(savedTick)) != std::string::npos, "the save was not loaded: " + load.err);

		// --menu, and a launch with no game option (kenshi-k16.7.599.6), is the menu state.
		for (const std::string& label : {std::string("--menu"), std::string("no game option")})
		{
			const Run menu = run(label == "--menu" ? std::vector<std::string>{"--menu"} : std::vector<std::string>{}, saves);
			require(menu.code == 0, label + " run failed: " + menu.err);
			require(menu.connectedEarly, label + ": no early connect");
			require(menu.atListen.phase == ServerProgress::Phase::Menu, label + ": the progress is not Menu at listening");
			require(menu.err.find("ksim_server: navmesh ") == std::string::npos && menu.err.find("squad AI on") == std::string::npos,
				label + " loaded a navmesh or started the AI before a game start: " + menu.err);
			require(menu.err.find("load-save") == std::string::npos, label + " loaded a save");
		}

		std::filesystem::remove_all(saves);
		std::cout << "ksim_server_early_listen: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_server_early_listen: FAILED: " << e.what() << "\n";
		return 1;
	}
}
