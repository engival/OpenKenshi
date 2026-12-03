#pragma once

// The road fixup table (docs/formats/ROAD_FIXUPS.md; v1 kenshi-k16.6.713, v2 kenshi-k16.6.718): a user-made data fix (hand file) or the offline
// normalization (generated file, kroads_normalize) applied over the game's ROAD markers at RoadNetwork::load. One code path for the sim and the
// client's world editor: parse -> rows, apply -> patched roads + a result per row, write -> text (deterministic, so diffs stay readable).

#include "kworld/roads.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kworld {

// Declaration order is the writer's op order (v2: merge_node, split_at, share_run, reconnect_end, then the v1 ops, then veto).
enum class FixupOp { MergeNode, SplitAt, ShareRun, ReconnectEnd, Move, Insert, Delete, Mark, Veto };

const char* fixupOpName(FixupOp op);
// The junction id a split gets when its row names none: derived from the node's position (xz to 0.01), never allocated, so it is the same
// in every regeneration and for every road meeting at the node. Always has bit 30 set (game ids are small).
std::int32_t derivedJunction(double x, double z);

struct RoadFixup
{
	std::string road;           // the ROAD record's string id
	FixupOp op = FixupOp::Mark;
	int index = -1;             // marker index in the list the file addresses; -1 = none (a mark row of the whole road, a reconnect_end). Insert: after this marker.
	double x = 0.0, y = 0.0, z = 0.0; // move / insert / merge_node (x z) / split_at (a point on segment `index`)
	bool hasPos = false;        // split_at: x y z present (a point on a segment) rather than a marker
	// v2 ops (docs/formats/ROAD_FIXUPS.md has each op's columns):
	std::string roadB;          // merge_node: the second marker's road; share_run: the road keeping the run; veto: the vetoed row's roadB
	int indexB = -1;            // ... its marker (share_run: its run start)
	int indexEnd = -1;          // share_run: the run's last marker in `road`
	int indexBEnd = -1;         // share_run: the run's other end in roadB
	bool reversed = false;      // share_run: roadB's run goes the other way
	bool hasJunction = false, hasJunctionEnd = false;
	std::int32_t junction = 0, junctionEnd = 0; // split_at: the junction id; share_run: at the run's start / end; reconnect_end: the new id
	int end = -1;               // reconnect_end / veto of one: 0 = start, 1 = end
	FixupOp vetoed = FixupOp::Mark; // veto: the op of the generated row it cancels
	int line = 0;               // the row's line in its file (0 for a row made in memory)
	bool hasOld = false;        // old_x / old_z present: the guard
	double oldX = 0.0, oldZ = 0.0;
	std::string status;         // ok / unsure / bad
	std::string note;
};

struct RoadFixupTable
{
	int version = 1;
	// Generated file header (kroads_normalize): `# data-stamp <hex>`, `# tool <name> <version>`, one `# layer <name> <size>` per layer. Empty = none.
	std::string dataStamp, tool;
	std::vector<std::pair<std::string, std::uint64_t>> layers;
	std::vector<std::string> comments; // written as `# ...` lines after the header (what the tool listed but did not emit)
	std::vector<RoadFixup> rows;
	std::vector<std::string> errors; // the rows that did not parse ("road fixups: line N: ..."): skipped, the rest apply
};

struct RoadFixupResult
{
	bool applied = false;       // false: skipped; `why` says why
	std::string why;
	RoadNetwork::Marker before; // the marker before / after (move; insert: after only)
	RoadNetwork::Marker after;
	double lengthBefore = 0.0;  // the road's length before / after this row
	double lengthAfter = 0.0;
	int pieces = 0;             // split_at / share_run: roads this road became (0 = not split)
};

// Where a marker came from, in RoadNetwork::Road::origin: 0 = the game data, else (file << 24 | line): file 1 = the generated file, 2 = the hand file.
constexpr std::uint32_t kOriginGenerated = 1u << 24, kOriginHand = 2u << 24;

// Throws kworld::Error on a missing or newer version line (version 1 and 2 are read; a v2 op in a version 1 file is a bad row) (the whole file is then unusable). A malformed row, an unknown op or status is skipped and
// reported in `errors` with its line.
RoadFixupTable parseRoadFixups(std::string_view text);

// Applies the rows to `roads` (in place); rows refer to the original marker indices, so they are independent and order-free. A guard mismatch,
// an unknown road, an index out of range, a second edit of one marker or a delete of a road's end marker skips that row. The result vector
// matches `rows` one to one. A patched road keeps its original markers, and its length is rescaled to the new polyline (stored x new / old).
std::vector<RoadFixupResult> applyRoadFixups(std::vector<RoadNetwork::Road>& roads, const std::vector<RoadFixup>& rows);

// The v2 apply (A1: the one code path): the generated table (may be null) is applied first, then the hand table, whose rows address the network
// the generated rows made (derived sids `<sid>/<i>`, marker indices after the normalization). A hand `veto` row cancels the generated row it names; one
// that names none is a loud per-row error. Every marker the rows made or moved carries its origin tag (kOriginGenerated / kOriginHand | line).
struct RoadFixupApplied
{
	std::vector<RoadFixupResult> generated, hand;
};
RoadFixupApplied applyRoadFixupTables(std::vector<RoadNetwork::Road>& roads, const RoadFixupTable* generated, const RoadFixupTable* hand);

// Sorted by road id, then index (rows of one index keep their order), %.2f coordinates, tabs and newlines in notes as spaces.
std::string writeRoadFixups(const RoadFixupTable& table);

// The FNV-1a 64 of the file's bytes when it has at least one row, else 0 (absent, header only or unusable: no table).
std::uint64_t roadFixupsHash(std::string_view path);

// `dataHash` with the table's hash mixed in (unchanged when roadFixupsHash is 0): a save taken with another table differs.
std::uint64_t foldRoadFixups(std::uint64_t dataHash, std::string_view path);

// A shipped fixup table (data/fixups/<file>): $envName when set (empty = none), else simdata/fixups/<file> beside the executable (the
// install tree), else sourceDefault (the source tree's copy, nullptr = none) when it exists, else empty.
std::string fixupFilePath(const char* envName, const char* file, const char* sourceDefault);

// $KSIM_ROAD_FIXUPS (or simdata/fixups/ beside the exe), else the source tree's data/fixups/roads.tsv when it exists, else empty.
std::string defaultRoadFixupsPath();
// $KSIM_ROAD_NORMALIZED (or simdata/fixups/ beside the exe), else the source tree's data/fixups/roads_normalized.tsv (kroads_normalize) when it exists, else empty.
std::string defaultRoadNormalizedPath();

} // namespace kworld
