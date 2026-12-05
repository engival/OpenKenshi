#include "host/navgate.hpp"

#include <cstdlib>
#include <cstdio>

#include "app/config.hpp"
#include "app/userdirs.hpp"

namespace
{
const cfg::Text kNavCache{ cfg::Group{ "Single player" }, "session.navcache", "", "The shared world navmesh folder (the published bake is unzipped here; empty: the OS default, shown on the missing-navmesh screen)" };
}

namespace navgate
{
std::string cacheRoot()
{
	if (const std::string v = kNavCache.get(); !v.empty()) { return v; }
	if (const char* env = getenv("KENSHI_NAV_CACHE_SHARED"); env && *env) { return env; }
	return plat::navCacheDir();
}
}

#ifndef KENSHI_EMBED_SERVER
namespace navgate { void shutdown() {} }
#endif

#ifdef KENSHI_EMBED_SERVER
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <type_traits>
#include <thread>

#include "kutil/thread_priority.hpp"
#include "kworld/loadorder.hpp"
#include "ksim/nav/world_fill.hpp"
#include "ksim/server_main.hpp"
#include "navfetch/navfetch.hpp"
#include "platform/openfolder.hpp"
#include "platform/process.hpp"
#include "ui/navbake.hpp"

namespace
{
const cfg::Text kNavUrl{ cfg::Group{ "Single player" }, "session.navmesh_url", navfetch::kDefaultBase, "The folder the published world navmesh (navmesh-manifest.txt and its zip) is fetched from" };

// The sim's own rough cost of one zone: main.cpp's note on a live bake says ~3 s a zone on one job; the screen words it "about".
constexpr double kSecondsPerZoneJob = 3.0;

enum class Stage { kIdle, kKey, kAsk, kBake, kDownload, kCleared };

struct Gate
{
	Stage stage = Stage::kIdle;
	std::function<void()> quit;
	std::unique_ptr<ui::NavBake> screen;
	ksim::NativeCacheOptions cache;
	ksim::WorldFillSurvey survey;
	std::future<std::uint64_t> key;
	std::future<std::pair<bool, std::string>> manifestFut;
	bool manifestAsked = false, manifestDone = false, manifestOk = false;
	navfetch::Manifest manifest;
	std::string manifestWhy;
	std::unique_ptr<ksim::WorldFill> fill;
	std::unique_ptr<navfetch::Install> install;
	bool autoFill = false;	// a Fill plan (under 10 %): done means start, cancelled means ask
	std::string error;	// the progress view's error line
	std::chrono::steady_clock::time_point lastLog;
	ui::NavBakeState last;
	std::string root;
	std::string dataDir;
};
Gate g;

std::string bytesWords(int64_t b) { return ui::formatBytes(b); }

template <class T> decltype(auto) arg(const T& v) { if constexpr (std::is_same_v<T, std::string>) { return v.c_str(); } else { return v; } }
template <class... A> void log(const char* fmt, const A&... a)
{
	fprintf(stderr, fmt, arg(a)...);	// strings pass as std::string
	fputc('\n', stderr);
}

void resurvey()
{
	g.survey = ksim::surveyWorldFill(g.cache);
}

// Ask view fields from the survey and the manifest.
void fillAsk(ui::NavBakeState& s)
{
	s.view = ui::NavBakeState::View::kAsk;
	s.zonesMissing = (int)g.survey.zonesMissing;
	s.zonesTotal = (int)g.survey.zonesTotal;
	s.folder = g.root;
	// Download: only the tree this build's server will accept (the manifest's tree line against the survey's treeName), room for the zip and the tree.
	s.downloadBytes = g.manifestOk ? g.manifest.assetSize : 0;
	s.diskBytes = g.manifestOk ? g.manifest.bytes : 0;
	s.freeBytes = navfetch::freeBytes(g.root);
	s.downloadOk = false;
	if (!g.manifestDone) { s.downloadWhy = "Checking the published bake..."; }
	else if (!g.manifestOk) { s.downloadWhy = g.manifestWhy; }
	else if (g.manifest.tree != g.survey.treeName) { s.downloadWhy = "The published bake is for another version of the game (" + g.manifest.tree + ", this one needs " + g.survey.treeName + "). Run the bake instead."; }
	else if (const int64_t need = navfetch::installNeeds(g.manifest, g.root); s.freeBytes >= 0 && s.freeBytes < need) { s.downloadWhy = "Not enough disk space: needs " + bytesWords(need) + ", " + bytesWords(s.freeBytes) + " free."; }
	else { s.downloadOk = true; s.downloadWhy.clear(); }
	// Bake now: the job count and a rough time; the disk it writes.
	s.jobs = g.survey.suggestedJobs;
	s.bakeSeconds = g.survey.zonesMissing * kSecondsPerZoneJob / (s.jobs > 0 ? s.jobs : 1);
	s.bakeOk = true;
	s.bakeWhy.clear();
	if (s.freeBytes >= 0 && s.freeBytes < (int64_t)g.survey.bytesEstimate) { s.bakeOk = false; s.bakeWhy = "Not enough disk space: needs " + bytesWords((int64_t)g.survey.bytesEstimate) + ", " + bytesWords(s.freeBytes) + " free."; }
}

void ensureManifest()
{
	if (g.manifestAsked) { return; }
	g.manifestAsked = true;
	g.manifestFut = std::async(std::launch::async, []
	{
		navfetch::Manifest m;
		std::string err;
		const bool ok = navfetch::fetchManifest(kNavUrl.get(), m, err);
		g.manifest = m;	// written before the future is set; read only after it is ready
		return std::make_pair(ok, err);
	});
}

void toAsk()
{
	ensureManifest();
	g.stage = Stage::kAsk;
	g.error.clear();
	g.fill.reset();
	g.install.reset();
	resurvey();
	ui::NavBakeState s;
	fillAsk(s);
	g.last = s;
	g.screen->update(s);
}

void clear(const char* why)
{
	log("navgate: %s, starting the world", why);
	g.stage = Stage::kCleared;
	if (g.screen) { g.screen->show(false); }
}

void startFill(bool automatic)
{
	ksim::WorldFillConfig fc;
	fc.dataDir = g.dataDir;
	fc.cache = g.cache;
	fc.jobs = g.survey.suggestedJobs;
	fc.log = [](const std::string& line) { fprintf(stderr, "nav fill: %s\n", line.c_str()); };
	g.autoFill = automatic;
	g.error.clear();
	g.fill = std::make_unique<ksim::WorldFill>(fc);
	g.fill->start();
	g.lastLog = std::chrono::steady_clock::now();
	g.stage = Stage::kBake;
	log("navgate: baking %s of %s zones (%s) with %s jobs", std::to_string(g.survey.zonesMissing), std::to_string(g.survey.zonesTotal), automatic ? "under 10 pct, before the world starts" : "asked for", std::to_string(g.survey.suggestedJobs));
}

void startDownload()
{
	g.error.clear();
	g.install = std::make_unique<navfetch::Install>(g.manifest, kNavUrl.get(), g.root);
	g.install->start();
	g.stage = Stage::kDownload;
	log("navgate: downloading %s into %s", g.manifest.assetName, g.root);
}

ui::NavBake& screen()
{
	if (!g.screen)
	{
		ui::NavBakeActions a;
		a.download = [] { if (g.stage == Stage::kAsk && g.last.downloadOk) { startDownload(); } };
		a.bake = [] { if (g.stage == Stage::kAsk && g.last.bakeOk) { startFill(false); } };
		a.exit = [] { log("navgate: exit chosen%s", ""); if (g.quit) { g.quit(); } };
		a.openFolder = [] { std::string err; if (!plat::openFolder(g.root, err)) { log("navgate: open folder: %s", err); } };
		a.cancel = [] { if (g.fill) { g.fill->cancel(); } if (g.install) { g.install->cancel(); } };
		a.retry = [] { if (g.fill) { startFill(g.autoFill); } else if (g.install) { startDownload(); } };
		a.back = [] { toAsk(); };
		g.screen = std::make_unique<ui::NavBake>(std::move(a));
	}
	return *g.screen;
}

ui::NavBakeState progressState()
{
	ui::NavBakeState s;
	s.view = ui::NavBakeState::View::kProgress;
	s.zonesMissing = (int)g.survey.zonesMissing;
	s.zonesTotal = (int)g.survey.zonesTotal;
	s.folder = g.root;
	s.error = g.error;
	return s;
}
}

