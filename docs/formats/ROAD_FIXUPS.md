# Road fixup table (format v1, v2)

A user-made data fix over the game's ROAD markers: the original walks the broken data (the Hub spike of `424-Newwworld` marker 3, kenshi-rwh.300),
we patch it. The game's files are never edited. Agreed on kenshi-k16.6.713 (ksim + client); loader kenshi-k16.6.712; the client's in-world editor
(kenshi-k16.2.513) writes the rows. Code: `kworld/roadfixups.hpp` (`parseRoadFixups`, `applyRoadFixups`, `writeRoadFixups`): the sim and the editor
share it, so what the user sees is what the sim walks. Test `ksim_road_fixups`.

**File:** `data/fixups/roads.tsv` (source tree; `kworld::defaultRoadFixupsPath()` = `$KSIM_ROAD_FIXUPS`, else that file). `RoadNetwork::load(dataDir, fixupsPath)`
takes the path explicitly (empty = no table). The file ships with the header only; the editor writes the rows.

**Text:** UTF-8 TSV. `#` lines are comments, except the first, which must be `# kenshi-road-fixups 1`. Then the header row, then one row per edit:

| column | meaning |
|---|---|
| `road` | the ROAD record's string id (`424-Newwworld`) |
| `op` | `move`, `insert`, `delete`, `mark` |
| `index` | the marker's index in the road **as the game data loads it** (hex-key order). Empty only on a `mark` row: the whole road |
| `x y z` | the new position (world units): `move`, `insert`. Empty otherwise |
| `old_x old_z` | the original marker's xz, the guard: required on `move` / `delete`, optional on `mark` |
| `status` | `ok` / `unsure` / `bad`: the reviewer's mark |
| `note` | free text (optional last column) |

**Rules.** Indices always refer to the original list, so rows are independent and order-free. At most one `move`/`delete` per original marker (a second is
skipped). `insert` puts a new marker after original marker `index` (not after the last); several inserts after one index keep file order. A road's first and
last markers may move but not be deleted. `mark` changes nothing in the sim. Reconnecting an end to another junction is `reconnect_end` (v2).

**Apply.** A guard mismatch (xz off by more than 0.5 u), an unknown road, an index out of range or a rule break skips that row with a warning; the rest apply. A
malformed row (unknown op or status, bad number) is skipped and reported with its line (`RoadFixupTable::errors`); a missing or newer version line, a bad header or an
unreadable file makes `load` log a loud warning naming the file and load the roads UNPATCHED. A bad table never takes routing down or stops the server. A patched road
keeps its `original` markers and has `patched = true`; its stored `length` is rescaled by (new polyline / old polyline). Each applied row is logged once on
stderr: road, marker, before -> after, road length before -> after. `Road` also carries `sid` and `hidden`.

**Hash.** `foldRoadFixups` folds a table with at least one row (FNV-1a 64 of the bytes) into a data hash; a header-only table leaves it unchanged. The
server does **not** fold the tables into its world data hash (since kenshi-k16.6.718): the client's simlink hello sends the load-order hash alone, so a folded
server hash refused every client once a table had rows, and the navmesh cache is keyed on the load order. Flagging a client with another table waits on the
client folding the same tables (kenshi-dmad1); the navmesh key stays the load order either way.

**Writer.** Deterministic: rows sorted by road id, then index (a road-level `mark` first; ties keep their order), `%.2f` coordinates, tabs and newlines in notes
written as spaces.

## Format v2 (kenshi-k16.6.718; agreed on kenshi-k16.6.717, amendments B1-B8)

v2 adds the ops the offline normalization needs and a second, **generated** file. A v1 file stays valid (a v2 parser reads both; a v2 op in a v1 file is a bad row).
Code: the same `parseRoadFixups` / `applyRoadFixupTables` / `writeRoadFixups`; the loader `RoadNetwork::load(dataDir, handPath, generatedPath)`. Test `kworld_road_fixups_v2`.

