#include "host/loadbox.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "ui/gfx.hpp"
#include "ui/progressbars.hpp"
#include "ui/style.hpp"
#include "ui/ui.hpp"

namespace
{
	constexpr float kW = 640, kPad = 20, kBtnW = 180, kBtnH = 40;	// units
}

class LoadBox::Backdrop : public ui::Widget
{
public:
	Widget* owner = nullptr;
	Backdrop()
	{
		solid = true;
		halign = valign = Align::kStretch;
	}
	void onClick(ui::Btn) override { if (owner) { ui::focus(owner); } }

protected:
	void paint() const override { ui::gfx::fill(screen_, ui::Color{ 0, 0, 0, 0.6f }); }
};

class LoadBox::Bar : public ui::Widget
{
public:
	float progress = 0;
	ui::Size preferred() const override { return { rect.w, original() ? 24.0f : 12.0f }; }

protected:
	void paint() const override
	{
		if (original()) { ui::drawProgressBar(screen_, progress, scale_); return; }
		const ui::Rect fill{ screen_.x, screen_.y, std::round(screen_.w * std::clamp(progress, 0.0f, 1.0f)), screen_.h };
		ui::style().draw(ui::Look::kProgressTrack, screen_, scale_, ui::State::kNormal, false);
		if (fill.w > 0) { ui::style().draw(ui::Look::kProgressFill, fill, scale_, ui::State::kNormal, false); }
	}

private:
	static bool original() { return ui::style().natural(ui::Look::kSlotBar).h > 12; }
};

LoadBox::LoadBox(Actions actions) : act_(std::move(actions))
{
	using A = ui::Widget::Align;
	const ui::Color ink = ui::style().textColour(ui::Look::kWindow, ui::State::kNormal, false);
	const ui::Color warn = ui::style().colour("BadBright", ui::Color{ 0.93f, 0.46f, 0.37f, 1 });
	const ui::Color dim = ui::style().colour("Secondary", ink);
	backdrop_ = &ui::root().add<Backdrop>();
	backdrop_->visible = false;
	win_ = &ui::root().add<ui::CaptionWindow>("Starting the game", std::function<void()>{}, kPad);
	win_->movable = false;
	win_->halign = win_->valign = A::kCenter;
	win_->visible = false;
	win_->onEscape = [] {};
	backdrop_->owner = win_;
	ui::Box& body = win_->body().add<ui::Box>(true, 10);
	body.rect.w = kW;
	stage_ = &body.add<ui::Label>("", "Kenshi_PaintedTextFont_Medium");
	stage_->colour = ink;
	bar_ = &body.add<Bar>();
	bar_->rect.w = kW;
	counts_ = &body.add<ui::Label>("", "Kenshi_StandardFont_Medium");
	counts_->colour = ink;
	time_ = &body.add<ui::Label>("", "Kenshi_StandardFont_Medium");
	time_->colour = ink;
	saved_ = &body.add<ui::Label>("", "Kenshi_StandardFont_Medium");
	saved_->wrap = true;
	saved_->rect.w = kW;
	saved_->colour = dim;
	reason_ = &body.add<ui::Label>("", "Kenshi_StandardFont_Medium");
	reason_->wrap = true;
	reason_->rect.w = kW;
	reason_->colour = warn;
	ui::Box& btns = body.add<ui::Box>(false, 10);
	btns.halign = A::kEnd;
	abort_ = &btns.add<ui::Button>("Abort");
	ok_ = &btns.add<ui::Button>("OK");
	for (ui::Button* b : { abort_, ok_ }) { b->rect.w = kBtnW; b->rect.h = kBtnH; }
	abort_->onClicked = [this] { if (act_.abort) { act_.abort(); } };
	ok_->onClicked = [this] { if (act_.ok) { act_.ok(); } };
}

LoadBox::~LoadBox()
{
	if (!ui::ready()) { return; }
	if (win_) { ui::root().remove(win_); }
	if (backdrop_) { ui::root().remove(backdrop_); }
}

bool LoadBox::shown() const { return win_->visible; }
float LoadBox::fill() const { return bar_->progress; }

void LoadBox::hide()
{
	if (!win_->visible) { return; }
	backdrop_->visible = win_->visible = false;
	if (ui::focused(win_)) { ui::focus(nullptr); }
	lastKey_.clear();
}

std::string LoadBox::duration(double seconds)
{
	const long long t = std::llround(std::max(seconds, 0.0));
	char b[48];
	if (t < 60) { snprintf(b, sizeof b, "%lld s", t); }
	else if (t < 3600) { snprintf(b, sizeof b, "%lld min %02lld s", t / 60, t % 60); }
	else { snprintf(b, sizeof b, "%lld h %02lld min", t / 3600, (t % 3600) / 60); }
	return b;
}

std::string LoadBox::stageText(const LoadStatus& s)
{
	std::string t;
	switch (s.state)
	{
	case LoadStatus::kStarting: t = "Starting the game server"; break;
	case LoadStatus::kLoadingData: t = "Loading the game data"; break;
	case LoadStatus::kFailed: t = "The game could not start"; break;
	case LoadStatus::kLoadingGame:
		switch (s.step)
		{
		case LoadStatus::kNavmeshLoad: t = "Loading the navmesh"; break;
		case LoadStatus::kCalibrating: t = "Calibrating the navmesh bake"; break;
		case LoadStatus::kBaking: t = "Baking the navmesh (first start only)"; break;
		case LoadStatus::kSaveLayer: t = "Loading the saved game"; break;
		default: t = "Starting the game"; break;
		}
		break;
	default: break;
	}
	if (t.empty() || (s.state == LoadStatus::kLoadingGame && s.step == LoadStatus::kOther && !s.stage.empty())) { t = s.stage.empty() ? "Loading" : s.stage; }
	return t + (s.state == LoadStatus::kFailed ? "" : "...");
}

void LoadBox::update(const LoadStatus& s, double elapsed, bool menuUp)
{
	if (!win_->visible)
	{
		backdrop_->visible = win_->visible = true;
		backdrop_->raise();
		win_->raise();
		ui::focus(win_);
	}
	const bool failed = s.state == LoadStatus::kFailed;
	stage_->text = stageText(s);
	bar_->visible = !failed && s.total > 0;
	bar_->progress = s.total > 0 ? std::clamp((float)((double)s.done / (double)s.total), 0.0f, 1.0f) : 0.0f;
	if (!failed && s.total > 0)
	{
		char b[96];
		snprintf(b, sizeof b, "%llu of %llu (%d %%)", (unsigned long long)s.done, (unsigned long long)s.total,
			(int)std::floor(100.0 * std::clamp((double)s.done / (double)s.total, 0.0, 1.0)));
		counts_->text = b;
	}
	else { counts_->text.clear(); }
	counts_->visible = !counts_->text.empty();
	std::string tm;
	if (!failed)
	{
		tm = "Elapsed " + duration(elapsed);
		if (s.estimateKnown()) { tm += "     Estimate about " + duration(s.estimateSeconds); }
		if (s.etaKnown()) { tm += "     Time left " + duration(s.etaSeconds); }
	}
	time_->text = tm;
	time_->visible = !tm.empty();
	saved_->text = !failed && !s.cachePath.empty() ? "saved to: " + s.cachePath : std::string();
	saved_->visible = !saved_->text.empty();
	reason_->text = failed ? (s.reason.empty() ? "The server gave no reason." : s.reason) : std::string();
	reason_->visible = failed;
	abort_->visible = !failed && s.abortAllowed();
	ok_->visible = failed && menuUp;
}
