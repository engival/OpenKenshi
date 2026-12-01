// The pre-start world fill (kenshi-k16.24.19, ksim/nav/world_fill.hpp). A small "world" of the 16 zones of one region stands in for the 4096:
//  - the plan on fake trees: complete -> None; 1 of 16 missing (6 %) -> Fill; 2 of 16 (12.5 %) -> Ask, Fill with permission; cache off -> CacheOff;
//  - the real fill (against the install, exit 77 without the navtiles): a cold tree filled whole on permission, one deleted entry filled back
//    alone (progress, finished, nothing else rebaked), and a cancel that returns.

#include "ksim/nav/world_fill.hpp"

#include "knav/native.hpp"
#include "kworld/loadorder.hpp"

#include "test_util.hpp"
#include "ksim/dev/build_paths.hpp"

#include "kutil/thread_priority.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

namespace fs = std::filesystem;
using ksim::WorldFillPlan;
using ksim::WorldFillProgress;

std::vector<kworld::ZoneCell> smallWorld()
{
	std::vector<kworld::ZoneCell> zones;
	for (int dz = 0; dz < 4; ++dz)
		for (int dx = 0; dx < 4; ++dx)
			zones.push_back({ 8 + dx, 32 + dz });
	return zones;
}

void testPlan(const fs::path& scratch, std::uint64_t worldKey)
{
	const std::vector<kworld::ZoneCell> zones = smallWorld();
	ksim::NativeCacheOptions cache;
	cache.dir = (scratch / "fake").string();
	cache.sharedDir = (scratch / "no_shared").string(); // a set KENSHI_NAV_CACHE_SHARED would fill the tree
	cache.worldKey = worldKey;
	ksim::WorldFillSurvey survey = ksim::surveyWorldFill(cache, &zones);
	test::require(survey.zonesTotal == 16 && survey.zonesMissing == 16, "an empty tree does not miss every zone");
	test::require(survey.treeName.rfind("w", 0) == 0 && survey.privateTree.size() > 16 && survey.privateTree.substr(survey.privateTree.size() - 16) == survey.treeName.substr(survey.treeName.size() - 16),
		"the private tree does not end in the tree name's data hash");
	test::require(survey.bytesEstimate > 0 && survey.suggestedJobs >= 1, "no size estimate or job count");
	test::require(ksim::planWorldFill(survey, false) == WorldFillPlan::Ask, "a missing world is not refused");
	fs::create_directories(survey.privateTree);
	for (const kworld::ZoneCell zone : zones)
		std::ofstream(fs::path(survey.privateTree) / ("zone_" + std::to_string(zone.x) + "_" + std::to_string(zone.z) + "_00ff.knav")) << "x";
	survey = ksim::surveyWorldFill(cache, &zones);
	test::require(survey.zonesMissing == 0 && ksim::planWorldFill(survey, false) == WorldFillPlan::None, "a complete cache is not None");
	fs::remove(fs::path(survey.privateTree) / "zone_8_32_00ff.knav");
	survey = ksim::surveyWorldFill(cache, &zones);
	test::require(survey.zonesMissing == 1 && ksim::planWorldFill(survey, false) == WorldFillPlan::Fill, "1 of 16 missing does not fill by itself");
	fs::remove(fs::path(survey.privateTree) / "zone_9_32_00ff.knav");
	survey = ksim::surveyWorldFill(cache, &zones);
	test::require(survey.zonesMissing == 2 && ksim::planWorldFill(survey, false) == WorldFillPlan::Ask, "2 of 16 missing (12.5 %) is not refused");
	test::require(ksim::planWorldFill(survey, true) == WorldFillPlan::Fill, "permission does not allow the fill");
	cache.enabled = false;
	test::require(ksim::planWorldFill(ksim::surveyWorldFill(cache, &zones), true) == WorldFillPlan::CacheOff, "a cache that is off is not CacheOff");
}

