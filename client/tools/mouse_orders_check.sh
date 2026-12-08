#!/bin/bash
# Runs on the runtime mesh (the server's shipped navtiles + patch cache, no world bake; kenshi-w0082).
# Right-drag is non-stop move orders, middle-drag the camera, every mouse camera move eases (kenshi-mth05; user 2026-11-30: "Original kenshi lets you
# drag right click to issue non-stop movement orders. You have to hold middle mouse to pan."; "the camera violently jumps after the snap position").
# order_sounds' first player character is selected; then, at the RTS camera:
#   1. a right press on the ground and a held drag across it: repeated move_to orders that follow the cursor, the camera (yaw, pitch, eye) not moving;
#   2. a plain right click: exactly one order;
#   3. a middle press, one 200-count burst in a single frame (the old threshold's jump): the yaw step of the burst frame is at most the eased share
#      (1 - exp(-dt / 0.04) of the burst, + 5%), and the yaw settles on the whole burst within 25 frames; then a 40-frame drag at 30 counts a frame: no step above
#      the input (30 counts = 0.075 rad) + 5% (real: 1.75 x, the backlog a long frame eats).
# RIGHT=camera (input.right_drag = camera, kenshi-l8m29) runs the camera variant instead of 1 and the right-drag part: a right press, one 200-count burst in a
# single frame (crosses the threshold at once: its first-frame yaw step is at most the eased share) and a 40-frame drag at 30 counts a frame give 0 move orders
# and a yaw change (the camera still before the burst, the whole 0.5 + 3.0 rad nearly settled at the end); a plain right click is exactly 1 order; the middle part is as above.
# MODE=real: `set framedt real` + gfx.fps_cap=30 (about 30 fps). Exit 0 PASS, 1 FAIL.  usage: mouse_orders_check.sh OUT_DIR [PORT] (MODE=fixed|real)
. "$(dirname "${BASH_SOURCE[0]}")/help.sh"; help_flag "$@"
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TREE=$(cd "$HERE/../.." && pwd)
OUT=${1:?usage: mouse_orders_check.sh OUT_DIR [PORT]}
PORTARG=(); [ -n "${2:-}" ] && PORTARG=(--port "$2")
MODE=${MODE:-fixed}
RIGHT=${RIGHT:-orders}
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
RT=; CAP=; [ "$MODE" = real ] && { RT="12 set framedt real"; CAP="--set gfx.fps_cap=30"; }
[ "$RIGHT" = camera ] && CAP="$CAP --set input.right_drag=camera"
{
echo "10 set animate 1"
[ -n "$RT" ] && echo "$RT"
cat <<EOS
200 key 1 down
201 key 1 up
300 mouse pos 640 330
303 mouse down right
EOS
# the held drag: the pointer walks 300 px right over 120 frames
if [ "$RIGHT" = camera ]; then
echo "350 mouse 200 0"
for i in $(seq 1 40); do echo "$((400 + i)) mouse 30 0"; done
else
for i in $(seq 1 24); do echo "$((310 + i * 5)) mouse pos $((640 + i * 12)) 330"; done
fi
cat <<EOS
441 mouse up right
500 mouse pos 700 400
503 mouse down right
505 mouse up right
601 mouse down middle
650 mouse 200 0
EOS
for i in $(seq 1 40); do echo "$((700 + i)) mouse 30 0"; done
cat <<EOS
780 mouse up middle
820 quit
EOS
} > "$OUT/script.txt"
HEADLESS_TIMEOUT=300 KCLIENT_CAMTRACE=1 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} \
	--scenario-file "$TREE/scenarios/order_sounds.kscen" -- --size 1280x720 --script "$OUT/script.txt" $CAP > "$OUT/run.log" 2>&1 || true
