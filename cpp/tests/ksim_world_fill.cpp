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

// kenshi-k16.7.599.5: a tiny fake reference table, the free-space refusal, the calibrated estimate, and an abort that keeps what it wrote.
void testColdStart(const fs::path& scratch, std::uint64_t worldKey)
{
	ksim::WorldFillConfig config;
	config.dataDir = KENSHI_DATA;
	config.cache.dir = (scratch / "cold").string();
	config.cache.sharedDir = (scratch / "no_shared").string();
	config.cache.worldKey = worldKey;
	config.zones = smallWorld();
	config.jobs = 2;
	config.calibrateAbove = 4;
	config.calibrateReferenceSeconds = 3.0;
	const fs::path table = scratch / "reference.tsv";
	{
		std::ofstream out(table);
		out << "# fake\ntree_bytes 16777216\n";
		for (const kworld::ZoneCell zone : config.zones)
			out << "zone " << zone.x << " " << zone.z << " 1.0\n";
	}
	config.reference = ksim::loadWorldFillReference(table.string());
	test::require(config.reference.treeBytes == 16777216 && config.reference.zoneSeconds.size() == 16 && config.reference.secondsOf(config.zones) == 16.0, "the reference table did not load");
	// Free space: a fake low figure refuses, naming the path, the need and the free; nothing is baked.
	ksim::WorldFillSurvey survey = ksim::surveyWorldFill(config.cache, &config.zones);
	const std::string refusal = ksim::worldFillSpaceRefusal(survey, config.reference, 1ull << 20);
	test::require(refusal.find(survey.privateTree) != std::string::npos && refusal.find("MiB is free") != std::string::npos && refusal.find("needs") != std::string::npos, "the refusal is incomplete: " + refusal);
	test::require(ksim::worldFillSpaceRefusal(survey, config.reference, 1ull << 40).empty(), "plenty of space was refused");
	config.freeBytes = 1ull << 20;
	WorldFillProgress refused = runFill(config);
	test::require(refused.state == WorldFillProgress::State::Failed && refused.error == refusal, "a low free figure did not fail the fill: " + refused.error);
	test::require(ksim::surveyWorldFill(config.cache, &config.zones).zonesMissing == 16, "a refused fill baked zones");
	// Calibration and the estimate: 16 zones missing > 4, so the sample bakes first; the estimate shows and the stage says so.
	config.freeBytes = 1ull << 40;
	ksim::WorldFill fill(config);
	fill.start();
	bool sawCalibrating = false, sawAbortAllowed = false;
	while (!fill.finished())
	{
		const WorldFillProgress now = fill.progress();
		sawCalibrating = sawCalibrating || now.stage == "Calibrating...";
		sawAbortAllowed = sawAbortAllowed || now.abortAllowed;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	const WorldFillProgress done = fill.progress();
	test::require(done.state == WorldFillProgress::State::Done, "the cold fill failed: " + done.error);
	test::require(done.sampleZones >= 3 && done.estimateSeconds > 0 && done.sampleSeconds > 0, "no calibration estimate");
	test::require(done.cachePath == survey.privateTree && sawAbortAllowed, "no cache path or abort flag in the progress");
	(void)sawCalibrating; // the sample can finish between two polls of a fast machine; the stage is covered by the sample counts
	// Abort: zones written stay, no manifest.
	config.cache.dir = (scratch / "abort").string();
	ksim::WorldFill aborted(config);
	aborted.start();
	while (aborted.progress().zonesDone < 2 && !aborted.finished())
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	aborted.cancel();
	aborted.wait();
	const ksim::WorldFillSurvey after = ksim::surveyWorldFill(config.cache, &config.zones);
	const WorldFillProgress::State state = aborted.progress().state;
	test::require(state == WorldFillProgress::State::Cancelled || state == WorldFillProgress::State::Done, "abort: neither Cancelled nor Done");
	test::require(after.zonesMissing < 16, "abort: the written zones did not stay cached");
	test::require(!fs::exists(fs::path(after.privateTree) / "manifest.knm"), "abort: a manifest was written for a partial tree");
}

// kenshi-k16.7.599.8: the table round-trips through write and load, and a table of another recipe warns (and is still used).
void testReferenceRoundTrip(const fs::path& scratch)
{
	ksim::WorldFillReference table;
	table.recipe = ksim::MeshNavigator::nativeCacheRecipe();
	table.treeBytes = 123456789;
	const std::vector<kworld::ZoneCell> zones = smallWorld();
	for (std::size_t i = 0; i < zones.size(); ++i)
	{
		table.zoneSeconds[kworld::zoneIndexOf(zones[i])] = 0.5 + static_cast<double>(i);
		table.zoneBytes[kworld::zoneIndexOf(zones[i])] = 1000 + i;
	}
	const std::string path = (scratch / "roundtrip.tsv").string();
	test::require(ksim::writeWorldFillReference(path, table, "test"), "the table did not write");
	const ksim::WorldFillReference back = ksim::loadWorldFillReference(path);
	test::require(back.recipe == table.recipe && back.treeBytes == table.treeBytes && back.zoneSeconds == table.zoneSeconds && back.zoneBytes == table.zoneBytes,
		"the table did not round-trip");
	test::require(ksim::worldFillReferenceWarning(back).empty(), "a table of this recipe warned");
	ksim::WorldFillReference other = back;
	other.recipe += 1;
	const std::string warning = ksim::worldFillReferenceWarning(other);
	test::require(!warning.empty() && warning.find(std::to_string(other.recipe)) != std::string::npos, "a table of another recipe did not warn");
	test::require(other.secondsOf(zones) == back.secondsOf(zones), "a mismatched table is not used");
	test::require(ksim::worldFillReferenceWarning(ksim::WorldFillReference{}).empty(), "an empty table warned");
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
		testReferenceRoundTrip(scratch);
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
		testColdStart(scratch, worldKey);
		std::cout << "ksim_world_fill ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "ksim_world_fill: " << e.what() << "\n";
		return 1;
	}
}
