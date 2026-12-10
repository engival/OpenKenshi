#!/bin/bash
# Runs on the runtime mesh (the server's shipped navtiles + patch cache, no world bake; kenshi-w0082).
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
732 mouse pos 1270 300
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
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script.txt" > "$OUT/run.log" 2>&1 || true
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
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_chars.txt" > "$OUT/run_chars.log" 2>&1 || true
grep -E '^build: (dump: open|chars)' "$OUT/run_chars.log" | paste - - > "$OUT/chars.txt" || true
# third run (kenshi-5awtn.7, kenshi-rwh.413): the ghost upright (build slope 0) at its lowest altitude over a standing Greenlander (51521, ground, 17 u hull) 12 u under its
# parts: the part boxes sit at the mesh box centres above the ghost origin (+41.40 / +36.55 on an untilted ghost), half-extents unscaled, the standing body is not blocked
cat > "$OUT/script_flat.txt" <<EOS
402 set pos -50640,-935
403 set alt 200
404 set yaw 0
405 set pitch -70
421 build open
422 build pick Small Shack
423 build slope 0
430 build height -100
500 mouse pos 640 360
720 mouse pos 720 340
740 build dump
745 quit
EOS
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_flat.txt" > "$OUT/run_flat.log" 2>&1 || true
grep -E '^build: (dump: open|chars)' "$OUT/run_flat.log" | paste - - > "$OUT/flat.txt" || true
# fourth run (kenshi-5awtn.8): Confirm's BUILD end to end on open ground (build_site: the player alone, 3 Building Materials in the pack, no town in range): a Small
# Shack ghost ~237 u from the character (clear of the world building 217 at 81766..81811, 46940..46991, kenshi-5awtn.24), placed, Confirm -> the character walks over, feeds its materials in and builds: the site's progress and hp rise over the run
{
	echo "402 set pos 81780,47250"; echo "403 set alt 200"; echo "404 set yaw 0"; echo "405 set pitch -70"
	echo "420 build open"; echo "422 build pick Small Shack"; echo "500 mouse pos 640 360"; echo "540 build dump"
	echo "541 mouse down left"; echo "542 mouse up left"; echo "550 build dump"; echo "560 build confirm"
	echo "600 dump inv 51520"
	for f in $(seq 800 400 6400); do echo "$f dump playerbuildings"; done
	echo "6500 dump inv 51520"
	echo "7100 set pos 81780,47270"; echo "7101 set alt 150"; echo "7102 set pitch -50"	# north of the site: heading N looks toward -z, onto it
	echo "7110 screenshot $OUT/11_site_part_built.png"; echo "7200 quit"
} > "$OUT/script_site.txt"
HEADLESS_TIMEOUT=900 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/build_site.kscen" -- --debug --play build_site --script "$OUT/script_site.txt" > "$OUT/run_site.log" 2>&1 || true
grep -E '^(build:|inv |pbuilding .*TwoStorey)' "$OUT/run_site.log" > "$OUT/site.txt" || true
# fifth run (kenshi-5awtn.16): furniture as the original's location rule, the sim judging. The records are the data's classes (BUILDING `is interior furniture` /
# `is exterior furniture` / `is node`, as `build list` prints them), never a list here: the first unlocked piece that is inside only, the first unlocked one that is
# either and creates no player town. Open ground away from towns, a Hub ruin (the Hub's ruined Storm House, -51192 3192), an intact foreign Hub building (its Storm House,
# -51181 2639). The camera stands 75 u south of the spot (alt 200 pitch -70 looks toward -z).
printf '421 build open\n430 build list\n440 quit\n' > "$OUT/script_list.txt"
HEADLESS_TIMEOUT=300 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_list.txt" > "$OUT/run_list.log" 2>&1 || true
grep '^build: list:' "$OUT/run_list.log" > "$OUT/list.txt" || true
pickclass() { python3 -I - "$OUT/list.txt" "$1" <<'EOP'
import re, sys
for l in open(sys.argv[1]):
    m = re.match(r'build: list: (.*?) \| (\S+) \| .* \| inside (\d) outside (\d) creates_town (\d) unlocked (\d)', l)
    if not m or m.group(6) != '1': continue
    n, sid, i, o, t = m.group(1), m.group(2), m.group(3), m.group(4), m.group(5)
    if sys.argv[2] == 'inonly' and i == '1' and o == '0': print(n + '|' + sid); break
    if sys.argv[2] == 'either' and i == '1' and o == '1' and t == '0': print(n + '|' + sid); break
EOP
}
INONLY=$(pickclass inonly); EITHER=$(pickclass either)
IN_NAME=${INONLY%%|*}; IN_SID=${INONLY##*|}; EI_NAME=${EITHER%%|*}; EI_SID=${EITHER##*|}
echo "build_place_check: furniture classes: inside only '$IN_NAME' $IN_SID, either '$EI_NAME' $EI_SID"
{
	echo "402 set yaw 0"; echo "403 set pitch -70"; echo "404 set alt 200"; echo "421 build open"
	f=500
	at() { echo "$f set pos $1"; f=$((f+40)); }
	pickdump() { echo "$f build pick $1"; f=$((f+30)); echo "$f mouse pos 640 361"; echo "$((f+1)) mouse pos 640 360"; f=$((f+70)); echo "$f build dump"; echo "$((f+2)) screenshot $OUT/$2.png"; f=$((f+20)); }
	at -60000,-3925; pickdump "$IN_NAME" 12_open_inside_only; pickdump "$EI_NAME" 13_open_either
	echo "$f mouse down left"; echo "$((f+1)) mouse up left"; f=$((f+10)); echo "$f build dump"; f=$((f+10))
	at -51192,3267; pickdump "$EI_NAME" 14_ruin_either; pickdump "$IN_NAME" 15_ruin_inside_only
	at -51181,2714; pickdump "$IN_NAME" 16_house_inside_only; pickdump "$EI_NAME" 17_house_either
	echo "$f quit"
} > "$OUT/script_furn.txt"
HEADLESS_TIMEOUT=900 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_furn.txt" > "$OUT/run_furn.log" 2>&1 || true
grep -E '^build: (dump: open|placed|place refused|check refused)' "$OUT/run_furn.log" > "$OUT/furn.txt" || true
# sixth run: furniture in a player construction site (build_site: open ground, no town): a Small Shack placed and confirmed, the window opened again, an inside-only piece's ghost
# over the unfinished site is incomplete_building (the sim's: the host is not complete). The dump waits for the site to be drawn and the sim's check reply,
# which on the runtime mesh (no bake) arrive after frame 1200 (kenshi-k16.2.558)
{
	echo "402 set pos 81780,47250"; echo "403 set alt 200"; echo "404 set yaw 0"; echo "405 set pitch -70"
	echo "420 build open"; echo "422 build pick Small Shack"; echo "500 mouse pos 640 360"; echo "540 build dump"
	echo "541 mouse down left"; echo "542 mouse up left"; echo "550 build dump"; echo "560 build confirm"
	echo "900 build open"; echo "905 build pick $IN_NAME"; echo "940 mouse pos 640 361"; echo "941 mouse pos 640 360"; echo "1350 build dump"; echo "1352 screenshot $OUT/18_site_inside_only.png"
	echo "1380 build pick $EI_NAME"; echo "1550 build dump"; echo "1552 screenshot $OUT/19_site_either.png"
	echo "1600 quit"
} > "$OUT/script_sitefurn.txt"
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/build_site.kscen" -- --debug --play build_site --script "$OUT/script_sitefurn.txt" > "$OUT/run_sitefurn.log" 2>&1 || true
grep -E '^build: (dump: open|placed|place refused|check refused|confirm)' "$OUT/run_sitefurn.log" > "$OUT/sitefurn.txt" || true
# seventh run (kenshi-5awtn.18, kenshi-00zbd.29): an inside-only piece that founds no town (INTERIOR Bench 3461-otto.mod, Table 3472-otto.mod: `is interior furniture` true, exterior false, `creates player town`
# false) is unlocked by the RESEARCH record "Basic Furniture" (62165-rebirth.mod, `enable buildings` Bench / Small Table / Table). The scenario is bar_lure plus a `research sid=` line (KSCEN 2; a copy in
# OUT, the tree's file stays as it is; no --play: SCENARIO_LOAD would swap in the server's scenarios/bar_lure.kscen, without the research line). `build list` must print the pieces unlocked; ghosts on open ground (must_be_inside, blue) and on the Hub ruin floor (green, a placement). Camp Bed (16845-nodes_otto1.mod,
# inside and outside, no town) on the ruin floors at -51515,3409 and -51609,4068 (kenshi-00zbd.30: no bad_value any more): the same verdict as the Campfire in the Hub ruin.
BENCH=3461-otto.mod; TABLE=3472-otto.mod; CAMPBED=16845-nodes_otto1.mod
cp "$TREE/scenarios/bar_lure.kscen" "$OUT/bar_lure_research.kscen"; printf 'research sid=62165-rebirth.mod\n' >> "$OUT/bar_lure_research.kscen"
{
	echo "402 set yaw 0"; echo "403 set pitch -70"; echo "404 set alt 200"; echo "421 build open"; echo "430 build list"
	f=500
	at() { echo "$f set pos $1"; f=$((f+40)); }
	pickdump() { echo "$f build pick $1"; f=$((f+30)); echo "$f mouse pos 640 361"; echo "$((f+1)) mouse pos 640 360"; f=$((f+70)); echo "$f build dump"; echo "$((f+2)) screenshot $OUT/$2.png"; f=$((f+20)); }
	at -60000,-3925; pickdump $BENCH 20_research_bench_open; pickdump $TABLE 21_research_table_open
	at -51192,3267; pickdump $BENCH 22_research_bench_ruin; pickdump $TABLE 23_research_table_ruin
	at -51515,3484; pickdump $CAMPBED 24_campbed_ruin_a
	at -51609,4143; pickdump $CAMPBED 25_campbed_ruin_b
	echo "$f quit"
} > "$OUT/script_research.txt"
HEADLESS_TIMEOUT=900 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$OUT/bar_lure_research.kscen" -- --debug --script "$OUT/script_research.txt" > "$OUT/run_research.log" 2>&1 || true
grep -E '^build: (dump: open|placed|place refused|check refused|list: (Bench|Table|Small Table|Camp Bed) )' "$OUT/run_research.log" > "$OUT/research.txt" || true
# eighth run (kenshi-5awtn.22): build mode has no wall building. `build list` marks every `links together` record and every record that snaps only to such records (wall 1);
# a script pick of one (by name, then by sid, then `build force`) is refused with a log line and starts no ghost; the window lists none. The window's own tree is the
# unlocked records minus those, so the list is the check for the records and the shot (walls_category.png) for what the window shows.
printf '421 build open\n430 build list\n440 quit\n' > "$OUT/script_walls_list.txt"
HEADLESS_TIMEOUT=300 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_walls_list.txt" > "$OUT/run_walls_list.log" 2>&1 || true
grep '^build: list:' "$OUT/run_walls_list.log" > "$OUT/walls_list.txt" || true
WALL=$(grep -E 'wall 1$' "$OUT/walls_list.txt" | head -1 | sed -E 's/^build: list: (.*) \| ([^ ]+) \| .*/\1|\2/')
WALL_NAME=${WALL%%|*}; WALL_SID=${WALL##*|}
printf '%s\n' "402 set yaw 0" "403 set pitch -70" "404 set alt 200" "421 build open" "430 build pick $WALL_NAME" "431 build pick $WALL_SID" "432 build force $WALL_SID" \
	"500 mouse pos 640 361" "501 mouse pos 640 360" "540 build dump" "541 screenshot $OUT/walls_refused.png" "600 quit" > "$OUT/script_walls.txt"
HEADLESS_TIMEOUT=300 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_walls.txt" > "$OUT/run_walls.log" 2>&1 || true
grep -E '^build: (refused|dump: open)' "$OUT/run_walls.log" > "$OUT/walls.txt" || true
# ninth run (kenshi-5awtn.22 round 2): the four wall researches (Makeshift / Defensive / Large Defensive / Strong Defensive Walls) unlocked, which enable wall pieces and wall ramps: the
# window's own tree (`build window`, from the state the window is drawn from) has no WALLS category, and `build list` shows no unlocked WALLS record that is not wall 1.
cp "$TREE/scenarios/bar_lure.kscen" "$OUT/bar_lure_walls.kscen"
for R in 2910-gamedata.base 2915-gamedata.base 2994-gamedata.base 2996-gamedata.base; do printf 'research sid=%s\n' "$R" >> "$OUT/bar_lure_walls.kscen"; done
printf '%s\n' "421 build open" "440 build list" "450 build window" "460 quit" > "$OUT/script_wwin.txt"
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$OUT/bar_lure_walls.kscen" -- --debug --script "$OUT/script_wwin.txt" > "$OUT/run_wwin.log" 2>&1 || true
grep -E '^build: (window:|list: .* WALLS / )' "$OUT/run_wwin.log" > "$OUT/wwin.txt" || true
# tenth run (kenshi-5awtn.24, Footprint::vf2 1404d48f0, row 9 "Too close to another building."): the ghost's part boxes against the collision triangles of the world buildings the client
# gathers for picking. (a) the Hub (a town: the sim's row 1 names the message, so the test reads the dump's `buildings:` field and the red state): a Small Shack swept along a screen row
# over the Hub's buildings is red with a named shape where its boxes meet one and has none where it is clear. (b) open ground: a placed ghost, then a second swept away from it by its
# part boxes: red with `placed ghost 0` while the boxes touch or overlap, green with none once apart.
{
	echo "402 set pos -50612,-957"; echo "403 set alt 200"; echo "404 set yaw 0"; echo "405 set pitch -70"
	echo "421 build open"; echo "422 build pick Small Shack"; echo "500 mouse pos 640 300"
	f=520
	for x in 300 500 700 900; do echo "$f mouse pos $x 100"; echo "$((f+6)) build dump"; echo "$((f+7)) screenshot $OUT/27_row9_x$x.png"; f=$((f+14)); done
	echo "$f quit"
} > "$OUT/script_bld.txt"
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_bld.txt" > "$OUT/run_bld.log" 2>&1 || true
grep -E '^build: (dump: open|chars)' "$OUT/run_bld.log" | paste - - > "$OUT/bld.txt" || true
{
	echo "402 set pos -60000,-4000"; echo "403 set alt 200"; echo "404 set yaw 0"; echo "405 set pitch -70"
	echo "421 build open"; echo "422 build pick Small Shack"; echo "500 mouse pos 640 300"; echo "560 mouse down left"; echo "561 mouse up left"
	f=570
	for x in $(seq 640 30 1270); do echo "$f mouse pos $x 300"; echo "$((f+8)) build dump"; f=$((f+12)); done
	echo "$f screenshot $OUT/26_pair_apart.png"; echo "$((f+10)) quit"
} > "$OUT/script_pair.txt"
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_pair.txt" > "$OUT/run_pair.log" 2>&1 || true
grep -E '^build: (dump: open|chars)' "$OUT/run_pair.log" | paste - - > "$OUT/pair.txt" || true
cat "$OUT/build.txt"
# eleventh run (kenshi-5awtn.26): right-click clears the cursor ghost and the building selection as the original (placed ghosts stay, the window stays open); Shift+click on a placed
# ghost picks it back up (removed from the placed list, the cursor ghost again). Same open ground and camera as the first run; the second ghost ~110 u to the side, clear of
# the first by the row-9 part-box test (kenshi-5awtn.24: the pair run turns green ~78 u apart).
printf '%s\n' "402 set pos -60000,-4000" "403 set alt 200" "404 set yaw 0" "405 set pitch -70" "421 build open" "422 build pick Small Shack" "500 mouse pos 640 300" \
	"640 mouse down left" "641 mouse up left" "642 mouse pos 1060 300" "720 mouse down left" "721 mouse up left" "740 build dump" \
	"750 mouse down right" "751 mouse up right" "760 build dump" "761 build window" \
	"770 mouse down left" "771 mouse up left" "780 build dump" \
	"790 mouse pos 640 300" "800 key SHIFT down" "801 mouse down left" "802 mouse up left" "803 key SHIFT up" "830 build dump" "831 build window" \
	"840 mouse pos 1060 300" "900 mouse down left" "901 mouse up left" "920 build dump" "930 quit" > "$OUT/script_rclear.txt"
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_rclear.txt" > "$OUT/run_rclear.log" 2>&1 || true
grep -E '^build: (dump: open|placed|cursor ghost cleared|picked up|window:)' "$OUT/run_rclear.log" > "$OUT/rclear.txt" || true
# twelfth run (kenshi-5awtn.27): a click on a build-window button never reaches the world. A ghost is placed, UNDO is tapped (press and release at the button with no
# mouse move before them, so the hover is stale: the old order let the press start a world click under the button) and removes just that one; two are placed and CONFIRM is
# tapped: it runs once and sends exactly the two, no third ghost is placed under the button. The second ghost ~110 u to the side (row 9, kenshi-5awtn.24).
cat > "$OUT/script_tap.txt" <<EOS
402 set pos -60000,-4000
403 set alt 200
404 set yaw 0
405 set pitch -70
421 build open
422 build pick Small Shack
500 mouse pos 640 300
561 mouse down left
562 mouse up left
600 mouse tap build undo
610 build dump
640 mouse pos 640 301
650 mouse pos 640 300
661 mouse down left
662 mouse up left
680 mouse pos 1060 300
701 mouse down left
702 mouse up left
720 mouse pos 640 300
721 mouse tap build confirm
740 build dump
760 quit
EOS
HEADLESS_TIMEOUT=600 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --scenario-file "$TREE/scenarios/bar_lure.kscen" -- --debug --play bar_lure --script "$OUT/script_tap.txt" > "$OUT/run_tap.log" 2>&1 || true
grep -E '^build: (dump: open|placed|confirm|undo|window)' "$OUT/run_tap.log" > "$OUT/tap.txt" || true
fail=0
[ -n "$WALL_SID" ] || { echo "build_place_check: FAIL: no wall record in the build list"; fail=1; }
wchk() { grep -q -E "$2" "$OUT/walls.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
wchk "a script pick of a wall piece by name is refused with a log line" "refused: pick '$WALL_NAME' \\($WALL_SID\\)"
wchk "build force of a wall piece is refused" "refused: .*\\($WALL_SID\\) is a wall piece"
wchk "no ghost starts for a wall piece" 'dump: open 1 placing 0 cursor -'
wwchk() { grep -q -E "$2" "$OUT/wwin.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
wwchk "wall researches unlocked: the build list holds unlocked WALLS records (the case is live)" 'list: .* \| WALLS / .*unlocked 1 wall 1$'
wwchk "the window lists its categories" 'window: [0-9]+ categories'
! grep -q -E 'build: window: WALLS ' "$OUT/wwin.txt" || { echo "build_place_check: FAIL: the window offers a WALLS category"; fail=1; }
! grep -E 'list: .* \| WALLS / .*unlocked 1' "$OUT/wwin.txt" | grep -q -v 'wall 1$' || { echo "build_place_check: FAIL: an unlocked WALLS record is not hidden"; fail=1; }
chk() { grep -q -E "$2" "$OUT/build.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
chk "paused on open" 'window open \(paused by us: 1\)'
chk "green ghost" 'dump: open 1 placing 1 cursor .* state 0 reason ..'
chk "two placed" '\(2 placed\)'
chk "a refused click shows the refusal (here the sim's town row 1, which outranks the slope's row 15: kenshi-rwh.412 order)" 'place refused: (too_close_town|not_level)'
chk "undo and confirm enabled with ghosts placed" 'buttons undo enabled 1 confirm enabled 1'
chk "undo leaves one" 'build: undo \(1 placed\)'
chk "red on a character (its message follows the original's row order, so the sim's town row 1 may name it)" 'state 2 reason'
chk "the blocker is named by id, part and gap" 'build: chars: blocked by [0-9]+ part [0-9]+ gap -?[0-9.]+ body'
# the eighth run: row 9 against the world buildings and the placed ghosts
bchk() { grep -q -E "$3" "$OUT/$2" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
bchk "row 9: a ghost whose part boxes meet a Hub building's collision is red and names the shape" bld.txt "state 2 reason .*buildings: shape [0-9]+ part [0-9]+ tri [0-9]+"
bchk "row 9: a ghost clear of every building is not red and has no blocker" bld.txt "state 1 reason .*buildings: none shapes [0-9]+"
bchk "row 9: a ghost touching or overlapping a placed ghost is red (too_close_building) and names it" pair.txt "state 2 reason 'too_close_building' .*buildings: placed ghost 0"
bchk "row 9: a ghost whose boxes clear the placed ghost is green" pair.txt "state 0 reason '' .*placed 1 .*buildings: none shapes"
# the second run (build_chars): per-part boxes, no margin, KO'd skipped
cchk() { grep -q -E "$2" "$OUT/chars.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
cchk "red when a standing character's box overlaps a footprint part" "state 2 .*blocked by [0-9]+ part [0-9]+ gap -[0-9.]+"
cchk "not red just outside the part box, inside the old 2.5 u margin (the chars test; the Hub's buildings may redden the ghost by row 9)" "state [012] .*none bodies [0-9]+ skipped.* nearest gap (0\\.[1-9]|1\\.[0-9]|2\\.[0-4])"
# a KO'd character is skipped by the test (the dump counts it: skipped(carried/KO/dead)); no cheap scenario puts one under a ghost: see the close report
# the upright ghost at its lowest altitude: the part boxes at the mesh centres (rwh413: +41.40 the walls, +36.55 the upper black walls), unscaled halves, the body 17 u tall not blocked
fchk() { grep -q -E "$2" "$OUT/flat.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
fchk "upright ghost: walls part centre 41.40 over the ghost origin, half 37.94 21.32 63.53" 'Exterior_WALLS.mesh c [-0-9.]+ [-0-9.]+ [-0-9.]+ \(\+41\.40\) half 37\.94 21\.32 63\.53'
fchk "upright ghost: upper black walls centre 36.55 over the origin, half 34.23 17.18 58.49" 'BLACK_UPPER.mesh c [-0-9.]+ [-0-9.]+ [-0-9.]+ \(\+36\.55\) half 34\.23 17\.18 58\.49'
fchk "a standing human under the parts is not blocked" 'chars: none bodies [0-9]+ skipped'
python3 -I - "$OUT/flat.txt" <<'EOP' || { echo "build_place_check: FAIL: the nearest gap is not the lowest part face over the body top"; fail=1; }
import re, sys
t = open(sys.argv[1]).read()
gap = float(re.search(r'nearest gap (-?[0-9.]+) \(\d+ body [-0-9.]+ [-0-9.]+ [-0-9.]+ \.\. [-0-9.]+ ([-0-9.]+)', t).group(1))
top = float(re.search(r'nearest gap -?[0-9.]+ \(\d+ body [-0-9.]+ [-0-9.]+ [-0-9.]+ \.\. [-0-9.]+ ([-0-9.]+)', t).group(1))
bottoms = [float(c) - float(h) for c, h in re.findall(r'part \d \S+ c [-0-9.]+ ([-0-9.]+) [-0-9.]+ \(\+[0-9.]+\) half [0-9.]+ ([0-9.]+) ', t)]
want = min(bottoms) - top
print("flat: nearest gap %.2f, lowest part face minus body top %.2f" % (gap, want))
sys.exit(0 if abs(gap - want) < 0.3 else 1)	# 0.3: the dump prints one decimal on the centre
EOP
chk "confirm sends one build_place" 'confirm: 1 build_place sent of 1 placed'
chk "the sim's BUILDING record arrives" 'pbuilding .*TwoStorey.* drawn 1'
chk "the Storm House's window on a flat plane is 45 wide (note: W = 0 - (-45))" 'flat: 3384-TwoStorey.mod parts 3 .* W 45\.00 '
chk "the Storm House's slope numbers print" 'limits: .*theta [0-9.]+ clamp 10\.00 '
chk "closed" 'window closed'
chk "pause restored" 'dump: open 0 .* sim-paused 0'
# the fourth run: the sim applies Confirm's build_work (kenshi-00zbd.19): the builder feeds its pack materials into the site, the site's progress and hp rise
schk() { grep -q -E "$2" "$OUT/site.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
schk "site run: Confirm sends the place and the build_work" 'confirm: 1 build_place sent of 1 placed, build_work sent \(mode 0, building 0\)'
schk "site run: the progress rises over the run (pbuilding progress > 0 with hp > 0)" 'pbuilding .*TwoStorey.* progress (0\.[0-9]*[1-9][0-9]*|1\.0+) .* hp [1-9][0-9]*/'
schk "site run: the builder's materials were consumed" 'inv 51520: held total 0:'
# the fifth and sixth runs (kenshi-5awtn.16): the sim judges furniture by the data's classes; states: blue 1 for rows 5 / 7 (and 2, 6), green 0
[ -n "$IN_SID" ] && [ -n "$EI_SID" ] || { echo "build_place_check: FAIL: no unlocked inside-only / either-class furniture record in the build list"; fail=1; }
uchk() { grep -q -E "$2" "$OUT/furn.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
uchk "an inside-only piece on open ground away from towns: must_be_inside (blue)" "cursor $IN_SID state 1 reason 'must_be_inside' pos -600[0-9][0-9]"
uchk "an either piece on open ground: green" "cursor $EI_SID state 0 reason '' pos -600[0-9][0-9]"
uchk "the either piece is placed there" "placed $EI_SID at -600[0-9][0-9]"
uchk "a creates-no-town either piece in a Hub ruin: green, on that floor" "cursor $EI_SID state 0 reason '' pos -511[0-9][0-9]\\.[0-9] [0-9.]+ 31[0-9][0-9]"
uchk "an inside-only piece in the Hub ruin (founds a town): not_your_building (blue)" "cursor $IN_SID state 1 reason 'not_your_building' pos -511[0-9][0-9]\\.[0-9] [0-9.]+ 31[0-9][0-9]"
uchk "an inside-only piece in an intact foreign Hub building: not_your_building" "cursor $IN_SID state 1 reason 'not_your_building' pos -511[0-9][0-9]\\.[0-9] [0-9.]+ 26[0-9][0-9]"
uchk "an either piece in an intact foreign Hub building: not_your_building" "cursor $EI_SID state 1 reason 'not_your_building' pos -511[0-9][0-9]\\.[0-9] [0-9.]+ 26[0-9][0-9]"
vchk() { grep -q -E "$2" "$OUT/sitefurn.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
vchk "an inside-only piece over a player construction site: incomplete_building (blue), the ghost on the site's floor" "cursor $IN_SID state 1 reason 'incomplete_building' pos 8178[0-9]\\.[0-9] 10[0-9][0-9]"
vchk "an either piece over the same site: incomplete_building" "cursor $EI_SID state 1 reason 'incomplete_building'"
rchk() { grep -q -E "$2" "$OUT/research.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
rchk "research run: Bench (inside only, no town) listed unlocked" "list: Bench \\| $BENCH \\| .*inside 1 outside 0 creates_town 0 unlocked 1"
rchk "research run: Table listed unlocked" "list: Table \\| $TABLE \\| .*inside 1 outside 0 creates_town 0 unlocked 1"
rchk "research run: Bench on open ground: must_be_inside (blue)" "cursor $BENCH state 1 reason 'must_be_inside' pos -600[0-9][0-9]"
rchk "research run: Table on open ground: must_be_inside (blue)" "cursor $TABLE state 1 reason 'must_be_inside' pos -600[0-9][0-9]"
rchk "research run: Bench on the Hub ruin floor: green" "cursor $BENCH state 0 reason '' pos -511[0-9][0-9]\\.[0-9] [0-9.]+ 31[0-9][0-9]"
rchk "research run: Table on the Hub ruin floor: green" "cursor $TABLE state 0 reason '' pos -511[0-9][0-9]\\.[0-9] [0-9.]+ 31[0-9][0-9]"
rchk "research run: Camp Bed on the ruin floor at -51515,3409 is not bad_value" "cursor $CAMPBED state [0-9] reason '[a-z_]*' pos -515[0-9][0-9]\\.[0-9] [0-9.]+ 34[0-9][0-9]"
rchk "research run: Camp Bed on the ruin floor at -51609,4068 is not bad_value" "cursor $CAMPBED state [0-9] reason '[a-z_]*' pos -516[0-9][0-9]\\.[0-9] [0-9.]+ 40[0-9][0-9]"
! grep -q "bad_value" "$OUT/research.txt" || { echo "build_place_check: FAIL: bad_value in the research run"; fail=1; }
# the eleventh run: right-click and Shift+click (kenshi-5awtn.26)
xchk() { grep -q -E "$2" "$OUT/rclear.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
xchk "right-click: the cursor ghost is cleared, the two placed ghosts stay" 'build: cursor ghost cleared \(.*, selection cleared, 2 placed stay\)'
xchk "right-click: the window stays open, no cursor ghost, 2 placed" 'dump: open 1 placing 0 .* placed 2 '
xchk "a left click with no cursor ghost places nothing (still 2 placed)" 'dump: open 1 placing 0 .* placed 2 .*\n?'
xchk "Shift+click on a placed ghost picks it up: 1 placed left, the cursor ghost is back" 'build: picked up placed ghost [0-9]+ \(.*; 1 placed left\)'
xchk "after the pick-up: placing, 1 placed" 'dump: open 1 placing 1 .* placed 1 '
xchk "the pick-up ghost places again (2 placed)" 'build: placed .* \(2 placed\)'
[ "$(grep -c 'dump: open 1 placing 0 .* placed 2 ' "$OUT/rclear.txt")" -ge 2 ] || { echo "build_place_check: FAIL: the click after right-click placed a ghost"; fail=1; }
tchk() { grep -q -E "$2" "$OUT/tap.txt" || { echo "build_place_check: FAIL: $1"; fail=1; }; }
tchk "tap run: a tap on UNDO undoes the one ghost and places nothing" 'undo \(0 placed\)'
tchk "tap run: a tap on CONFIRM sends exactly the two placed, once" 'confirm: 2 build_place sent of 2 placed'
[ "$(grep -c 'build: confirm:' "$OUT/tap.txt")" = 1 ] || { echo "build_place_check: FAIL: tap run: Confirm did not run exactly once"; fail=1; }
[ "$(grep -c 'build: placed' "$OUT/tap.txt")" = 3 ] || { echo "build_place_check: FAIL: tap run: placed count changed by a button click (want 3: one, then two after the undo)"; fail=1; }
grep -q "REJECTED" "$OUT/run.log" && { echo "build_place_check: FAIL: an order was rejected"; fail=1; }
grep -q '\[sg\]\[error\]' "$OUT/run.log" && { echo "build_place_check: FAIL: [sg][error]"; fail=1; }
[ "$fail" = 0 ] && echo "build_place_check: PASS (shots in $OUT)" || exit 1
