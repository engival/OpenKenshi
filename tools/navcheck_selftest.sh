#!/bin/sh
# Test of the whole-world navmesh check on two hand-made trees (ctest ksim_navcheck_trees, kenshi-k16.7.329): the reader, tools/navcheck.sh and
# the report together, data-free (an empty shipped-tile directory: every zone "noship", our own figures only).
# Usage: tools/navcheck_selftest.sh BUILD_DIR      (knav_navcheck and knav_navcheck_trees in it)
here="$(cd "$(dirname "$0")/.." && pwd)"
tmp="$(mktemp -d "$1/navcheck_selftest.XXXXXX")" || exit 1
trap 'rm -rf -- "$1/navcheck_selftest.${tmp##*navcheck_selftest.}"' EXIT
fail() { echo "navcheck_selftest: $1" >&2; exit 1; }
"$1/knav_navcheck_trees" "$tmp/trees" || fail "the trees were not made"
mkdir "$tmp/noship"
printf 'ratchet\topen_edges\t*\tabs=0\t\nratchet\tcomps\t*\tabs=0\t\nratchet\tours\tworld\trel=0.1\t\nabs\tours\t20,32\tmin=500,max=520\t\nabs\tfold_pairs\t*\tmax=0\t\n' > "$tmp/thr.tsv"
export NAVCHECK_BIN="$1/knav_navcheck" NAVCHECK_OUT="$tmp/out" NAVCHECK_NAVTILES="$tmp/noship" NAVCHECK_THRESHOLDS="$tmp/thr.tsv" NAVCHECK_JOBS=2
a="$tmp/trees/wA_test"; b="$tmp/trees/wB_test"
# a tree against itself passes; its rows hold the hand-made figures
"$here/tools/navcheck.sh" "$a" "$a" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on A vs A"; }
[ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: PASS" ] || fail "A vs A: $(cat "$tmp/out/wA_test/verdict.txt")"
col() { awk -F'\t' -v c="$2" -v x="$3" 'NR==1{for(i=1;i<=NF;i++)if($i==c)n=i} $1==x&&$2==32{print $n}' "$1/report.tsv"; }
[ "$(col "$tmp/out/wA_test" ours 20)" = 512 ] || fail "A 20,32 area $(col "$tmp/out/wA_test" ours 20), want 512"
[ "$(col "$tmp/out/wA_test" comps 20)" = 1 ] || fail "A 20,32 components $(col "$tmp/out/wA_test" comps 20), want 1"
[ "$(col "$tmp/out/wA_test" state 21)" = noship ] || fail "A 21,32 state $(col "$tmp/out/wA_test" state 21), want noship"
# B against A: the wall opens the shared edge and splits the zone (two ratchet rows), and zone 21,32 is gone; the world row sees the lost area
"$here/tools/navcheck.sh" "$b" "$a" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on B vs A"; }
[ "$(cat "$tmp/out/wB_test/verdict.txt")" = "NAVCHECK wB: FAIL (2 zones worse)" ] || fail "B vs A: $(cat "$tmp/out/wB_test/verdict.txt")"
[ "$(col "$tmp/out/wB_test" open_edges 20)" = 1 ] || fail "B 20,32 open edges $(col "$tmp/out/wB_test" open_edges 20), want 1"
grep -q 'open_edges 1 vs baseline 0' "$tmp/out/wB_test/report.tsv" || fail "B: no open_edges reason"
grep -q 'comps 2 vs baseline 1' "$tmp/out/wB_test/report.tsv" || fail "B: no comps reason"
grep -q 'state no row (baseline noship)' "$tmp/out/wB_test/report.tsv" || fail "B: the zone baked before and gone now is not worse"
# A against B: nothing is worse (a zone the baseline did not bake has no ratchet), the absolute rows hold
"$here/tools/navcheck.sh" "$a" "$b" > "$tmp/log" 2>&1 || { cat "$tmp/log" >&2; fail "navcheck.sh failed on A vs B"; }
[ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: PASS" ] || fail "A vs B: $(cat "$tmp/out/wA_test/verdict.txt")"
# an absolute row outside its limits fails, and an except row lets the zone off
printf 'abs\tcomps\t*\tmax=0\t\n' >> "$tmp/thr.tsv"
"$here/tools/navcheck.sh" "$a" > "$tmp/log" 2>&1; [ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: FAIL (2 zones worse)" ] || fail "abs row: $(cat "$tmp/out/wA_test/verdict.txt")"
printf 'except\tcomps\t20,32 21,32\t\tkenshi-test\n' >> "$tmp/thr.tsv"
"$here/tools/navcheck.sh" "$a" > "$tmp/log" 2>&1; [ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: PASS" ] || fail "except row: $(cat "$tmp/out/wA_test/verdict.txt")"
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
printf 'abs\troutes_bad\tworld\tmax=1\t\nratchet\troutes_bad\tworld\tabs=0\t\n' >> "$tmp/thr.tsv"
export NAVCHECK_ROUTES="$tmp/routes.tsv"
"$here/tools/navcheck.sh" "$a" > "$tmp/log" 2>&1; grep -q 'Named routes.*3, 2 break' "$tmp/out/wA_test/summary.md" || { cat "$tmp/log" >&2; fail "A: the report's route line: $(grep Named "$tmp/out/wA_test/summary.md")"; }
[ "$(cat "$tmp/out/wA_test/verdict.txt")" = "NAVCHECK wA: FAIL (0 zones worse)" ] || fail "A routes_bad 2 > max 1: $(cat "$tmp/out/wA_test/verdict.txt")"
# A (square passes) against B (square fails): fine; B against A: the square route passed on the baseline and fails now
"$here/tools/navcheck.sh" "$b" "$a" > "$tmp/log" 2>&1; grep -q 'route square (open doors, expect route): passed on the baseline' "$tmp/out/wB_test/summary.md" || fail "B vs A: no route regression line"
echo "navcheck_selftest: ok"
