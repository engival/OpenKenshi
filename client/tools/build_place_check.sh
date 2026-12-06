#!/bin/bash
# Build mode placement, the first slice (kenshi-oatsn; docs/CLIENT.md "Build mode"). bar_lure: the build window opens (the game pauses), a building is
# picked, its ghost follows the cursor on open ground away from every town (green), rotates, rises, is placed, a second is placed and undone, a ghost on a
# character is red, a ghost on a slope tilts; Confirm sends one build_place per placed ghost, the window closes (the pause comes back off) and the sim's
# BUILDING record draws the site. Exit 0 PASS, 1 FAIL.
# Second run (kenshi-5awtn.4, kenshi-rwh.412): the characters-in-the-way test per footprint part against each character's body box,
# no margin: red where a standing character's box meets a part, not red where it is just outside (gap under the old 2.5 u margin).
# usage: build_place_check.sh OUT_DIR [PORT]   (PORT one of this worker's 47830-47839)
. "$(dirname "${BASH_SOURCE[0]}")/help.sh"; help_flag "$@"
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TREE=$(cd "$HERE/../.." && pwd)
OUT=${1:?usage: build_place_check.sh OUT_DIR [PORT]}
PORTARG=(); [ -n "${2:-}" ] && PORTARG=(--port "$2")
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
NAVWORLD=${NAVWORLD:-$HOME/git/kenshi/navworld}	# demo.sh on ds needs a bake (a live zone bake crushes the cgroup)
BANDIT=51525	# a Dust Bandit standing at -50612 1103 -957 in bar_lure; seen from the camera below (-50612,-957 alt 200 pitch -70) its feet are at pixel 615 222 of 1280x720
	# (mouse char= aims at the body: its ground ray lands ~90 u behind the feet, outside the footprint)
