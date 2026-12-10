#pragma once
#include <cstdint>
#include <string>

// Where the game server stands while it loads (SIMLINK.md SERVER_STATUS 68, kenshi-b29fg.2): the one struct the loading box reads. The wire decoder fills it
// from the frame (simlink.cpp); the combo build's in-process ServerProgress::Snapshot fills it by fromSnapshot (platform/localserver.cpp). One definition of
// the fields, so the box has no idea which path fed it.
struct LoadStatus
{
	enum State : uint8_t { kStarting = 0, kLoadingData = 1, kMenu = 2, kLoadingGame = 3, kReady = 4, kFailed = 5 };
	enum Step : uint8_t { kOther = 0, kNavmeshLoad = 1, kCalibrating = 2, kBaking = 3, kSaveLayer = 4 };
	enum Flag : uint8_t { kAbortAllowed = 1, kEstimateKnown = 2, kEtaKnown = 4 };
	bool valid = false;	// a status was heard (a server older than protocol 9 sends none: the box never shows)
	uint32_t serial = 0;
	uint8_t state = kStarting, step = kOther, flags = 0;
	uint64_t done = 0, total = 0;	// total 0: no count (no bar)
	float estimateSeconds = -1, etaSeconds = -1, elapsedSeconds = 0;
	std::string stage, cachePath;
	uint8_t reasonKind = 0;	// state kFailed: 1 no space, 2 cold cache with --nav-cold-bake no, 3 aborted, 4 other
	std::string reason;
	uint64_t dataHash = 0;	// 0 until the server's data is loaded

	bool abortAllowed() const { return (flags & kAbortAllowed) != 0; }
	bool estimateKnown() const { return (flags & kEstimateKnown) != 0 && estimateSeconds >= 0; }
	bool etaKnown() const { return (flags & kEtaKnown) != 0 && etaSeconds >= 0; }
	// The box is up for these (the server is busy); kMenu and kReady drop it, kFailed keeps it until the menu state that follows.
	bool busy() const { return valid && (state == kStarting || state == kLoadingData || state == kLoadingGame); }
	bool failed() const { return valid && state == kFailed; }
};
