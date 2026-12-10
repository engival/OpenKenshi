// The world navmesh fill (kenshi-k16.24.19; docs/formats/NAVMESH_CACHE.md "Bake thread"): zones missing from the nav cache at this
// recipe are baked into it BEFORE a server starts, never while one runs (user 2026-11-30). A library API: the ksim_server CLI is one
// caller (server_main.cpp), the combo OpenKenshi binary's start-up popup (Download / Bake now / Exit) is another. The cache root is the
// caller's: it goes in NativeCacheOptions::dir (and ::sharedDir), nothing here names a default.
//
//   const WorldFillSurvey survey = surveyWorldFill(cache);       // cheap: lists the tree directories
//   if (planWorldFill(survey, userSaidBake) == WorldFillPlan::Fill) { WorldFill fill({dataDir, gameData, cache, survey.suggestedJobs}); fill.start();
//       while (!fill.finished()) { draw(fill.progress()); } }   // poll once a frame; cancel() keeps what is written

#pragma once

#include "ksim/nav/navigator.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ksim {

// Under this share of the world's zones missing the fill runs by itself; at or over it the caller must be told to ask the user first.
constexpr double kWorldFillAutoShare = 0.10;

struct WorldFillSurvey
{
	std::size_t zonesTotal = 0;
	std::size_t zonesMissing = 0; // no entry file in the private or the shared tree (a stale entry counts as present here and bakes anyway)
	std::string treeName; // "w<recipe>_<datahash>": the tree a published bake for this build and game data has (the shared tree's directory name)
	std::string privateTree; // the directory a fill writes into (empty with the cache off); the private tree's own name also carries the bake source hash
	std::string sharedTree; // empty when no shared root
	std::uint64_t bytesEstimate = 0; // what the fill will write (about 1 MiB a zone): for a free-space check
	int suggestedJobs = 1; // bake thread budget from usable CPUs and free memory (a heavy region holds several GB); NativeCacheOptions::bakeThreads
	bool cacheOff = false; // cache disabled or no world key: nothing can be filled
	std::vector<kworld::ZoneCell> missing; // the zones with no entry, in world order
};

// The reference table (kenshi-k16.7.599.5): each zone's bake seconds on the CI reference machine and the full tree's size, written by the CI
// whole-world navcheck run at the current recipe. Text: `#` comments, `tree_bytes N`, and one `zone X Z SECONDS` row per zone. Without the file
// (or a zone's row) a zone costs the mean of the rows, else 1 s, and a zone's size is 1 MiB: the estimate is then only as good as that.
struct WorldFillReference
{
	std::map<int, double> zoneSeconds; // by kworld::zoneIndexOf
	std::uint64_t treeBytes = 0; // the full tree's size; 0 = unknown
	std::map<int, std::uint64_t> zoneBytes; // by kworld::zoneIndexOf: the zone entry's size (optional rows `zone_bytes X Z N`)
	std::uint32_t recipe = 0; // the nav cache recipe the table was measured at (`recipe N`); 0 = not stated
	double secondsOf(kworld::ZoneCell zone) const;
	double secondsOf(const std::vector<kworld::ZoneCell>& zones) const;
};
WorldFillReference loadWorldFillReference(const std::string& path); // a missing or unreadable file: an empty table
// Writes the table (the format above plus `recipe N` and `zone_bytes X Z N` rows); `comment` goes in a leading `#` line. False when the file cannot be written.
bool writeWorldFillReference(const std::string& path, const WorldFillReference& table, const std::string& comment = {});
// The one-line warning when the table was measured at another recipe than this build's (it is still used), else empty.
std::string worldFillReferenceWarning(const WorldFillReference& table);

// The reason a fill must not start, or empty: the cache directory's filesystem has less free than the tree needs (the table's full size, else the
// survey's estimate for the missing zones) plus a margin. `freeBytes` empty: asks the filesystem. The text names the path, the space needed and free.
std::string worldFillSpaceRefusal(const WorldFillSurvey& survey, const WorldFillReference& reference, std::optional<std::uint64_t> freeBytes = std::nullopt);

