#pragma once

// SERVER_STATUS (type 68) and START_ABORT (client frame 105), docs/formats/SIMLINK.md (kenshi-k16.7.599.10): ServerProgress on the wire.
// encodeServerStatus is the one definition of the frame; StatusPacer decides which snapshots go out; StatusResponder serves the early socket
// (HELLO with dataHash 0 + SERVER_STATUS only, no sim) until the full server takes it over.

#include "ksim/net/server_progress.hpp"
#include "ksim/net/simlink.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace ksim::simlink {

// SERVER_STATUS `state`.
enum StatusState : std::uint8_t { kStatusStarting = 0, kStatusLoadingData = 1, kStatusMenu = 2, kStatusLoadingGame = 3, kStatusReady = 4, kStatusFailed = 5 };
// SERVER_STATUS `flags`.
inline constexpr std::uint8_t kStatusAbortAllowed = 1, kStatusEstimateKnown = 2, kStatusEtaKnown = 4;

std::uint8_t statusState(ServerProgress::Phase phase);
// One whole-status frame (no deltas). Strings are cut at 2 KiB.
void encodeServerStatus(RecordWriter& out, const ServerProgress::Snapshot& snapshot);

// What a client reads out of a SERVER_STATUS payload (the bytes after the frame header). false: malformed.
struct ServerStatus
{
	std::uint32_t serial = 0;
	std::uint8_t state = 0, step = 0, flags = 0;
	std::uint64_t done = 0, total = 0;
	float estimateSeconds = -1, etaSeconds = -1, elapsedSeconds = 0;
	std::string stage, cachePath;
	std::uint8_t reasonKind = 0;
	std::string reason;
	std::uint64_t dataHash = 0;
};
bool decodeServerStatus(const std::uint8_t* payload, std::size_t size, ServerStatus& out);

// Which snapshots one client gets: the first at once, a change of state, step, abort flag, failure or data hash at once, the rest (progress)
// at most 4 per second, the last value always (`force` sends a changed one without waiting). A Failed snapshot is followed by the Menu one when `menuAfterFailure` (the connection stays
// up and the user may start again); a headless start that failed is about to exit.
class StatusPacer
{
public:
	using Clock = std::chrono::steady_clock;
	explicit StatusPacer(bool menuAfterFailure) : menuAfterFailure_(menuAfterFailure) {}
	std::vector<ServerProgress::Snapshot> due(const ServerProgress::Snapshot& now, Clock::time_point at, bool force = false);

private:
	bool menuAfterFailure_;
	bool sentAny_ = false;
	ServerProgress::Snapshot last_;
	Clock::time_point lastAt_;
};

// Serves the early-bound listening socket from its own thread while the server loads (and, for a headless launch, while the game starts):
// each client gets the server HELLO (dataHash from the progress, 0 until the data is loaded) and SERVER_STATUS frames; START_ABORT calls
// ServerProgress::requestAbort while the status allows it. finish() sends every client the last status, closes them and joins: the full
// server takes the socket over after it, and a client reconnects to it (its HELLO then carries the real dataHash).
class StatusResponder
{
public:
	StatusResponder(kutil::net::Socket listener, std::shared_ptr<ServerProgress> progress, std::string name);
	~StatusResponder();
	StatusResponder(const StatusResponder&) = delete;
	StatusResponder& operator=(const StatusResponder&) = delete;
	void finish();

private:
	void run();
	kutil::net::Socket listener_;
	std::shared_ptr<ServerProgress> progress_;
	std::string name_;
	std::atomic<bool> stop_{false};
	std::thread thread_;
};

} // namespace ksim::simlink
