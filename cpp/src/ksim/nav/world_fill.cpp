#include "ksim/nav/world_fill.hpp"

#include "kutil/thread_priority.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>

namespace ksim {

namespace {

constexpr std::uint64_t kBytesPerZone = 1ull << 20;
constexpr double kGbPerJob = 2.0;

double availableGb()
{
	const std::uint64_t bytes = kutil::availableMemoryBytes();
	if (bytes == 0)
	{
		std::fprintf(stderr, "world fill: free memory unknown on this host, job count is CPU-bound\n");
		return 1e9;
	}
	return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
}

} // namespace

int suggestedFillJobs(std::size_t zonesMissing)
{
	const int cpus = std::max(1, static_cast<int>(kutil::usableCpus()));
	const int byMemory = std::max(1, static_cast<int>(availableGb() / kGbPerJob));
	return std::max(1, std::min({ cpus, byMemory, static_cast<int>(std::min<std::size_t>(zonesMissing, 1024)) }));
}

WorldFillSurvey surveyWorldFill(const NativeCacheOptions& cache, const std::vector<kworld::ZoneCell>* zones)
{
	WorldFillSurvey survey;
	std::vector<std::string> trees;
	survey.zonesTotal = zones != nullptr ? zones->size() : MeshNavigator::worldZones().size();
	MeshNavigator::worldCachePresent(cache, &survey.zonesMissing, zones, &trees);
	survey.cacheOff = !cache.enabled || cache.worldKey == 0;
	if (!survey.cacheOff)
	{
		char name[64];
		std::snprintf(name, sizeof name, "w%u_%016llx", MeshNavigator::nativeCacheRecipe(), static_cast<unsigned long long>(MeshNavigator::cacheKey(cache)));
		survey.treeName = name;
		survey.privateTree = trees.empty() ? std::string() : trees.front();
		survey.sharedTree = trees.size() > 1 ? trees.back() : std::string();
	}
	survey.bytesEstimate = survey.zonesMissing * kBytesPerZone;
	survey.suggestedJobs = suggestedFillJobs(survey.zonesMissing);
	return survey;
}

WorldFillPlan planWorldFill(const WorldFillSurvey& survey, bool permitted)
{
	if (survey.zonesMissing == 0)
		return WorldFillPlan::None;
	if (survey.cacheOff)
		return WorldFillPlan::CacheOff;
	if (permitted || static_cast<double>(survey.zonesMissing) < kWorldFillAutoShare * static_cast<double>(survey.zonesTotal))
		return WorldFillPlan::Fill;
	return WorldFillPlan::Ask;
}

WorldFill::WorldFill(WorldFillConfig config) : config_(std::move(config)) {}

WorldFill::~WorldFill()
{
	cancel();
	if (thread_.joinable())
		thread_.join();
}

void WorldFill::start()
{
	{
		const std::lock_guard<std::mutex> lock(mutex_);
		if (progress_.state != WorldFillProgress::State::Idle)
			return;
		progress_.state = WorldFillProgress::State::Running;
	}
	thread_ = std::thread([this] { run(); });
}

void WorldFill::cancel()
{
	cancel_ = true;
}

WorldFillProgress WorldFill::progress() const
{
	const std::lock_guard<std::mutex> lock(mutex_);
	return progress_;
}

bool WorldFill::finished() const
{
	const std::lock_guard<std::mutex> lock(mutex_);
	return progress_.state != WorldFillProgress::State::Idle && progress_.state != WorldFillProgress::State::Running;
}

void WorldFill::wait() const
{
	std::unique_lock<std::mutex> lock(mutex_);
	changed_.wait(lock, [this] { return progress_.state != WorldFillProgress::State::Idle && progress_.state != WorldFillProgress::State::Running; });
}

void WorldFill::run()
{
	using Clock = std::chrono::steady_clock;
	const auto begin = Clock::now();
	const auto finish = [&](WorldFillProgress::State state, const std::string& error)
	{
		{
			const std::lock_guard<std::mutex> lock(mutex_);
			progress_.state = state;
			progress_.error = error;
			progress_.elapsedSeconds = std::chrono::duration<double>(Clock::now() - begin).count();
		}
		changed_.notify_all();
	};
	try
	{
		const std::vector<kworld::ZoneCell> zones = config_.zones.empty() ? MeshNavigator::worldZones() : config_.zones;
		const WorldFillSurvey survey = surveyWorldFill(config_.cache, &zones);
		NativeCacheOptions cache = config_.cache;
		cache.bakeMode = NavBakeMode::Background;
		cache.bakeThreads = config_.jobs > 0 ? config_.jobs : survey.suggestedJobs;
		{
			const std::lock_guard<std::mutex> lock(mutex_);
			progress_.zonesTotal = survey.zonesMissing;
			progress_.jobs = cache.bakeThreads;
		}
		if (survey.cacheOff)
			throw std::runtime_error("the nav cache is off: nothing to fill");
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(config_.dataDir, {}, config_.log, config_.gameData, cache);
		if (!nav->queueWorld(zones))
			throw std::runtime_error("the bake pool refused the world queue");
		for (;;)
		{
			const MeshNavigator::WorldProgress world = nav->worldProgress();
			const std::size_t baked = world.done > world.cacheSkipped ? world.done - world.cacheSkipped : 0;
			const double elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
			{
				const std::lock_guard<std::mutex> lock(mutex_);
				progress_.zonesTotal = std::max(survey.zonesMissing, baked);
				progress_.zonesDone = baked;
				progress_.zonesFailed = world.failed;
				progress_.elapsedSeconds = elapsed;
				progress_.zonesPerSecond = elapsed > 0 ? static_cast<double>(baked) / elapsed : 0;
				progress_.etaSeconds = baked > 0 && elapsed > 0 ? (progress_.zonesTotal - baked) * elapsed / baked : -1;
			}
			if (world.done + world.failed >= world.queued)
			{
				finish(world.failed == 0 ? WorldFillProgress::State::Done : WorldFillProgress::State::Failed,
					world.failed == 0 ? std::string() : std::to_string(world.failed) + " zones failed to bake");
				return;
			}
			if (cancel_)
			{
				finish(WorldFillProgress::State::Cancelled, {}); // the navigator's destructor drops the queue and joins the running jobs
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	} catch (const std::exception& e) {
		finish(WorldFillProgress::State::Failed, e.what());
	}
}

} // namespace ksim