// `zones`: the zone set that counts as the world (null: all 4096; a test passes a small one).
WorldFillSurvey surveyWorldFill(const NativeCacheOptions& cache, const std::vector<kworld::ZoneCell>* zones = nullptr);

// The bake thread budget for `zonesMissing` zones: min(usable CPUs, free memory / 2 GB, zones), at least 1. Free memory is /proc/meminfo
// MemAvailable on Linux; elsewhere memory does not limit it (a caller that knows better passes its own jobs).
int suggestedFillJobs(std::size_t zonesMissing);

enum class WorldFillPlan
{
	None, // nothing missing: start
	Fill, // fewer than kWorldFillAutoShare missing, or the caller has permission: fill, then start
	Ask, // that share or more missing and no permission: refuse, or ask the user
	CacheOff, // something is missing and the cache is off: no fill is possible
};
WorldFillPlan planWorldFill(const WorldFillSurvey& survey, bool permitted);

struct WorldFillConfig
{
	std::string dataDir; // the game data dir (the shipped navtiles)
	const kdata::GameData* gameData = nullptr; // null: the loader loads its own; must outlive the fill
	NativeCacheOptions cache; // the caller's roots; bakeMode and bakeThreads are set by the fill
	int jobs = 0; // bake thread budget; 0 = suggestedFillJobs
	std::vector<kworld::ZoneCell> zones; // empty: the whole world
	std::function<void(const std::string&)> log; // called from the fill's threads
	WorldFillReference reference; // empty: a uniform cost per zone
	std::optional<std::uint64_t> freeBytes; // a test's fake free-space figure; empty: the filesystem's
	std::size_t calibrateAbove = 8; // more missing zones than this: bake a sample first and measure (a handful just bakes)
	double calibrateReferenceSeconds = 15.0; // the sample's reference cost
};

struct WorldFillProgress
{
	enum class State { Idle, Running, Done, Cancelled, Failed };
	State state = State::Idle;
	std::size_t zonesTotal = 0; // the zones missing when the fill started
	std::size_t zonesDone = 0; // baked so far (zones already on disk do not count)
	std::size_t zonesFailed = 0;
	double elapsedSeconds = 0;
	double zonesPerSecond = 0;
	double etaSeconds = -1; // -1 until a zone has finished
	int jobs = 0;
	std::string error; // Failed: why
	// The interactive start (kenshi-k16.7.599.5):
	std::string stage; // "Calibrating...", then "Baking the navmesh"
	std::string cachePath; // the tree being written
	double estimateSeconds = -1; // the whole fill's measured estimate (reference cost of the missing zones x measured / reference on the sample); -1 until calibrated
	double sampleSeconds = 0; // what the sample took
	std::size_t sampleZones = 0; // 0: no calibration (a handful of zones)
	bool abortAllowed = true; // cancel() works while Running
};

// One fill on its own thread; never blocks the caller. Destroying it cancels and joins.
class WorldFill
{
public:
	explicit WorldFill(WorldFillConfig config);
	~WorldFill();
	WorldFill(const WorldFill&) = delete;
	WorldFill& operator=(const WorldFill&) = delete;
	void start(); // once
	void cancel(); // asks the thread to stop; zones already written stay (the running jobs finish, the queued ones go)
	WorldFillProgress progress() const; // thread-safe snapshot: poll it every frame
	bool finished() const; // Done, Cancelled or Failed
	void wait() const; // blocks until finished (the CLI)

private:
	void run();
	WorldFillConfig config_;
	mutable std::mutex mutex_;
	mutable std::condition_variable changed_;
	WorldFillProgress progress_;
	std::atomic<bool> cancel_{false};
	std::thread thread_;
};

} // namespace ksim