grep -E '^(camtrace|sim click|click record)' "$OUT/run.log" > "$OUT/trace.txt" || true
fail() { echo "mouse_orders_check ($MODE): FAIL ($*)"; exit 1; }
grep -q 'simlink: server: HELLO timeout' "$OUT/run.log" && fail "HELLO timeout: rerun when the machine is quiet"
FRAC=0.36; DRAGMAX=0.0788; [ "$MODE" = real ] && { FRAC=0.66; DRAGMAX=0.131; }	# real: a long frame eats more of the backlog (at most 1.75 x the input: 0.75 x input of backlog at 30 fps)	# the burst frame's eased share of the 0.5 rad burst: 1 - exp(-dt/0.04) at 1/60 s (0.34), at the frame cap's ~1/30 s (0.57), + slack
if [ "$RIGHT" = camera ]; then
# 1. right-drag is the camera: no move order in the press..release, the look holds before the burst, the burst frame is eased, the yaw settles; a click is one order
awk '/^click record:/ { split($4, f, "="); fr = f[2] + 0; if ($5 == "btn=right" && fr >= 300 && fr <= 442) n++; if (fr >= 500 && fr <= 520) m++ }
	END { printf "right-camera: %d orders between the press (303) and the release (441); plain click: %d order(s)\n", n, m; exit !(n == 0 && m == 1) }' "$OUT/trace.txt" || fail "the right-drag sent a move order, or the plain click is not one order"
awk -v frac="$FRAC" '/^camtrace:/ { f = $3 + 0; y[f] = $21 + 0 }
	END { y0 = y[349]; h = 0; for (f = 304; f <= 349; f++) { d = y[f] - y[304]; if (d < 0) d = -d; if (d > h) h = d }
		b = 0; for (f = 350; f <= 441; f++) { s = y[f] - y[f - 1]; if (s > b) b = s }
		printf "right-camera: yaw held before the burst (max change %.6f); burst frame step %.4f (cap %.4f), max step %.4f, yaw at 441 %.4f of 3.5\n", h, y[350] - y0, frac * 0.5, b, y[441] - y0
		exit !(h < 1e-9 && y[350] > y0 && b <= frac * 0.5 && y[441] - y0 > 3.2 && y[441] - y0 < 3.6) }' "$OUT/trace.txt" || fail "the right-drag did not look (or jumped)"
else
# 1. right-drag: orders follow the cursor, the camera look holds still
awk '/^click record:/ { split($4, f, "="); fr = f[2] + 0; if ($5 == "btn=right" && fr >= 300 && fr <= 442) n++; if (fr >= 500 && fr <= 520) m++ }
	END { printf "right-drag: %d orders between the press (303) and the release (441); plain click: %d order(s)\n", n, m; exit !(n >= 5 && m == 1) }' "$OUT/trace.txt" || fail "right-drag orders < 5 or the plain click is not one order"
awk '/^camtrace:/ && $3 >= 303 && $3 <= 442 { if (!h) { y = $21; p = $23; h = 1 } d = ($21 - y) ^ 2 + ($23 - p) ^ 2; if (d > m) m = d }
	END { printf "right-drag: max look change %.6f rad (camera look held)\n", sqrt(m); exit !(h && m < 1e-9) }' "$OUT/trace.txt" || fail "the right-drag moved the camera look"
fi
# 2. middle-drag: the burst frame and the drag
awk -v frac="$FRAC" '/^camtrace:/ { f = $3 + 0; y[f] = $21 + 0 }
	END { y0 = y[649]; b = 0; for (f = 650; f <= 700; f++) { s = y[f] - y[f - 1]; if (s > b) b = s }
		printf "middle burst 0.5 rad: first-frame yaw step %.4f (cap %.4f), max step %.4f, yaw at 700 %.4f of 0.5\n", y[650] - y0, frac * 0.5, b, y[700] - y0
		exit !(b <= frac * 0.5 && y[650] > y0 && y[700] - y0 > 0.49 && y[700] - y0 < 0.51) }' "$OUT/trace.txt" || fail "the burst jumped (or never settled)"
awk -v dm="$DRAGMAX" '/^camtrace:/ { f = $3 + 0; y[f] = $21 + 0 }
	END { b = 0; for (f = 702; f <= 742; f++) { s = y[f] - y[f - 1]; if (s > b) b = s } printf "middle drag 30 counts a frame: max yaw step %.4f (input 0.0750, cap %.4f)\n", b, dm; exit !(b <= dm && b > 0.05) }' "$OUT/trace.txt" || fail "a drag step above the input"
echo "mouse_orders_check ($MODE): PASS"
