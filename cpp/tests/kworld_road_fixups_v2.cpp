// Road fixup format v2 (kenshi-k16.6.718; docs/formats/ROAD_FIXUPS.md): the generated data/fixups/roads_normalized.tsv from kroads_normalize and the
// loader's one code path. Part 1, hand-made roads: every op parses, writes (sorted, %.2f) and round-trips; a v2 op in a v1 file is refused; emit ->
// write -> parse -> apply turns a road end touching another road's middle into a three-way junction a route turns at (without the rows there is no
// route); a hand veto cancels a generated row and a veto naming none is loud; marker origin tags. Part 2 (needs the install): the committed generated
// file is what the tool emits now; 1601-Newwworld / 1886-Newww Fixes load as one shared run with a junction at the fork (49108.2, -20364.6), and a
// route from 1601 north of the fork to 1886F south of it turns there where the plain network goes out to 46403.5,-23984.8 and back; a data-stamp
// mismatch skips the file with one warning naming the tool.

#include "kworld/error.hpp"
#include "kworld/roadfixups.hpp"
#include "kworld/roads.hpp"
#include "kworld/roads_normalize.hpp"

#include "test_util.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

#ifndef KENSHI_DATA
#error KENSHI_DATA must be defined
#endif

namespace {

using namespace kworld;
using Road = RoadNetwork::Road;
using Marker = RoadNetwork::Marker;

Road road(const std::string& id, int a, int b, std::vector<Marker> markers)
{
	Road r;
	r.id = r.sid = id;
	r.start = a;
	r.end = b;
	r.width = 100.0;
	r.markers = std::move(markers);
	for (std::size_t i = 0; i + 1 < r.markers.size(); ++i)
		r.length += std::hypot(r.markers[i + 1].x - r.markers[i].x, r.markers[i + 1].z - r.markers[i].z);
	return r;
}

const Road* find(const std::vector<Road>& roads, const std::string& sid)
{
	for (const Road& r : roads)
		if (r.sid == sid)
			return &r;
	return nullptr;
}

bool refuses(const std::string& text)
{
	try { parseRoadFixups(text); }
	catch (const Error&) { return true; }
	return false;
}

const char* kHead2 = "# kenshi-road-fixups 2\nroad\top\tindex\t(columns by op)\tstatus\tnote\n";

// Every op, in the order the writer sorts them (merge_node, split_at, share_run, reconnect_end, the v1 ops, veto).
const char* kAllOps =
	"a\tmerge_node\t1\tb\t2\t10.00\t20.00\tok\tn1\n"
	"a\tsplit_at\t2\t\t\t\t77\tok\tmarker\n"
	"a\tsplit_at\t0\t5.00\t0.00\t6.00\t\tok\tpoint, derived id\n"
	"a\tshare_run\t1\t3\tb\t4\t6\t1\t12\t13\tok\trun\n"
	"a\treconnect_end\t\tend\t99\tok\tdkh3\n"
	"a\tmove\t1\t1.00\t2.00\t3.00\t4.00\t5.00\tok\tm\n"
	"a\tmark\t\t\t\t\t\t\tunsure\twhole\n"
	"a\tveto\t1\tmerge_node\tb\t2\t\tok\tcancel\n";

void format()
{
	test::require(refuses("# kenshi-road-fixups 3\nroad\top\n"), "a newer version is refused");
	const std::string v1 = "# kenshi-road-fixups 1\nroad\top\tindex\tx\ty\tz\told_x\told_z\tstatus\tnote\n";
	const RoadFixupTable old = parseRoadFixups(v1 + "a\tmove\t1\t1\t2\t3\t4\t5\tok\t\na\tsplit_at\t2\t\t\t\t7\tok\t\n");
	test::require(old.rows.size() == 1 && old.errors.size() == 1 && old.errors[0].find("needs format version 2") != std::string::npos, "a v2 op in a v1 file is a bad row");
	test::require(parseRoadFixups(v1 + "a\tmove\t1\t1\t2\t3\t4\t5\tok\t\n").rows.size() == 1, "a v1 file is still read");

	const RoadFixupTable all = parseRoadFixups(std::string(kHead2) + kAllOps);
	test::require(all.errors.empty() && all.rows.size() == 8, "every op parses: " + (all.errors.empty() ? std::string() : all.errors[0]));
	test::require(all.rows[0].roadB == "b" && all.rows[0].indexB == 2 && all.rows[0].x == 10.0 && all.rows[0].z == 20.0, "merge_node columns");
	test::require(all.rows[1].hasJunction && all.rows[1].junction == 77 && !all.rows[1].hasPos && all.rows[2].hasPos && !all.rows[2].hasJunction, "split_at: a marker with a junction, a point with none");
	test::require(all.rows[3].indexEnd == 3 && all.rows[3].roadB == "b" && all.rows[3].indexB == 4 && all.rows[3].indexBEnd == 6 && all.rows[3].reversed && all.rows[3].junction == 12 && all.rows[3].junctionEnd == 13, "share_run columns");
	test::require(all.rows[4].end == 1 && all.rows[4].junction == 99 && all.rows[4].index == -1, "reconnect_end columns");
	test::require(all.rows[7].vetoed == FixupOp::MergeNode && all.rows[7].roadB == "b" && all.rows[7].indexB == 2, "veto columns");
	test::require(all.rows[0].line == 3, "a row keeps its line");
	// A row of the wrong width, a bad number and a veto of a mark are errors per row; the rest stay.
	const RoadFixupTable bad = parseRoadFixups(std::string(kHead2) + "a\tmerge_node\t1\tb\t2\t10\tok\t\n" + "a\tsplit_at\t2\t\t\t\tx\tok\t\n" + "a\tveto\t1\tmark\t\t\t\tok\t\n" + "a\treconnect_end\t\tmiddle\t5\tok\t\n" + "a\tsplit_at\t2\t\t\t\t\tok\tgood\n");
	test::require(bad.rows.size() == 1 && bad.errors.size() == 4, "four bad rows are skipped and reported: " + std::to_string(bad.errors.size()));

	// The writer: sorted by (op group, road, index), %.2f, one spelling of the header, tabs in notes gone; write -> parse -> write is stable.
	RoadFixupTable messy = all;
	messy.dataStamp = "0123456789abcdef";
	messy.tool = "kroads_normalize 2";
	messy.layers = {{"Newwworld", 123}, {".", 9}};
	messy.comments = {"listed only"};
	messy.rows[0].note = "a\tb\nc";
	std::reverse(messy.rows.begin(), messy.rows.end());
	const std::string out = writeRoadFixups(messy);
	test::require(out.rfind("# kenshi-road-fixups 2\n# data-stamp 0123456789abcdef\n# tool kroads_normalize 2\n# layer Newwworld 123\n# layer . 9\n# listed only\nroad\t", 0) == 0, "the header lines come first, in order");
	test::require(out.find("a b c") != std::string::npos && out.find("10.00\t20.00") != std::string::npos, "notes cleaned, %.2f");
	const auto at = [&](const char* op) { return out.find(std::string("\n") + "a\t" + op + "\t"); };
	test::require(at("merge_node") < at("split_at") && at("split_at") < at("share_run") && at("share_run") < at("reconnect_end") && at("reconnect_end") < at("move") && at("move") < at("veto"), "ops sort merge_node, split_at, share_run, reconnect_end, v1 ops, veto");
	test::require(writeRoadFixups(parseRoadFixups(out)) == out, "write -> parse -> write is stable");
	test::require(writeRoadFixups(parseRoadFixups(v1)).rfind("# kenshi-road-fixups 1\n", 0) == 0, "a v1 table with no v2 op is written as v1");
	test::require(derivedJunction(1.0, 2.0) == derivedJunction(1.001, 2.0) && derivedJunction(1.0, 2.0) != derivedJunction(1.0, 2.5) && (derivedJunction(5.0, 5.0) & 0x40000000) != 0, "derived junction ids come from the position");
}

// A runs x 0..2000 along z 0 (junctions 1, 2); B starts 10 u above A's middle (a T; junctions 3, 4) and goes north 600; C is a duplicate of A's first half.
std::vector<Road> teeRoads()
{
	return {
		road("A", 1, 2, {{0, 0, 0}, {1000, 0, 0}, {2000, 0, 0}}),
		road("B", 3, 4, {{500, 0, 10}, {500, 0, 600}}),
	};
}

std::size_t reach(const RoadNetwork& net, std::int32_t junction)
{
	std::size_t n = 0;
	for (const Road& r : net.roads())
		n += (r.start == junction) + (r.end == junction);
	return n;
}

void synthetic()
{
	const RoadNetwork plain = RoadNetwork::fromRoads(teeRoads());
	test::require(plain.route(-50.0, 30.0, 520.0, 700.0).empty(), "without the rows B does not connect to A: no route");

	const RoadNetwork net = RoadNetwork::fromRoads(teeRoads());
	const RoadNormalizeResult analysis = normalizeRoads(net);
	RoadInputStamp stamp;
	stamp.hash = 0xabc;
	stamp.layers = {{".", 5, 6}};
	const std::string text = writeRoadFixups(emitNormalizedFixups(net, analysis, stamp));
	test::require(text == writeRoadFixups(emitNormalizedFixups(net, normalizeRoads(net), stamp)), "emitting is deterministic");
	test::require(text.find("# data-stamp 0000000000000abc") != std::string::npos && text.find("# tool kroads_normalize") != std::string::npos, "the stamp and the tool are in the header");
	const RoadFixupTable table = parseRoadFixups(text);
	test::require(table.errors.empty() && table.dataStamp == "0000000000000abc", "the emitted file parses");
	bool split = false, move = false, reconnect = false;
	for (const RoadFixup& r : table.rows)
	{
		split = split || (r.op == FixupOp::SplitAt && r.road == "A" && r.hasPos && r.index == 0 && r.hasJunction && r.junction == 3);
		move = move || (r.op == FixupOp::Move && r.road == "B" && r.index == 0 && r.x == 500.0 && r.z == 0.0);
		reconnect = reconnect || r.op == FixupOp::ReconnectEnd;
	}
	test::require(split && move && !reconnect, "the T is a split_at point on A's segment 0 at B's end junction (3), B's marker onto it");

	std::vector<Road> roads = teeRoads();
	const RoadFixupApplied applied = applyRoadFixupTables(roads, &table, nullptr);
	for (const RoadFixupResult& r : applied.generated)
		test::require(r.applied, "a generated row did not apply: " + r.why);
	test::require(roads.size() == 3 && find(roads, "A/0") && find(roads, "A/0+500") && !find(roads, "A"), "A split into derived pieces A/0 and A/0+500: " + std::to_string(roads.size()));
	test::require(find(roads, "B") && find(roads, "B")->markers[0].z == 0.0, "B's end marker sits on A");
	const RoadNetwork joined = RoadNetwork::fromRoads(roads);
	test::require(reach(joined, 3) == 3 && find(roads, "A/0")->end == 3 && find(roads, "A/0+500")->start == 3 && find(roads, "A/0+500")->end == 2, "junction 3 is a three-way: A/0, A/0+500 and B");
	test::require(std::fabs(find(roads, "A/0")->length + find(roads, "A/0+500")->length - 2000.0) < 1.0, "the pieces share A's length");
	const auto trip = joined.route(-50.0, 30.0, 520.0, 700.0);
	test::require(!trip.empty(), "a route from beside A's start to beside B's far end now exists");
	bool turn = false;
	for (const Marker& m : trip)
		turn = turn || (std::fabs(m.x - 500.0) < 1.0 && std::fabs(m.z) < 1.0);
	test::require(turn && trip.back().z > 560.0, "the route turns at the T (500, 0) and ends up B");
	// Origin tags: the markers the generated file made carry its tag and line.
	test::require(find(roads, "A/0")->origin.size() == find(roads, "A/0")->markers.size() && (find(roads, "A/0")->origin.back() & 0xff000000u) == kOriginGenerated && (find(roads, "A/0")->origin.back() & 0xffffffu) > 0, "the new marker's origin is the generated file and its line");
	test::require(find(roads, "A/0")->origin.front() == 0 && find(roads, "B")->origin[0] != 0, "an untouched marker has no origin; a moved one has");

	// A hand veto cancels the move row: B stays where the game has it; a veto naming no generated row is a loud error. Hand rows address the new network.
	const RoadFixupTable hand = parseRoadFixups(std::string(kHead2) + "B\tveto\t0\tmove\t\t\t\tok\tdo not snap\n" + "B\tveto\t1\tmove\t\t\t\tok\tnone\n" + "A/0+500\tmove\t1\t1000.00\t0.00\t5.00\t1000.00\t0.00\tok\thand row on a piece\n");
	std::vector<Road> again = teeRoads();
	const RoadFixupApplied both = applyRoadFixupTables(again, &table, &hand);
	std::size_t vetoed = 0;
	for (const RoadFixupResult& r : both.generated)
		vetoed += r.why.find("vetoed by hand row 3") != std::string::npos;
	test::require(vetoed == 1 && find(again, "B")->markers[0].z == 10.0, "the veto skips the generated move: B's marker stays");
	test::require(both.hand[0].applied && !both.hand[1].applied && both.hand[1].why.find("veto names no generated row") != std::string::npos, "a veto naming no generated row is a loud per-row error");
	test::require(both.hand[2].applied && find(again, "A/0+500") && find(again, "A/0+500")->markers[1].z == 5.0 && (find(again, "A/0+500")->origin[1] & 0xff000000u) == kOriginHand, "a hand row addresses the derived piece and its marker carries the hand tag");
}

// ---- the install ----

struct Cleanup
{
	std::string path;
	~Cleanup() { std::error_code ignore; std::filesystem::remove(path, ignore); }
};

const Road* byId(const RoadNetwork& net, const std::string& sid)
{
	for (const Road& r : net.roads())
		if (r.sid == sid)
			return &r;
	return nullptr;
}

double minX(const std::vector<Marker>& route)
{
	double lowest = 1.0e18;
	for (const Marker& m : route)
		lowest = std::min(lowest, m.x);
	return lowest;
}

void install()
{
	if (!std::filesystem::is_directory(std::string(KENSHI_DATA) + "/newland/leveldata/Newwworld"))
	{
		std::cerr << "kworld_road_fixups_v2: part 2 skipped: no Newwworld leveldata in " << KENSHI_DATA << "\n";
		return;
	}
	const std::string generated = defaultRoadNormalizedPath();
	test::require(!generated.empty(), "the source tree's data/fixups/roads_normalized.tsv is not found");
	const RoadNetwork plain = RoadNetwork::load(KENSHI_DATA);
	const RoadInputStamp stamp = roadInputStamp(KENSHI_DATA);
	{
		// The committed file is what the tool emits for this data, byte for byte: regenerate it with `kroads_normalize --emit` after a roads change.
		std::ifstream in(generated, std::ios::binary);
		std::ostringstream have;
		have << in.rdbuf();
		const std::string want = writeRoadFixups(emitNormalizedFixups(plain, normalizeRoads(plain), stamp));
		test::require(have.str() == want, "data/fixups/roads_normalized.tsv is stale: regenerate with kroads_normalize --emit");
	}
	const RoadNetwork net = RoadNetwork::load(KENSHI_DATA, "", generated);
	std::cout << "kworld_road_fixups_v2: roads " << plain.roads().size() << " -> " << net.roads().size() << " with the generated file\n";

	// 1601-Newwworld #15..#18 = 1886-Newww Fixes #3..#0 (and 1601 #8..#15 = 1324-Boneyard Wolf #4..#9, 1886F #3..#16 = 1324 #9..#22): the stacked runs are shared;
	// every road is cut at the nodes; 1886F's copies (its south branch is 1324's)  of the 1601 run (its pieces 0..3) is dropped, 1601's pieces 15..18 carry it.
	test::require(!byId(net, "1601-Newwworld") && !byId(net, "1886-Newww Fixes") && byId(net, "1601-Newwworld/15"), "1601 and 1886F are cut into derived pieces");
	test::require(!byId(net, "1886-Newww Fixes/0") && !byId(net, "1886-Newww Fixes/1") && !byId(net, "1886-Newww Fixes/2"), "1886F's copy of the stacked run (#0..#3) is dropped");
	test::require(byId(net, "1601-Newwworld/17") && byId(net, "1601-Newwworld/17")->end == 2044, "1601's stacked run still ends at junction 2044");
	std::vector<std::int32_t> atFork;
	std::size_t forkPieces = 0;
	for (const Road& r : net.roads())
	{
		const auto at = [](const Marker& m) { return std::hypot(m.x - 49108.2, m.z + 20364.6) < 1.0; };
		if (at(r.markers.front()))
			atFork.push_back(r.start);
		if (at(r.markers.back()))
			atFork.push_back(r.end);
		forkPieces += at(r.markers.front()) || at(r.markers.back());
	}
	test::require(atFork.size() >= 3 && forkPieces >= 3 && std::all_of(atFork.begin(), atFork.end(), [&](std::int32_t j) { return j == atFork[0]; }), "one junction at (49108.2, -20364.6) joins " + std::to_string(forkPieces) + " pieces");
	test::require(byId(net, "1601-Newwworld/15")->start == atFork[0], "1601's stacked run starts at the fork junction");
	bool tagged = false;
	for (const Road& r : net.roads())
		tagged = tagged || (!r.origin.empty() && (r.origin.back() & 0xff000000u) == kOriginGenerated);
	test::require(tagged, "markers the generated file made carry its origin");

	// A far order from 1601 north of the fork to 1886F south of it: the plain network goes out to 46403.5,-23984.8 (junction 2044) and back; the
	// normalized one turns at the fork.
	const double fromX = 49084.0, fromZ = -20077.0; // 1601 #14
	const double toX = 48744.7, toZ = -23829.6;     // 1886F #6
	// Factor 0 (road preference 1: the road's length costs nothing in the use test) so the plain network takes the route at all: it walks out and back.
	const auto before = plain.route(fromX, fromZ, toX, toZ, 0.0);
	const auto after = net.route(fromX, fromZ, toX, toZ, 0.0);
	test::require(!before.empty() && minX(before) < 46500.0, "the plain network's route goes out to junction 2044 (x " + std::to_string(before.empty() ? 0.0 : minX(before)) + ") and back");
	test::require(!after.empty() && minX(after) > 48000.0, "the normalized route turns at the fork (lowest x " + std::to_string(after.empty() ? 0.0 : minX(after)) + ")");
	test::require(plain.route(fromX, fromZ, toX, toZ, RoadNetwork::kDefaultFactor).empty() && !net.route(fromX, fromZ, toX, toZ, RoadNetwork::kDefaultFactor).empty(),
		"at the default factor the out-and-back fails the use test (no road route); the normalized road passes it");
	bool onRoute = false;
	for (const Marker& m : after)
		onRoute = onRoute || std::hypot(m.x - 49108.2, m.z + 20364.6) < 1.0;
	test::require(onRoute, "the route passes the fork marker");

	// A hand veto of the share_run row puts 1886F's copy back; the split stays.
	const std::string vetoFile = "kworld_road_fixups_v2_" + std::to_string(::getpid()) + ".tsv";
	Cleanup cleanup{vetoFile};
	std::ofstream(vetoFile, std::ios::binary) << kHead2 << "1886-Newww Fixes\tveto\t0\tshare_run\t1601-Newwworld\t18\t\tok\tkeep the copy\n";
	const RoadNetwork vetoed = RoadNetwork::load(KENSHI_DATA, vetoFile, generated);
	test::require(byId(vetoed, "1886-Newww Fixes/0") != nullptr, "a hand veto of the share_run brings 1886F's copy back");

	// A data-stamp mismatch skips the generated file, once, naming the tool.
	const std::string stale = vetoFile + ".stale";
	Cleanup cleanupStale{stale};
	{
		std::ifstream in(generated, std::ios::binary);
		std::ostringstream text;
		text << in.rdbuf();
		std::string body = text.str();
		const std::size_t at = body.find("# data-stamp ") + 13;
		body[at] = body[at] == '0' ? '1' : '0';
		std::ofstream(stale, std::ios::binary) << body;
	}
	std::ostringstream captured;
	std::streambuf* was = std::cerr.rdbuf(captured.rdbuf());
	const RoadNetwork skipped = RoadNetwork::load(KENSHI_DATA, "", stale);
	const RoadNetwork skippedAgain = RoadNetwork::load(KENSHI_DATA, "", stale);
	std::cerr.rdbuf(was);
	const std::string log = captured.str();
	const std::size_t first = log.find("data stamp"), other = log.find("data stamp", first + 1);
	test::require(first != std::string::npos && other == std::string::npos, "a stamp mismatch warns once for two loads: " + log.substr(0, 300));
	test::require(log.find("kroads_normalize") != std::string::npos && log.find("SKIPPED") != std::string::npos, "the warning names the tool and says the file is skipped");
	test::require(skipped.roads().size() == plain.roads().size() && byId(skipped, "1601-Newwworld") && byId(skippedAgain, "1601-Newwworld"), "a mismatched generated file leaves the roads as the game has them");
}

} // namespace

int main()
{
	try
	{
		format();
		synthetic();
		install();
		std::cout << "kworld_road_fixups_v2: ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "kworld_road_fixups_v2: " << e.what() << "\n";
		return 1;
	}
}
