#pragma once

// Where a server start stands (kenshi-k16.7.599.2): one place for the stage text and n / m, written by the start and read by whoever shows
// it (the status frame, kenshi-k16.7.599.4, and the combo client). The wire part is not here. Thread-safe.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>

namespace ksim {

class ServerProgress
{
public:
	enum class Phase : std::uint8_t
	{
		Starting,       // before the first stage
		LoadingData,    // records, heightmap, the world's build
		Menu,           // --menu: the world is up, no game started: the menu orders answer
		LoadingNavmesh, // a game start's navmesh load (done / total zones when known)
		StartingGame,   // the scenario, import or save of the launch
		Ready,          // the game runs
		Failed,         // a start failed or was aborted (reasonKind, reason); the wire sender follows it with a Menu frame (SIMLINK.md SERVER_STATUS)
	};
	// SERVER_STATUS `step` (what a loading phase is doing) and `reasonKind` (state Failed only).
	enum Step : std::uint8_t { kStepOther = 0, kStepNavmeshLoad = 1, kStepCalibrating = 2, kStepBaking = 3, kStepSaveLayer = 4 };
	enum Reason : std::uint8_t { kReasonNone = 0, kReasonNoSpace = 1, kReasonColdNoBake = 2, kReasonAborted = 3, kReasonOther = 4 };
	struct Snapshot
	{
		Phase phase = Phase::Starting;
		std::string stage;
		std::uint64_t done = 0;
		std::uint64_t total = 0; // 0 = no count
		// A cold-cache bake (kenshi-k16.7.599.5; the wire fields are .4's): the tree being written, the measured estimate and the ETA in seconds
		// (-1 = not known yet), and whether an abort is accepted. done / total count the zones then.
		std::string cachePath;
		double estimateSeconds = -1;
		double etaSeconds = -1;
		bool abortAllowed = false;
		// The wire's own fields (kenshi-k16.7.599.10): `serial` counts up with every change (a Failed state takes two: the second is the Menu
		// frame that follows it), `elapsedSeconds` is the time since the phase began (filled by get()), dataHash is 0 until the data is loaded.
		std::uint32_t serial = 0;
		std::uint8_t step = kStepOther;
		std::uint8_t reasonKind = kReasonNone;
		std::string reason;
		std::uint64_t dataHash = 0;
		double elapsedSeconds = 0;
	};

	void set(Phase phase, std::string stage, std::uint64_t done, std::uint64_t total, std::uint8_t step = kStepOther)
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		const std::uint32_t serial = state_.serial + 1;
		const std::uint64_t hash = state_.dataHash;
		if (phase != state_.phase)
			since_ = std::chrono::steady_clock::now();
		state_ = Snapshot{};
		state_.phase = phase;
		state_.stage = std::move(stage);
		state_.done = done;
		state_.total = total;
		state_.serial = serial;
		state_.dataHash = hash;
		state_.step = step;
	}
	// The merged load-order hash, once the data is loaded (HELLO's dataHash); the wire carries it from then on.
	void setDataHash(std::uint64_t hash)
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		state_.dataHash = hash;
		++state_.serial;
	}
	// A failed or aborted start: the Failed phase with its reason; the next `set` leaves it.
	void fail(std::uint8_t kind, std::string reason)
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		const std::uint32_t serial = state_.serial + 2; // the Menu frame after it takes the second
		const std::uint64_t hash = state_.dataHash;
		since_ = std::chrono::steady_clock::now();
		state_ = Snapshot{};
		state_.phase = Phase::Failed;
		state_.stage = "failed";
		state_.serial = serial;
		state_.dataHash = hash;
		state_.reasonKind = kind;
		state_.reason = std::move(reason);
	}
	// The bake's part of the snapshot; phase, stage, done and total stay as `set` left them unless given here.
	void setBake(std::string stage, std::uint64_t done, std::uint64_t total, std::string cachePath, double estimateSeconds, double etaSeconds, bool abortAllowed,
		std::uint8_t step = kStepOther)
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		++state_.serial;
		state_.step = step;
		state_.stage = std::move(stage);
		state_.done = done;
		state_.total = total;
		state_.cachePath = std::move(cachePath);
		state_.estimateSeconds = estimateSeconds;
		state_.etaSeconds = etaSeconds;
		state_.abortAllowed = abortAllowed;
	}
	// The abort order (the in-process call; the wire's START_ABORT frame 105 calls it): the bake in progress stops, the game start fails, the state goes back to the menu.
	void requestAbort() { abort_ = true; }
	bool abortRequested() const { return abort_; }
	void clearAbort() { abort_ = false; }
	Snapshot get() const
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		Snapshot copy = state_;
		copy.elapsedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - since_).count();
		return copy;
	}

private:
	mutable std::mutex mutex_;
	Snapshot state_;
	std::chrono::steady_clock::time_point since_ = std::chrono::steady_clock::now();
	std::atomic<bool> abort_{false};
};

} // namespace ksim
