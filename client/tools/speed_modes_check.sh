#!/bin/bash
# Runs on the runtime mesh (the server's shipped navtiles + patch cache, no world bake; kenshi-w0082).
# Speed diamond check (kenshi-k16.2.24.1; SIMLINK order 10 which 5: 0 Walk / 1 Jog / 2 Run / 3 Group, read back as CHAR_DYNAMIC flags >> 17 & 3):
# three player Wanderers (scenarios/speed_modes.kscen: Athletics 1 / 50 / 100, one squad) are all selected and ordered ~200 u across open Hub ground
# once per mode. The mode is set with Num6 (cycle_run_speed: the toggle the diamond's arrow sends, SimView::setToggle(5, mode)); the order is Group, Walk,
# Jog, Run. Per character the run logs the mode readback, the run bit (flags bit 12) and the speed over the 60..140 u stretch of the walk (no
# acceleration, no braking), from the wire's sim ticks (20 per sim-second) and positions; a shot per mode shows the diamond.
# usage: speed_modes_check.sh OUT_DIR [PORT]
#   OUT_DIR gets server.log, client.log, check.txt (the client script), mode_<name>.png and table.txt (the per-mode table).
#   Expect (docs: findings move_kinematics.md "Speed modes"): Walk = the race's walk speed (Human 15) for all three, Jog = 55 for all three,
#   Run = each one's run max (Athletics 1: 70.5, the others higher), Group = every member at the slowest member's run max (within 5%), arriving together.
#   PASS needs: readback == mode for every character at every mode, Walk < Jog < Run per character, Group speeds within 5% of the slowest's Run speed
#   and of each other, arrival spread in Group <= 1 s.
. "$(dirname "${BASH_SOURCE[0]}")/help.sh"; help_flag "$@"
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
CLIENT=$(cd "$HERE/.." && pwd)
TREE=$(cd "$CLIENT/.." && pwd)
OUT=${1:?usage: speed_modes_check.sh OUT_DIR [PORT]}
WANT=${2:-}
SCENARIO=$TREE/scenarios/speed_modes.kscen
. "$HERE/ports.sh"
. "$HERE/server_bin.sh"
pick_server "$TREE" "$CLIENT/build/cpp/OpenKenshi-server"
[ -x "$SERVER" ] || [ "$SHARED" = 1 ] || SERVER=$TREE/cpp/build/OpenKenshi-server
KCLIENT=$CLIENT/build/kclient
[ -x "$KCLIENT" ] || { echo "speed_modes_check: no $KCLIENT (build target kclient)" >&2; exit 2; }
[ -x "$SERVER" ] || { echo "speed_modes_check: no OpenKenshi-server (build target ksim_server)" >&2; exit 2; }
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
SCRIPT=$OUT/check.txt
LEN=1500	# frames per mode
# Num6 cycles 2 (the start) -> 3 Group -> 0 Walk -> 1 Jog -> 2 Run. Each phase: cycle, wait, ask for the readback, order a 200 u move (east, west, ...), sample the wire.
NAMES=(group walk jog run)
{
	echo "5 set animate 1"
	echo "10 set pos -50885,2915"
	echo "12 set alt 130"
	echo "14 set yaw 0"
	echo "16 set pitch -40"
	echo "20 portrait Slow"
	echo "21 portrait add Mid"
	echo "22 portrait add Fast"
	for k in 0 1 2 3; do
		S=$((100 + k * LEN))
		if [ $((k % 2)) = 0 ]; then X=-50770; else X=-50970; fi
		echo "$S key KP_6 down"
		echo "$((S + 3)) key KP_6 up"
		echo "$((S + 60)) dump wire Slow"
		echo "$((S + 60)) dump wire Mid"
		echo "$((S + 60)) dump wire Fast"
		echo "$((S + 70)) move $X 2915"
		for f in $(seq $((S + 75)) 10 $((S + LEN - 60))); do
			echo "$f dump wire Slow"; echo "$f dump wire Mid"; echo "$f dump wire Fast"
		done
		echo "$((S + 400)) screenshot $OUT/mode_${NAMES[$k]}.png"
	done
	echo "$((100 + 4 * LEN)) quit"
} > "$SCRIPT"
START_PORT=$WANT start_server_on_free_port "$OUT/server.log" env -C "$TREE" "$SERVER" ${SRV_ARGS[@]+"${SRV_ARGS[@]}"} --listen "127.0.0.1:@PORT@" --scenario-file "$SCENARIO"
pid=$SERVER_PID; PORT=$SERVER_PORT
trap 'kill $pid 2>/dev/null || true' EXIT
HEADLESS_TIMEOUT=900 nice -n 10 "$HERE/headless.sh" -- "$KCLIENT" --debug --simlink "127.0.0.1:$PORT" --script "$SCRIPT" > "$OUT/client.log" 2>&1 || true
kill $pid 2>/dev/null || true
trap - EXIT
# wire <id> frame F tick T complete C at X Z fwd .. action A flags 0xH ...  ->  phase from the frame, per-character tracks
grep -E '^wire [0-9]+ frame' "$OUT/client.log" > "$OUT/wire.txt" || true
[ -s "$OUT/wire.txt" ] || { echo "speed_modes_check: FAIL (no wire lines: see client.log)"; exit 1; }
awk -v len=$LEN -v names="${NAMES[*]}" '
	function absf(v) { return v < 0 ? -v : v }
	BEGIN { split(names, nm, " ") }
	{
		id = $2; f = $4 + 0; t = $6 + 0; x = $10 + 0; z = $11 + 0
		fl = 0; for (i = 1; i <= NF; i++) { if ($i == "flags") { fl = strtonum($(i + 1)) } }
		k = int((f - 100) / len); if (k < 0 || k > 3) { next }
		n = ++cnt[k, id]; T[k, id, n] = t; X[k, id, n] = x; Z[k, id, n] = z
		mode[k, id] = int(fl / 131072) % 4; run[k, id] = int(fl / 4096) % 2
		ids[id] = 1
		if (n == 1) { mode0[k, id] = mode[k, id] }
	}
	END {
		fail = 0
		printf "%-6s %-4s %-5s %-4s %-9s %-9s %-8s\n", "mode", "id", "read", "run", "u/s", "arrive_t", "moved"
		for (k = 0; k <= 3; k++) {
			for (id in ids) {
				n = cnt[k, id]; sp[k, id] = -1
				if (n < 10) { printf "%-6s %s: only %d samples\n", nm[k + 1], id, n; fail = 1; continue }
				# the order starts at the first sample whose position differs from the first by > 0.5 u; speed over the 60..140 u stretch
				x0 = X[k, id, 1]; z0 = Z[k, id, 1]; lo = 0; hi = 0; arr = 0
				fx = X[k, id, n]; fz = Z[k, id, n]
				for (i = 1; i <= n; i++) {
					d = sqrt((X[k, id, i] - x0) ^ 2 + (Z[k, id, i] - z0) ^ 2)
					if (!lo && d >= 60) { lo = i } if (!hi && d >= 140) { hi = i }
					if (!arr && sqrt((X[k, id, i] - fx) ^ 2 + (Z[k, id, i] - fz) ^ 2) < 2) { arr = i }
				}
				if (lo && hi && T[k, id, hi] > T[k, id, lo]) {
					dd = sqrt((X[k, id, hi] - X[k, id, lo]) ^ 2 + (Z[k, id, hi] - Z[k, id, lo]) ^ 2)
					sp[k, id] = dd / ((T[k, id, hi] - T[k, id, lo]) * 0.05)
				}
				at[k, id] = arr ? T[k, id, arr] : -1
				mv[k, id] = sqrt((fx - x0) ^ 2 + (fz - z0) ^ 2)
				printf "%-6s %-4s %-5d %-4d %-9.2f %-9.2f %-8.1f\n", nm[k + 1], id, mode[k, id], run[k, id], sp[k, id], arr ? (T[k, id, arr] - T[k, id, 1]) * 0.05 : -1, mv[k, id]
				want = (k == 0) ? 3 : k - 1
				if (mode[k, id] != want || mode0[k, id] != want) { printf "  FAIL: %s readback %d, want %d\n", id, mode[k, id], want; fail = 1 }
				if (sp[k, id] < 0 || mv[k, id] < 150) { printf "  FAIL: %s did not walk the 200 u (moved %.1f)\n", id, mv[k, id]; fail = 1 }
			}
		}
		# per character: Walk (k1) < Jog (k2) < Run (k3)
		slow = 1e9
		for (id in ids) {
			if (!(sp[1, id] < sp[2, id] && sp[2, id] < sp[3, id])) { printf "  FAIL: %s walk %.1f jog %.1f run %.1f is not increasing\n", id, sp[1, id], sp[2, id], sp[3, id]; fail = 1 }
			if (sp[3, id] < slow) { slow = sp[3, id]; slowid = id }
		}
		amin = 1e9; amax = -1e9
		for (id in ids) {
			if (absf(sp[0, id] - slow) > 0.05 * slow) { printf "  FAIL: group speed of %s is %.1f, the slowest member runs %.1f (id %s)\n", id, sp[0, id], slow, slowid; fail = 1 }
			if (at[0, id] < amin) { amin = at[0, id] } if (at[0, id] > amax) { amax = at[0, id] }
		}
		printf "group arrival spread %.2f s (first %d, last %d ticks)\n", (amax - amin) * 0.05, amin, amax
		if ((amax - amin) * 0.05 > 1.0) { print "  FAIL: group did not arrive together"; fail = 1 }
		exit fail
	}' "$OUT/wire.txt" | tee "$OUT/table.txt"
rc=${PIPESTATUS[0]}
for n in "${NAMES[@]}"; do [ -f "$OUT/mode_$n.png" ] || { echo "speed_modes_check: no mode_$n.png"; rc=1; }; done
echo "speed_modes_check: $([ "$rc" = 0 ] && echo PASS || echo FAIL)"
exit "$rc"
