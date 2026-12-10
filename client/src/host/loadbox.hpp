#pragma once
#include <functional>
#include <string>

#include "app/loadstatus.hpp"
#include "ui/widget.hpp"

// The loading box (kenshi-b29fg.2, user 2026-12-10): what the game server is doing while the player waits, one widget for both paths (a --simlink join reads
// SERVER_STATUS frames, the combo / local start reads its ServerProgress; both arrive as a LoadStatus). A dimmed screen and a window: the stage's wording, a bar
// when the server counts (done of total), the time since the state began, the bake's estimate and time left when known, "saved to: <path>" for a bake, and an
// Abort button only while the status allows it. A failed start keeps its reason up (the window stays until the player's OK, or for good when no menu follows).
// It lives in host/ because it is the host's box; the ui library's own widgets are the UI worker's (a ui::LoadBox could take its place later: same state in).
// Host use: update(status, elapsed, reasonOk) every frame; cheap when unchanged.
class LoadBox
{
public:
	struct Actions
	{
		std::function<void()> abort;	// START_ABORT / ServerProgress::requestAbort
		std::function<void()> ok;	// the failure reason acknowledged (the menu is up behind it)
	};
	explicit LoadBox(Actions actions);
	~LoadBox();
	LoadBox(const LoadBox&) = delete;
	LoadBox& operator=(const LoadBox&) = delete;
	bool shown() const;
	// `s`: the status to draw (never a valid-less one: the caller hides the box then). `elapsed` seconds in this state (the frame's plus the time since it came).
	// `menuUp`: the menu state follows a failure, so the OK button shows.
	void update(const LoadStatus& s, double elapsed, bool menuUp);
	void hide();
	// Scripted tests.
	ui::Label* stageLabel() const { return stage_; }
	ui::Label* countsLabel() const { return counts_; }
	ui::Label* timeLabel() const { return time_; }
	ui::Label* savedLabel() const { return saved_; }
	ui::Label* reasonLabel() const { return reason_; }
	ui::Button* abortButton() const { return abort_; }
	ui::Button* okButton() const { return ok_; }
	float fill() const;
	// The wording of a status (the server's stage text is the fallback).
	static std::string stageText(const LoadStatus& s);
	static std::string duration(double seconds);

private:
	class Backdrop;
	class Bar;
	Backdrop* backdrop_ = nullptr;
	ui::CaptionWindow* win_ = nullptr;
	ui::Label *stage_ = nullptr, *counts_ = nullptr, *time_ = nullptr, *saved_ = nullptr, *reason_ = nullptr;
	Bar* bar_ = nullptr;
	ui::Button *abort_ = nullptr, *ok_ = nullptr;
	Actions act_;
	std::string lastKey_;
};