ksim::WorldFillProgress runFill(ksim::WorldFillConfig config)
{
	ksim::WorldFill fill(std::move(config));
	fill.start();
	while (!fill.finished())
	{
		(void)fill.progress(); // the client's per-frame poll
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	fill.wait();
	return fill.progress();
}

void testFill(const fs::path& scratch, std::uint64_t worldKey)
{
	ksim::WorldFillConfig config;
	config.dataDir = KENSHI_DATA;
	config.cache.dir = (scratch / "real").string();
	config.cache.sharedDir = (scratch / "no_shared").string();
	config.cache.worldKey = worldKey;
	config.zones = smallWorld();
	config.jobs = 2;
	// Cold: everything missing; the whole small world fills.
	ksim::WorldFillSurvey survey = ksim::surveyWorldFill(config.cache, &config.zones);
	test::require(ksim::planWorldFill(survey, false) == WorldFillPlan::Ask && ksim::planWorldFill(survey, true) == WorldFillPlan::Fill, "the cold plan is wrong");
	WorldFillProgress done = runFill(config);
	test::require(done.state == WorldFillProgress::State::Done, "the cold fill did not finish: " + done.error);
	test::require(done.zonesDone == 16 && done.zonesTotal == 16 && done.zonesFailed == 0, "the cold fill baked " + std::to_string(done.zonesDone) + " of 16");
	survey = ksim::surveyWorldFill(config.cache, &config.zones);
	test::require(survey.zonesMissing == 0, "zones are still missing after the fill");
	// One entry deleted: under 10 %, the fill bakes that one alone.
	fs::path victim;
	for (const auto& entry : fs::directory_iterator(survey.privateTree))
		if (entry.path().filename().string().rfind("zone_9_33_", 0) == 0)
			victim = entry.path();
	test::require(!victim.empty(), "no entry for zone 9,33");
	fs::remove(victim);
	survey = ksim::surveyWorldFill(config.cache, &config.zones);
	test::require(survey.zonesMissing == 1 && ksim::planWorldFill(survey, false) == WorldFillPlan::Fill, "one deleted entry does not plan a fill");
	done = runFill(config);
	test::require(done.state == WorldFillProgress::State::Done && done.zonesDone == 1 && done.zonesTotal == 1, "the one-zone fill baked " + std::to_string(done.zonesDone));
	test::require(ksim::surveyWorldFill(config.cache, &config.zones).zonesMissing == 0, "the deleted entry did not come back");
	// A cancel returns and reports Cancelled (or Done if it was too late).
	config.cache.dir = (scratch / "cancel").string();
	ksim::WorldFill fill(config);
	fill.start();
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	fill.cancel();
	fill.wait();
	const WorldFillProgress::State state = fill.progress().state;
	test::require(state == WorldFillProgress::State::Cancelled || state == WorldFillProgress::State::Done, "a cancelled fill is neither Cancelled nor Done");
}

} // namespace

int main()
{
	try
	{
		const fs::path scratch = fs::path(KSIM_BINARY_DIR) / "world_fill_test";
		std::error_code error;
		fs::remove_all(scratch, error);
		fs::create_directories(scratch);
		const std::uint64_t worldKey = kworld::dataHash(kworld::resolveLoadOrder(KENSHI_DATA));
		testPlan(scratch, worldKey);
#ifdef __linux__
		const double freeGb = static_cast<double>(kutil::availableMemoryBytes()) / (1024.0 * 1024.0 * 1024.0);
		test::require(freeGb > 0, "availableMemoryBytes is 0 on Linux");
		test::require(ksim::suggestedFillJobs(1024) <= std::max(1, static_cast<int>(freeGb / 2.0)), "suggestedFillJobs ignores free memory");
#endif
		if (!fs::is_directory(knav::native::navtilesDir(KENSHI_DATA)))
		{
			std::cerr << "ksim_world_fill: plan ok; fill SKIPPED: no shipped navtiles in " << KENSHI_DATA << "\n";
			return 77;
		}
		testFill(scratch, worldKey);
		std::cout << "ksim_world_fill ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_world_fill: " << e.what() << "\n";
		return 1;
	}
}
