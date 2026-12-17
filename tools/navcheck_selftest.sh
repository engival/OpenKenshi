#!/bin/sh
case "${1:-}" in -h|--help) echo "usage: ${0##*/} [args]"; sed -n '2,9{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# Test of the whole-world navmesh check on two hand-made trees (ctest ksim_navcheck_trees, kenshi-k16.7.329): the reader, tools/navcheck.sh and
# the report together, data-free (an empty shipped-tile directory: every zone "noship", our own figures only).
# Usage: tools/navcheck_selftest.sh BUILD_DIR      (knav_navcheck and knav_navcheck_trees in it)
here="$(cd "$(dirname "$0")/.." && pwd)"
tmp="$(mktemp -d "$1/navcheck_selftest.XXXXXX")" || exit 1
trap 'rm -rf -- "$1/navcheck_selftest.${tmp##*navcheck_selftest.}"' EXIT
fail() { echo "navcheck_selftest: $1" >&2; exit 1; }
"$1/knav_navcheck_trees" "$tmp/trees" || fail "the trees were not made"
mkdir "$tmp/noship"
printf 'ratchet\topen_edges\t*\tabs=0\t\nratchet\tcomps\t*\tabs=0\t\nratchet\tours\tworld\trel=0.1\t\nabs\tours\t20,32\tmin=500,max=520\t\nabs\tfold_pairs\t*\tmax=0\t\ngate\topen_edges\t*\t\ngate\tcomps\t*\t\ngate\tfold_pairs\tfootprint\t\n' > "$tmp/thr.tsv"
export NAVCHECK_BIN="$1/knav_navcheck" NAVCHECK_OUT="$tmp/out" NAVCHECK_NAVTILES="$tmp/noship" NAVCHECK_THRESHOLDS="$tmp/thr.tsv" NAVCHECK_JOBS=2
a="$tmp/trees/wA_test"; b="$tmp/trees/wB_test"
# a tree against itself passes; its rows hold the hand-made figures
"$here/tools/navcheck.sh" "$a" "$a" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on A vs A"; }
[ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: PASS (no footprint)" ] || fail "A vs A: $(cat "$tmp/out/wA_test/verdict.txt")"
col() { awk -F'\t' -v c="$2" -v x="$3" 'NR==1{for(i=1;i<=NF;i++)if($i==c)n=i} $1==x&&$2==32{print $n}' "$1/report.tsv"; }
[ "$(col "$tmp/out/wA_test" ours 20)" = 512 ] || fail "A 20,32 area $(col "$tmp/out/wA_test" ours 20), want 512"
[ "$(col "$tmp/out/wA_test" comps 20)" = 1 ] || fail "A 20,32 components $(col "$tmp/out/wA_test" comps 20), want 1"
[ "$(col "$tmp/out/wA_test" state 21)" = noship ] || fail "A 21,32 state $(col "$tmp/out/wA_test" state 21), want noship"
# B against A: the wall opens the shared edge and splits the zone (two ratchet rows), and zone 21,32 is gone; the world row sees the lost area
"$here/tools/navcheck.sh" "$b" "$a" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on B vs A"; }
[ "$(cat "$tmp/out/wB_test/verdict.txt")" = "NAVCHECK wB: FAIL (2 gate zones, 0 gate world rows) (no footprint)" ] || fail "B vs A: $(cat "$tmp/out/wB_test/verdict.txt")"
[ "$(col "$tmp/out/wB_test" open_edges 20)" = 1 ] || fail "B 20,32 open edges $(col "$tmp/out/wB_test" open_edges 20), want 1"
grep -q 'open_edges 1 vs baseline 0' "$tmp/out/wB_test/report.tsv" || fail "B: no open_edges reason"
grep -q 'comps 2 vs baseline 1' "$tmp/out/wB_test/report.tsv" || fail "B: no comps reason"
grep -q 'state no row (baseline noship)' "$tmp/out/wB_test/report.tsv" || fail "B: the zone baked before and gone now is not worse"
# the footprint (kenshi-k16.7.736): open_edges and comps gate in the footprint only. B vs A, footprint 20,32 (the wall's zone): its two rows gate, plus the lost zone 21,32 (always a gate);
# footprint 21,32: 20,32 is outside, its rows are INFO, only the lost zone gates, and 20,32 is listed as moved outside the footprint. Without a footprint the rows are INFO (the lost zone gates).
printf 'ratchet\topen_edges\t*\tabs=0\t\nratchet\tcomps\t*\tabs=0\t\ngate\topen_edges\tfootprint\t\ngate\tcomps\tfootprint\t\n' > "$tmp/thr_fp.tsv"
fp() { NAVCHECK_THRESHOLDS="$tmp/thr_fp.tsv" NAVCHECK_FOOTPRINT="$1" "$here/tools/navcheck.sh" "$b" "$a" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on B vs A, footprint '$1'"; }; cat "$tmp/out/wB_test/verdict.txt"; }
[ "$(fp 20,32)" = "NAVCHECK wB: FAIL (2 gate zones, 0 gate world rows) (footprint 1 zones)" ] || fail "footprint 20,32: $(fp 20,32)"
grep -q 'GATE: zones worse (2)' "$tmp/out/wB_test/summary.md" && ! grep -q 'moved at all' "$tmp/out/wB_test/summary.md" || fail "footprint 20,32: gate table / non-local list"
[ "$(fp 21,32)" = "NAVCHECK wB: FAIL (1 gate zones, 0 gate world rows) (footprint 1 zones)" ] || fail "footprint 21,32: $(fp 21,32)"
grep -q 'INFO: zones worse' "$tmp/out/wB_test/summary.md" && grep -q 'Zones outside the footprint that moved at all (1)' "$tmp/out/wB_test/summary.md" || fail "footprint 21,32: no INFO table or non-local list"
awk -F'\t' 'NR==1{for(i=1;i<=NF;i++){if($i=="gate")g=i;if($i=="info")n=i}} $1==20&&$2==32{exit !($g==""&&$n ~ /open_edges 1 vs baseline 0/)}' "$tmp/out/wB_test/report.tsv" || fail "footprint 21,32: 20,32 open_edges is not an info reason only"
[ "$(fp "")" = "NAVCHECK wB: FAIL (1 gate zones, 0 gate world rows) (no footprint)" ] || fail "no footprint: $(fp "")"
# straight corners count on the wall chain (kenshi-k16.7.390): one 32 x 16 u outline as two squares (wG) and as one six-vertex face (wH) holds the same
# two corners on its long walls, and the old in-polygon count (straight_poly) sees them only in the merged face
"$here/tools/navcheck.sh" "$tmp/trees/wG_split" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on G"; }
"$here/tools/navcheck.sh" "$tmp/trees/wH_merged" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on H"; }
[ "$(col "$tmp/out/wG_split" straight 20)" = 2 ] && [ "$(col "$tmp/out/wH_merged" straight 20)" = 2 ] || fail "straight: split $(col "$tmp/out/wG_split" straight 20), merged $(col "$tmp/out/wH_merged" straight 20), want 2 and 2"
[ "$(col "$tmp/out/wG_split" straight_poly 20)" = 0 ] && [ "$(col "$tmp/out/wH_merged" straight_poly 20)" = 2 ] || fail "straight_poly: split $(col "$tmp/out/wG_split" straight_poly 20), merged $(col "$tmp/out/wH_merged" straight_poly 20), want 0 and 2"
# the doodad class (kenshi-k16.7.387): a doodad footprint (a fixed site, x z r name) round the wall. Ground polygons never count as doodad, so the same wall over ground
# is still a FAIL; the wE/wF trees tag the squares as object tops, and there the delta is JUDGE: the zone's rest columns are clean, the delta is in dd_ columns and the
# summary names the doodad; zone 21,32 (gone, no doodad there) still fails.
printf '# x z r name\n-55216\t72\t10\ttestwall\n' > "$tmp/sites.tsv"
NAVCHECK_DOODAD_SITES="$tmp/sites.tsv" "$here/tools/navcheck.sh" "$b" "$a" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on B vs A with a doodad site"; }
[ "$(cat "$tmp/out/wB_test/verdict.txt")" = "NAVCHECK wB: FAIL (2 gate zones, 0 gate world rows) (no footprint)" ] || fail "B vs A, ground inside a doodad footprint: $(cat "$tmp/out/wB_test/verdict.txt")"
[ "$(col "$tmp/out/wB_test" open_edges 20)" = 1 ] && [ "$(col "$tmp/out/wB_test" dd_open_edges 20)" = 0 ] || fail "ground in a footprint: open edges rest $(col "$tmp/out/wB_test" open_edges 20) dd $(col "$tmp/out/wB_test" dd_open_edges 20), want 1 and 0"
e="$tmp/trees/wE_test"; f="$tmp/trees/wF_test"
NAVCHECK_DOODAD_SITES="$tmp/sites.tsv" "$here/tools/navcheck.sh" "$f" "$e" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on F vs E with a doodad site"; }
[ "$(cat "$tmp/out/wF_test/verdict.txt")" = "NAVCHECK wF: FAIL (1 gate zones, 0 gate world rows) (no footprint) (JUDGE 1 doodad zones)" ] || fail "F vs E with the doodad: $(cat "$tmp/out/wF_test/verdict.txt")"
[ "$(col "$tmp/out/wF_test" open_edges 20)" = 0 ] && [ "$(col "$tmp/out/wF_test" dd_open_edges 20)" = 1 ] || fail "doodad: open edges rest $(col "$tmp/out/wF_test" open_edges 20) dd $(col "$tmp/out/wF_test" dd_open_edges 20), want 0 and 1"
[ "$(col "$tmp/out/wF_test" comps 20)" = 1 ] && [ "$(col "$tmp/out/wF_test" dd_comps 20)" = 1 ] || fail "doodad: components rest $(col "$tmp/out/wF_test" comps 20) dd $(col "$tmp/out/wF_test" dd_comps 20), want 1 and 1"
grep -q 'JUDGE: doodad counts worse (1 zones)' "$tmp/out/wF_test/summary.md" && grep -q 'site testwall' "$tmp/out/wF_test/summary.md" || fail "doodad: no JUDGE section naming the site"
grep -q '[^_]open_edges 1 vs baseline 0' "$tmp/out/wF_test/report.tsv" && fail "doodad: the doodad-only delta is still a failure reason"
# a world sanity row on the doodad sums still fails a class-wide jump
printf 'ratchet\tdd_open_edges\tworld\tabs=0\t\n' >> "$tmp/thr.tsv"
NAVCHECK_DOODAD_SITES="$tmp/sites.tsv" "$here/tools/navcheck.sh" "$f" "$e" > "$tmp/log" 2>&1
grep -q 'world dd_open_edges 1 vs baseline 0' "$tmp/out/wF_test/summary.md" || fail "doodad: the world sanity row did not fire"
sed -i '$d' "$tmp/thr.tsv"
# the interior fold class (kenshi-ffmi.53, kenshi-k16.7.505): an interior x top fold pair under 0.3 u2 is counted apart (fold_int), every other fold still counts in fold_pairs / fold_area
for t in wI_foldint_small wI_foldint_big wI_foldgnd_small; do "$here/tools/navcheck.sh" "$tmp/trees/$t" > "$tmp/log" 2>&1; done
[ "$(col "$tmp/out/wI_foldint_small" fold_int 20)" = 1 ] && [ "$(col "$tmp/out/wI_foldint_small" fold_pairs 20)" = 0 ] || fail "interior fold 0.25 u2: fold_int $(col "$tmp/out/wI_foldint_small" fold_int 20) fold_pairs $(col "$tmp/out/wI_foldint_small" fold_pairs 20), want 1 and 0"
[ "$(col "$tmp/out/wI_foldint_big" fold_int 20)" = 0 ] && [ "$(col "$tmp/out/wI_foldint_big" fold_pairs 20)" = 1 ] || fail "interior fold 0.5 u2: fold_int $(col "$tmp/out/wI_foldint_big" fold_int 20) fold_pairs $(col "$tmp/out/wI_foldint_big" fold_pairs 20), want 0 and 1"
[ "$(col "$tmp/out/wI_foldgnd_small" fold_int 20)" = 0 ] && [ "$(col "$tmp/out/wI_foldgnd_small" fold_pairs 20)" = 1 ] || fail "ground fold 0.25 u2: fold_int $(col "$tmp/out/wI_foldgnd_small" fold_int 20) fold_pairs $(col "$tmp/out/wI_foldgnd_small" fold_pairs 20), want 0 and 1"
grep -q 'interior fold pairs under 0.3 u2' "$tmp/out/wI_foldint_small/summary.md" || fail "the totals line does not name the exempted interior folds"
# A against B: nothing is worse (a zone the baseline did not bake has no ratchet), the absolute rows hold
"$here/tools/navcheck.sh" "$a" "$b" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on A vs B"; }
[ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: PASS (no footprint)" ] || fail "A vs B: $(cat "$tmp/out/wA_test/verdict.txt")"
# an absolute row outside its limits fails, and an except row lets the zone off
printf 'abs\tcomps\t*\tmax=0\t\n' >> "$tmp/thr.tsv"
"$here/tools/navcheck.sh" "$a" > "$tmp/log" 2>&1; [ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: FAIL (2 gate zones, 0 gate world rows) (no footprint)" ] || fail "abs row: $(cat "$tmp/out/wA_test/verdict.txt")"
printf 'except\tcomps\t20,32 21,32\t\tkenshi-test\n' >> "$tmp/thr.tsv"
"$here/tools/navcheck.sh" "$a" > "$tmp/log" 2>&1; [ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: PASS (no footprint)" ] || fail "except row: $(cat "$tmp/out/wA_test/verdict.txt")"
# the named routes (kenshi-k16.7.340): across a zone border on wC_cross, through the shared edge of wA, a wall (wB) that stops it; and through navcheck.sh
printf 'cross\topen\troute\t-50712\t100\t72\t-50664\t100\t72\t4\tzone 20,32 to 21,32\nsquare\topen\troute\t-55224\t100\t72\t-55208\t100\t72\t4\tone zone\noff\topen\troute\t-55224\t100\t72\t-55208\t100\t-900\t4\tgoal off the mesh: no reach\n' > "$tmp/routes.tsv"
res() { awk -F'\t' -v n="$2" '$2==n{print $5}' "$1"; }
"$1/knav_navroutes" "$tmp/trees/wC_cross" "$tmp/routes.tsv" > "$tmp/c.rows" 2> "$tmp/c.err" || fail "the route runner failed on C: $(cat "$tmp/c.err")"
[ "$(res "$tmp/c.rows" cross)" = pass ] || fail "C: the route across the zone border: $(grep '^R.cross' "$tmp/c.rows")"
"$1/knav_navroutes" "$tmp/trees/wA_test" "$tmp/routes.tsv" > "$tmp/a.rows" 2>/dev/null; [ "$(res "$tmp/a.rows" square)" = pass ] || fail "A: the square route: $(grep '^R.square' "$tmp/a.rows")"
[ "$(res "$tmp/a.rows" cross)" = FAIL ] || fail "A: a route into a zone with no file must fail: $(grep '^R.cross' "$tmp/a.rows")"
"$1/knav_navroutes" "$tmp/trees/wB_test" "$tmp/routes.tsv" > "$tmp/b.rows" 2>/dev/null; [ "$(res "$tmp/b.rows" square)" = FAIL ] || fail "B: the wall must stop the square route: $(grep '^R.square' "$tmp/b.rows")"
printf 'wall\tshut\tnone\t-55224\t100\t72\t-55208\t100\t72\t4\tmust fail through the wall\n' > "$tmp/routes2.tsv"
"$1/knav_navroutes" "$tmp/trees/wB_test" "$tmp/routes2.tsv" > "$tmp/b2.rows" 2>/dev/null; [ "$(res "$tmp/b2.rows" wall)" = pass ] || fail "B: a none row through the wall: $(grep '^R.wall' "$tmp/b2.rows")"
grep -q '^#R' "$tmp/b2.rows" || fail "no route header"
# in the report: A's routes (cross has no file: FAIL) count in routes_bad; the baseline B has square failing, so nothing passed-then-failed
printf 'abs\troutes_bad\tworld\tmax=1\t\nratchet\troutes_bad\tworld\tabs=0\t\ngate\troutes_bad\tworld\t\n' >> "$tmp/thr.tsv"
export NAVCHECK_ROUTES="$tmp/routes.tsv"
"$here/tools/navcheck.sh" "$a" > "$tmp/log" 2>&1; grep -q 'Named routes.*3, 2 break' "$tmp/out/wA_test/summary.md" || { cat "$tmp/log" >&2; fail "A: the report's route line: $(grep Named "$tmp/out/wA_test/summary.md")"; }
[ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: FAIL (0 gate zones, 1 gate world rows) (no footprint)" ] || fail "A routes_bad 2 > max 1: $(cat "$tmp/out/wA_test/verdict.txt")"
# A (square passes) against B (square fails): fine; B against A: the square route passed on the baseline and fails now
"$here/tools/navcheck.sh" "$b" "$a" > "$tmp/log" 2>&1; grep -q 'route square (open doors, expect route): passed on the baseline' "$tmp/out/wB_test/summary.md" || fail "B vs A: no route regression line"
# an interactable is judged on the detail triangles, not the outline plane (kenshi-k16.7.392): wN_nonplanar's quad has the fan plane 50 u off the detail
# triangles at the use point (y 125 by the triangles, 175 by the outline). A use at 125 is reached (not none); at 200 it is out of reach by both.
n="$tmp/trees/wN_nonplanar"
printf -- '-55222 125 76 3\n' > "$tmp/use_in.tsv"; printf -- '-55222 200 76 3\n' > "$tmp/use_out.tsv"
NAVCHECK_USE_SITES="$tmp/use_in.tsv" "$here/tools/navcheck.sh" "$n" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on N"; }
[ "$(col "$tmp/out/wN_nonplanar" use_n 20)" = 1 ] && [ "$(col "$tmp/out/wN_nonplanar" use_none 20)" = 0 ] && [ "$(col "$tmp/out/wN_nonplanar" use_island 20)" = 0 ] || fail "N: a use the detail triangles hold: n $(col "$tmp/out/wN_nonplanar" use_n 20) none $(col "$tmp/out/wN_nonplanar" use_none 20)"
NAVCHECK_USE_SITES="$tmp/use_out.tsv" "$here/tools/navcheck.sh" "$n" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on N (out)"; }
[ "$(col "$tmp/out/wN_nonplanar" use_none 20)" = 1 ] || fail "N: a use 75 u above the detail triangles must be none, got $(col "$tmp/out/wN_nonplanar" use_none 20)"
# heightAt against Detour's getPolyHeight (kenshi-k16.7.392): 20 sample points per polygon on every fixture tree, within 0.01 u, and the check really sampled
for t in wA_test wC_cross wH_merged wN_nonplanar; do
	NAVCHECK_HEIGHT_CHECK=1 "$1/knav_navcheck" --navtiles "$tmp/noship" "$tmp/trees/$t" 20 32 21 32 2>&1 >/dev/null | grep HEIGHTCHECK > "$tmp/hc" || fail "$t: no HEIGHTCHECK line"
	awk '{s+=$5;b+=$7}END{exit !(s>0&&b==0)}' "$tmp/hc" || fail "$t: heightAt differs from getPolyHeight: $(cat "$tmp/hc")"
done
echo "navcheck_selftest: ok"
