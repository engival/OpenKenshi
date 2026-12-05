#include "ui/navbake.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "ui/progressbars.hpp"
#include "ui/ui.hpp"

namespace ui
{
	namespace
	{
		const float kPad = 20, kBtnW = 200, kBtnH = 40, kGap = 18;	// units: body padding, the Ask view's buttons, the gap beside them
		const float kInfoW = NavBake::kW - kBtnW - kGap;	// the text column beside a button

		const char* phaseName(NavBakeState::Phase p)
		{
			switch (p)
			{
				case NavBakeState::Phase::kDownloading: return "Downloading";
				case NavBakeState::Phase::kVerifying: return "Verifying";
				case NavBakeState::Phase::kUnpacking: return "Unpacking";
				case NavBakeState::Phase::kBaking: return "Baking";
			}
			return "";
		}

		std::string commas(int64_t n)
		{
			std::string s = std::to_string(n < 0 ? -n : n);
			for (int i = (int)s.size() - 3; i > 0; i -= 3) { s.insert((size_t)i, ","); }
			return n < 0 ? "-" + s : s;
		}
	}

	std::string formatBytes(int64_t bytes)
	{
		const char* const units[] = { "bytes", "KB", "MB", "GB", "TB" };
		double v = (double)std::max<int64_t>(bytes, 0);
		int u = 0;
		while (v >= 1000 && u < 4) { v /= 1000; u++; }
		char b[48];
		if (u == 0) { snprintf(b, sizeof b, "%lld bytes", (long long)bytes); }
		else if (v < 10) { snprintf(b, sizeof b, "%.1f %s", v, units[u]); }
		else { snprintf(b, sizeof b, "%.0f %s", v, units[u]); }
		return b;
	}

	std::string formatDuration(double seconds)
	{
		const long long t = std::llround(std::max(seconds, 0.0));
		char b[48];
		if (t < 60) { snprintf(b, sizeof b, "%lld s", t); }
		else if (t < 3600)
		{
			const long long m = (t + 30) / 60;
			if (m < 60) { snprintf(b, sizeof b, "%lld min", m); }
			else { snprintf(b, sizeof b, "1 h 00 min"); }
		} else {
			const long long m = (t + 30) / 60;
			snprintf(b, sizeof b, "%lld h %02lld min", m / 60, m % 60);
		}
		return b;
	}

	// Covers the screen: dims what the host left under it (the title screen) and swallows the mouse.
	class NavBake::Backdrop : public Widget
	{
	public:
		Widget* owner = nullptr;

		Backdrop()
		{
			solid = true;
			halign = valign = Align::kStretch;
		}

		void onClick(Btn) override { if (owner) { focus(owner); } }

	protected:
		void paint() const override { gfx::fill(screen_, Color{ 0, 0, 0, 0.6f }); }
	};

	// The progress bar: flat, the track and fill looks; original, the skinned Kenshi_ProgressBarFill (as the main menu's step bar).
	class NavBake::Bar : public Widget
	{
	public:
		float progress = 0;
		Size preferred() const override { return { rect.w, original() ? 24.0f : 12.0f }; }

	protected:
		void paint() const override
		{
			if (original())
			{
				drawProgressBar(screen_, progress, scale_);
				return;
			}
			const Rect fill{ screen_.x, screen_.y, std::round(screen_.w * std::clamp(progress, 0.0f, 1.0f)), screen_.h };
			style().draw(Look::kProgressTrack, screen_, scale_, State::kNormal, false);
			if (fill.w > 0) { style().draw(Look::kProgressFill, fill, scale_, State::kNormal, false); }
		}

	private:
		static bool original() { return style().natural(Look::kSlotBar).h > 12; }	// the skinned style's slot bars are the template's
	};

