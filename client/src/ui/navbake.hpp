#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "ui/widget.hpp"

// The missing world-navmesh screen (docs/UI.md "World navmesh screen"; user 2026-11-30, kenshi-218mj under kenshi-379.40.4): before the world
// starts, when the combined OpenKenshi binary finds 10 % or more of the world's nav zones missing (the sim decides), the host shows this instead
// of starting the world. Two views in one window over a dimmed screen:
//	Ask: "N of M zones missing", then Download (the size and the free space), Bake now (the estimate and the job count), Open folder (the cache
//	folder's path, for the manual unzip route) and Exit. Download and Bake now grey out with the host's reason in the player's words under them.
//	Progress, shared by Download and Bake: the phase (Downloading / Verifying / Unpacking / Baking), a bar, done / total (bytes, or zones while
//	baking), speed and time left ("--" until known) and Cancel; on an error the error line with Retry and Back instead of Cancel.
// Host-fed: NavBakeState in, NavBakeActions out. The view follows the state: Cancel and Back only call the host, which keeps what is done and
// switches state.view back to kAsk. Escape is taken and does nothing (Exit and Cancel are buttons, never a stray key).
//
// Host use:
//	ui::NavBake nb(actions);	// once, after ui::init
//	nb.show(true); nb.update(state);	// update every frame while shown (cheap when unchanged)
namespace ui
{
	struct NavBakeState
	{
		enum class View { kAsk, kProgress };
		enum class Phase { kDownloading, kVerifying, kUnpacking, kBaking };
		View view = View::kAsk;
		int zonesMissing = 0, zonesTotal = 0;	// the heading: "412 of 4096 zones missing"
		std::string folder;	// the cache folder, shown under Open folder
		// Ask: Download.
		int64_t downloadBytes = 0, diskBytes = 0;	// the archive, and what it takes unpacked ("693 MB download, 3.4 GB on disk"); 0: not shown
		int64_t freeBytes = -1;	// free space on the cache folder's disk; < 0 unknown (not shown)
		bool downloadOk = true;
		std::string downloadWhy;	// why not, when !downloadOk, the host's words ("not enough disk space: needs 3.4 GB, 1.2 GB free", "no connection")
		// Ask: Bake now.
		double bakeSeconds = -1;	// the estimate; < 0 unknown
		int jobs = 0;	// the bake's worker count
		bool bakeOk = true;
		std::string bakeWhy;
		// Progress.
		Phase phase = Phase::kDownloading;	// kBaking counts zones, the rest bytes
		int64_t done = 0, total = 0;	// bytes or zones; total 0: the bar empty, "--"
		double rate = -1;	// per second (bytes or zones); < 0 unknown: "--"
		double eta = -1;	// seconds left; < 0 unknown: "--"
		std::string error;	// not empty: the error line, Retry and Back instead of Cancel
		bool operator==(const NavBakeState&) const = default;
	};

	struct NavBakeActions
	{
		std::function<void()> download, bake, exit, openFolder;	// the Ask view's buttons
		std::function<void()> cancel;	// Progress: stop, keep what is done, back to Ask (the host switches the view)
		std::function<void()> retry, back;	// Progress with an error: try the same task again / back to Ask
	};

	// "693 MB", "3.4 GB", "512 KB": decimal units (1000), as download sizes are given. "about 21 min" style durations: "45 s", "21 min", "1 h 05 min".
	std::string formatBytes(int64_t bytes);
	std::string formatDuration(double seconds);

	class NavBake
	{
	public:
		static constexpr float kW = 780;	// units: the window's body width

		explicit NavBake(NavBakeActions actions = {});
		~NavBake();
		NavBake(const NavBake&) = delete;
		NavBake& operator=(const NavBake&) = delete;
		bool shown() const;
		void show(bool on);
		void update(const NavBakeState& s);
		// For scripted tests.
		Widget* window() const;
		Label* heading() const { return heading_; }
		Widget* askView() const { return ask_; }
		Widget* progressView() const { return progress_; }
		Button* downloadButton() const { return download_; }
		Button* bakeButton() const { return bake_; }
		Button* exitButton() const { return exit_; }
		Button* folderButton() const { return folderBtn_; }
		Label* downloadInfo() const { return downloadInfo_; }	// "693 MB download, 3.4 GB on disk. 120 GB free."
		Label* downloadWhy() const { return downloadWhy_; }	// shown when greyed
		Label* bakeInfo() const { return bakeInfo_; }	// "About 21 min with 6 jobs."
		Label* bakeWhy() const { return bakeWhy_; }
		Label* folderPath() const { return folderPath_; }
		Label* phase() const { return phase_; }
		Label* counts() const { return counts_; }	// "312 MB of 693 MB (45 %)"
		Label* speed() const { return speed_; }	// "Speed 4.2 MB/s   Time left 1 min 30 s"
		Label* errorLine() const { return error_; }
		Button* cancelButton() const { return cancel_; }
		Button* retryButton() const { return retry_; }
		Button* backButton() const { return back_; }
		float fill() const;	// the bar's fill, 0..1

	private:
		class Backdrop;
		class Bar;
		Backdrop* backdrop_ = nullptr;
		CaptionWindow* win_ = nullptr;
		Label* heading_ = nullptr;
		Widget* ask_ = nullptr;
		Widget* progress_ = nullptr;
		Button* download_ = nullptr;
		Button* bake_ = nullptr;
		Button* exit_ = nullptr;
		Button* folderBtn_ = nullptr;
		Label* downloadInfo_ = nullptr;
		Label* downloadWhy_ = nullptr;
		Label* bakeInfo_ = nullptr;
		Label* bakeWhy_ = nullptr;
		Label* folderPath_ = nullptr;
		Label* phase_ = nullptr;
		Bar* bar_ = nullptr;
		Label* counts_ = nullptr;
		Label* speed_ = nullptr;
		Label* error_ = nullptr;
		Button* cancel_ = nullptr;
		Button* retry_ = nullptr;
		Button* back_ = nullptr;
		NavBakeActions act_;
		NavBakeState last_;
		bool fresh_ = true;	// update() not called yet
		void apply(const NavBakeState& s);
	};
}
