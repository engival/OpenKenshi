// The TCP half of the SIMLINK server: one single-threaded loop that accepts a client, reads
// order frames, ticks the simulation in real time and writes snapshots. Sockets through kutil/platform/socket.hpp (POSIX or Winsock).

#include "ksim/net/simlink.hpp"
#include "ksim/net/simlink_status.hpp"
#include "kutil/crashlog.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <stdexcept>

#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <set>

namespace ksim::simlink {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxOutbound = 64u << 20; // a client that stops reading is dropped
constexpr double kMenuGraceSeconds = 30.0; // DIALOGUE.md 13.3: the session grace (MULTIPLAYER 2c default) before a lone menu ends
constexpr int kFlushGraceMs = 2000; // after ERROR: time the client gets to read it before the close

[[noreturn]] void fail(const std::string& what, const std::string& reason)
{
	throw std::runtime_error("simlink: " + what + ": " + reason);
}

struct Client
{
	kutil::net::Socket fd = kutil::net::kNoSocket;
	std::vector<std::uint8_t> held; // read by a game start's pump while the loop was held: joins `in` at the next pass
	std::vector<std::uint8_t> in;
	std::vector<std::uint8_t> out;
	std::size_t outSent = 0;
	std::unique_ptr<Session> session;
	bool closeAfterFlush = false;
	bool initialSent = false;
	StatusPacer pacer{true}; // SERVER_STATUS frames (kenshi-k16.7.599.10); a failed start is followed by the menu
	Clock::time_point lastFrame;    // last complete frame of any type (HELLO or PING included)
	Clock::time_point frameStarted; // when the oldest unfinished frame's first byte arrived
	Clock::time_point rateWindow;
	Clock::time_point closeAt;      // set with closeAfterFlush
};

} // namespace

SimLinkServer::SimLinkServer(Simulation& sim, ServerContext& context, ServerOptions options)
	: sim_(sim)
	, ctx_(context)
	, options_(std::move(options))
{
}

SimLinkServer::~SimLinkServer()
{
	kutil::net::tcpClose(listenFd_);
}

int SimLinkServer::listen()
{
	std::string err;
	int port = options_.adoptPort;
	if (options_.adoptSocket != kutil::net::kNoSocket)
	{
		listenFd_ = options_.adoptSocket;
		options_.adoptSocket = kutil::net::kNoSocket;
	} else {
		listenFd_ = kutil::net::tcpListen(options_.host, options_.port, 1, port, err);
		if (listenFd_ == kutil::net::kNoSocket)
			throw std::runtime_error("simlink: " + err);
	}
	if (options_.onListening)
		options_.onListening(port);
	return port;
}