**Two files.** `data/fixups/roads_normalized.tsv` is written only by `kroads_normalize --emit` (never by the editor): it normalizes the road network (repeated
points, stacked runs, T-touches). `data/fixups/roads.tsv` is the hand file (the editor's). The loader applies the generated file first, then the hand file, whose rows
address the network the generated rows made. **Nothing is normalized at launch**; regenerate with `kroads_normalize --emit [DATA_DIR] data/fixups/roads_normalized.tsv`
(`kworld_road_fixups_v2` fails when the committed file is not what the tool emits now). Both default paths: `kworld::defaultRoadNormalizedPath()` (`$KSIM_ROAD_NORMALIZED`,
else the source tree's file), `defaultRoadFixupsPath()`. Neither folds into the server's world data hash yet ("Hash" above).

**Header (B1).** Line 1 `# kenshi-road-fixups 2`. A generated file then has `# data-stamp <hex16>`, `# tool kroads_normalize <version>`, one `# layer <name> <size>` per road-bearing
leveldata layer, free `# ...` comment lines (what the tool listed but did not emit: crossings, runs it could not express, the counts), then the header row. The stamp is FNV-1a 64
over (layer name, 0, size, content hash) of every layer's `leveldata.level` in load order (`kworld::roadInputStamp`). **A stamp that is not the loaded data's** (a mod adding
roads) skips the generated file only, with one warning per process naming the tool; the hand file still applies. A hand file needs no stamp.

**Rows, v2 (B6).** TSV, columns `road`, `op`, `index`, then the op's own columns, then `status`, then `note` (optional). `road` is the string id, or a derived piece id (below). The
writer sorts by group (merge_node, split_at, share_run, reconnect_end, the v1 ops, veto), then road, then index; `%.2f`; tabs and newlines in notes become spaces. A row whose column
count or content does not match its op is a parse error for that row only.

| op | index | op columns | meaning |
|---|---|---|---|
| `move` `insert` `delete` `mark` | as v1 | `x y z old_x old_z` | v1, unchanged |
| `merge_node` | marker of `road` | `road_b index_b x z` | the marker of `road_b` snaps to (x z) (its y stays); `road`'s marker is the node's anchor and must be at (x z) (guard 0.5 u); `road_b`'s within 150 u |
| `split_at` | marker, or segment | `x y z junction` | marker (x y z empty): the road is cut there into two. Segment (x y z given): a new marker is inserted on the segment after `index` and the road cut there. `junction` empty = `derivedJunction(x, z)` of the marker's final position. A road's end marker is already a junction: a no-op |
| `share_run` | `j0` (first marker of the run in `road`) | `index_end road_b index_b index_b_end rev junction junction_end` | `road`'s markers `j0..index_end` are the same nodes as `road_b`'s `index_b..index_b_end` (`rev` 1: the other way). `road` is cut at both ends (the two junction ids; empty = derived) and the pieces between them are dropped: `road_b`'s pieces carry the run. Guard: both run ends within 150 u of `road_b`'s polyline (`index_b`, `index_b_end` must exist; they only say which markers) |
| `reconnect_end` | empty | `end junction` | `end` is `start` or `end`: the road's end (its first / last piece) is junction `junction`. Covers kenshi-dkh3 |
| `veto` | the vetoed row's index (empty for reconnect_end) | `vetoed_op road_b index_b end` | hand file only: the generated row with the same key (op, road, index[, road_b, index_b][, end]) is skipped (its result says "vetoed by hand row N"). A veto naming no generated row is a loud per-row error. A generated file never contains one |

**Addressing.** All rows of one file address the list as that file finds it, so they are independent and order-free (v1's rule). The hand file's `road` and `index` address the **post-normalization**
network. A road cut by rows becomes pieces with derived string ids (B2): `<sid>/<i>`, `i` = the first marker of the piece in the original list; a piece that starts at a point a `split_at`
inserted is `<sid>/<s>+<t>` (segment `s`, `t` in thousandths along it). A road that is not cut keeps its id. Junction ids a row does not name are derived from the node's position
(`0x40000000 | hash(xz to 0.01)`): the same for every road meeting there and in every regeneration; nothing is allocated, so allocation order never changes an id. A hand row's guard
(`old_x old_z`) that misses after a regeneration skips that row loudly (stderr, and the row's result); it is never re-matched. A piece's stored length is the road's length times the piece's
share of the polyline.

**Origin (B7).** `RoadNetwork::Road::origin` is parallel to `markers` (empty = all from the game data): 0 = the game data, else `(file << 24) | line`, file 1 = the generated file, 2 = the hand file
(`kOriginGenerated`, `kOriginHand`). A moved, inserted or cut marker carries the row that made it. `Road::original` keeps the game's markers of a road whose geometry rows applied (a cut road's pieces do not).

**What the generator emits** (`kworld::emitNormalizedFixups`; zone 25 u as `roads_normalize.hpp`): markers within 50 u of each other (cross-road or not) are one node: the lowest
marker anchors it (`merge_node` for the others), every interior marker of it is a `split_at` and every road end in it a `reconnect_end` to the node's junction (the lowest existing end id, else a derived
one; the file's header comment counts the nodes that join two distinct ids). A marker within 25 u of another road's segment middle (a T): a `split_at` point on that segment and a `move` of the touching marker onto it.
Consecutive markers of one road in one node: the later is a `delete`. A run of two or more shared nodes: a `share_run` dropping the later road's copy (trimmed to whole markers). **Crossings are never
joined** and near misses are ignored (both listed in comments).

## Deviation from the original

Normalization (v2, the generated file) is a user direction (kenshi-k16.6.715), not the original's behaviour. The original joins roads **only by junction id** (kenshi-rwh.305, static): no merge, T-split or crossing join at load
or in the A*, and the follower walks out to a shared junction and back along stacked markers. So where a repeated point or a T-touch joins roads that share no id in the game data, our routes turn where the original's cannot
(26 mid-span T-touches without a junction in vanilla; the stacked 1601/1886F fork). The live walk across that fork (kenshi-rwh.306) used one navmesh plan and never the roads, so the original's walked path there does not show the
out-and-back either; a T or crossing walk is untried there (unknown). Crossings stay unjoined for that reason.

## Deviation from the original (hand rows)

A data fix the user makes, not the original's behaviour: the original follows the broken marker (a 3 km out-and-back into the Hub from `424-Newwworld` #3).
With rows in the table the sim's road routes differ from the original's there. Listed in `docs/reference/PATHFINDING_STATIC.md` section 2, item 8.