	NavBake::NavBake(NavBakeActions actions) : act_(std::move(actions))
	{
		using A = Widget::Align;
		const auto call = [](const std::function<void()>& f) { if (f) { f(); } };
		const Color ink = style().textColour(Look::kWindow, State::kNormal, false);
		const Color warn = style().colour("BadBright", Color{ 0.93f, 0.46f, 0.37f, 1 });
		const Color dim = style().colour("Secondary", ink);

		backdrop_ = &root().add<Backdrop>();
		backdrop_->visible = false;
		win_ = &root().add<CaptionWindow>("World navmesh incomplete", std::function<void()>{}, kPad);
		win_->movable = false;
		win_->halign = win_->valign = A::kCenter;
		win_->visible = false;
		win_->onEscape = [] {};	// taken, nothing happens: leaving is the Exit button's
		backdrop_->owner = win_;

		Box& body = win_->body().add<Box>(true, 14);
		body.rect.w = kW;
		heading_ = &body.add<Label>("", "Kenshi_PaintedTextFont_Medium");
		// Flat: the Title gold; original: the window's ink (its Title reads dark red on the skinned frame).
		heading_->colour = style().natural(Look::kSlotBar).h > 12 ? ink : style().colour("Title", ink);
		Label& blurb = body.add<Label>("Characters need the world navmesh to find their way, and part of it is not on this computer yet. Download the published one, "
			"or bake it here from your game data.", "Kenshi_StandardFont_Medium");
		blurb.wrap = true;
		blurb.rect.w = kW;
		blurb.colour = ink;

		// The Ask view: a button with its text column on each row, Exit at the bottom right.
		Box& ask = body.add<Box>(true, 16);
		ask_ = &ask;
		const auto row = [&](const char* caption, Label*& info, Label*& why) -> Button&
		{
			Box& r = ask.add<Box>(false, kGap);
			Button& b = r.add<Button>(caption);
			b.rect.w = kBtnW;
			b.rect.h = kBtnH;
			Box& col = r.add<Box>(true, 4);
			col.valign = A::kCenter;
			info = &col.add<Label>("", "Kenshi_StandardFont_Medium");
			info->wrap = true;
			info->rect.w = kInfoW;
			info->colour = ink;
			why = &col.add<Label>("", "Kenshi_StandardFont_Medium");
			why->wrap = true;
			why->rect.w = kInfoW;
			why->colour = warn;
			why->visible = false;
			return b;
		};
		download_ = &row("Download", downloadInfo_, downloadWhy_);
		bake_ = &row("Bake now", bakeInfo_, bakeWhy_);
		Label* folderHint = nullptr;
		folderBtn_ = &row("Open folder", folderPath_, folderHint);
		folderHint->text = "For a bake you fetched yourself: unzip it into this folder, then start the game again.";
		folderHint->colour = dim;
		folderHint->visible = true;
		exit_ = &ask.add<Button>("Exit");
		exit_->rect.w = kBtnW;
		exit_->rect.h = kBtnH;
		exit_->halign = A::kEnd;
		download_->onClicked = [this, call] { call(act_.download); };
		bake_->onClicked = [this, call] { call(act_.bake); };
		folderBtn_->onClicked = [this, call] { call(act_.openFolder); };
		exit_->onClicked = [this, call] { call(act_.exit); };

		// The Progress view: phase, bar, counts, speed and time left, the error line, the buttons at the bottom right.
		Box& prog = body.add<Box>(true, 10);
		progress_ = &prog;
		prog.visible = false;
		phase_ = &prog.add<Label>("", "Kenshi_PaintedTextFont_Medium");
		phase_->colour = ink;
		bar_ = &prog.add<Bar>();
		bar_->rect.w = kW;
		counts_ = &prog.add<Label>("", "Kenshi_StandardFont_Medium");
		counts_->colour = ink;
		speed_ = &prog.add<Label>("", "Kenshi_StandardFont_Medium");
		speed_->colour = ink;
		error_ = &prog.add<Label>("", "Kenshi_StandardFont_Medium");
		error_->wrap = true;
		error_->rect.w = kW;
		error_->colour = warn;
		error_->visible = false;
		Box& btns = prog.add<Box>(false, 10);
		btns.halign = A::kEnd;
		for (auto [b, caption] : { std::pair{ &cancel_, "Cancel" }, { &retry_, "Retry" }, { &back_, "Back" } })
		{
			*b = &btns.add<Button>(caption);
			(*b)->rect.w = kBtnW;
			(*b)->rect.h = kBtnH;
		}
		cancel_->onClicked = [this, call] { call(act_.cancel); };
		retry_->onClicked = [this, call] { call(act_.retry); };
		back_->onClicked = [this, call] { call(act_.back); };
		apply(last_);
	}

