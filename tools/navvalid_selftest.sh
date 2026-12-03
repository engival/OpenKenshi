#!/bin/sh
case "${1:-}" in -h|--help) echo "usage: ${0##*/} BUILD_DIR"; sed -n '2,4{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac
# Test of knav_navvalid on a hand-made six-square town (ctest knav_navvalid, kenshi-k16.7.457): a sealed tree passes every rule, a tree whose gate
# is plain ground fails the sealing rules (exit 1, NEW rows), and the same failures listed in a known file pass (exit 0, status known).
# Usage: tools/navvalid_selftest.sh BUILD_DIR      (knav_navvalid and knav_navvalid_fixture in it)
tmp="$(mktemp -d "$1/navvalid_selftest.XXXXXX")" || exit 1
trap 'rm -rf -- "$1/navvalid_selftest.${tmp##*navvalid_selftest.}"' EXIT
T="$(printf '\t')"
fail() { echo "navvalid_selftest: $1" >&2; exit 1; }
"$1/knav_navvalid_fixture" "$tmp" || fail "no fixture"
: > "$tmp/none.tsv"
run() { "$1/knav_navvalid" "$tmp/$2" "$tmp/reviewed.tsv" "$tmp/generated.tsv" "$3" t1 > "$tmp/out" 2> "$tmp/err"; }
run "$1" tree_sealed "$tmp/none.tsv"; rc=$?
[ $rc = 0 ] || { cat "$tmp/err" >&2; fail "sealed tree: exit $rc, want 0"; }
grep -q '^F' "$tmp/out" && fail "sealed tree has failed cases"
for rule in door_on_mesh edge_two_way gate_point_snap gate_out_reaches_door door_to_door door_to_gate_out gate_out_to_door; do
	grep -q "^S.${T}[0-9]${T}$rule" "$tmp/out" || grep -q "$rule" "$tmp/out" || fail "no summary row for $rule"
done
grep -E "^S${T}2${T}door_to_door${T}t1${T}2${T}0" "$tmp/out" >/dev/null || fail "door_to_door should be 2 cases, 0 failed: $(grep door_to_door "$tmp/out")"
grep -E "^S${T}2${T}gate_out_to_door${T}t1${T}2${T}0" "$tmp/out" >/dev/null || fail "gate_out_to_door should be 2 cases, 0 failed"
run "$1" tree_leak "$tmp/none.tsv"; rc=$?
[ $rc = 1 ] || fail "leak tree: exit $rc, want 1"
[ "$(grep -cE "^F${T}NEW${T}2${T}(door_to_gate_out|gate_out_to_door)" "$tmp/out")" = 4 ] || fail "leak tree: want 4 sealing rows: $(grep '^F' "$tmp/out")"
grep -E "^F${T}NEW${T}2${T}door_to_door" "$tmp/out" && fail "leak tree: the doors still reach each other"
# the same failures, listed
grep '^F' "$tmp/out" | awk -F'\t' '{print $3 ":" $4 ":" $5 ":" $6 ":" $7 ":" $8 "\tkenshi-bug\tfixture"}' > "$tmp/known.tsv"
run "$1" tree_leak "$tmp/known.tsv"; rc=$?
[ $rc = 0 ] || fail "listed leak: exit $rc, want 0"
[ "$(grep -cE "^F${T}known" "$tmp/out")" = 5 ] || fail "listed leak: want 5 known rows"
# a listed case that passes is reported
printf '2:door_to_door:t1:b1#x:b2:gates_shut\tkenshi-bug\tgone\n' > "$tmp/gone.tsv"
run "$1" tree_sealed "$tmp/gone.tsv"
grep -E "^F${T}FIXED" "$tmp/out" >/dev/null || fail "a listed case that passes is not reported"
echo "navvalid_selftest: ok"
