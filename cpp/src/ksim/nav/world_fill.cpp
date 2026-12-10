#include "ksim/nav/world_fill.hpp"

#include "kutil/thread_priority.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <unordered_set>
#include <sstream>

namespace ksim {

namespace {

constexpr std::uint64_t kBytesPerZone = 1ull << 20;
constexpr double kGbPerJob = 2.0;
constexpr double kDefaultZoneSeconds = 1.0;
constexpr std::uint64_t kSpaceMargin = 512ull << 20; // free space left over after the tree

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

double WorldFillReference::secondsOf(kworld::ZoneCell zone) const
{
	const auto found = zoneSeconds.find(kworld::zoneIndexOf(zone));
	if (found != zoneSeconds.end())
		return found->second;
	if (zoneSeconds.empty())
		return kDefaultZoneSeconds;
	double sum = 0;
	for (const auto& entry : zoneSeconds)
		sum += entry.second;
	return sum / static_cast<double>(zoneSeconds.size());
}

double WorldFillReference::secondsOf(const std::vector<kworld::ZoneCell>& zones) const
{
	double sum = 0;
	for (const kworld::ZoneCell zone : zones)
		sum += secondsOf(zone);
	return sum;
}

WorldFillReference loadWorldFillReference(const std::string& path)
{
	WorldFillReference table;
	std::ifstream in(path);
	std::string line;
	while (std::getline(in, line))
	{
		if (line.empty() || line[0] == '#')
			continue;
		std::istringstream fields(line);
		std::string kind;
		fields >> kind;
		if (kind == "tree_bytes")
			fields >> table.treeBytes;
		else if (kind == "recipe")
			fields >> table.recipe;
		else if (kind == "zone_bytes")
		{
			int x = 0, z = 0;
			std::uint64_t bytes = 0;
			if (fields >> x >> z >> bytes)
				table.zoneBytes[kworld::zoneIndexOf({ x, z })] = bytes;
		}
		else if (kind == "zone")
		{
			int x = 0, z = 0;
			double seconds = 0;
			if (fields >> x >> z >> seconds && seconds > 0)
				table.zoneSeconds[kworld::zoneIndexOf({ x, z })] = seconds;
		}
	}
	return table;
}

bool writeWorldFillReference(const std::string& path, const WorldFillReference& table, const std::string& comment)
{
	std::ofstream out(path, std::ios::trunc);
	if (!out)
		return false;
	if (!comment.empty())
		out << "# " << comment << "\n";
	out << "recipe " << table.recipe << "\ntree_bytes " << table.treeBytes << "\n";
	for (const kworld::ZoneCell zone : MeshNavigator::worldZones())
	{
		const int index = kworld::zoneIndexOf(zone);
		const auto seconds = table.zoneSeconds.find(index);
		if (seconds == table.zoneSeconds.end())
			continue;
		out << "zone " << zone.x << ' ' << zone.z << ' ' << seconds->second << "\n";
		if (const auto bytes = table.zoneBytes.find(index); bytes != table.zoneBytes.end())
			out << "zone_bytes " << zone.x << ' ' << zone.z << ' ' << bytes->second << "\n";
	}
	out.flush();
	return static_cast<bool>(out);
}

std::string worldFillReferenceWarning(const WorldFillReference& table)
{
	if (table.recipe == MeshNavigator::nativeCacheRecipe() || (table.recipe == 0 && table.zoneSeconds.empty()))
		return {};
	return "nav fill: the bake reference table is for recipe " + (table.recipe == 0 ? std::string("(unstated)") : std::to_string(table.recipe))
		+ ", this build is " + std::to_string(MeshNavigator::nativeCacheRecipe()) + "; its estimate and size may be off (still used)";
}

std::string worldFillSpaceRefusal(const WorldFillSurvey& survey, const WorldFillReference& reference, std::optional<std::uint64_t> freeBytes)
{
	namespace fs = std::filesystem;
	if (survey.privateTree.empty())
		return {};
	const std::uint64_t needed = (reference.treeBytes > 0 ? reference.treeBytes : survey.bytesEstimate) + kSpaceMargin;
	std::uint64_t have = 0;
	if (freeBytes)
		have = *freeBytes;
	else
	{
		fs::path probe = fs::path(survey.privateTree);
		std::error_code error;
		while (!probe.empty() && !fs::exists(probe, error))
			probe = probe.parent_path();
		const fs::space_info info = fs::space(probe.empty() ? fs::path(".") : probe, error);
		if (error)
			return {}; // cannot tell: do not refuse
		have = info.available;
	}
	if (have >= needed)
		return {};
	const auto mib = [](std::uint64_t bytes) { return std::to_string(bytes / (1ull << 20)) + " MiB"; };
	return "not enough disk space for the navmesh cache at " + survey.privateTree + ": the bake needs " + mib(needed) + " (the tree plus a margin), "
		+ mib(have) + " is free. Free some space or point KENSHI_NAV_CACHE at a bigger disk";
}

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
	MeshNavigator::worldCachePresent(cache, &survey.zonesMissing, zones, &trees, &survey.missing);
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
		if (config_.log)
			if (const std::string warning = worldFillReferenceWarning(config_.reference); !warning.empty())
				config_.log(warning);
		if (const std::string refusal = worldFillSpaceRefusal(survey, config_.reference, config_.freeBytes); !refusal.empty())
			throw std::runtime_error(refusal);
		// Calibration (kenshi-k16.7.599.5): the first zones of the queue are a sample of known reference cost, kept as real cache. Their wall time
		// on this machine, with the threads the bake uses, against their reference seconds scales the reference cost of the whole fill.
		std::vector<kworld::ZoneCell> order;
		std::size_t sample = 0;
		double sampleReference = 0;
		if (survey.missing.size() > config_.calibrateAbove)
		{
			const std::size_t most = std::min<std::size_t>(survey.missing.size(), static_cast<std::size_t>(cache.bakeThreads) * 4 + 4);
			while (sample < most && (sample < static_cast<std::size_t>(cache.bakeThreads) || sampleReference < config_.calibrateReferenceSeconds))
				sampleReference += config_.reference.secondsOf(survey.missing[sample++]);
		}
		order = survey.missing;
		std::unordered_set<int> inOrder;
		for (const kworld::ZoneCell zone : order)
			inOrder.insert(kworld::zoneIndexOf(zone));
		for (const kworld::ZoneCell zone : zones)
			if (inOrder.count(kworld::zoneIndexOf(zone)) == 0)
				order.push_back(zone); // the zones the tree has: a stale entry bakes here
		const double referenceTotal = config_.reference.secondsOf(survey.missing);
		{
			const std::lock_guard<std::mutex> lock(mutex_);
			progress_.cachePath = survey.privateTree;
			progress_.sampleZones = sample;
			progress_.stage = sample > 0 ? "Calibrating..." : "Baking the navmesh";
		}
		const std::shared_ptr<MeshNavigator> nav = MeshNavigator::openNative(config_.dataDir, {}, config_.log, config_.gameData, cache);
		if (!nav->queueWorld(order))
			throw std::runtime_error("the bake pool refused the world queue");
		bool calibrated = sample == 0;
		const auto queuedAt = Clock::now(); // the sample's clock starts here, not at the data load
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
				if (!calibrated && baked >= sample)
				{
					calibrated = true;
					progress_.sampleSeconds = std::chrono::duration<double>(Clock::now() - queuedAt).count();
					progress_.estimateSeconds = sampleReference > 0 ? referenceTotal * progress_.sampleSeconds / sampleReference : -1;
					progress_.stage = "Baking the navmesh";
				}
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