	NavBake::~NavBake()
	{
		if (!ready()) { return; }
		if (win_) { root().remove(win_); }
		if (backdrop_) { root().remove(backdrop_); }
	}

	bool NavBake::shown() const { return win_->visible; }
	Widget* NavBake::window() const { return win_; }
	float NavBake::fill() const { return bar_->progress; }

	void NavBake::show(bool on)
	{
		backdrop_->visible = win_->visible = on;
		if (on)
		{
			backdrop_->raise();
			win_->raise();
			focus(win_);
		}
		else if (focused(win_)) { focus(nullptr); }
	}

	void NavBake::update(const NavBakeState& s)
	{
		if (!fresh_ && s == last_) { return; }
		fresh_ = false;
		last_ = s;
		apply(s);
	}

	void NavBake::apply(const NavBakeState& s)
	{
		const bool asking = s.view == NavBakeState::View::kAsk;
		heading_->text = commas(s.zonesMissing) + " of " + commas(s.zonesTotal) + " zones missing";
		ask_->visible = asking;
		progress_->visible = !asking;

		std::string dl;
		if (s.downloadBytes > 0) { dl = formatBytes(s.downloadBytes) + " download"; }
		if (s.diskBytes > 0) { dl += (dl.empty() ? "" : ", ") + formatBytes(s.diskBytes) + " on disk"; }
		if (!dl.empty()) { dl += "."; }
		if (s.freeBytes >= 0) { dl += (dl.empty() ? "" : " ") + formatBytes(s.freeBytes) + " free."; }
		downloadInfo_->text = dl.empty() ? "Fetches the published navmesh." : dl;
		download_->enabled = s.downloadOk;
		downloadWhy_->text = s.downloadWhy.empty() ? "Not available." : s.downloadWhy;
		downloadWhy_->visible = !s.downloadOk;

		std::string bk = s.bakeSeconds >= 0 ? "About " + formatDuration(s.bakeSeconds) : "Time unknown";
		if (s.jobs > 0) { bk += " with " + std::to_string(s.jobs) + (s.jobs == 1 ? " job" : " jobs"); }
		bakeInfo_->text = bk + ".";
		bake_->enabled = s.bakeOk;
		bakeWhy_->text = s.bakeWhy.empty() ? "Not available." : s.bakeWhy;
		bakeWhy_->visible = !s.bakeOk;
		folderPath_->text = s.folder.empty() ? "--" : s.folder;

		const bool zones = s.phase == NavBakeState::Phase::kBaking;
		phase_->text = std::string(phaseName(s.phase)) + "...";
		bar_->progress = s.total > 0 ? std::clamp((float)((double)s.done / (double)s.total), 0.0f, 1.0f) : 0.0f;
		const auto amount = [zones](int64_t n) { return zones ? commas(n) : formatBytes(n); };
		if (s.total > 0)
		{
			char pct[16];
			snprintf(pct, sizeof pct, " (%d %%)", (int)std::floor(100.0 * std::clamp((double)s.done / (double)s.total, 0.0, 1.0)));
			counts_->text = amount(s.done) + " of " + amount(s.total) + (zones ? " zones" : "") + pct;
		}
		else { counts_->text = amount(s.done) + (zones ? " zones" : "") + " of --"; }
		std::string rate = "--";
		if (s.rate >= 0)
		{
			char b[32];
			if (!zones) { rate = formatBytes((int64_t)s.rate) + "/s"; }
			else if (s.rate >= 1) { snprintf(b, sizeof b, "%.1f zones/s", s.rate); rate = b; }
			else { snprintf(b, sizeof b, "%.1f zones/min", s.rate * 60); rate = b; }
		}
		speed_->text = "Speed " + rate + "     Time left " + (s.eta >= 0 ? formatDuration(s.eta) : std::string("--"));
		const bool failed = !s.error.empty();
		error_->text = s.error;
		error_->visible = failed;
		cancel_->visible = !failed;
		retry_->visible = back_->visible = failed;
	}
}
