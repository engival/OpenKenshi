#!/bin/bash
# Runs on the runtime mesh (the server's shipped navtiles + patch cache, no world bake; kenshi-w0082).
# Build mode limits with the Slopeless mod (kenshi-v6h1f; docs/CLIENT.md "Build mode"): the same slope spot twice, vanilla then `--mods LIST` (Slopeless.mod; client and server both).
# The Small Shack and the Storm House at -61500,-4000 (a 28 degree slope clear of towns; -50300,-1300 is near one and the sim answers too_close_town) are red ("Ground needs to be more level.") vanilla and green with Slopeless's BUILDING data merged in by the load order
# (max slope changed in the data; no code path knows the mod). The verdict is the client's `build: limits:` line; the sim's own slope test (kenshi-00zbd.3)
# may still refuse the pose at Place.
# The mod folder is copied into a scratch install (a symlinked data dir, a mods/ dir beside it): nothing is written into the real install.
# usage: build_slopeless_check.sh OUT_DIR MODDIR [PORT]   (MODDIR: a Slopeless mod folder, Slopeless.mod + its _Slopeless.* files; the data dir: KENSHI_DATA or client/build's CMakeCache)
. "$(dirname "${BASH_SOURCE[0]}")/help.sh"; help_flag "$@"
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TREE=$(cd "$HERE/../.." && pwd)
OUT=${1:?usage: build_slopeless_check.sh OUT_DIR MODDIR [PORT]}
MODDIR=${2:?usage: build_slopeless_check.sh OUT_DIR MODDIR [PORT]}
[ -f "$MODDIR/Slopeless.mod" ] || { echo "build_slopeless_check: no Slopeless.mod in $MODDIR" >&2; exit 2; }
PORTARG=(); [ -n "${3:-}" ] && PORTARG=(--port "$3")
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
INST="$OUT/install"; case "$INST" in /?*/install) rm -rf -- "$INST" ;; *) echo "build_slopeless_check: GUARD REFUSED: $INST" >&2; exit 2 ;; esac; mkdir -p "$INST/Kenshi/data" "$INST/Kenshi/mods"
REAL=${KENSHI_DATA:-}
if [ -z "$REAL" ] && [ -f "$TREE/client/build/CMakeCache.txt" ]; then REAL=$(sed -n 's/^KENSHI_DATA:[A-Z]*=//p' "$TREE/client/build/CMakeCache.txt" | head -n 1); fi
[ -n "$REAL" ] || { echo "build_slopeless_check: no data dir (export KENSHI_DATA or configure client/build)" >&2; exit 2; }
for f in "$REAL"/*; do ln -s "$f" "$INST/Kenshi/data/$(basename "$f")"; done	# the install's data files by link; only the scratch dirs are ours
for f in "$(dirname "$REAL")"/*; do case "$(basename "$f")" in data|mods) ;; *) ln -s "$f" "$INST/Kenshi/$(basename "$f")" ;; esac; done	# the install root's files (resources.cfg, ...) by link
cp -r "$MODDIR" "$INST/Kenshi/mods/Slopeless"
printf 'gamedata.base\nNewwworld.mod\nDialogue.mod\nrebirth.mod\nSlopeless.mod\n' > "$INST/mods.list"	# the four shipped files, then the mod; resolveLoadOrder finds it in <install>/mods/*/ (the data dir's parent)
# The Slopeless data is not the tree the shared nav cache was baked for (all 4096 zones missing = the server refuses to start), so the server holds only
# the zones the check visits (--nav-zones 17,30,21,33, zone cells: the slope spot (18,31) and the Hub (20,32)); it bakes them itself into its own
# per-data-tree cache (~/.cache/kenshi-sim/navmesh/w162_*_<tree>), which the next run reuses (kenshi-k16.2.560). Needs a KSIM_DEV server (shared_server.sh's is).
NAVZ=(--server-arg --nav-zones --server-arg 17,30,21,33)
fail=0
for leg in vanilla slopeless; do
	MODARG=(); SRVARG=(); DATAARG=(--data "$INST/Kenshi/data")
	[ "$leg" = slopeless ] && { MODARG=(--mods "$INST/mods.list"); SRVARG=(--server-arg --mods --server-arg "$INST/mods.list"); }
	cat > "$OUT/script_$leg.txt" <<EOS
402 set pos -61500,-4000
403 set alt 200
404 set pitch -70
420 build open
421 build pick Small Shack
450 mouse pos 640 300
480 build dump
481 screenshot $OUT/${leg}_shack.png
490 build cancel
500 build open
501 build force 3384-TwoStorey.mod
530 mouse pos 640 300
560 build dump
561 screenshot $OUT/${leg}_storm.png
590 build cancel
620 quit
EOS
	HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} ${SRVARG[@]+"${SRVARG[@]}"} "${NAVZ[@]}" --server-arg --data --server-arg "$INST/Kenshi/data" --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure "${DATAARG[@]}" ${MODARG[@]+"${MODARG[@]}"} --script "$OUT/script_$leg.txt" > "$OUT/run_$leg.log" 2>&1 || true
	grep -E '^(build:|kclient: mod)' "$OUT/run_$leg.log" > "$OUT/build_$leg.txt" || true
	echo "== $leg"; cat "$OUT/build_$leg.txt"
done
chk() { grep -q -E "$2" "$OUT/$3" || { echo "build_slopeless_check: FAIL: $1"; fail=1; }; }
chk "vanilla: the slope is red" 'verdict red:not_level' build_vanilla.txt
chk "slopeless: the same slope is not red" 'dump: open 1 placing 1 cursor .* state 0' build_slopeless.txt
chk "slopeless: green verdict" 'verdict ok' build_slopeless.txt
case "$INST" in /?*/install) rm -rf -- "$INST" ;; esac	# the scratch install (symlinks, the mod copy)
[ $fail = 0 ] && echo "build_slopeless_check: PASS"
exit $fail