cat > "$OUT/script.txt" <<EOS
402 set pos -50612,-957
403 set alt 200
404 set yaw 0
405 set pitch -70
420 build dump
421 build open
422 build pick Small Shack
500 mouse pos 640 300
520 mouse pos 615 222
550 build dump
551 screenshot $OUT/5_red_on_character.png
560 set pos -60000,-4000
561 set alt 200
562 set pitch -70
600 mouse pos 640 300
630 build dump
631 screenshot $OUT/1_green.png
640 key PERIOD down
670 key PERIOD up
680 build dump
681 screenshot $OUT/2_rotated.png
685 key PLUS down
710 key PLUS up
720 build dump
721 screenshot $OUT/3_raised.png
730 mouse down left
731 mouse up left
732 mouse pos 640 470
760 build dump
761 mouse down left
762 mouse up left
768 build dump
769 screenshot $OUT/4_two_placed.png
770 key BACKSPACE down
771 key BACKSPACE up
775 build dump
1080 set pos -50300,-1300
1081 set alt 200
1082 set pitch -70
1090 mouse pos 640 300
1120 build dump
1121 screenshot $OUT/6_slope_tilt.png
1125 mouse down left
1126 mouse up left
1129 screenshot $OUT/6b_refusal_message.png
1130 set pos -60000,-4000
1131 set alt 200
1132 set pitch -70
1140 mouse pos 640 120
1150 build dump
1160 build confirm
1180 build dump
1260 dump playerbuildings
1261 dump chars
1790 dump chars
1500 dump playerbuildings
1800 build dump
1801 dump playerbuildings
1802 set pos -60000,-4130
1804 set alt 300
1805 set pitch -70
1806 mouse pos 640 650
1810 groundclick right site
1830 dump playerbuildings
1850 screenshot $OUT/7_site_after_confirm.png
1870 set pos -60000,-4000
1871 set alt 200
1872 set pitch -70
1880 build open
1881 build force 3384-TwoStorey.mod
1920 mouse pos 640 360
1930 build flat
1960 build dump
1961 screenshot $OUT/8_storm_flat.png
1980 key PLUS down
2040 key PLUS up
2050 build dump
2051 screenshot $OUT/9_storm_raised.png
2060 build height 0
2070 set pos -50300,-1300
2071 set alt 200
2072 set pitch -70
2080 mouse pos 640 300
2120 build dump
2121 screenshot $OUT/10_storm_slope.png
2130 build cancel
2160 quit
EOS
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --navworld "$NAVWORLD" --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script.txt" > "$OUT/run.log" 2>&1 || true
grep -E '^(build:|pbuilding |ptask |click hint|sim click|REJECTED)' "$OUT/run.log" > "$OUT/build.txt" || true
# second run (same scenario, no Confirm): a ghost swept in pixel steps along a row through a standing world character (6646, on the Hub bar's first floor,
# -50588 -1174) and out past it, a dump at each step: the part boxes meet its body box, then clear it by less than the old 2.5 u margin
{
	echo "402 set pos -50612,-957"; echo "403 set alt 200"; echo "404 set yaw 0"; echo "405 set pitch -70"
	echo "421 build open"; echo "422 build pick Small Shack"; echo "500 mouse pos 640 300"
	f=520
	for x in $(seq 560 8 700) $(seq 740 3 830); do echo "$f mouse pos $x 222"; echo "$((f+6)) build dump"; f=$((f+9)); done
	echo "$f quit"
} > "$OUT/script_chars.txt"
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --navworld "$NAVWORLD" --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_chars.txt" > "$OUT/run_chars.log" 2>&1 || true
grep -E '^build: (dump: open|chars)' "$OUT/run_chars.log" | paste - - > "$OUT/chars.txt" || true
cat "$OUT/build.txt"
fail=0
chk() { grep -q -E "$2" "$OUT/build.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
chk "paused on open" 'window open \(paused by us: 1\)'
chk "green ghost" 'dump: open 1 placing 1 cursor .* state 0 reason ..'
chk "two placed" '\(2 placed\)'
chk "a refused click shows the refusal (here the sim's town row 1, which outranks the slope's row 15: kenshi-rwh.412 order)" 'place refused: (too_close_town|not_level)'
chk "undo and confirm enabled with ghosts placed" 'buttons undo enabled 1 confirm enabled 1'
chk "undo leaves one" 'build: undo \(1 placed\)'
chk "red on a character (its message follows the original's row order, so the sim's town row 1 may name it)" 'state 2 reason'
chk "the blocker is named by id, part and gap" 'build: chars: blocked by [0-9]+ part [0-9]+ gap -?[0-9.]+ body'
# the second run (build_chars): per-part boxes, no margin, KO'd skipped
cchk() { grep -q -E "$2" "$OUT/chars.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
cchk "red when a standing character's box overlaps a footprint part" "state 2 .*blocked by [0-9]+ part [0-9]+ gap -[0-9.]+"
cchk "not red just outside the part box, inside the old 2.5 u margin" "state [01] .*none bodies [0-9]+ skipped.* nearest gap (0\\.[1-9]|1\\.[0-9]|2\\.[0-4])"
# a KO'd character is skipped by the test (the dump counts it: skipped(carried/KO/dead)); no cheap scenario puts one under a ghost: see the close report
chk "confirm sends one build_place" 'confirm: 1 build_place sent of 1 placed'
chk "the sim's BUILDING record arrives" 'pbuilding .*TwoStorey.* drawn 1'
chk "the Storm House's window on a flat plane is 45 wide (note: W = 0 - (-45))" 'flat: 3384-TwoStorey.mod parts 3 .* W 45\.00 '
chk "the Storm House's slope numbers print" 'limits: .*theta [0-9.]+ clamp 10\.00 '
chk "closed" 'window closed'
chk "pause restored" 'dump: open 0 .* sim-paused 0'
grep -q "REJECTED" "$OUT/run.log" && { echo "build_place_check: FAIL: an order was rejected"; fail=1; }
grep -q '\[sg\]\[error\]' "$OUT/run.log" && { echo "build_place_check: FAIL: [sg][error]"; fail=1; }
[ "$fail" = 0 ] && echo "build_place_check: PASS (shots in $OUT)" || exit 1