namespace navgate
{
void shutdown() { g.fill.reset(); g.install.reset(); }
bool active() { return g.stage != Stage::kIdle && g.stage != Stage::kCleared; }

bool pass(const std::vector<std::string>& args, const std::function<void()>& quit)
{
	if (g.stage == Stage::kCleared) { g.stage = Stage::kIdle; return true; }
	if (g.stage != Stage::kIdle) { return false; }
	g.quit = quit;
	g.root = cacheRoot();
	plat::setEnv("KENSHI_NAV_CACHE_SHARED", g.root.c_str());
	std::vector<std::string> all = { "OpenKenshi-server", "--listen", "127.0.0.1:0" };
	all.insert(all.end(), args.begin(), args.end());
	std::vector<char*> argv;
	for (std::string& a : all) { argv.push_back(a.data()); }
	argv.push_back(nullptr);
	ksim::ServerConfig config;
	// The server's own rules decide whether the shared native cache is in play: a dev zone set, a prebuilt navmesh or no cache goes without the gate.
	if (const int rc = ksim::parseServerArgs((int)all.size(), argv.data(), config); rc >= 0) { log("navgate: the server options were not parsed (code %d), no survey", rc); return true; }
	log("navgate: shared nav cache %s (KENSHI_NAV_CACHE_SHARED)", g.root);
	if (!config.navmesh.empty() || !config.navworld.empty() || !config.navZones.empty() || !config.navCache) { log("navgate: %s", std::string("this server's navmesh does not use the shared tree, no survey")); return true; }
	g.dataDir = config.data;
	const std::string mods = config.mods, data = config.data;
	g.cache = {};
	g.cache.enabled = config.navCache;
	g.stage = Stage::kKey;
	screen();
	// The world key is the load order's content hash (the server computes the same before its own fill): a few seconds of file reading, off the frame.
	g.key = std::async(std::launch::async, [data, mods] { return kworld::dataHash(kworld::resolveLoadOrder(data, mods)); });
	return false;
}

bool tick()
{
	switch (g.stage)
	{
	case Stage::kKey:
	{
		if (g.key.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { return false; }
		g.cache.worldKey = g.key.get();
		resurvey();
		const ksim::WorldFillPlan plan = ksim::planWorldFill(g.survey, false);
		log("navgate: tree %s: %s of %s zones missing", g.survey.treeName, std::to_string(g.survey.zonesMissing), std::to_string(g.survey.zonesTotal));
		if (plan == ksim::WorldFillPlan::None) { clear("the world's navmesh is complete"); return true; }
		if (plan == ksim::WorldFillPlan::CacheOff) { clear("the navmesh cache is off, nothing to fill"); return true; }
		g.screen->show(true);
		if (plan == ksim::WorldFillPlan::Fill) { startFill(true); return false; }
		// Ask: the machine's numbers go in the log with the job count the screen shows.
		log("navgate: 10 %% or more missing: asking; %s jobs, %s MB free memory", std::to_string(g.survey.suggestedJobs), std::to_string(kutil::availableMemoryBytes() >> 20));
		fprintf(stderr, "navgate: %u cores\n", std::thread::hardware_concurrency());
		toAsk();
		return false;
	}
	case Stage::kAsk:
	{
		if (g.manifestAsked && !g.manifestDone && g.manifestFut.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			const auto r = g.manifestFut.get();
			g.manifestDone = true;
			g.manifestOk = r.first;
			g.manifestWhy = r.first ? std::string() : r.second;
			log("navgate: manifest: %s", std::string(r.first ? "tree " + g.manifest.tree : "unavailable: " + r.second));
		}
		ui::NavBakeState s;
		fillAsk(s);
		g.last = s;
		g.screen->update(s);
		return false;
	}
	case Stage::kBake:
	{
		const ksim::WorldFillProgress p = g.fill->progress();
		using St = ksim::WorldFillProgress::State;
		const auto now = std::chrono::steady_clock::now();
		if (now - g.lastLog >= std::chrono::seconds(10) && p.state == St::Running)
		{
			g.lastLog = now;
			fprintf(stderr, "navgate: bake %zu / %zu zones, %.2f zones/s, eta %s s\n", p.zonesDone, p.zonesTotal, p.zonesPerSecond, p.etaSeconds < 0 ? "?" : std::to_string((long)p.etaSeconds).c_str());
		}
		if (p.state == St::Done)
		{
			g.fill->wait();
			g.fill.reset();
			resurvey();
			if (g.survey.zonesMissing == 0 || ksim::planWorldFill(g.survey, true) == ksim::WorldFillPlan::None) { clear("the bake finished"); return true; }
			toAsk();	// zones still failed: back to the choice
			return false;
		}
		if (p.state == St::Cancelled) { log("navgate: bake cancelled (%s zones kept)", std::to_string(p.zonesDone)); toAsk(); return false; }
		if (p.state == St::Failed) { g.error = "The bake stopped: " + p.error; log("navgate: %s", g.error); }
		ui::NavBakeState s = progressState();
		s.phase = ui::NavBakeState::Phase::kBaking;
		s.done = (int64_t)p.zonesDone;
		s.total = (int64_t)p.zonesTotal;
		s.rate = p.zonesDone > 0 ? p.zonesPerSecond : -1;
		s.eta = p.etaSeconds;
		s.jobs = p.jobs;
		g.last = s;
		g.screen->update(s);
		return false;
	}
	case Stage::kDownload:
	{
		const navfetch::Progress p = g.install->progress();
		using Ph = navfetch::Progress::Phase;
		if (p.phase == Ph::kDone)
		{
			g.install.reset();
			resurvey();
			if (ksim::planWorldFill(g.survey, true) == ksim::WorldFillPlan::None) { clear("the published bake is installed"); return true; }
			toAsk();
			return false;
		}
		if (p.phase == Ph::kCancelled) { log("navgate: download cancelled (the partial file is kept to resume)%s", ""); toAsk(); return false; }
		if (p.phase == Ph::kFailed) { g.error = p.error; log("navgate: download failed: %s", p.error); }
		ui::NavBakeState s = progressState();
		s.phase = p.phase == Ph::kVerifying ? ui::NavBakeState::Phase::kVerifying : p.phase == Ph::kUnpacking ? ui::NavBakeState::Phase::kUnpacking : ui::NavBakeState::Phase::kDownloading;
		s.done = p.done;
		s.total = p.total;
		s.rate = p.rate;
		s.eta = p.eta;
		g.last = s;
		g.screen->update(s);
		return false;
	}
	case Stage::kCleared: return true;
	default: return false;
	}
}
}
#endif
