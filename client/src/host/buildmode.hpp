#pragma once

// Build mode, the placement slice (kenshi-oatsn, parent kenshi-5awtn; kinspect build20_static.md / build_mode_static.md): the build window's ghost.
// Picking a building in the window starts placement; a ghost of the record's shell follows the cursor, flat green (valid), blue (a soft refusal) or red
// (a hard one), left-click places it client-side, right-click clears a placed one, Backspace undoes the last, Esc cancels all, CONFIRM sends one
// build_place (SIMLINK order 91) per placed ghost. The window pauses the game while it is up (the state it found is restored on close).
// The window's own widgets are ui::Build (client/src/ui, not ours); this file is the host half it asks for (BuildActions, BuildState).

#include <string>
#include <vector>

#include "host/app.hpp"
#include "ui/build.hpp"

namespace host::buildmode
{

// Called once a logic frame (logicframe.cpp, before the props list): the window's open / close transitions (pause, reset), the held keys (rotate,
// height, slope), the cursor ray and the validity check's cadence and answers.
void update(double dt);
// Called by events.cpp's event(): the keys ahead of ui::event, the mouse buttons only after the UI declined them. The keys and clicks the placement owns. True when the event is consumed.
bool event(const sapp_event& e);
// A press or release the UI used (events.cpp): the half-made click is forgotten, nothing is placed or cleared (kenshi-5awtn.27).
void dropPress(bool left);
// The pick / arrow actions of the window: placement (re)starts on the building the window now shows.
void want();
// The window's Confirm, Undo and Cancel (the hammer, Esc, close).
void confirm();
void undo();
void cancel();
// build_state() (main.cpp): the building the window shows (record stringID; empty none), and the window's placing / canUndo / commands fields.
void shown(const std::string& sid);
void fill(ui::BuildState& s);
// The ghosts as props (placed ones and the cursor's) for WorldBuildings::setProps, and a serial that moves with every change of them.
void appendProps(std::vector<WorldBuildings::Prop>& props);
uint32_t serial();
// For the scripted tests' `build ...` op (dev/buildscript.cpp, fenced): the state to print, and the yaw to set (degrees).
struct Probe
{
	bool open = false, placing = false, cursorValid = false, pausedByUs = false;
	std::string sid, reason;
	int state = 0;
	double pos[3] = {}, yawDeg = 0, slope = 1, height = 0;
	float quat[4] = {};
	size_t placed = 0;
	struct Limits	// the last pose's numbers (build_place_tests_static.md), for the dump op: the sim's checker is compared against them
	{
		size_t parts = 0, nodeCount = 0;
		bool hasParts = false, haveAbove = false, haveBelow = false, fallbackL = false, fallbackU = false, clamped = false, matchSlope = false, tiltRed = false, s1Red = false, groundOk = true, nodesOk = true;
		double L = 0, U = 0, A = 0, thetaDeg = 0, clampDeg = 0, tiltDeg = 0, normalY = 1, maxSlopeDeg = 0, tol = 0, scale = 1;
		int nodesPass = 0;
		std::string verdict, chars;	// chars: the characters-in-the-way test (kenshi-rwh.412): the blocker, the parts tested
	} lim;
	struct Flat { std::string sid; size_t parts = 0; double L = 0, U = 0, tol = 0, scale = 1; std::vector<std::string> list; };
};
Probe probe();
Probe::Flat flat();	// the cursor record's window on a perfectly flat plane
void setYaw(double deg);
bool refuseWall(const std::string& sid);	// wall pieces are not buildable (kenshi-5awtn.22): logs and returns true for one
void force(const std::string& sid);	// dev: ghost a record the window does not list (locked); Confirm would still be refused by the sim
void setHeight(double h);
void setSlope(double f);	// dev: the tilt factor (0: the ghost stays upright on a slope)

}
