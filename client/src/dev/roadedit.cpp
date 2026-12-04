// The road editor, step 1: see roadedit.hpp.
#include "dev/roadedit.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <exception>
#include <fstream>
#include <sstream>
#include <memory>
#include <set>
#include <map>
#include <unordered_map>
#include <vector>

#include "app/config.hpp"
#include "kworld/heightmap.hpp"
#include "kworld/roadfixups.hpp"
#include "kworld/roads.hpp"
#include "kworld/roads_normalize.hpp"
#include "render/overlaylist.hpp"
#include "render/roadribbons.hpp"

namespace dev::roadedit
{
namespace
{
const cfg::Bool kRoads{ cfg::Group{ "Road editor" }, "debug.roads", false, "Debug (kenshi-ix9r): the original's road network drawn on the terrain (a line through each road's markers, a handle on each marker, an orange diamond on each road's two junction ends), the suspect markers (legs over twice the chord of their neighbours and a turn over 140 degrees) in red; debug.road_next / debug.road_prev fly the camera to the next / previous suspect, the marker under the cursor is described in the debug text" };

const cfg::Bool kRibbon{ cfg::Group{ "Road editor" }, "debug.road_ribbon", true, "Debug (kenshi-y8ni): the road overlay draws real-width ribbons draped on the terrain with colour (debug.road_color: direction, gradient or distance; suspect segments outlined in red, parts hidden behind terrain dimmed and dashed, faded out toward the range edge); off draws the thin 1-px lines of kenshi-ix9r" };

const cfg::Text kColor{ cfg::Group{ "Road editor" }, "debug.road_color", "direction", "Debug (kenshi-5t9w): how the road overlay colours a segment. direction (default): its compass heading on a colour wheel (legend in the corner), each segment a half-width strip from its centre line out to its right-hand side, so roads of opposite directions fill opposite sides and a same-direction duplicate is hatched; gradient: start junction green to end violet; distance: one colour, darker with distance. Suspect segments are outlined in red in every mode. Changing it rebuilds the strips" };

constexpr float kLift = 1.5f;	// over the terrain
// The road width in u: each road's own (kworld::RoadNetwork::Road::width, the ROAD record's float, kenshi-k16.6.711). Only a road the loader gives no width (0: a hand-made
// one) is drawn this wide, and its debug line says "width n/a".
constexpr double kRoadWidth = 100.0;
constexpr double kStep = 25.0;	// u: the ribbon mesh samples the terrain this often
constexpr int kBudget = 40000;	// this overlay's share of the overlay context's vertices (k16.19.6.1: the context holds 56000, the navmesh and collision overlays share it)
constexpr double kHandleRange = 4000.0;	// u from the camera: handles drawn
constexpr double kRatioMin = 2.0, kTurnMin = 140.0;	// outliers.py

constexpr double kTouch = 1.0;	// u: two markers this close are one point; a marker this close to another road's segment touches that road (kenshi-tqtd item 8)

struct Suspect
{
	int road = 0, k = 0;
	double ratio = 0, turn = 0, extra = 0;
	const char* kind = "reversal";	// "reversal", "overlap" (repeated points / stacked roads), "T-junction"
};

// One road network with everything derived from it: the original's raw data and the normalized one the sim walks (kenshi-yd3e) are each a Net.
struct Net
{
	kworld::RoadNetwork net;
	std::vector<Suspect> suspects;
	size_t markers = 0;
	std::vector<std::vector<float>> cum;	// per road, the length along it at each marker
	std::map<int, int> degree;	// junction id -> the roads that start or end there
	std::unordered_map<int64_t, std::vector<std::pair<int, int>>> mgrid, sgrid;	// 64 u cells: the markers; the segments (by their sampled points)
	std::map<std::pair<int, int>, int> marks;	// (road, marker) -> ui::RoadMark, in memory (step 2 saves them as the fixup table's mark rows)
	std::map<std::string, int> bySid;	// the ROAD record's string id -> road index
	std::shared_ptr<const roadribbons::Mesh> mesh;	// built at the first draw and when debug.road_color changes (buildMesh)
	int meshMode = -1;
};

// What normalization did, one row per analysis change of the raw data (kworld::normalizeRoads), anchored on the nearest marker of the normalized network.
struct Change
{
	const char* kind = "";	// "repeat-merged", "overlap-merged", "T-split", "crossing", "near-miss"
	double x = 0, z = 0, x2 = 0, z2 = 0;	// the position (an overlap: its start and end node)
	double dist = 0;	// the distance that qualified it (an overlap: its shared nodes)
	std::string text;	// what it joined (road ids)
	int road = -1, k = -1;	// the nearest normalized marker
};

// One row of the oracle's audit (debug.road_suspects: desktop-findings/roads_export/audit/road_suspects.tsv): the game-data marker it names, its kind, size and proposed fix.
struct Audit
{
	std::string sid, kind, fix;
	int index = 0;
	double size = 0;
};
struct AuditHit
{
	int audit, road, k;	// the audit row and the marker of the shown network it names (matched by string id and marker index)
};

struct State
{
	bool tried = false, ok = false;
	// Step 2 (kenshi-wsm5): the editable layer. `base` is the network the sim walks before any hand row (the game data + the generated table); the live network (nets[0]) is always
	// kworld::applyRoadFixupTables(base, none, table), rebuilt after every edit, so the screen shows what the sim will load from the saved file.
	kworld::RoadNetwork base;
	std::map<std::string, int> baseIdx;
	kworld::RoadFixupTable table;	// the hand table in memory: loaded from the --road-fixups path at the start, edited, saved
	std::vector<kworld::RoadFixupResult> results;	// per table row, the apply result (skipped rows say why)
	std::vector<std::vector<kworld::RoadFixup>> undoS, redoS;	// the row list before each edit
	std::string handPath;	// the path the table was loaded from ("" = none)
	std::vector<Audit> audit;
	std::set<std::string> handSids;	// the roads a hand row (not a mark) changed: what the editor shows as patched (Road::patched is also set by the generated table)
	std::map<int, int> roadMarks;	// live road -> the mark of a road-level mark row
	bool dragging = false, dragMoved = false, pendValid = false;
	double pendX = 0, pendY = 0;
	std::chrono::steady_clock::time_point lastDrag;
	bool dirty = false;	// the table differs from the last save / load
	std::string error;
	Net nets[2];	// 0 the normalized network (the sim's), 1 the raw data
	bool normalized = false;	// the normalized file was found and applied
	std::vector<Change> changes;
	std::map<std::string, std::pair<int, int>> opCount;	// the generated table's rows by op: {rows, rows skipped}
	std::string view = "normalized";	// debug.road_view as last seen
	int sel = -1;	// index into suspects (-1: the selection is not a suspect, or none)
	int selChange = -1;	// index into changes when the selection is a change row
	int selRoad = -1, selK = -1;	// the selected marker, any marker
	int hoverRoad = -1, hoverK = -1;
	ui::RoadsPanelState ps;
	bool psDirty = true;
	float mvp[16] = {};
	double cam[3] = {};
	float w = 0, h = 0;
	const kworld::Heightmap* hm = nullptr;
	std::string dataDir;	// as load() was given it (the loader check of `roads route`)
	int rev = 0;	// +1 at every rebuild of the live network (the route preview's cache key)
};
State g;

const cfg::Text kView{ cfg::Group{ "Road editor" }, "debug.road_view", "normalized", "Debug (kenshi-yd3e): which road network the editor shows. normalized (default): the network the sim walks (the game's roads with data/fixups/roads_normalized.tsv applied: repeated points merged, overlapping stretches shared, T-junctions split), with what was merged or split marked and listed; raw: the game's data as loaded before the fixups, with its own suspects; ghost: the normalized network with the raw one drawn thin and dim over it" };

int forceNet = -1;
int viewIdx() { if (forceNet >= 0) { return forceNet; } return kView.get() == "raw" ? 1 : 0; }
Net& N() { return g.nets[viewIdx()]; }
bool isRaw() { return viewIdx() == 1; }
bool isGhost() { return kView.get() == "ghost"; }
// A change of debug.road_view drops the selection (the road indices differ between the two networks) and rebuilds the panel's rows.
void syncView()
{
	const std::string v = kView.get();
	if (v == g.view) { return; }
	g.view = v;
	g.selRoad = g.selK = g.sel = g.selChange = -1;
	g.hoverRoad = g.hoverK = -1;
	g.psDirty = true;
}

double hd(const kworld::RoadNetwork::Marker& a, const kworld::RoadNetwork::Marker& b) { return std::hypot(a.x - b.x, a.z - b.z); }

int64_t cellKey(int cx, int cz) { return (int64_t)cx * 1000003 + cz; }
int cellOf(double v) { return (int)std::floor(v / 64.0); }

// One road through a marker: another road whose marker lies within kTouch of it (other >= 0: that marker's index) or whose segment does (other -1).
struct Touch
{
	int road, other;
};

std::vector<Touch> touching(int road, int k)
{
	const auto& roads = N().net.roads();
	const auto& m = roads[road].markers[k];
	std::map<int, int> best;	// other road -> the marker (>= 0) or -1
	const int cx = cellOf(m.x), cz = cellOf(m.z);
	for (int dx = -1; dx <= 1; dx++)
	{
		for (int dz = -1; dz <= 1; dz++)
		{
			const auto im = N().mgrid.find(cellKey(cx + dx, cz + dz));
			if (im != N().mgrid.end())
			{
				for (const auto& [r2, k2] : im->second) { if (r2 != road && hd(m, roads[r2].markers[k2]) < kTouch) { best[r2] = k2; } }
			}
			const auto is = N().sgrid.find(cellKey(cx + dx, cz + dz));
			if (is == N().sgrid.end()) { continue; }
			for (const auto& [r2, k2] : is->second)
			{
				if (r2 == road || best.count(r2) && best[r2] >= 0) { continue; }
				const auto &a = roads[r2].markers[k2], &b = roads[r2].markers[k2 + 1];
				const double sx = b.x - a.x, sz = b.z - a.z, l2 = sx * sx + sz * sz;
				const double t = l2 > 0 ? std::clamp(((m.x - a.x) * sx + (m.z - a.z) * sz) / l2, 0.0, 1.0) : 0.0;
				if (std::hypot(m.x - (a.x + sx * t), m.z - (a.z + sz * t)) < kTouch) { best[r2] = -1; }
			}
		}
	}
	std::vector<Touch> out;
	for (const auto& [r2, k2] : best) { out.push_back({ r2, k2 }); }
	return out;
}

// The road as the loader names it: its string id first (the table's rows address it), then its index in this network and its junctions.
std::string roadText(int road)
{
	const auto& r = N().net.roads()[road];
	return (r.sid.empty() ? std::string("(no id)") : r.sid) + " (#" + std::to_string(road) + " junctions " + std::to_string(r.start) + "-" + std::to_string(r.end) + ")";
}

// Every road through the marker, this one first ("" when it is alone).
std::string throughText(int road, int k)
{
	const auto t = touching(road, k);
	if (t.empty()) { return ""; }
	std::string s = roadText(road);
	for (const Touch& x : t) { s += ", " + roadText(x.road) + (x.other >= 0 ? " #" + std::to_string(x.other) : " segment"); }
	return s;
}

// An interior marker of both roads shared by two roads (a road end meeting a junction is no overlap).
bool sharedInterior(int road, int k)
{
	const auto& roads = N().net.roads();
	if (k <= 0 || k + 1 >= (int)roads[road].markers.size()) { return false; }
	for (const Touch& t : touching(road, k)) { if (t.other > 0 && t.other + 1 < (int)roads[t.road].markers.size()) { return true; } }
	return false;
}

const char* classify(int road, int k)
{
	for (const Touch& t : touching(road, k)) { if (t.other >= 0) { return "overlap"; } }
	if (!touching(road, k).empty()) { return "T-junction"; }
	if (sharedInterior(road, k - 1) || sharedInterior(road, k + 1)) { return "overlap"; }
	return "reversal";
}

// The grids, lengths, junction degrees and suspects of nets[idx] (its network already set).
void analyse(int idx)
{
	forceNet = idx;
	Net& n = g.nets[idx];
	const auto& roads = n.net.roads();
	for (size_t i = 0; i < roads.size(); i++)
	{
		const auto& m = roads[i].markers;
		if (!roads[i].sid.empty()) { n.bySid[roads[i].sid] = (int)i; }
		n.markers += m.size();
		n.cum.emplace_back(m.size(), 0.0f);
		n.degree[roads[i].start]++;
		n.degree[roads[i].end]++;
		for (size_t k = 0; k < m.size(); k++)
		{
			n.mgrid[cellKey(cellOf(m[k].x), cellOf(m[k].z))].emplace_back((int)i, (int)k);
			if (k + 1 == m.size()) { continue; }
			const double len = hd(m[k], m[k + 1]);
			const int cnt = std::max(1, (int)(len / 32.0));
			std::vector<int64_t> seen;
			for (int j = 0; j <= cnt; j++)
			{
				const double u = (double)j / cnt;
				const int64_t key = cellKey(cellOf(m[k].x + (m[k + 1].x - m[k].x) * u), cellOf(m[k].z + (m[k + 1].z - m[k].z) * u));
				if (std::find(seen.begin(), seen.end(), key) == seen.end()) { seen.push_back(key); n.sgrid[key].emplace_back((int)i, (int)k); }
			}
		}
		for (size_t k = 1; k < m.size(); k++) { n.cum.back()[k] = n.cum.back()[k - 1] + (float)hd(m[k - 1], m[k]); }
		for (size_t k = 1; k + 1 < m.size(); k++)
		{
			const double l1 = hd(m[k - 1], m[k]), l2 = hd(m[k], m[k + 1]), ch = hd(m[k - 1], m[k + 1]);
			if (l1 == 0 || l2 == 0) { continue; }
			const double cosv = ((m[k - 1].x - m[k].x) * (m[k + 1].x - m[k].x) + (m[k - 1].z - m[k].z) * (m[k + 1].z - m[k].z)) / (l1 * l2);
			const double turn = 180.0 - std::acos(std::clamp(cosv, -1.0, 1.0)) * 180.0 / 3.14159265358979;	// 0 straight, 180 a full reversal
			const double ratio = (l1 + l2) / std::max(ch, 1.0);
			if (ratio > kRatioMin && turn > kTurnMin) { n.suspects.push_back({ (int)i, (int)k, ratio, turn, l1 + l2 - ch }); }
		}
	}
	for (Suspect& s : n.suspects) { s.kind = classify(s.road, s.k); }
	// the bent-marker reversals first (the worst on top), then the overlaps and T-junctions: kept apart, never ranked among the reversals
	std::sort(n.suspects.begin(), n.suspects.end(), [](const Suspect& a, const Suspect& b)
	{
		const bool ra = std::string(a.kind) == "reversal", rb = std::string(b.kind) == "reversal";
		return ra != rb ? ra : a.extra > b.extra;
	});
	forceNet = -1;
}

std::map<std::string, int> countKinds(const std::vector<Suspect>& v)
{
	std::map<std::string, int> c;
	for (const Suspect& s : v) { c[s.kind]++; }
	return c;
}

std::string kindsText(const std::vector<Suspect>& v)
{
	std::string t;
	for (const auto& [k, n] : countKinds(v)) { t += (t.empty() ? "" : ", ") + std::to_string(n) + " " + k; }
	return t.empty() ? "none" : t;
}

// What normalization did, from the analysis of the raw data (kworld::normalizeRoads, the one the generated file was made from), each row anchored on the
// nearest marker of the normalized network. Crossings and near misses are listed but were never merged.
// The nearest marker of the live network to a change's position (redone after each edit: a marker may have moved).
void anchorChange(Change& ch)
{
	const auto& roads = g.nets[0].net.roads();
	double best = 1e30;
	for (size_t i = 0; i < roads.size(); i++)
	{
		for (size_t k = 0; k < roads[i].markers.size(); k++)
		{
			const double d = std::hypot(roads[i].markers[k].x - ch.x, roads[i].markers[k].z - ch.z);
			if (d < best) { best = d; ch.road = (int)i; ch.k = (int)k; }
		}
	}
}

void buildChanges()
{
	const auto& roads = g.nets[0].net.roads();
	const kworld::RoadNormalizeResult res = kworld::normalizeRoads(g.nets[1].net);
	using K = kworld::RoadChange::Kind;
	// the repeats inside an overlap run are that run's nodes: the run's row stands for them
	struct Run { std::string a, b; int a0, a1, b0, b1; };
	std::vector<Run> runs;
	for (const kworld::RoadChange& c : res.changes)
	{
		if (c.kind == K::Overlap) { runs.push_back({ c.a.road, c.b.road, std::min(c.a.marker, c.aEnd.marker), std::max(c.a.marker, c.aEnd.marker), std::min(c.b.marker, c.bEnd.marker), std::max(c.b.marker, c.bEnd.marker) }); }
	}
	const auto inRun = [&](const kworld::RoadChange& c)
	{
		for (const Run& r : runs)
		{
			const auto in = [](int v, int lo, int hi) { return v >= lo && v <= hi; };
			if (c.a.road == r.a && c.b.road == r.b && in(c.a.marker, r.a0, r.a1) && in(c.b.marker, r.b0, r.b1)) { return true; }
			if (c.a.road == r.b && c.b.road == r.a && in(c.a.marker, r.b0, r.b1) && in(c.b.marker, r.a0, r.a1)) { return true; }
		}
		return false;
	};
	size_t folded = 0;
	for (const kworld::RoadChange& c : res.changes)
	{
		if (c.kind == K::Repeat && inRun(c)) { folded++; continue; }
		Change ch;
		ch.kind = c.kind == K::Repeat ? "repeat-merged" : c.kind == K::Overlap ? "overlap-merged" : c.kind == K::TTouch ? "T-split" : c.kind == K::Crossing ? "crossing" : "near-miss";
		ch.x = c.x; ch.z = c.z; ch.x2 = c.kind == K::Overlap ? c.x2 : c.x; ch.z2 = c.kind == K::Overlap ? c.z2 : c.z;
		ch.dist = c.kind == K::Overlap ? c.nodes : c.distance;
		ch.text = c.a.road + (c.a.marker >= 0 ? " #" + std::to_string(c.a.marker) : "") + " + " + c.b.road + (c.b.marker >= 0 ? " #" + std::to_string(c.b.marker) : "");
		if (!c.note.empty()) { ch.text += " (" + c.note + ")"; }
		anchorChange(ch);
		g.changes.push_back(std::move(ch));
	}
	std::map<std::string, int> n;
	for (const Change& c : g.changes) { n[c.kind]++; }
	std::string t;
	for (const auto& [k, v] : n) { t += (t.empty() ? "" : ", ") + std::to_string(v) + " " + k; }
	printf("roads normalization: %s (%zu repeats inside overlap runs are listed under their run)\n", t.c_str(), folded);
}

// ---- step 2 (kenshi-wsm5): the table, the live network, the edits ----
const cfg::Text kSave{ cfg::Group{ "Road editor" }, "debug.road_fixups", "", "Debug (kenshi-wsm5, --road-fixups PATH): the road fixup table the editor loads at the start and debug.road_save writes (the hand file of docs/formats/ROAD_FIXUPS.md); empty = kworld::defaultRoadFixupsPath() (data/fixups/roads.tsv in the source tree, or $KSIM_ROAD_FIXUPS)" };
const cfg::Text kAuditPath{ cfg::Group{ "Road editor" }, "debug.road_suspects", "", "Debug (kenshi-wsm5): the oracle's audit table (desktop-findings/roads_export/audit/road_suspects.tsv: road_sid, marker_index, kind, size_u, mod_suffix, proposed_fix); every row is listed with the computed suspects, matched to its marker by string id and index" };

std::string savePath() { return kSave.get().empty() ? kworld::defaultRoadFixupsPath() : kSave.get(); }

void loadAudit()
{
	g.audit.clear();
	const std::string path = kAuditPath.get();
	if (path.empty()) { return; }
	std::ifstream in(path);
	if (!in) { fprintf(stderr, "roads: cannot read the audit table %s (debug.road_suspects)\n", path.c_str()); return; }
	std::string line;
	bool header = true;
	while (std::getline(in, line))
	{
		std::vector<std::string> c;
		size_t a = 0;
		for (;;)
		{
			const size_t b = line.find('\t', a);
			c.push_back(line.substr(a, b == std::string::npos ? std::string::npos : b - a));
			if (b == std::string::npos) { break; }
			a = b + 1;
		}
		if (header) { header = false; continue; }	// road_sid marker_index kind size_u mod_suffix proposed_fix
		if (c.size() < 6) { continue; }
		Audit r;
		r.sid = c[0]; r.index = atoi(c[1].c_str()); r.kind = c[2]; r.size = atof(c[3].c_str()); r.fix = c[5];
		g.audit.push_back(std::move(r));
	}
}

// The live network: the generated-only network with the table's hand rows applied by kworld (the sim's own apply), and what each row came to.
kworld::RoadNetwork liveNetwork()
{
	std::vector<kworld::RoadNetwork::Road> roads = g.base.roads();
	g.results = kworld::applyRoadFixupTables(roads, nullptr, &g.table).hand;
	return kworld::RoadNetwork::fromRoads(std::move(roads));
}

void updateHandSids()
{
	g.handSids.clear();
	for (size_t i = 0; i < g.table.rows.size() && i < g.results.size(); i++) { if (g.results[i].applied && g.table.rows[i].op != kworld::FixupOp::Mark) { g.handSids.insert(g.table.rows[i].road); } }
}

size_t appliedRows() { size_t n = 0; for (const auto& r : g.results) { n += r.applied; } return n; }
size_t widthCount() { size_t n = 0; for (const auto& r : g.nets[0].net.roads()) { n += r.width > 0; } return n; }

// The marks of net 0 are the table's mark rows (a marker's own, or the road's); a mark row that was skipped shows nothing.
int markStatus(const std::string& s) { return s == "ok" ? ui::kRoadOk : s == "unsure" ? ui::kRoadUnsure : ui::kRoadBad; }
std::string markName(int m) { return m == ui::kRoadOk ? "ok" : m == ui::kRoadUnsure ? "unsure" : "bad"; }

// Where each marker of a live road came from: Ref.base = the marker's index in the base list it was made from (an inserted marker: the one it follows), Ref.row = the insert row
// that made it (-1: a base marker). Hand rows never cut a road, so a live road is its base road one to one.
struct Ref
{
	int base = -1, row = -1;
};
std::vector<Ref> refsOf(int road)
{
	std::vector<Ref> out;
	const auto& live = g.nets[0].net.roads()[road];
	const auto bi = g.baseIdx.find(live.sid);
	if (bi == g.baseIdx.end()) { return out; }
	const int nb = (int)g.base.roads()[bi->second].markers.size();
	std::vector<char> del(nb, 0);
	std::vector<std::vector<int>> ins(nb);
	for (size_t i = 0; i < g.table.rows.size(); i++)
	{
		const kworld::RoadFixup& r = g.table.rows[i];
		if (r.road != live.sid || r.index < 0 || r.index >= nb || i >= g.results.size() || !g.results[i].applied) { continue; }
		if (r.op == kworld::FixupOp::Delete) { del[r.index] = 1; }
		else if (r.op == kworld::FixupOp::Insert) { ins[r.index].push_back((int)i); }
	}
	for (int b = 0; b < nb; b++)
	{
		if (!del[b]) { out.push_back({ b, -1 }); }
		for (int row : ins[b]) { out.push_back({ b, row }); }
	}
	if (out.size() != live.markers.size()) { out.clear(); }	// a network the rows did not make: no mapping
	return out;
}

void deriveMarks()
{
	Net& n = g.nets[0];
	n.marks.clear();
	g.roadMarks.clear();
	for (size_t i = 0; i < g.table.rows.size(); i++)
	{
		const kworld::RoadFixup& r = g.table.rows[i];
		if (r.op != kworld::FixupOp::Mark || i >= g.results.size() || !g.results[i].applied) { continue; }
		const auto it = n.bySid.find(r.road);
		if (it == n.bySid.end()) { continue; }
		if (r.index < 0) { g.roadMarks[it->second] = markStatus(r.status); continue; }
		const std::vector<Ref> refs = refsOf(it->second);
		for (size_t k = 0; k < refs.size(); k++) { if (refs[k].base == r.index && refs[k].row < 0) { n.marks[{ it->second, (int)k }] = markStatus(r.status); } }
	}
}

// After an edit: the live network again from the table, analysed (grids, suspects), the ribbons dropped for the next frame, the normalization rows re-anchored.
void rebuildLive()
{
	g.nets[0] = Net{};
	g.nets[0].net = liveNetwork();
	g.rev++;
	updateHandSids();
	analyse(0);
	deriveMarks();
	for (Change& c : g.changes) { anchorChange(c); }
	g.selChange = -1;
	g.psDirty = true;
}

void load(const std::string& dataDir)
{
	if (g.tried) { return; }
	g.tried = true;
	g.dataDir = dataDir;
	const std::string normPath = kworld::defaultRoadNormalizedPath();
	try
	{
		g.nets[1].net = kworld::RoadNetwork::load(dataDir);	// the game's data, as loaded before any fixup
		// the sim's code path: the same loader applies the generated table (a stamp mismatch skips the generated file with one warning); the hand rows are applied over it
		// by rebuildLive below, through the same kworld::applyRoadFixupTables the loader calls
		g.base = kworld::RoadNetwork::load(dataDir, std::string_view{}, normPath);
	}
	catch (const std::exception& e) { g.error = e.what(); fprintf(stderr, "roads: cannot load the road network from %s: %s\n", dataDir.c_str(), e.what()); return; }
	g.ok = true;
	for (size_t i = 0; i < g.base.roads().size(); i++) { if (!g.base.roads()[i].sid.empty()) { g.baseIdx[g.base.roads()[i].sid] = (int)i; } }
	g.handPath = savePath();
	g.table = kworld::RoadFixupTable{};
	if (!g.handPath.empty())
	{
		std::ifstream in(g.handPath);
		if (in)
		{
			std::stringstream ss;
			ss << in.rdbuf();
			try { g.table = kworld::parseRoadFixups(ss.str()); for (const std::string& e : g.table.errors) { fprintf(stderr, "%s\n", e.c_str()); } }
			catch (const std::exception& e) { fprintf(stderr, "roads: the fixup table %s is unusable (%s): editing starts from an empty table\n", g.handPath.c_str(), e.what()); }
		}
	}
	g.table.version = std::max(1, g.table.version);
	g.table.dataStamp.clear(); g.table.tool.clear(); g.table.layers.clear(); g.table.comments.clear();
	loadAudit();
	g.nets[0].net = liveNetwork();
	updateHandSids();
	size_t tagged = 0;
	for (const auto& r : g.base.roads()) { for (std::uint32_t o : r.origin) { tagged += o != 0; } }
	g.normalized = tagged > 0;
	if (!g.normalized) { fprintf(stderr, "roads: the normalized network is the raw data (no generated fixups applied: %s)\n", normPath.empty() ? "no roads_normalized.tsv found" : normPath.c_str()); }
	if (!normPath.empty())
	{
		try
		{
			std::ifstream in(normPath);
			std::stringstream ss;
			ss << in.rdbuf();
			for (const kworld::RoadFixup& row : kworld::parseRoadFixups(ss.str()).rows) { g.opCount[kworld::fixupOpName(row.op)].first++; }
		}
		catch (const std::exception&) {}
	}
	analyse(0);
	analyse(1);
	deriveMarks();
	if (g.normalized) { buildChanges(); }
	printf("roads: %zu roads, %zu markers, %zu suspects\n", g.nets[0].net.roads().size(), g.nets[0].markers, g.nets[0].suspects.size());
	printf("roads suspects raw: %zu (%s)\n", g.nets[1].suspects.size(), kindsText(g.nets[1].suspects).c_str());
	printf("roads suspects normalized: %zu (%s)\n", g.nets[0].suspects.size(), kindsText(g.nets[0].suspects).c_str());
	std::string ops;
	for (const auto& [k, v] : g.opCount) { ops += (ops.empty() ? "" : ", ") + std::to_string(v.first) + " " + k; }
	printf("roads generated rows: %s; markers made or moved: %zu\n", ops.empty() ? "none" : ops.c_str(), tagged);
	printf("roads hand table %s: %zu rows (%zu applied, %zu skipped)%s; road widths: %zu of %zu roads have one; audit rows %zu\n", g.handPath.empty() ? "(no path)" : g.handPath.c_str(), g.table.rows.size(), appliedRows(), g.table.rows.size() - appliedRows(),
		g.table.errors.empty() ? "" : " (some rows did not parse)", widthCount(), g.nets[0].net.roads().size(), g.audit.size());
}

bool project(const float mvp[16], const double cam[3], float w, float h, double x, double y, double z, float& sx, float& sy)
{
	const float v[3] = { (float)(x - cam[0]), (float)(y - cam[1]), (float)(z - cam[2]) };
	float c[4];
	for (int i = 0; i < 4; i++) { c[i] = mvp[i] * v[0] + mvp[4 + i] * v[1] + mvp[8 + i] * v[2] + mvp[12 + i]; }
	if (c[3] < 1.0f) { return false; }
	sx = (c[0] / c[3] * 0.5f + 0.5f) * w;
	sy = (0.5f - c[1] / c[3] * 0.5f) * h;
	return true;
}

float smooth(double a, double b, double x) { const double t = std::clamp((x - a) / (b - a), 0.0, 1.0); return (float)(t * t * (3 - 2 * t)); }

// Pixels per world unit at a point (the projection's focal scale over the clip depth).
float pxPerUnit(const float mvp[16], const double cam[3], float h, double x, double y, double z)
{
	const float f = std::sqrt(mvp[1] * mvp[1] + mvp[5] * mvp[5] + mvp[9] * mvp[9]);
	const float v[3] = { (float)(x - cam[0]), (float)(y - cam[1]), (float)(z - cam[2]) };
	const float w = mvp[3] * v[0] + mvp[7] * v[1] + mvp[11] * v[2] + mvp[15];
	return w < 1.0f ? 0.0f : 0.5f * h * f / w;
}

// Direction colour: the compass heading (0 north = -z, 90 east = +x) as a hue on the full wheel at full saturation.
void headingRgb(double dx, double dz, float& r, float& gg, float& b)
{
	const double deg = std::fmod(std::atan2(dx, -dz) * 57.29577951308232 + 360.0, 360.0), h6 = deg / 60.0;
	const int i = (int)h6 % 6;
	const float f = (float)(h6 - std::floor(h6)), q = 1.0f - f;
	const float v[6][3] = { { 1, f, 0 }, { q, 1, 0 }, { 0, 1, f }, { 0, q, 1 }, { f, 0, 1 }, { 1, 0, q } };
	r = v[i][0]; gg = v[i][1]; b = v[i][2];
}

int colorMode()
{
	const std::string s = kColor.get();
	return s == "gradient" ? 1 : s == "distance" ? 2 : 0;
}

// The whole network as strips, once (kenshi-qjzb): the terrain does not change, so nothing here runs per frame. Each segment is cut every kStep u and sits on the terrain (the
// lift, the width floor, the fade and the dark are the shader's). A segment is a HALF-width strip from its centre line out to its right-hand side (kenshi-5t9w, right-hand
// traffic seen from above): two opposite roads on one stretch fill both halves, an overshoot-and-back shows on one side then the other, and a same-direction duplicate of an
// earlier segment is hatched. Colour by mode: direction = the segment's heading on the colour wheel; gradient = start junction green to end violet; distance = one neutral
// colour (the shader darkens it with distance). A suspect keeps its colour and gets a red outline along its strip's two long edges.
std::shared_ptr<const roadribbons::Mesh> buildMesh(const kworld::Heightmap& hm, int mode)
{
	auto mesh = std::make_shared<roadribbons::Mesh>();
	const auto& roads = N().net.roads();
	std::vector<std::pair<int, int>> susp;
	for (const Suspect& s : N().suspects) { susp.push_back({ s.road, s.k - 1 }); susp.push_back({ s.road, s.k }); }
	std::sort(susp.begin(), susp.end());
	const float ol = 7.0f;	// the suspect outline's width

	// same-direction duplicates: a segment is one when an earlier segment runs the same way (within ~37 degrees), its centre line within 0.3 road widths of this midpoint,
	// and the midpoint falls inside its extent
	struct Seg { double ax, az, tx, tz, len; };
	std::vector<Seg> segs;
	std::unordered_map<int64_t, std::vector<int>> cells;
	const auto cellOf = [](double x, double z) { return ((int64_t)(int32_t)std::floor(x / 128.0) << 32) ^ (int64_t)(uint32_t)(int32_t)std::floor(z / 128.0); };
	std::vector<std::vector<char>> dup(roads.size());
	for (size_t i = 0; i < roads.size(); i++)
	{
		const auto& m = roads[i].markers;
		dup[i].assign(m.size(), 0);
		for (size_t k = 0; k + 1 < m.size(); k++)
		{
			const double len = hd(m[k], m[k + 1]);
			if (len <= 0) { continue; }
			const Seg s{ m[k].x, m[k].z, (m[k + 1].x - m[k].x) / len, (m[k + 1].z - m[k].z) / len, len };
			const double mx = (m[k].x + m[k + 1].x) * 0.5, mz = (m[k].z + m[k + 1].z) * 0.5;
			bool d = false;
			for (int cx = -1; cx <= 1 && !d; cx++)
			{
				for (int cz = -1; cz <= 1 && !d; cz++)
				{
					const auto it = cells.find(cellOf(mx + cx * 128.0, mz + cz * 128.0));
					if (it == cells.end()) { continue; }
					for (int e : it->second)
					{
						const Seg& o = segs[e];
						if (o.tx * s.tx + o.tz * s.tz < 0.8) { continue; }
						const double rx = mx - o.ax, rz = mz - o.az, al = rx * o.tx + rz * o.tz, lat = -rx * o.tz + rz * o.tx;
						if (al > -10.0 && al < o.len + 10.0 && std::fabs(lat) < kRoadWidth * 0.3) { d = true; break; }
					}
				}
			}
			dup[i][k] = d;
			const int e = (int)segs.size();
			segs.push_back(s);
			for (double t = 0; t < len; t += 64.0) { cells[cellOf(s.ax + s.tx * t, s.az + s.tz * t)].push_back(e); }
			cells[cellOf(m[k + 1].x, m[k + 1].z)].push_back(e);
		}
	}

	struct Strip { float a, b, r, g, bl, hatch; };
	for (size_t i = 0; i < roads.size(); i++)
	{
		const auto& m = roads[i].markers;
		const float hw = (float)((roads[i].width > 0 ? roads[i].width : kRoadWidth) * 0.5);	// the strip: half of the road's own width, centre line to the right (the edge line of the band)
		const double total = std::max((double)N().cum[i].back(), 1.0);
		for (size_t k = 0; k + 1 < m.size(); k++)
		{
			const double len = hd(m[k], m[k + 1]);
			if (len <= 0) { continue; }
			const double tx = (m[k + 1].x - m[k].x) / len, tz = (m[k + 1].z - m[k].z) / len;
			const float nx = (float)-tz, nz = (float)tx;	// the right-hand side seen from above, north = -z
			const bool isSusp = std::binary_search(susp.begin(), susp.end(), std::make_pair((int)i, (int)k));
			float dr, dgr, dbl;
			headingRgb(tx, tz, dr, dgr, dbl);
			const int n = std::max(1, (int)std::ceil(len / kStep));
			for (int si = 0; si < (isSusp ? 3 : 1); si++)	// the body, then the suspect's two outline strips
			{
				for (int j = 0; j <= n; j++)
				{
					const double u = (double)j / n, x = m[k].x + (m[k + 1].x - m[k].x) * u, z = m[k].z + (m[k + 1].z - m[k].z) * u;
					const double along = N().cum[i][k] + len * u, al = along / total;
					Strip st;
					if (si == 0)
					{
						st = { 0.0f, hw, 0, 0, 0, dup[i][k] ? 1.0f : 0.0f };
						if (mode == 0) { st.r = dr; st.g = dgr; st.bl = dbl; }
						else if (mode == 1) { st.r = 0.15f + 0.4f * (float)al; st.g = 0.95f - 0.6f * (float)al; st.bl = 0.5f + 0.5f * (float)al; }
						else { st.r = 0.3f; st.g = 0.85f; st.bl = 0.9f; }
					}
					else { st = si == 1 ? Strip{ 0.0f, ol, 1.0f, 0.1f, 0.1f, 0.0f } : Strip{ hw - ol, hw, 1.0f, 0.1f, 0.1f, 0.0f }; }
					const uint32_t first = (uint32_t)(mesh->verts.size() / 12);
					for (int e = 0; e < 2; e++)	// inner edge, outer edge
					{
						const float off = e == 0 ? st.a : st.b;
						const double ex = x + nx * off, ez = z + nz * off;
						const float v[12] = { (float)ex, (float)hm.height(ex, ez), (float)ez, nx, nz, hw, st.r, st.g, st.bl, (float)along, off, st.hatch };
						mesh->verts.insert(mesh->verts.end(), v, v + 12);
					}
					if (j > 0)
					{
						const uint32_t a = first - 2;
						for (uint32_t q : { a, a + 1, a + 3, a, a + 3, a + 2 }) { mesh->idx.push_back(q); }
					}
				}
			}
		}
	}
	printf("roads: ribbon mesh %zu vertices, %zu triangles\n", mesh->verts.size() / 12, mesh->idx.size() / 3);
	return mesh;
}

// printf into a std::string of any length (paths and ids are not bounded)
std::string sfmt(const char* f, ...)
{
	va_list a, a2;
	va_start(a, f);
	va_copy(a2, a);
	const int n = vsnprintf(nullptr, 0, f, a);
	va_end(a);
	std::string r(n > 0 ? (size_t)n : 0, '\0');
	if (n > 0) { vsnprintf(r.data(), (size_t)n + 1, f, a2); }
	va_end(a2);
	return r;
}

std::string changeLine(const Change& c)
{
	char b[200];
	snprintf(b, sizeof b, "%s at (%.1f, %.1f) %s %.1f anchor road #%d marker %d: ", c.kind, c.x, c.z, std::string(c.kind) == "overlap-merged" ? "nodes" : "dist", c.dist, c.road, c.k);
	return b + c.text;
}

std::string describeBase(int road, int k, const Suspect* s)
{
	const auto& r = N().net.roads()[road];
	const auto& m = r.markers[k];
	char b[480];
	int n = snprintf(b, sizeof b, "road %s marker %d/%zu (%.1f, %.1f, %.1f)", roadText(road).c_str(), k, r.markers.size(), m.x, m.y, m.z);
	if (!s) { for (const Suspect& q : N().suspects) { if (q.road == road && q.k == k) { s = &q; break; } } }
	if (s) { snprintf(b + n, sizeof b - n, " ratio %.2f turn %.0f extra %.0f", s->ratio, s->turn, s->extra); }
	else if (k > 0 && k + 1 < (int)r.markers.size())
	{
		const auto& a = r.markers[k - 1];
		const auto& c = r.markers[k + 1];
		const double l1 = hd(a, m), l2 = hd(m, c), ch = hd(a, c);
		snprintf(b + n, sizeof b - n, " ratio %.2f extra %.0f", (l1 + l2) / std::max(ch, 1.0), l1 + l2 - ch);
	}
	return b;
}
const Suspect* suspectAt(int road, int k)
{
	for (const Suspect& q : N().suspects) { if (q.road == road && q.k == k) { return &q; } }
	return nullptr;
}

const Audit* auditAt(int road, int k)
{
	const std::string& sid = N().net.roads()[road].sid;
	for (const Audit& a : g.audit) { if (a.index == k && a.sid == sid) { return &a; } }
	return nullptr;
}

// The audit rows whose road and marker exist in the shown network (matched by string id and marker index).
std::vector<AuditHit> auditHits()
{
	std::vector<AuditHit> out;
	for (size_t i = 0; i < g.audit.size(); i++)
	{
		const auto it = N().bySid.find(g.audit[i].sid);
		if (it != N().bySid.end() && g.audit[i].index >= 0 && g.audit[i].index < (int)N().net.roads()[it->second].markers.size()) { out.push_back({ (int)i, it->second, g.audit[i].index }); }
	}
	return out;
}

int markOf(int road, int k)
{
	const auto it = N().marks.find({ road, k });
	return it == N().marks.end() ? 0 : it->second;
}

std::string describe(int road, int k, const Suspect* s)
{
	if (!s) { s = suspectAt(road, k); }
	std::string r = describeBase(road, k, s);
	if (g.selChange >= 0 && g.selChange < (int)g.changes.size() && g.selRoad == road && g.selK == k)
	{
		const Change& c = g.changes[g.selChange];
		char b[160];
		snprintf(b, sizeof b, " change %s at (%.1f, %.1f) %s %.1f: ", c.kind, c.x, c.z, std::string(c.kind) == "overlap-merged" ? "nodes" : "dist", c.dist);
		r += b + c.text;
	}
	{
		const auto& orig = N().net.roads()[road].origin;
		if (k < (int)orig.size() && orig[k] != 0) { r += std::string(" origin ") + (orig[k] >> 24 == 1 ? "generated" : "hand") + " line " + std::to_string(orig[k] & 0xffffff); }
	}
	{
		const auto& rd = N().net.roads()[road];
		char w[64];
		if (rd.width > 0) { snprintf(w, sizeof w, " width %.0f", rd.width); } else { snprintf(w, sizeof w, " width n/a"); }
		r += w;
		if (rd.hidden) { r += " hidden"; }
		if (g.handSids.count(rd.sid)) { r += " patched"; }
		if (const Audit* a = auditAt(road, k)) { char b[120]; snprintf(b, sizeof b, " audit %s size %.0f u", a->kind.c_str(), a->size); r += b + std::string(" fix: ") + a->fix; }
	}
	if (s) { r += std::string(" kind ") + s->kind; }
	if (const int mk = markOf(road, k)) { r += std::string(" mark ") + ui::roadMarkName(mk); }
	const std::string th = throughText(road, k);
	if (!th.empty()) { r += " roads: " + th; }
	return r;
}

void select(int road, int k)
{
	g.selRoad = road;
	g.selK = k;
	g.sel = -1;
	g.selChange = -1;
	for (size_t i = 0; i < N().suspects.size(); i++) { if (N().suspects[i].road == road && N().suspects[i].k == k) { g.sel = (int)i; } }
}
}	// namespace

bool on() { return kRoads.get(); }
void toggle() { kRoads.set(!kRoads.get()); }
void setOn(bool v) { kRoads.set(v); }

roadribbons::Frame ribbons(const std::string& dataDir, const kworld::Heightmap& hm)
{
	roadribbons::Frame f;
	if (!on()) { return f; }
	load(dataDir);
	syncView();
	if (!g.ok) { return f; }
	const int mode = colorMode();
	if (!N().mesh || N().meshMode != mode) { N().mesh = buildMesh(hm, mode); N().meshMode = mode; }
	f.mesh = N().mesh;
	f.params.ribbon = kRibbon.get();
	return f;
}

bool step(int dir, const std::string& dataDir, const kworld::Heightmap& hm, Pose& out)
{
	load(dataDir);
	if (g.ok) { syncView(); }
	if (!g.ok || N().suspects.empty()) { return false; }
	const int n = (int)N().suspects.size();
	return selectSuspect(g.sel < 0 ? (dir > 0 ? 0 : n - 1) : ((g.sel + (dir > 0 ? 1 : -1)) % n + n) % n, dataDir, hm, out);
}

// The camera pose that frames a marker and its two neighbours from above at an angle, looking across their chord from the side opposite the marker.
static void frameMarker(int road, int k, const kworld::Heightmap& hm, Pose& out)
{
	const auto& m = N().net.roads()[road].markers;
	const int n = (int)m.size();
	const auto &a = m[std::max(k - 1, 0)], &b = m[k], &c = m[std::min(k + 1, n - 1)];
	const double cx = (a.x + b.x + c.x) / 3, cz = (a.z + b.z + c.z) / 3;
	double r = 0;
	for (const auto* p : { &a, &b, &c }) { r = std::max(r, std::hypot(p->x - cx, p->z - cz)); }
	double dx = c.x - a.x, dz = c.z - a.z;
	if (std::hypot(dx, dz) < 1.0) { dx = b.x - a.x; dz = b.z - a.z; }
	if (std::hypot(dx, dz) < 1.0) { dx = 1.0; dz = 0.0; }
	double nx = -dz, nz = dx;
	if (nx * (b.x - (a.x + c.x) * 0.5) + nz * (b.z - (a.z + c.z) * 0.5) < 0) { nx = -nx; nz = -nz; }
	const double nl = std::hypot(nx, nz);
	nx /= nl; nz /= nl;
	out.pitch = -40.0 * 3.14159265358979 / 180.0;
	out.yaw = std::atan2(nx, -nz);
	const double dist = std::max(150.0, r * 3.2);
	const double ty = std::max((a.y + b.y + c.y) / 3, hm.height(cx, cz));
	const double f[3] = { std::sin(out.yaw) * std::cos(out.pitch), std::sin(out.pitch), -std::cos(out.yaw) * std::cos(out.pitch) };
	out.eye[0] = cx - f[0] * dist;
	out.eye[1] = ty - f[1] * dist;
	out.eye[2] = cz - f[2] * dist;
}

bool selectSuspect(int index, const std::string& dataDir, const kworld::Heightmap& hm, Pose& out)
{
	load(dataDir);
	if (g.ok) { syncView(); }
	const int ns = (int)N().suspects.size(), nc = isRaw() ? 0 : (int)g.changes.size();
	if (g.ok && index >= ns && index < ns + nc)	// a normalization row: select its anchor marker, frame the spot from above
	{
		const Change& c = g.changes[index - ns];
		select(c.road, c.k);
		g.selChange = index - ns;
		const double cx = (c.x + c.x2) * 0.5, cz = (c.z + c.z2) * 0.5, r = std::hypot(c.x2 - c.x, c.z2 - c.z) * 0.5;
		out.pitch = -50.0 * 3.14159265358979 / 180.0;
		out.yaw = 0;
		const double dist = std::max(250.0, r * 3.0 + 200.0);
		const double f[3] = { 0.0, std::sin(out.pitch), -std::cos(out.pitch) };
		out.eye[0] = cx;
		out.eye[1] = hm.height(cx, cz) - f[1] * dist;
		out.eye[2] = cz - f[2] * dist;
		printf("%s\n", dump().c_str());
		return true;
	}
	if (g.ok && index >= ns + nc && index < ns + nc + (int)auditHits().size())	// an audit row: select its marker, frame it
	{
		const AuditHit h = auditHits()[index - ns - nc];
		select(h.road, h.k);
		frameMarker(h.road, h.k, hm, out);
		printf("%s\n", dump().c_str());
		return true;
	}
	if (!g.ok || index < 0 || index >= ns) { return false; }
	const Suspect& s = N().suspects[index];
	select(s.road, s.k);
	frameMarker(s.road, s.k, hm, out);
	printf("%s\n", dump().c_str());
	return true;
}


// Step 5 (kenshi-1toy; user 2026-11-22: "preview a far-order road route between two clicked points with the edited network"): with debug.road_route on, two clicks on the terrain
// set From and To (a third starts over). The route is kworld::RoadNetwork::route (the sim's call, the default factor) over the live network (the generated table + the hand rows) and over
// the base (the generated table alone, what the sim walks today), drawn live in bright green and the original ghosted in grey.
const cfg::Bool kRoute{ cfg::Group{ "Road editor" }, "debug.road_route", false, "Debug (kenshi-1toy): the road editor's route preview: with it on, a click on bare terrain sets the From point, the next the To point (a third starts over); the overlay draws kworld::RoadNetwork::route (the sim's own far-order call, default factor) over the edited network in green and over the original (generated table only) ghosted in grey, and the debug line shows both lengths or why there is no route" };
struct RouteSide
{
	std::vector<kworld::RoadNetwork::Marker> wp;
	double len = 0;	// the road part, entry point to exit point along the waypoints
	int reversals = 0;	// waypoint turns of more than 140 degrees
};
struct Route
{
	bool has[2] = {};
	double x[2] = {}, z[2] = {};
	int rev = -1;
	bool done = false;
	RouteSide live, orig;
} R;

RouteSide routeOn(const kworld::RoadNetwork& n)
{
	RouteSide s;
	s.wp = n.route(R.x[0], R.z[0], R.x[1], R.z[1]);
	for (size_t i = 0; i + 1 < s.wp.size(); i++) { s.len += hd(s.wp[i], s.wp[i + 1]); }
	for (size_t i = 1; i + 1 < s.wp.size(); i++)
	{
		const double ax = s.wp[i].x - s.wp[i - 1].x, az = s.wp[i].z - s.wp[i - 1].z, bx = s.wp[i + 1].x - s.wp[i].x, bz = s.wp[i + 1].z - s.wp[i].z;
		const double la = std::hypot(ax, az), lb = std::hypot(bx, bz);
		if (la > 1e-6 && lb > 1e-6 && (ax * bx + az * bz) / (la * lb) < std::cos(140.0 * 3.14159265358979 / 180.0)) { s.reversals++; }
	}
	return s;
}

void routeEnsure()
{
	if (!g.ok || !R.has[0] || !R.has[1]) { R.live = R.orig = RouteSide{}; R.done = false; return; }
	if (R.done && R.rev == g.rev) { return; }
	R.live = routeOn(g.nets[0].net);
	R.orig = routeOn(g.base);
	R.rev = g.rev;
	R.done = true;
}

std::string routeSideText(const RouteSide& s, double fx, double fz, double tx, double tz)
{
	if (s.wp.empty()) { return "none"; }
	char b[200];
	snprintf(b, sizeof b, "%.0f u (%zu waypoints, +%.0f u legs, %d reversals)", s.len, s.wp.size(), std::hypot(s.wp.front().x - fx, s.wp.front().z - fz) + std::hypot(s.wp.back().x - tx, s.wp.back().z - tz), s.reversals);
	return b;
}

// Why there is no route, from what the call's inputs say (the call itself answers only with an empty list).
std::string routeWhy(const kworld::RoadNetwork& n)
{
	const auto near = [&](double x, double z)
	{
		double best = 1e18;
		for (const auto& r : n.roads()) { for (const auto& m : r.markers) { best = std::min(best, std::hypot(m.x - x, m.z - z)); } }
		return best;
	};
	const double a = near(R.x[0], R.z[0]), b = near(R.x[1], R.z[1]);
	if (a > kworld::RoadNetwork::kScanRadius || b > kworld::RoadNetwork::kScanRadius) { return "no road near an end"; }
	if (std::hypot(R.x[1] - R.x[0], R.z[1] - R.z[0]) < kworld::RoadNetwork::kLongMove) { return "under the long-move distance (1000 u): the sim walks it"; }
	return "the roads do not connect the ends, or the use test failed";
}

std::string routeLine()
{
	if (!R.has[0]) { return "route: click the From point"; }
	if (!R.has[1]) { return "route: From (" + std::to_string((int)R.x[0]) + ", " + std::to_string((int)R.z[0]) + "), click the To point"; }
	routeEnsure();
	std::string t = "route edited " + (R.live.wp.empty() ? "none (" + routeWhy(g.nets[0].net) + ")" : routeSideText(R.live, R.x[0], R.z[0], R.x[1], R.z[1]));
	t += " | original " + (R.orig.wp.empty() ? "none (" + routeWhy(g.base) + ")" : routeSideText(R.orig, R.x[0], R.z[0], R.x[1], R.z[1]));
	return t;
}

// The ground point under a screen point: the camera ray (the inverse of the packet's mvp) marched down to the terrain and bisected.
bool pickGround(double mx, double my, double& x, double& z)
{
	if (!g.hm || g.w <= 0 || g.h <= 0) { return false; }
	double a[4][8] = {};
	for (int r = 0; r < 4; r++) { for (int c = 0; c < 4; c++) { a[r][c] = g.mvp[c * 4 + r]; } a[r][4 + r] = 1; }
	for (int c = 0; c < 4; c++)	// Gauss-Jordan
	{
		int p = c;
		for (int r = c + 1; r < 4; r++) { if (std::fabs(a[r][c]) > std::fabs(a[p][c])) { p = r; } }
		if (std::fabs(a[p][c]) < 1e-12) { return false; }
		for (int k = 0; k < 8; k++) { std::swap(a[c][k], a[p][k]); }
		const double d = a[c][c];
		for (int k = 0; k < 8; k++) { a[c][k] /= d; }
		for (int r = 0; r < 4; r++) { if (r != c) { const double f = a[r][c]; for (int k = 0; k < 8; k++) { a[r][k] -= f * a[c][k]; } } }
	}
	const double nx = mx / g.w * 2 - 1, ny = 1 - my / g.h * 2, in[4] = { nx, ny, 0.5, 1.0 };
	double o[4] = {};
	for (int r = 0; r < 4; r++) { for (int c = 0; c < 4; c++) { o[r] += a[r][4 + c] * in[c]; } }
	if (std::fabs(o[3]) < 1e-12) { return false; }
	double d[3] = { o[0] / o[3], o[1] / o[3], o[2] / o[3] };	// camera-relative; the ray starts at the camera (the origin)
	const double dl = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	if (dl < 1e-9) { return false; }
	for (double& v : d) { v /= dl; }
	const auto above = [&](double t) { return g.cam[1] + d[1] * t - g.hm->height(g.cam[0] + d[0] * t, g.cam[2] + d[2] * t) > 0; };
	double t = 1, step = 20, prev = 0;
	if (!above(0.0)) { return false; }
	for (; t < 400000; t += step, step *= 1.02) { if (!above(t)) { break; } prev = t; }
	if (t >= 400000) { return false; }
	double lo = prev, hi = t;
	for (int i = 0; i < 40; i++) { const double m = (lo + hi) * 0.5; if (above(m)) { lo = m; } else { hi = m; } }
	x = g.cam[0] + d[0] * lo;
	z = g.cam[2] + d[2] * lo;
	return true;
}

void draw(const std::string& dataDir, const kworld::Heightmap& hm, const float mvp[16], const double cam[3], float width, float height, double mouseX, double mouseY)
{
	if (!on()) { g.hoverRoad = g.hoverK = -1; return; }
	load(dataDir);
	if (g.ok) { syncView(); }
	if (!g.ok) { return; }
	std::copy(mvp, mvp + 16, g.mvp);
	std::copy(cam, cam + 3, g.cam);
	g.w = width;
	g.h = height;
	g.hm = &hm;
	ovl::disable_texture();
	const int base = ovl::num_vertices();
	const auto room = [&](int need) { return ovl::num_vertices() - base + need <= kBudget; };
	const auto& roads = N().net.roads();
	float sx, sy, ex, ey;
	ovl::begin_lines();

	if (isGhost())	// the raw data, thin and dim, under the normalized network
	{
		ovl::c4f(0.6f, 0.7f, 1.0f, 0.4f);
		for (const auto& r : g.nets[1].net.roads())
		{
			for (size_t k = 0; k + 1 < r.markers.size(); k++)
			{
				const auto &a = r.markers[k], &b = r.markers[k + 1];
				if (std::hypot((a.x + b.x) * 0.5 - cam[0], (a.z + b.z) * 0.5 - cam[2]) > kHandleRange * 1.5 || !room(4)) { continue; }
				float ax, ay, bx, by;
				if (project(mvp, cam, width, height, a.x, hm.height(a.x, a.z) + kLift * 3, a.z, ax, ay) && project(mvp, cam, width, height, b.x, hm.height(b.x, b.z) + kLift * 3, b.z, bx, by)) { ovl::v2f(ax, ay); ovl::v2f(bx, by); }
			}
		}
	}
	{
		// step 2 (kenshi-wsm5): a patched road keeps its pre-edit geometry as a grey ghost (the generated-only network, which the table's rows start from) under the live one in
		// green; a hidden road is dashed violet; the selected and every patched road show their width as two edge lines
		const auto gseg = [&](double ax, double az, double bx, double bz, float yl)
		{
			float x1, y1, x2, y2;
			if (project(mvp, cam, width, height, ax, hm.height(ax, az) + yl, az, x1, y1) && project(mvp, cam, width, height, bx, hm.height(bx, bz) + yl, bz, x2, y2)) { ovl::v2f(x1, y1); ovl::v2f(x2, y2); }
		};
		for (size_t i = 0; i < roads.size(); i++)
		{
			const auto& r = roads[i];
			const bool sel = (int)i == g.selRoad;
			const bool hand = g.handSids.count(r.sid) > 0;
			if (!(r.hidden || hand || sel)) { continue; }
			const auto& m = r.markers;
			const auto bi = g.baseIdx.find(r.sid);
			if (hand && bi != g.baseIdx.end())
			{
				ovl::c4f(0.8f, 0.8f, 0.85f, 0.55f);
				const auto& bm = g.base.roads()[bi->second].markers;
				for (size_t k = 0; k + 1 < bm.size(); k++)
				{
					if (std::hypot(bm[k].x - cam[0], bm[k].z - cam[2]) > kHandleRange * 1.5 || !room(4)) { continue; }
					gseg(bm[k].x, bm[k].z, bm[k + 1].x, bm[k + 1].z, kLift * 4);
				}
			}
			for (size_t k = 0; k + 1 < m.size(); k++)
			{
				if (std::hypot(m[k].x - cam[0], m[k].z - cam[2]) > kHandleRange * 1.5 || !room(40)) { continue; }
				const double dx = m[k + 1].x - m[k].x, dz = m[k + 1].z - m[k].z, len = std::hypot(dx, dz);
				if (len <= 0) { continue; }
				if (hand) { ovl::c4f(0.4f, 1.0f, 0.4f, 0.95f); gseg(m[k].x, m[k].z, m[k + 1].x, m[k + 1].z, kLift * 3); }
				if (r.hidden)
				{
					ovl::c4f(0.8f, 0.4f, 1.0f, 0.95f);
					for (double t = 0; t < len; t += 80.0)
					{
						const double t1 = std::min(t + 40.0, len);
						gseg(m[k].x + dx * t / len, m[k].z + dz * t / len, m[k].x + dx * t1 / len, m[k].z + dz * t1 / len, kLift * 3);
					}
				}
				if (hand || sel)
				{
					const double hw = (r.width > 0 ? r.width : kRoadWidth) * 0.5, nx = -dz / len * hw, nz = dx / len * hw;
					ovl::c4f(1.0f, 1.0f, 1.0f, 0.4f);
					gseg(m[k].x + nx, m[k].z + nz, m[k + 1].x + nx, m[k + 1].z + nz, kLift * 3);
					gseg(m[k].x - nx, m[k].z - nz, m[k + 1].x - nx, m[k + 1].z - nz, kLift * 3);
				}
			}
		}
	}
	// the handles, junction ends and suspects near the camera; the nearest handle to the pointer is the hover
	auto at = [&](const kworld::RoadNetwork::Marker& m, float& x, float& y) { return project(mvp, cam, width, height, m.x, hm.height(m.x, m.z) + kLift * 2, m.z, x, y); };
	auto cross = [&](float x, float y, float h) { ovl::v2f(x - h, y); ovl::v2f(x + h, y); ovl::v2f(x, y - h); ovl::v2f(x, y + h); };
	auto box = [&](float x, float y, float h) { ovl::v2f(x - h, y - h); ovl::v2f(x + h, y - h); ovl::v2f(x + h, y - h); ovl::v2f(x + h, y + h); ovl::v2f(x + h, y + h); ovl::v2f(x - h, y + h); ovl::v2f(x - h, y + h); ovl::v2f(x - h, y - h); };
	double best = 12.0 * 12.0;
	int hr = -1, hk = -1;
	for (size_t i = 0; i < roads.size(); i++)
	{
		const auto& m = roads[i].markers;
		for (size_t k = 0; k < m.size(); k++)
		{
			const double dd = std::hypot(m[k].x - cam[0], m[k].z - cam[2]);
			if (dd > kHandleRange || !room(16)) { continue; }
			if (!at(m[k], sx, sy)) { continue; }
			const double gy = hm.height(m[k].x, m[k].z);
			const float ppu = pxPerUnit(mvp, cam, height, m[k].x, gy, m[k].z);
			const float fade = 1.0f - smooth(kHandleRange * 0.7, kHandleRange, dd);
			if (std::fabs(m[k].y - gy) > 3.0)	// the data height: a thin stem from the ground up (or down) to the marker's own y, a cap on it
			{
				float tx, ty;
				if (project(mvp, cam, width, height, m[k].x, m[k].y, m[k].z, tx, ty))
				{
					ovl::c4f(1.0f, 0.9f, 0.3f, 0.8f * fade);
					ovl::v2f(sx, sy); ovl::v2f(tx, ty);
					ovl::v2f(tx - 3, ty); ovl::v2f(tx + 3, ty);
				}
			}
			const bool end = k == 0 || k + 1 == m.size();
			if (end)
			{
				const float h = std::clamp(35.0f * ppu, 6.0f, 16.0f);
				ovl::c4f(1.0f, 0.6f, 0.1f, fade);
				ovl::v2f(sx - h, sy); ovl::v2f(sx, sy - h); ovl::v2f(sx, sy - h); ovl::v2f(sx + h, sy); ovl::v2f(sx + h, sy); ovl::v2f(sx, sy + h); ovl::v2f(sx, sy + h); ovl::v2f(sx - h, sy);
			}
			else if (k < roads[i].origin.size() && roads[i].origin[k] >> 24 == 2) { ovl::c4f(1.0f, 0.5f, 0.85f, fade); cross(sx, sy, std::clamp(18.0f * ppu, 4.5f, 9.0f)); box(sx, sy, 5.0f); }	// made or moved by a hand row (the editor's)
			else if (k < roads[i].origin.size() && roads[i].origin[k] != 0) { ovl::c4f(0.2f, 1.0f, 0.8f, 0.95f * fade); cross(sx, sy, std::clamp(15.0f * ppu, 3.5f, 8.0f)); }	// made or moved by a generated row (read-only layer)
			else { ovl::c4f(0.9f, 1.0f, 1.0f, 0.9f * fade); cross(sx, sy, std::clamp(15.0f * ppu, 2.5f, 7.0f)); }
			const double d2 = (sx - mouseX) * (sx - mouseX) + (sy - mouseY) * (sy - mouseY);
			if (d2 < best) { best = d2; hr = (int)i; hk = (int)k; }
		}
	}
	if (!isRaw())	// what normalization merged (cyan circle), shared (green boxes and a line along the run) and split (orange triangle); crossings (magenta X) were never joined
	{
		const auto circle = [&](float x, float y, float h) { for (int a = 0; a < 12; a++) { const float t0 = a * 0.5235988f, t1 = (a + 1) * 0.5235988f; ovl::v2f(x + std::cos(t0) * h, y + std::sin(t0) * h); ovl::v2f(x + std::cos(t1) * h, y + std::sin(t1) * h); } };
		for (const Change& c : g.changes)
		{
			const std::string kd = c.kind;
			if (kd == "near-miss" || std::hypot(c.x - cam[0], c.z - cam[2]) > 6000.0 || !room(40)) { continue; }
			float x1, y1, x2, y2;
			const double y = hm.height(c.x, c.z) + kLift * 3;
			if (!project(mvp, cam, width, height, c.x, y, c.z, x1, y1)) { continue; }
			if (kd == "repeat-merged") { ovl::c4f(0.2f, 0.9f, 1.0f, 1.0f); circle(x1, y1, 11.0f); }
			else if (kd == "T-split") { ovl::c4f(1.0f, 0.55f, 0.1f, 1.0f); ovl::v2f(x1, y1 - 13); ovl::v2f(x1 + 12, y1 + 9); ovl::v2f(x1 + 12, y1 + 9); ovl::v2f(x1 - 12, y1 + 9); ovl::v2f(x1 - 12, y1 + 9); ovl::v2f(x1, y1 - 13); }
			else if (kd == "overlap-merged")
			{
				ovl::c4f(0.3f, 1.0f, 0.3f, 1.0f);
				box(x1, y1, 11.0f);
				if (project(mvp, cam, width, height, c.x2, hm.height(c.x2, c.z2) + kLift * 3, c.z2, x2, y2)) { box(x2, y2, 11.0f); ovl::v2f(x1, y1); ovl::v2f(x2, y2); }
			}
			else { ovl::c4f(1.0f, 0.2f, 0.9f, 1.0f); ovl::v2f(x1 - 10, y1 - 10); ovl::v2f(x1 + 10, y1 + 10); ovl::v2f(x1 - 10, y1 + 10); ovl::v2f(x1 + 10, y1 - 10); }
		}
	}
	for (const Suspect& s : N().suspects)	// suspects in red at any range (they are few)
	{
		if (!room(8) || !at(roads[s.road].markers[s.k], sx, sy)) { continue; }
		ovl::c4f(1.0f, 0.15f, 0.1f, 1.0f);
		cross(sx, sy, 7.0f);
		const double d2 = (sx - mouseX) * (sx - mouseX) + (sy - mouseY) * (sy - mouseY);
		if (d2 < best) { best = d2; hr = s.road; hk = s.k; }
	}
	g.hoverRoad = hr;
	g.hoverK = hk;
	for (const auto& [key, mk] : N().marks)	// a marked handle shows its mark colour (ok green, unsure amber, bad magenta), at any range
	{
		if (!room(8) || !at(roads[key.first].markers[key.second], sx, sy)) { continue; }
		if (mk == ui::kRoadOk) { ovl::c4f(0.2f, 1.0f, 0.3f, 1.0f); } else if (mk == ui::kRoadUnsure) { ovl::c4f(1.0f, 0.7f, 0.1f, 1.0f); } else { ovl::c4f(1.0f, 0.2f, 0.9f, 1.0f); }
		box(sx, sy, 11.0f);
		box(sx, sy, 10.0f);
	}
	if (g.selRoad >= 0)	// the selection, any marker: a double yellow box with a diamond, and a small box on each neighbour
	{
		const int n = (int)roads[g.selRoad].markers.size();
		for (int d = -1; d <= 1; d++)
		{
			const int k = g.selK + d;
			if (k < 0 || k >= n || !room(24) || !at(roads[g.selRoad].markers[k], sx, sy)) { continue; }
			ovl::c4f(1.0f, 0.95f, 0.2f, 1.0f);
			if (d != 0) { box(sx, sy, 6.0f); continue; }
			box(sx, sy, 9.0f);
			box(sx, sy, 13.0f);
			const float h = 17.0f;
			ovl::v2f(sx - h, sy); ovl::v2f(sx, sy - h); ovl::v2f(sx, sy - h); ovl::v2f(sx + h, sy); ovl::v2f(sx + h, sy); ovl::v2f(sx, sy + h); ovl::v2f(sx, sy + h); ovl::v2f(sx - h, sy);
		}
	}
	if (hr >= 0 && room(8) && at(roads[hr].markers[hk], ex, ey)) { ovl::c4f(1.0f, 1.0f, 1.0f, 1.0f); box(ex, ey, 8.0f); }
	if (kRoute.get() && (R.has[0] || R.has[1]))	// the route preview: the original ghosted, the edited one bright, From and To marked
	{
		routeEnsure();
		const auto path = [&](const RouteSide& s, double fx, double fz, double tx, double tz, float cr, float cg, float cb, float ca, float lift)
		{
			std::vector<std::pair<double, double>> pts;
			if (!s.wp.empty()) { pts.push_back({ fx, fz }); for (const auto& m : s.wp) { pts.push_back({ m.x, m.z }); } pts.push_back({ tx, tz }); }
			ovl::c4f(cr, cg, cb, ca);
			for (size_t i = 0; i + 1 < pts.size(); i++)
			{
				float ax, ay, bx, by;
				if (!room(4)) { return; }
				if (project(mvp, cam, width, height, pts[i].first, hm.height(pts[i].first, pts[i].second) + lift, pts[i].second, ax, ay) && project(mvp, cam, width, height, pts[i + 1].first, hm.height(pts[i + 1].first, pts[i + 1].second) + lift, pts[i + 1].second, bx, by)) { ovl::v2f(ax, ay); ovl::v2f(bx, by); }
			}
		};
		if (R.has[1]) { path(R.orig, R.x[0], R.z[0], R.x[1], R.z[1], 0.65f, 0.65f, 0.7f, 0.55f, kLift * 4); path(R.live, R.x[0], R.z[0], R.x[1], R.z[1], 0.1f, 1.0f, 0.2f, 1.0f, kLift * 5); }
		for (int e = 0; e < 2; e++)
		{
			float px, py;
			if (!R.has[e] || !room(16) || !project(mvp, cam, width, height, R.x[e], hm.height(R.x[e], R.z[e]) + kLift * 5, R.z[e], px, py)) { continue; }
			if (e == 0) { ovl::c4f(0.2f, 0.9f, 1.0f, 1.0f); } else { ovl::c4f(1.0f, 0.6f, 0.1f, 1.0f); }
			box(px, py, 10.0f);
			cross(px, py, 16.0f);
			if (e == 0) { box(px, py, 6.0f); }
		}
	}

	if (colorMode() == 0 && kRibbon.get())	// the legend: the heading wheel with N / E / S / W, bottom left
	{
		const float cx = 64.0f, cy = height - 72.0f;
		const float PI = 3.14159265f;
		for (int a = 0; a < 360; a += 2)
		{
			const float th = (float)a * PI / 180.0f, dx = std::sin(th), dz = -std::cos(th);
			float r, gg, b;
			headingRgb(dx, dz, r, gg, b);
			ovl::c4f(r, gg, b, 1.0f);
			ovl::v2f(cx + dx * 20.0f, cy + dz * 20.0f);
			ovl::v2f(cx + dx * 34.0f, cy + dz * 34.0f);
		}
		ovl::c4f(1.0f, 1.0f, 1.0f, 1.0f);
		const auto ln = [&](float x0, float y0, float x1, float y1) { ovl::v2f(x0, y0); ovl::v2f(x1, y1); };
		{ const float x = cx, y = cy - 46.0f; ln(x - 4, y + 5, x - 4, y - 5); ln(x - 4, y - 5, x + 4, y + 5); ln(x + 4, y + 5, x + 4, y - 5); }	// N
		{ const float x = cx + 46.0f, y = cy; ln(x - 4, y - 5, x - 4, y + 5); ln(x - 4, y - 5, x + 4, y - 5); ln(x - 4, y, x + 3, y); ln(x - 4, y + 5, x + 4, y + 5); }	// E
		{ const float x = cx, y = cy + 46.0f; ln(x + 4, y - 5, x - 4, y - 5); ln(x - 4, y - 5, x - 4, y); ln(x - 4, y, x + 4, y); ln(x + 4, y, x + 4, y + 5); ln(x + 4, y + 5, x - 4, y + 5); }	// S
		{ const float x = cx - 46.0f, y = cy; ln(x - 5, y - 5, x - 3, y + 5); ln(x - 3, y + 5, x, y - 2); ln(x, y - 2, x + 3, y + 5); ln(x + 3, y + 5, x + 5, y - 5); }	// W
	}
	ovl::count_lines();
	ovl::end();
}

// The table in a line: its rows, the skipped ones with their reason (each one named), whether it differs from the last save.
std::string tableSummary()
{
	std::string t = "table " + std::to_string(g.table.rows.size()) + " rows" + (g.dirty ? " (unsaved)" : "");
	int shown = 0;
	for (size_t i = 0; i < g.table.rows.size() && i < g.results.size(); i++)
	{
		if (g.results[i].applied) { continue; }
		if (shown++ == 0) { t += ", skipped:"; }
		if (shown <= 3) { t += " [" + g.table.rows[i].road + " " + kworld::fixupOpName(g.table.rows[i].op) + " #" + std::to_string(g.table.rows[i].index) + ": " + g.results[i].why + "]"; }
	}
	if (shown > 3) { t += " +" + std::to_string(shown - 3) + " more"; }
	return t;
}

bool legend(std::string& line)
{
	if (!on()) { return false; }
	if (!g.tried) { line = "roads: loading"; return true; }
	if (g.ok) { syncView(); }
	if (!g.ok) { line = "roads: " + (g.error.empty() ? std::string("not loaded") : g.error); return true; }
	if (g.hoverRoad >= 0) { line = "roads hover: " + describe(g.hoverRoad, g.hoverK, nullptr); }
	else if (g.selRoad >= 0 && g.sel < 0) { line = "roads selected: " + describe(g.selRoad, g.selK, nullptr); }
	else if (g.sel >= 0) { line = "roads suspect " + std::to_string(g.sel + 1) + "/" + std::to_string(N().suspects.size()) + ": " + describe(N().suspects[g.sel].road, N().suspects[g.sel].k, &N().suspects[g.sel]); }
	else { line = "roads: " + std::to_string(N().suspects.size()) + " suspects (road_next / road_prev)"; }
	if (!isRaw()) { line += " | " + tableSummary(); }
	if (kRoute.get()) { line += " | " + routeLine(); }
	return true;
}

std::string dump()
{
	if (g.selRoad < 0) { return "roads: none selected"; }
	if (g.sel < 0) { return "roads marker: " + describe(g.selRoad, g.selK, nullptr); }
	const Suspect& s = N().suspects[g.sel];
	return "roads suspect " + std::to_string(g.sel + 1) + "/" + std::to_string(N().suspects.size()) + ": " + describe(s.road, s.k, &s);
}

std::string summary()
{
	return "roads: " + std::to_string(N().net.roads().size()) + " roads, " + std::to_string(N().markers) + " markers, " + std::to_string(N().suspects.size()) + " suspects";
}

bool selectMarker(int road, int marker, const std::string& dataDir)
{
	load(dataDir);
	if (g.ok) { syncView(); }
	if (!g.ok || road < 0 || road >= (int)N().net.roads().size() || marker < 0 || marker >= (int)N().net.roads()[road].markers.size()) { return false; }
	select(road, marker);
	return true;
}

void clearSelection() { g.selRoad = g.selK = g.sel = -1; }

void click(double mx, double my)
{
	if (kRoute.get() && g.hoverRoad < 0)	// the route preview: a click on bare terrain is a route end
	{
		double x, z;
		if (pickGround(mx, my, x, z))
		{
			float sx = 0, sy = 0;
			const bool vis = project(g.mvp, g.cam, g.w, g.h, x, g.hm->height(x, z), z, sx, sy);	// the picked point projected back: it must land on the click
			printf("roads route click (%.0f, %.0f) -> ground (%.1f, %.1f), back on screen (%.1f, %.1f)%s\n", mx, my, x, z, sx, sy, vis ? "" : " [behind the camera]");
			routePoint(x, z);
		}
		else { printf("roads route: the click is not on the terrain\n"); }
		return;
	}
	if (g.hoverRoad >= 0) { select(g.hoverRoad, g.hoverK); }
	else { clearSelection(); }
	g.dragging = g.hoverRoad >= 0 && !isRaw();	// a press on a handle holds it: the pointer drags it over the terrain until the button goes up (kenshi-wsm5)
	g.dragMoved = false;
	g.pendValid = false;
	printf("%s\n", dump().c_str());
}

namespace { bool markRow(int m); }

bool mark(int m)
{
	if (m < 0 || m > ui::kRoadBad) { return false; }
	if (g.ok && !isRaw()) { return markRow(m); }
	if (g.selRoad < 0) { return false; }
	if (m == ui::kRoadUnmarked) { N().marks.erase({ g.selRoad, g.selK }); } else { N().marks[{ g.selRoad, g.selK }] = m; }
	g.psDirty = true;
	return true;
}

std::string coords()
{
	if (g.selRoad < 0) { return ""; }
	const auto& m = N().net.roads()[g.selRoad].markers[g.selK];
	return ui::roadsVec({ (float)m.x, (float)m.y, (float)m.z });
}

bool screenOf(int road, int marker, double& x, double& y)
{
	if (!g.ok || !g.hm || road < 0 || road >= (int)N().net.roads().size() || marker < 0 || marker >= (int)N().net.roads()[road].markers.size()) { return false; }
	const auto& m = N().net.roads()[road].markers[marker];
	float sx, sy;
	if (!project(g.mvp, g.cam, g.w, g.h, m.x, g.hm->height(m.x, m.z) + kLift * 2, m.z, sx, sy)) { return false; }
	x = sx;
	y = sy;
	return true;
}

const ui::RoadsPanelState& panelState(const std::string& dataDir)
{
	load(dataDir);
	if (g.ok) { syncView(); }
	if (!g.ok) { g.ps.status = "roads: " + g.error; return g.ps; }
	const auto& roads = N().net.roads();
	const auto vec = [](const kworld::RoadNetwork::Marker& m) { return ui::RoadsVec{ (float)m.x, (float)m.y, (float)m.z }; };
	if (g.psDirty)
	{
		g.psDirty = false;
		g.ps.suspects.clear();
		int rank = 0;
		for (const Suspect& s : N().suspects)
		{
			ui::RoadsSuspect r;
			r.rank = ++rank;
			r.road = roadText(s.road);
			r.marker = s.k;
			r.count = (int)roads[s.road].markers.size();
			r.pos = vec(roads[s.road].markers[s.k]);
			r.ratio = (float)s.ratio;
			r.turn = (float)s.turn;
			r.extra = (float)s.extra;
			r.mark = markOf(s.road, s.k);
			r.kind = s.kind;
			g.ps.suspects.push_back(std::move(r));
		}
		const auto auditRows = [&]
		{
			for (const AuditHit& h : auditHits())	// the oracle's audit rows (debug.road_suspects), after normalization's: kind and size in the row, the proposed fix in the info block
			{
				const Audit& a = g.audit[h.audit];
				ui::RoadsSuspect r;
				r.rank = ++rank;
				r.road = roadText(h.road);
				r.marker = h.k;
				r.count = (int)roads[h.road].markers.size();
				r.pos = vec(roads[h.road].markers[h.k]);
				r.extra = (float)a.size;
				r.mark = markOf(h.road, h.k);
				r.kind = "audit " + a.kind;
				g.ps.suspects.push_back(std::move(r));
			}
		};
		if (!isRaw())
		{
			for (const Change& c : g.changes)	// normalization's own kinds, after the suspects (a click on a row selects its anchor marker)
			{
				ui::RoadsSuspect r;
				r.rank = ++rank;
				r.road = roadText(c.road);
				r.marker = c.k;
				r.count = (int)roads[c.road].markers.size();
				r.pos = vec(roads[c.road].markers[c.k]);
				r.extra = (float)c.dist;
				r.mark = markOf(c.road, c.k);
				r.kind = c.kind;
				g.ps.suspects.push_back(std::move(r));
			}
		}
		auditRows();
	}
	g.ps.selected = g.selChange >= 0 ? (int)N().suspects.size() + g.selChange : g.sel;
	if (g.ps.selected < 0 && g.selRoad >= 0)	// an audit row's marker
	{
		const auto hits = auditHits();
		for (size_t j = 0; j < hits.size(); j++) { if (hits[j].road == g.selRoad && hits[j].k == g.selK) { g.ps.selected = (int)(N().suspects.size() + (isRaw() ? 0 : g.changes.size()) + j); break; } }
	}
	ui::RoadsInfo in;
	if (g.selRoad >= 0)
	{
		const auto& r = roads[g.selRoad];
		const int n = (int)r.markers.size();
		in.valid = true;
		in.road = roadText(g.selRoad);
		in.marker = g.selK;
		in.count = n;
		in.pos = vec(r.markers[g.selK]);
		in.hasPrev = g.selK > 0;
		in.hasNext = g.selK + 1 < n;
		if (in.hasPrev) { in.prev = vec(r.markers[g.selK - 1]); }
		if (in.hasNext) { in.next = vec(r.markers[g.selK + 1]); }
		in.suspect = g.sel;
		if (g.selK == 0 || g.selK + 1 == n)
		{
			const int j = g.selK == 0 ? r.start : r.end;
			in.junction = std::to_string(j);
			in.degree = N().degree.count(j) ? N().degree[j] : 0;
		}
		in.mark = markOf(g.selRoad, g.selK);
		in.roads = throughText(g.selRoad, g.selK);
		{
			const auto add = [&](const std::string& t) { in.roads += (in.roads.empty() ? "" : "; ") + t; };
			if (const Audit* a = auditAt(g.selRoad, g.selK)) { add("audit " + a->kind + " " + std::to_string((int)a->size) + " u: " + a->fix); }
			if (r.hidden) { add("hidden road"); }
			if (g.handSids.count(r.sid)) { add("patched by the table"); }
			char w[48];
			snprintf(w, sizeof w, "width %.0f", r.width);
			add(r.width > 0 ? w : "width n/a");
		}
	}
	g.ps.info = in;
	g.ps.status = std::string(isRaw() ? "RAW " : isGhost() ? "normalized + raw ghost " : "normalized ") + summary() + ", " + std::to_string(N().marks.size()) + " marked";
	return g.ps;
}

std::string marksDump()
{
	std::string s = "roads marks: " + std::to_string(N().marks.size());
	for (const auto& [key, mk] : N().marks)
	{
		s += "\nroads mark " + roadText(key.first) + " marker " + std::to_string(key.second) + ": " + ui::roadMarkName(mk);
	}
	return s;
}

std::string list()
{
	std::string s;
	for (size_t i = 0; i < N().suspects.size(); i++)
	{
		s += "roads list " + std::to_string(i + 1) + "/" + std::to_string(N().suspects.size()) + ": " + describe(N().suspects[i].road, N().suspects[i].k, &N().suspects[i]) + "\n";
	}
	for (const AuditHit& h : auditHits()) { s += "roads audit " + std::to_string(h.audit + 1) + "/" + std::to_string(g.audit.size()) + ": " + describe(h.road, h.k, nullptr) + "\n"; }
	if (!isRaw()) { for (size_t i = 0; i < g.changes.size(); i++) { s += "roads change " + std::to_string(i + 1) + "/" + std::to_string(g.changes.size()) + ": " + changeLine(g.changes[i]) + "\n"; } }
	return s;
}

int changeIndex(const std::string& kind, const std::string& needle)
{
	if (!g.ok || isRaw()) { return -1; }
	for (size_t i = 0; i < g.changes.size(); i++)
	{
		if (kind == g.changes[i].kind && g.changes[i].text.find(needle) != std::string::npos) { return (int)(N().suspects.size() + i); }
	}
	return -1;
}

std::string counts()
{
	std::map<std::string, int> n;
	for (const Change& c : g.changes) { n[c.kind]++; }
	std::string t = "roads counts: view " + std::string(isRaw() ? "raw" : "normalized") + "; suspects raw " + std::to_string(g.nets[1].suspects.size()) + " (" + kindsText(g.nets[1].suspects) + "), normalized " + std::to_string(g.nets[0].suspects.size()) + " (" + kindsText(g.nets[0].suspects) + ")";
	for (const auto& [k, v] : n) { t += "; " + std::to_string(v) + " " + k; }
	return t;
}

namespace
{
bool editable(const char* what)
{
	if (!g.ok || !g.hm) { printf("roads: %s: the network is not loaded\n", what); return false; }
	if (isRaw()) { printf("roads: %s needs the normalized or ghost view (the raw data has no table)\n", what); return false; }
	return true;
}

int rowIndex(const std::string& sid, kworld::FixupOp op, int index)
{
	for (size_t i = 0; i < g.table.rows.size(); i++)
	{
		const kworld::RoadFixup& r = g.table.rows[i];
		if (r.road == sid && r.op == op && r.index == index) { return (int)i; }
	}
	return -1;
}

void pushUndo()
{
	g.undoS.push_back(g.table.rows);
	if (g.undoS.size() > 500) { g.undoS.erase(g.undoS.begin()); }
	g.redoS.clear();
}

// The edit is done on the rows: rebuild the live network through kworld's apply, keep the selection on (road, k).
void commit(int road, int k)
{
	g.dirty = true;
	const std::string sid = road >= 0 && road < (int)g.nets[0].net.roads().size() ? g.nets[0].net.roads()[road].sid : std::string();	// the rebuilt network may order its roads differently
	rebuildLive();
	if (!sid.empty()) { const auto it = g.nets[0].bySid.find(sid); road = it == g.nets[0].bySid.end() ? -1 : it->second; }
	g.hoverRoad = g.hoverK = -1;
	if (road >= 0 && road < (int)g.nets[0].net.roads().size()) { select(road, std::clamp(k, 0, (int)g.nets[0].net.roads()[road].markers.size() - 1)); }
	else { clearSelection(); }
}

double r2(double v) { return std::round(v * 100.0) / 100.0; }	// the writer's %.2f: what is stored is what the file says

// The marker the edit acts on: the selection, with its origin in the base list.
bool target(Ref& f, std::string& sid)
{
	if (g.selRoad < 0) { printf("roads: no marker selected\n"); return false; }
	const std::vector<Ref> refs = refsOf(g.selRoad);
	if (refs.empty() || g.selK >= (int)refs.size()) { printf("roads: this road has no string id in the table's network: not editable\n"); return false; }
	f = refs[g.selK];
	sid = g.nets[0].net.roads()[g.selRoad].sid;
	return true;
}

bool moveTo(double x, double z, bool step)
{
	Ref f;
	std::string sid;
	if (!editable("move") || !target(f, sid)) { return false; }
	x = r2(x);
	z = r2(z);
	const double y = r2(g.hm->height(x, z));
	const int road = g.selRoad, k = g.selK;
	if (step) { pushUndo(); }
	if (f.row >= 0) { kworld::RoadFixup& row = g.table.rows[f.row]; row.x = x; row.y = y; row.z = z; }
	else
	{
		const auto& bm = g.base.roads()[g.baseIdx[sid]].markers[f.base];
		const int at = rowIndex(sid, kworld::FixupOp::Move, f.base);
		if (std::hypot(x - bm.x, z - bm.z) < 0.005) { if (at >= 0) { g.table.rows.erase(g.table.rows.begin() + at); } }	// back on the original: no row
		else if (at >= 0) { kworld::RoadFixup& row = g.table.rows[at]; row.x = x; row.y = y; row.z = z; }
		else
		{
			kworld::RoadFixup row;
			row.road = sid; row.op = kworld::FixupOp::Move; row.index = f.base; row.x = x; row.y = y; row.z = z; row.hasPos = true;
			row.hasOld = true; row.oldX = r2(bm.x); row.oldZ = r2(bm.z); row.status = "ok";
			g.table.rows.push_back(row);
		}
	}
	commit(road, k);
	return true;
}

bool markRow(int m)
{
	if (!editable("mark")) { return false; }
	std::string sid;
	int index = -1;
	int road = g.selRoad >= 0 ? g.selRoad : g.hoverRoad;	// no marker selected: the mark goes on the road under the pointer
	if (road < 0) { printf("roads: nothing selected or under the pointer to mark\n"); return false; }
	sid = g.nets[0].net.roads()[road].sid;
	if (sid.empty()) { printf("roads: this road has no string id: not markable\n"); return false; }
	const double *ox = nullptr, *oz = nullptr;
	double bx = 0, bz = 0;
	if (g.selRoad >= 0)
	{
		Ref f;
		if (!target(f, sid)) { return false; }
		if (f.row >= 0) { printf("roads: mark an original marker (this one was inserted by a row)\n"); return false; }
		index = f.base;
		const auto& bm = g.base.roads()[g.baseIdx[sid]].markers[f.base];
		bx = r2(bm.x); bz = r2(bm.z); ox = &bx; oz = &bz;
	}
	pushUndo();
	const int at = rowIndex(sid, kworld::FixupOp::Mark, index);
	if (m == ui::kRoadUnmarked) { if (at >= 0) { g.table.rows.erase(g.table.rows.begin() + at); } }
	else if (at >= 0) { g.table.rows[at].status = markName(m); }
	else
	{
		kworld::RoadFixup row;
		row.road = sid; row.op = kworld::FixupOp::Mark; row.index = index; row.status = markName(m);
		if (ox) { row.hasOld = true; row.oldX = *ox; row.oldZ = *oz; }
		g.table.rows.push_back(row);
	}
	commit(g.selRoad, g.selK);
	return true;
}
}	// namespace

int roadIndex(const std::string& sid)
{
	if (!g.ok) { return -1; }
	const auto it = N().bySid.find(sid);
	return it == N().bySid.end() ? -1 : it->second;
}

bool moveSelected(double x, double z) { return moveTo(x, z, true); }

bool frameSelected(const kworld::Heightmap& hm, Pose& out)
{
	if (!g.ok || g.selRoad < 0) { return false; }
	frameMarker(g.selRoad, g.selK, hm, out);
	return true;
}

bool insertAfter()
{
	Ref f;
	std::string sid;
	if (!editable("insert") || !target(f, sid)) { return false; }
	const int road = g.selRoad, k = g.selK;
	const auto& m = g.nets[0].net.roads()[road].markers;
	if (k + 1 >= (int)m.size()) { printf("roads: insert goes after a marker that has a next one (this is the road's last)\n"); return false; }
	const double x = r2((m[k].x + m[k + 1].x) * 0.5), z = r2((m[k].z + m[k + 1].z) * 0.5);
	const auto& bm = g.base.roads()[g.baseIdx[sid]].markers[f.base];
	kworld::RoadFixup row;
	row.road = sid; row.op = kworld::FixupOp::Insert; row.index = f.base; row.x = x; row.y = r2(g.hm->height(x, z)); row.z = z; row.hasPos = true;
	row.hasOld = true; row.oldX = r2(bm.x); row.oldZ = r2(bm.z); row.status = "ok";
	pushUndo();
	size_t at = g.table.rows.size();
	if (f.row >= 0) { at = (size_t)f.row + 1; }	// after the selected inserted marker
	else { for (size_t i = 0; i < g.table.rows.size(); i++) { if (g.table.rows[i].op == kworld::FixupOp::Insert && g.table.rows[i].road == sid && g.table.rows[i].index == f.base) { at = i; break; } } }
	g.table.rows.insert(g.table.rows.begin() + at, row);
	commit(road, k + 1);
	return true;
}

bool deleteSelected()
{
	Ref f;
	std::string sid;
	if (!editable("delete") || !target(f, sid)) { return false; }
	const int road = g.selRoad, k = g.selK;
	const int n = (int)g.nets[0].net.roads()[road].markers.size();
	if (k == 0 || k + 1 == n) { printf("roads: a road's end marker is a junction and is never deleted\n"); return false; }
	pushUndo();
	if (f.row >= 0) { g.table.rows.erase(g.table.rows.begin() + f.row); }
	else
	{
		const auto& bm = g.base.roads()[g.baseIdx[sid]].markers[f.base];
		const int mv = rowIndex(sid, kworld::FixupOp::Move, f.base);
		if (mv >= 0) { g.table.rows.erase(g.table.rows.begin() + mv); }	// at most one move / delete per marker: the delete replaces the move
		kworld::RoadFixup row;
		row.road = sid; row.op = kworld::FixupOp::Delete; row.index = f.base; row.hasOld = true; row.oldX = r2(bm.x); row.oldZ = r2(bm.z); row.status = "ok";
		g.table.rows.push_back(row);
	}
	commit(road, k - 1);
	return true;
}

static bool walk(std::vector<std::vector<kworld::RoadFixup>>& from, std::vector<std::vector<kworld::RoadFixup>>& to, const char* what)
{
	if (!g.ok || from.empty()) { printf("roads: nothing to %s\n", what); return false; }
	to.push_back(g.table.rows);
	g.table.rows = from.back();
	from.pop_back();
	const int road = g.selRoad, k = g.selK;
	commit(road, k);
	printf("roads %s: %zu rows\n", what, g.table.rows.size());
	return true;
}
bool undo() { return walk(g.undoS, g.redoS, "undo"); }
bool redo() { return walk(g.redoS, g.undoS, "redo"); }

bool save(const std::string& pathIn)
{
	if (!g.ok) { return false; }
	const std::string path = pathIn.empty() ? savePath() : pathIn;
	if (path.empty()) { printf("roads: no fixup table path (--road-fixups PATH)\n"); return false; }
	const std::string text = kworld::writeRoadFixups(g.table);
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out << text;
	out.close();
	if (!out) { printf("roads: cannot write %s\n", path.c_str()); return false; }
	if (pathIn.empty() || path == g.handPath) { g.dirty = false; }
	printf("roads saved: %zu rows -> %s\n", g.table.rows.size(), path.c_str());
	fflush(stdout);
	return true;
}

bool dragging() { return g.dragging; }

// The ground point under a screen point: Newton's method on the projection of (x, ground(x, z), z) from the marker's own position.
static bool groundAt(double mx, double my, double x0, double z0, double& x, double& z)
{
	const auto f = [&](double X, double Z, float& sx, float& sy) { return project(g.mvp, g.cam, g.w, g.h, X, g.hm->height(X, Z) + kLift * 2, Z, sx, sy); };
	double X = x0, Z = z0;
	for (int it = 0; it < 14; it++)
	{
		float sx, sy, ax, ay, bx, by;
		if (!f(X, Z, sx, sy)) { return false; }
		const double ex = mx - sx, ey = my - sy;
		if (std::hypot(ex, ey) < 0.25) { break; }
		const double d = 4.0;
		if (!f(X + d, Z, ax, ay) || !f(X, Z + d, bx, by)) { return false; }
		const double a = (ax - sx) / d, b = (bx - sx) / d, c = (ay - sy) / d, dd = (by - sy) / d, det = a * dd - b * c;
		if (std::fabs(det) < 1e-9) { return false; }
		X += std::clamp((dd * ex - b * ey) / det, -400.0, 400.0);
		Z += std::clamp((-c * ex + a * ey) / det, -400.0, 400.0);
	}
	x = X;
	z = Z;
	return true;
}

static void dragApply()
{
	if (!g.pendValid || g.selRoad < 0 || !g.hm) { return; }
	g.pendValid = false;
	const auto& m = g.nets[0].net.roads()[g.selRoad].markers[g.selK];
	double x, z;
	if (!groundAt(g.pendX, g.pendY, m.x, m.z, x, z) || std::hypot(x - m.x, z - m.z) < 0.01) { return; }
	if (moveTo(x, z, !g.dragMoved)) { g.dragMoved = true; }
	g.lastDrag = std::chrono::steady_clock::now();
}

void drag(double mouseX, double mouseY)
{
	if (!g.dragging) { return; }
	g.pendX = mouseX;
	g.pendY = mouseY;
	g.pendValid = true;
	if (std::chrono::steady_clock::now() - g.lastDrag < std::chrono::milliseconds(40)) { return; }	// the rebuild is the whole network: at most every 40 ms, the last position is applied at the release
	dragApply();
}

void dragEnd()
{
	if (!g.dragging) { return; }
	dragApply();
	if (g.dragMoved && g.selRoad >= 0) { printf("roads drag: %s\n", dump().c_str()); fflush(stdout); }
	g.dragging = g.dragMoved = g.pendValid = false;
}

std::string tableDump()
{
	std::string s = "roads table: " + std::to_string(g.table.rows.size()) + " rows, " + std::to_string(appliedRows()) + " applied, " + std::to_string(g.table.rows.size() - appliedRows()) + " skipped, " + (g.dirty ? "unsaved" : "saved / as loaded") + ", undo " + std::to_string(g.undoS.size()) + " redo " + std::to_string(g.redoS.size()) + ", path " + (savePath().empty() ? "(none)" : savePath()) + "\n";
	for (size_t i = 0; i < g.table.rows.size(); i++)
	{
		const kworld::RoadFixup& r = g.table.rows[i];
		std::string b;
		const bool pos = r.op == kworld::FixupOp::Move || r.op == kworld::FixupOp::Insert;
		b = sfmt("roads table %zu/%zu: %s %s #%d", i + 1, g.table.rows.size(), kworld::fixupOpName(r.op), r.road.c_str(), r.index);
		if (pos) { b += sfmt(" -> (%.2f, %.2f, %.2f)", r.x, r.y, r.z); }
		if (r.op == kworld::FixupOp::Mark) { b += sfmt(" %s", r.status.c_str()); }
		const kworld::RoadFixupResult* rs = i < g.results.size() ? &g.results[i] : nullptr;
		if (rs && rs->applied && r.op != kworld::FixupOp::Mark) { b += sfmt(": applied, road length %.1f -> %.1f", rs->lengthBefore, rs->lengthAfter); }
		else if (rs && rs->applied) { b += ": applied"; }
		else { b += sfmt(": SKIPPED: %s", rs ? rs->why.c_str() : "not applied"); }
		s += b;
		s += "\n";
	}
	return s;
}

std::string auditDump()
{
	std::string s = "roads audit: " + std::to_string(g.audit.size()) + " rows (" + (kAuditPath.get().empty() ? "debug.road_suspects not set" : kAuditPath.get()) + "), " + std::to_string(auditHits().size()) + " matched in this view\n";
	const auto hits = auditHits();
	for (size_t i = 0; i < g.audit.size(); i++)
	{
		const Audit& a = g.audit[i];
		bool m = false;
		for (const AuditHit& h : hits) { m = m || h.audit == (int)i; }
		s += sfmt("roads audit row %zu/%zu: %s #%d %s %.0f u %s: %s\n", i + 1, g.audit.size(), a.sid.c_str(), a.index, a.kind.c_str(), a.size, m ? "matched" : "NOT in this view", a.fix.c_str());
	}
	return s;
}

static double polylineLen(const std::vector<kworld::RoadNetwork::Marker>& m, size_t a, size_t b)
{
	double l = 0;
	for (size_t k = a; k + 1 <= b && k + 1 < m.size(); k++) { l += hd(m[k], m[k + 1]); }
	return l;
}

std::string lengthDump(const std::string& sid)
{
	if (!g.ok) { return "roads length: not loaded"; }
	const auto lv = g.nets[0].bySid.find(sid);
	const auto bv = g.baseIdx.find(sid);
	if (lv == g.nets[0].bySid.end() || bv == g.baseIdx.end()) { return "roads length: no road " + sid; }
	const auto& live = g.nets[0].net.roads()[lv->second];
	const auto& base = g.base.roads()[bv->second];
	std::string b = sfmt("roads length %s: stored %.1f (base %.1f), polyline %.1f (base %.1f), markers %zu (base %zu), patched %d", sid.c_str(), live.length, base.length, polylineLen(live.markers, 0, live.markers.size()), polylineLen(base.markers, 0, base.markers.size()), live.markers.size(), base.markers.size(), g.handSids.count(sid) ? 1 : 0);
	if (g.selRoad == lv->second && g.selK > 0 && g.selK + 1 < (int)live.markers.size())
	{
		b += sfmt("; stretch markers %d..%d: %.1f (base %d..%d: %.1f)", g.selK - 1, g.selK + 1, polylineLen(live.markers, g.selK - 1, g.selK + 1), g.selK - 1, g.selK + 1, polylineLen(base.markers, g.selK - 1, g.selK + 1));
	}
	return b;
}

std::string verify(const std::string& dataDir, const std::string& pathIn)
{
	if (!g.ok) { return "roads verify: not loaded"; }
	const std::string path = pathIn.empty() ? savePath() : pathIn;
	kworld::RoadNetwork sim;
	try { sim = kworld::RoadNetwork::load(dataDir, path, kworld::defaultRoadNormalizedPath()); }	// the sim's own call
	catch (const std::exception& e) { return std::string("roads verify: the loader refused ") + path + ": " + e.what(); }
	size_t patchedSim = 0, patchedEd = 0, compared = 0;
	double worst = 0;
	std::string detail;
	std::map<std::string, const kworld::RoadNetwork::Road*> edMap;
	for (const auto& r : g.nets[0].net.roads()) { if (!r.sid.empty()) { edMap[r.sid] = &r; } patchedEd += r.patched; }
	for (const auto& r : sim.roads())
	{
		patchedSim += r.patched;
		const auto it = edMap.find(r.sid);
		if (it == edMap.end()) { worst = 1e9; continue; }
		compared++;
		const double d = std::fabs(r.length - it->second->length) + (r.markers.size() == it->second->markers.size() ? 0.0 : 1e6);
		worst = std::max(worst, d);
		if (r.patched) { detail += sfmt(" [%s length %.2f / editor %.2f]", r.sid.c_str(), r.length, it->second->length); }
	}
	const std::string b = sfmt("roads verify %s: sim loader %zu roads (%zu patched), editor %zu patched, %zu compared, max length diff %.4f, %s", path.c_str(), sim.roads().size(), patchedSim, patchedEd, compared, worst, worst < 0.01 && patchedSim == patchedEd ? "SAME" : "DIFFERENT");
	return b + detail;
}

// Step 5 (kenshi-1toy): the route preview's ends. The first call sets From, the second To, a third starts over from a new From.
void routePoint(double x, double z)
{
	if (R.has[0] && R.has[1]) { R.has[0] = R.has[1] = false; }
	const int e = R.has[0] ? 1 : 0;
	R.has[e] = true;
	R.x[e] = x;
	R.z[e] = z;
	R.done = false;
	printf("roads route: %s (%.1f, %.1f)\n", e == 0 ? "From" : "To", x, z);
	if (e == 1) { printf("%s\n", routeDump("").c_str()); }
}

void routeClear() { R.has[0] = R.has[1] = false; R.done = false; }

// `roads route`: both routes, and with `path` the sim's loader (RoadNetwork::load on that saved table) asked the same call: its waypoints against the editor's live ones.
std::string routeDump(const std::string& path)
{
	if (!g.ok) { return "roads route: not loaded"; }
	if (!R.has[0] || !R.has[1]) { return "roads route: set From and To first"; }
	routeEnsure();
	std::string t = "roads route (" + std::to_string((int)R.x[0]) + ", " + std::to_string((int)R.z[0]) + ") -> (" + std::to_string((int)R.x[1]) + ", " + std::to_string((int)R.z[1]) + "): " + routeLine();
	const auto wps = [](const RouteSide& s) { std::string w; for (const auto& m : s.wp) { char b[64]; snprintf(b, sizeof b, " %.0f,%.0f", m.x, m.z); w += b; } return w; };
	t += "\nroads route waypoints edited:" + wps(R.live) + "\nroads route waypoints original:" + wps(R.orig);
	if (!path.empty())
	{
		kworld::RoadNetwork sim;
		try { sim = kworld::RoadNetwork::load(g.dataDir, path, kworld::defaultRoadNormalizedPath()); }	// the sim's loader and the sim's call, on the saved table
		catch (const std::exception& e) { return t + "\nroads route check: the loader refused " + path + ": " + e.what(); }
		const RouteSide ss = routeOn(sim);
		bool same = ss.wp.size() == R.live.wp.size();
		for (size_t i = 0; same && i < ss.wp.size(); i++) { same = std::fabs(ss.wp[i].x - R.live.wp[i].x) < 0.01 && std::fabs(ss.wp[i].y - R.live.wp[i].y) < 0.01 && std::fabs(ss.wp[i].z - R.live.wp[i].z) < 0.01; }
		t += sfmt("\nroads route check %s: sim loader route %zu waypoints, %.1f u, editor %zu waypoints, %.1f u, %s", path.c_str(), ss.wp.size(), ss.len, R.live.wp.size(), R.live.len, same ? "SAME" : "DIFFERENT");
	}
	return t;
}
}