void SimLinkServer::run(const std::atomic<bool>& stop)
{
	if (listenFd_ == kutil::net::kNoSocket)
		throw std::logic_error("SimLinkServer::run before listen");
	std::ofstream record;
	if (!options_.recordPath.empty())
	{
		record.open(options_.recordPath, std::ios::binary | std::ios::trunc);
		if (!record)
			throw std::runtime_error("simlink: cannot write " + options_.recordPath);
	}

	Client client;
	const auto drop = [&]()
	{
		kutil::net::tcpClose(client.fd);
		// A gone client leaves nothing running away: its driven characters stop (SIMLINK.md
		// section 12). One client is served at a time, so every driven character is its.
		if (client.session && sim_.combat() != nullptr)
		{
			for (const CombatArena::Member& m : sim_.combat()->members())
			{
				if (!m.fighter.driving())
					continue;
				Command stopDrive = Command::fighterDrive(state::Id{m.id}, 0, m.fighter.driveHeading, 0, 0);
				stopDrive.tick = sim_.clockTick() + 1;
				sim_.enqueue(stopDrive);
				ctx_.orderLog.push_back(OrderLogEntry{stopDrive.tick, 0, 20, true, stopDrive,
					"drive id=" + std::to_string(m.id) + " drive=0 (client gone)"});
			}
		}
		client = Client{};
	};
	const auto queue = [&](const std::vector<std::uint8_t>& bytes)
	{
		client.out.insert(client.out.end(), bytes.begin(), bytes.end());
		if (record.is_open())
			record.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	};
	const auto flush = [&]() -> bool
	{
		while (client.outSent < client.out.size())
		{
			std::size_t n = 0;
			std::string sendError;
			const kutil::net::Io io = kutil::net::tcpSend(client.fd, client.out.data() + client.outSent, client.out.size() - client.outSent, n, sendError);
			if (io == kutil::net::Io::Ok)
			{
				client.outSent += n;
				continue;
			}
			if (io == kutil::net::Io::WouldBlock)
				break;
			return false; // reset or broken pipe
		}
		if (client.outSent == client.out.size())
		{
			client.out.clear();
			client.outSent = 0;
		}
		return client.out.size() - client.outSent <= kMaxOutbound;
	};

	// End this client (and only this client): ERROR if we can, then close once it is flushed.
	// Whatever is already in `out` is whole frames, so the ERROR lands on a frame boundary.
	const auto end = [&](const std::string& text, bool sendError)
	{
		if (client.fd == kutil::net::kNoSocket || client.closeAfterFlush)
			return;
		if (sendError && client.session)
		{
			try
			{
				std::vector<std::uint8_t> bytes;
				BinaryWriter writer(bytes);
				client.session->refuse(writer, text);
				queue(bytes);
			} catch (...) {
			}
		}
		client.closeAfterFlush = true;
		client.closeAt = Clock::now() + std::chrono::milliseconds(kFlushGraceMs);
	};
	const auto fault = [&](const char* where)
	{
		std::string what = "unknown exception";
		try
		{
			throw;
		} catch (const std::exception& e) {
			what = e.what();
		} catch (...) {
		}
		std::fprintf(stderr, "simlink: client fault in %s: %s\n", where, what.c_str());
		end(std::string("server fault: ") + where, true);
	};

	// Tick pacing: the next tick is due at `due`; speed changes the interval, never the tick.
	auto due = Clock::now();
	// Pause policy (MULTIPLAYER 6.2, single-server default): the sim idles while no ready session is connected. `idle` is separate from
	// the admin's `paused`, so a joining session never unpauses what an admin paused, and the speed is never touched.
	const auto updateIdle = [&]()
	{
		const bool ready = client.fd != kutil::net::kNoSocket && client.session && client.session->ready() && !client.closeAfterFlush;
		ctx_.idle = !options_.runWithoutClients && !ready;
	};
	updateIdle();
	// DIALOGUE.md 13.3: a menu with no ready session to answer it ends after the session grace, by a logged command (reason 5 no_client),
	// so no NPC waits for a player who never returns. A reconnect inside the grace gets the menus again (Session::sendTick initial).
	std::optional<Clock::time_point> noClientSince;
	std::set<std::pair<std::uint64_t, std::uint32_t>> graceEnded;
	const auto checkGrace = [&]()
	{
		const bool ready = client.fd != kutil::net::kNoSocket && client.session && client.session->ready() && !client.closeAfterFlush;
		if (ready)
		{
			noClientSince.reset();
			graceEnded.clear();
			return;
		}
		if (!noClientSince)
			noClientSince = Clock::now();
		if (std::chrono::duration<double>(Clock::now() - *noClientSince).count() < kMenuGraceSeconds)
			return;
		for (const Simulation::ReplyMenuEvent& menu : sim_.openMenus())
		{
			if (!graceEnded.insert({menu.speaker, menu.menuSeq}).second)
				continue;
			Command endIt = Command::endConversation(state::Id{menu.target}, state::Id{menu.speaker}, 5);
			endIt.tick = sim_.clockTick() + 1;
			sim_.enqueue(endIt);
			ctx_.orderLog.push_back(OrderLogEntry{endIt.tick, 0, 89, true, endIt,
				"end_talk id=" + std::to_string(menu.target) + " speaker=" + std::to_string(menu.speaker) + " reason=5 (no client)"});
		}
	};
		// SERVER_STATUS (kenshi-k16.7.599.10): the start's status to the connected client, paced (simlink_status.hpp). Before its HELLO is answered it
	// is just queued behind the server HELLO; the frames are whole, so a later ERROR still lands on a frame boundary.
	const auto sendStatus = [&]()
	{
		if (!ctx_.progress || client.fd == kutil::net::kNoSocket || client.closeAfterFlush)
			return;
		for (const ServerProgress::Snapshot& snapshot : client.pacer.due(ctx_.progress->get(), Clock::now()))
		{
			std::vector<std::uint8_t> bytes;
			BinaryWriter writer(bytes);
			encodeServerStatus(writer, snapshot);
			queue(bytes);
		}
	};
	// What a game start that holds this thread calls (ServerContext::pump): status out, START_ABORT in. Input is only read and scanned here,
	// never answered: the loop parses it when the start returns.
	Clock::time_point pumped{};
	ctx_.pump = [&]()
	{
		const auto t = Clock::now();
		if (client.fd == kutil::net::kNoSocket || client.closeAfterFlush || t - pumped < std::chrono::milliseconds(50))
			return;
		pumped = t;
		sendStatus();
		if (!flush())
		{
			// Not dropped here: the session is inside a frame handler. The loop sees the close when the start returns.
			client.closeAfterFlush = true;
			client.closeAt = t;
			return;
		}
		kutil::net::PollEntry entry{client.fd, true, false, false, false};
		std::string pollError;
		if (kutil::net::pollSockets(&entry, 1, 0, pollError) <= 0 || !entry.readable)
			return;
		std::uint8_t buffer[4096];
		std::size_t n = 0;
		std::string recvError;
		const kutil::net::Io io = kutil::net::tcpRecv(client.fd, buffer, sizeof(buffer), n, recvError);
		if (io == kutil::net::Io::Closed || io == kutil::net::Io::Error)
		{
			client.closeAfterFlush = true;
			client.closeAt = t;
			return;
		}
		if (io != kutil::net::Io::Ok || client.held.size() + n > 4 * kMaxClientFrame)
			return;
		client.held.insert(client.held.end(), buffer, buffer + n);
		client.lastFrame = client.frameStarted = t; // the client is alive: its keepalive frames wait in the buffer
		std::size_t at = 0;
		while (client.held.size() - at >= 6)
		{
			std::uint32_t len;
			std::memcpy(&len, &client.held[at], 4);
			if (len < 2 || len > kMaxClientFrame || client.held.size() - at - 4 < len)
				break;
			std::uint16_t type;
			std::memcpy(&type, &client.held[at + 4], 2);
			if (type == kStartAbort && ctx_.progress)
			{
				const ServerProgress::Snapshot status = ctx_.progress->get();
				if (status.abortAllowed)
					ctx_.progress->requestAbort();
			}
			at += 4 + len;
		}
	};
	struct PumpReset
	{
		ServerContext& context;
		~PumpReset() { context.pump = nullptr; }
	} pumpReset{ctx_};
	// Whole frames in client.in: answered in order; a partial one waits (the frame timeout below). Also run at the top of a pass, for what a
	// game start's pump read while the loop was held.
	const auto processInput = [&]()
	{
		std::size_t at = 0;
		while (!client.closeAfterFlush && client.in.size() - at >= 6)
		{
			std::uint32_t len;
			std::memcpy(&len, &client.in[at], 4);
			if (len < 2 || len > kMaxClientFrame)
			{
				end("bad frame length " + std::to_string(len) + " (client frames are at most "
					+ std::to_string(kMaxClientFrame) + " bytes)", true);
				break;
			}
			if (client.in.size() - at - 4 < len)
				break;
			std::uint16_t type;
			std::memcpy(&type, &client.in[at + 4], 2);
			const std::uint8_t* payload = &client.in[at + 6];
			const std::size_t size = len - 2;
			at += 4 + len;
			client.lastFrame = client.frameStarted = Clock::now();
			try
			{
				std::vector<std::uint8_t> bytes;
				BinaryWriter writer(bytes);
				const bool wasReady = client.session->ready();
				bool alive = client.session->onFrame(type, payload, size, writer);
				if (alive && !wasReady && client.session->ready())
				{
					// Both hellos are in: the full snapshot follows, and the sim resumes (CLOCK in it says running).
					updateIdle();
					client.session->sendTick(writer, true);
					client.initialSent = true;
				}
				queue(bytes);
				if (!alive)
				{
					client.closeAfterFlush = true;
					client.closeAt = Clock::now() + std::chrono::milliseconds(kFlushGraceMs);
				}
			} catch (...) {
				fault("frame");
			}
		}
		if (client.closeAfterFlush)
			client.in.clear();
		else
			client.in.erase(client.in.begin(), client.in.begin() + static_cast<std::ptrdiff_t>(at));
	};
	while (!stop.load())
	{
		drainCalls();
		if (!client.held.empty())
		{
			client.in.insert(client.in.end(), client.held.begin(), client.held.end());
			client.held.clear();
		}
		if (client.fd != kutil::net::kNoSocket && !client.in.empty() && !client.closeAfterFlush)
			processInput();
		updateIdle();
		checkGrace();
		const auto now = Clock::now();
		const double interval = Simulation::kTickSeconds / static_cast<double>(ctx_.speed);
		// KSIM_SNAPSHOT_PER_TICK=1 restores one snapshot per tick at any speed (the before / after profile of SIM_SCHEDULING 5O).
		static const bool perTick = std::getenv("KSIM_SNAPSHOT_PER_TICK") != nullptr;
		// One snapshot per `perSnapshot` ticks (SIMLINK.md "Cadence", SIM_SCHEDULING 5O): floor(speed), min 1, so the client's view
		// (delay 2 x speed ticks) always has two snapshots of history. At 1x that is one per tick. The loop sleeps until the whole
		// batch is due, so the ticks run back to back and one snapshot follows; the batch's events go out in tick order, each
		// stamped with its own tick (stampEvents).
		const int perSnapshot = perTick ? 1 : std::max(1, static_cast<int>(ctx_.speed));
		int timeoutMs = 50;
		if (!ctx_.pausedNow())
		{
			const double wait = std::chrono::duration<double>(due - now).count() + (perSnapshot - 1) * interval;
			timeoutMs = wait <= 0.0 ? 0 : static_cast<int>(std::min(50.0, wait * 1000.0 + 0.999));
		}

		kutil::net::PollEntry fds[2];
		fds[0] = {listenFd_, client.fd == kutil::net::kNoSocket, false, false, false};
		fds[1] = {client.fd, true, client.outSent < client.out.size(), false, false};
		std::string pollError;
		if (kutil::net::pollSockets(fds, client.fd != kutil::net::kNoSocket ? 2 : 1, timeoutMs, pollError) < 0)
			fail("poll", pollError);

		if (client.fd == kutil::net::kNoSocket && fds[0].readable)
		{
			bool loopback = false;
			const kutil::net::Socket fd = kutil::net::tcpAccept(listenFd_, loopback);
			if (fd != kutil::net::kNoSocket)
			{
				client.fd = fd;
				client.lastFrame = client.rateWindow = Clock::now();
				try
				{
					client.session = std::make_unique<Session>(sim_, ctx_);
					client.session->setOrderRateLimit(options_.orderRate);
					// The admin session (SIMLINK.md SAVES) and the debug view's peer check: for now the loopback client.
					client.session->setAdmin(loopback);
					client.session->setDebugPeer(loopback);
					std::vector<std::uint8_t> bytes;
					BinaryWriter writer(bytes);
					client.session->begin(writer);
					queue(bytes);
				} catch (...) {
					fault("accept");
				}
			}
		}

		if (client.fd != kutil::net::kNoSocket && fds[1].readable)
		{
			std::uint8_t buffer[65536];
			std::size_t n = 0;
			std::string recvError;
			const kutil::net::Io io = kutil::net::tcpRecv(client.fd, buffer, sizeof(buffer), n, recvError);
			if (io == kutil::net::Io::Closed || io == kutil::net::Io::Error)
			{
				drop();
			} else if (io == kutil::net::Io::Ok && !client.closeAfterFlush) {
				if (client.in.empty())
					client.frameStarted = Clock::now();
				client.in.insert(client.in.end(), buffer, buffer + n);
				processInput();
			}
		}

		// Timeouts. A silent socket must not hold the slot (SIMLINK.md section 11).
		if (client.fd != kutil::net::kNoSocket && !client.closeAfterFlush)
		{
			const auto t = Clock::now();
			const auto since = [&](Clock::time_point from) { return std::chrono::duration_cast<std::chrono::milliseconds>(t - from).count(); };
			if (!client.session->ready() && since(client.lastFrame) > options_.helloTimeoutMs)
				end("HELLO timeout", true);
			else if (!client.in.empty() && since(client.frameStarted) > options_.frameTimeoutMs)
				end("frame timeout (a started frame did not finish)", true);
			else if (client.session->ready() && since(client.lastFrame) > options_.pingTimeoutMs)
				end("keepalive timeout (no frame; clients send PING every 5 s)", true);
			if (since(client.rateWindow) >= 1000)
			{
				client.rateWindow = t;
				client.session->resetRateWindow();
			}
		}

		sendStatus();

		// Ticks that are due. Paused: none. A long stall resyncs instead of catching up. The pause is checked again before every tick of
		// the catch-up batch: a reply menu opening in one of them must stop the world at once (DIALOGUE.md 13.2), not after the batch.
		updateIdle();
		if (!ctx_.pausedNow())
		{
			const auto t = Clock::now();
			const double lag = std::chrono::duration<double>(t - due).count();
			if (lag > 0.0)
			{
				const double keep = catchUpLag(lag, interval, perSnapshot, ctx_.speed > 1);
				if (keep != lag)
					due = t - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(keep));
			}
			const auto sending = [&] { return client.fd != kutil::net::kNoSocket && client.initialSent && client.session->ready() && !client.closeAfterFlush; };
			int pending = 0;
			const auto sendSnapshot = [&]
			{
				pending = 0;
				if (!sending())
					return;
				try
				{
					std::vector<std::uint8_t> bytes;
					BinaryWriter writer(bytes);
					client.session->sendTick(writer, false);
					queue(bytes);
				} catch (...) {
					fault("snapshot");
				}
			};
			int budget = 8;
			while (!ctx_.pausedNow() && due <= t && budget-- > 0)
			{
				sim_.tick();
				kutil::crashlog_tick(sim_.clockTick()); // a crash report names the tick a replay names (kutil/crashlog.hpp)
				if (ctx_.scenario.active)
					ctx_.scenario.sample(sim_, sim_.clockTick()); // task CE: the playtest run's counters; observation only
				due += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(interval));
				if (sending())
					client.session->stampEvents();
				if (++pending >= perSnapshot)
					sendSnapshot();
			}
			if (pending > 0)
				sendSnapshot();
		} else {
			due = Clock::now();
			if (client.fd != kutil::net::kNoSocket && client.initialSent && client.session->ready() && !client.closeAfterFlush)
			{
				try
				{
					std::vector<std::uint8_t> bytes;
					BinaryWriter writer(bytes);
					client.session->sendDebugOnly(writer); // the debug view still answers while paused
					queue(bytes);
				} catch (...) {
					fault("debug");
				}
			}
		}

		if (client.fd != kutil::net::kNoSocket)
		{
			if (!flush())
				drop();
			else if (client.closeAfterFlush && (client.outSent == client.out.size() || Clock::now() > client.closeAt))
				drop();
		}
	}
	drop();
	drainCalls();
}

void SimLinkServer::call(const std::function<void()>& fn)
{
	std::promise<void> done;
	std::future<void> finished = done.get_future();
	{
		const std::lock_guard<std::mutex> lock(callMutex_);
		calls_.emplace_back(&fn, std::move(done));
	}
	finished.get(); // rethrows what fn threw
}

void SimLinkServer::drainCalls()
{
	for (;;)
	{
		std::pair<const std::function<void()>*, std::promise<void>> next;
		{
			const std::lock_guard<std::mutex> lock(callMutex_);
			if (calls_.empty())
				return;
			next = std::move(calls_.front());
			calls_.pop_front();
		}
		try
		{
			(*next.first)();
			next.second.set_value();
		} catch (...) {
			next.second.set_exception(std::current_exception());
		}
	}
}

} // namespace ksim::simlink
