// The `build ...` script op (kenshi-oatsn, fenced in kenshi-5awtn.1): test-only drive of the build window's placement, kept out of the game's host code.
// build open | pick NAME|STRINGID | yaw DEG | height A | slope F | force SID | flat | dump | undo | confirm | cancel. Built only with KCLIENT_DEV_TOOLS; the dispatch in host/script.cpp is fenced too.
// What it needs of the window comes through BuildHooks (dev/ cannot include host/).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "dev/devhooks.hpp"

namespace dev
{
bool buildOp(const BuildHooks& h, const std::vector<std::string>& a)
{
	if (a.empty()) { return false; }
	if (a[0] == "open") { h.open(); return true; }
	if (a[0] == "confirm") { h.confirm(); return true; }
	if (a[0] == "undo") { h.undo(); return true; }
	if (a[0] == "cancel") { h.cancel(); return true; }
	if (a[0] == "pick" && a.size() >= 2)	// the window's category and group of that record, its variant, placement started
	{
		std::string name;
		for (size_t i = 1; i < a.size(); i++) { name += (i > 1 ? " " : "") + a[i]; }
		const std::vector<BuildHooks::Rec> recs = h.records();
		const BuildHooks::Rec* rec = nullptr;
		for (const auto& b : recs) { if (b.name == name || b.sid == name) { rec = &b; break; } }
		if (!rec) { printf("build: pick: no record '%s'\n", name.c_str()); return true; }
		if (rec->wall) { printf("build: refused: pick '%s' (%s): a wall piece; build mode has no wall building\n", rec->name.c_str(), rec->sid.c_str()); return true; }
		std::vector<const BuildHooks::Rec*> members;
		for (const auto& b : recs) { if (b.category == rec->category && b.group == rec->group) { members.push_back(&b); } }
		std::stable_sort(members.begin(), members.end(), [](const BuildHooks::Rec* x, const BuildHooks::Rec* y) { return x->materials > y->materials; });
		h.pick(rec->category, rec->group, (int)(std::find(members.begin(), members.end(), rec) - members.begin()));
		return true;
	}
	if (a[0] == "list")	// every record the window lists: name, sid, category / group, materials (stdout)
	{
		for (const auto& b : h.records()) { printf("build: list: %s | %s | %s / %s | materials %d | inside %d outside %d creates_town %d unlocked %d wall %d\n", b.name.c_str(), b.sid.c_str(), b.category.c_str(), b.group.c_str(), b.materials, b.inside ? 1 : 0, b.outside ? 1 : 0, b.createsTown ? 1 : 0, b.unlocked ? 1 : 0, b.wall ? 1 : 0); }
		return true;
	}
	if (a[0] == "dump")
	{
		const BuildHooks::Probe p = h.probe();
		printf("build: dump: open %d placing %d cursor %s state %d reason '%s' pos %.1f %.1f %.1f yaw %.1f slope %.2f height %.1f placed %zu paused %d sim-paused %d\n", p.open ? 1 : 0,
			p.placing ? 1 : 0, p.cursorValid ? p.sid.c_str() : "-", p.state, p.reason.c_str(), p.pos[0], p.pos[1], p.pos[2], p.yawDeg, p.slope, p.height, p.placed, p.pausedByUs ? 1 : 0, p.simPaused);
		printf("build: dump: quat %.3f %.3f %.3f %.3f\n", p.quat[0], p.quat[1], p.quat[2], p.quat[3]);
		printf("build: limits: parts %zu above %d below %d tolFallback %d/%d L %.2f U %.2f W %.2f A %.2f | theta %.2f clamp %.2f clamped %d tilt %.2f match %d red %d normalY %.3f s1red %d | "
			"groundOk %d nodes %d/%zu nodesOk %d | rec max %.1f tol %.1f scale %.2f | verdict %s\n", p.parts, p.haveAbove ? 1 : 0, p.haveBelow ? 1 : 0, p.fallbackL ? 1 : 0, p.fallbackU ? 1 : 0,
			p.hasParts ? p.L : 0.0, p.hasParts ? p.U : 0.0, p.hasParts ? p.U - p.L : 0.0, p.A, p.thetaDeg, p.clampDeg, p.clamped ? 1 : 0, p.tiltDeg, p.matchSlope ? 1 : 0, p.tiltRed ? 1 : 0, p.normalY,
			p.s1Red ? 1 : 0, p.groundOk ? 1 : 0, p.nodesPass, p.nodeCount, p.nodesOk ? 1 : 0, p.maxSlopeDeg, p.tol, p.scale, p.verdict.c_str());
		printf("build: chars: %s\n", p.chars.c_str());
		if (p.haveButtons) { printf("build: dump: buttons undo enabled %d confirm enabled %d\n", p.undoEnabled ? 1 : 0, p.confirmEnabled ? 1 : 0); }
		return true;
	}
	if (a[0] == "flat")	// the cursor record's window on a perfectly flat plane at y 1000 (the note's W = (min fv_above - max fv_below) * s: the Storm House 45)
	{
		const BuildHooks::Flat f = h.flat();
		printf("build: flat: %s parts %zu L %.2f U %.2f W %.2f (tol %.1f scale %.2f)\n", f.sid.c_str(), f.parts, f.L, f.U, f.U - f.L, f.tol, f.scale);
		return true;
	}
	if (a[0] == "parts")	// the cursor record's footprint parts in list order, one line each (kenshi-5awtn.11)
	{
		const BuildHooks::Flat f = h.flat();
		printf("build: parts: %s count %zu\n", f.sid.c_str(), f.parts);
		for (const std::string& l : f.list) { printf("build: part: %s\n", l.c_str()); }
		return true;
	}
	if (a[0] == "window")	// what the open window offers: one line per category with its groups (stdout), the check for a hidden category
	{
		const std::vector<std::string> lines = h.window();
		for (const auto& l : lines) { printf("build: window: %s\n", l.c_str()); }
		printf("build: window: %zu categories\n", lines.size());
		return true;
	}
	if (a[0] == "force" && a.size() == 2) { h.force(a[1]); return true; }	// a record the window does not list (locked); Confirm would still be refused by the sim
	if (a[0] == "height" && a.size() == 2) { h.setHeight(atof(a[1].c_str())); return true; }
	if (a[0] == "slope" && a.size() == 2) { h.setSlope(atof(a[1].c_str())); return true; }	// the tilt factor (0: upright on a slope)
	if (a[0] == "yaw" && a.size() == 2) { h.setYaw(atof(a[1].c_str())); return true; }
	return false;
}
}
