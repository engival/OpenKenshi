#!/bin/bash
# Runs on the runtime mesh (the server's shipped navtiles + patch cache, no world bake; kenshi-w0082).
# The cage carry layer (kenshi-ogqkv; kb881 defects b and c). A selected character carries a KO'd body; a REAL right click on the cage (the free camera aims the
# screen centre at it, no `groundclick`, no `interact`) is the sim's put-in:
#   A. the outdoor Prisoner Cage (scenarios/cage_outdoor.kscen): `hints at` the centre lists "Put in <name>" (cursor use); one right click sends order 60 action 9
#      (`click hint: put_in_cage`, `sim click ...: put in cage KEY`, `put in KEY applied`), CAGES holds the body (`dump chars` shows it caged);
#      a second carried body right clicked in the full cage: the sim refuses (occupied) and the HUD says "The cage is full." (the `message:` line, a shot).
#   B. the shop cage piece (Heft slave shop, scenarios/cage_shop.kscen): the same click puts the body in.
#   C. the zone-placed Prisoner Pole (scenarios/cage_pole.kscen): the same click.
#   D. a player-built Prisoner Pole (scenarios/cage_pole_built.kscen: `building ... built=1 stand=1`): the click sends the wire BUILDING id (order 60 action 9,
#      kenshi-jhqmm); D1 as the scenario stands it, D2 after F5 quicksave + Ctrl+F9 quickload of that game. Then the second KO'd body (Sleeper2) is
#      picked up and the full pole hovered: `hints at` lists "Put in Prisoner Pole (occupied)", the right click is refused (REJECTED: occupied, HUD "The cage is
#      full."), and the CAGES entry names cage = the pole's wire BUILDING id, the id the hint prints in "put in cage <id>" (kenshi-xnkja).
# Needs a server with ksim 33dd3815e (CAGES carries a player-built cage by its wire BUILDING id, k16.6.862; on master; it includes the put-in rework 617dc6718).
# Exit 0 PASS, 1 FAIL.  usage: cage_putin_check.sh OUT_DIR [PORT]   (CASES="A B": the subset)
. "$(dirname "${BASH_SOURCE[0]}")/help.sh"; help_flag "$@"
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TREE=$(cd "$HERE/../.." && pwd)
OUT=${1:?usage: cage_putin_check.sh OUT_DIR [PORT]}
PORTARG=(); [ -n "${2:-}" ] && PORTARG=(--port "$2")
CASES=${CASES:-"A B C D"}
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
sleeper_id() { sed -n 's/^script echo: sleeper=//p' "$1" | head -1; }	# the body's wire id of this run (the script's `echo sleeper=@char:Sleeper@`)
fail() { echo "cage_putin_check: FAIL ($*)"; exit 1; }
run_case() {	# name scenario script
	HEADLESS_TIMEOUT=300 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} \
		--scenario-file "$2" -- --size 1280x720 --script "$3" > "$OUT/$1.log" 2>&1 || true
	grep -q 'simlink: server: HELLO timeout' "$OUT/$1.log" && fail "case $1: HELLO timeout: rerun when the machine is quiet"
	return 0
}
for c in $CASES; do
	case $c in
	A)	cat > "$OUT/A.txt" <<EOS
1500 select id=@char:Wanderer@
1510 interact id=@char:Sleeper@ 8
1511 echo sleeper=@char:Sleeper@
1701 set pos 81808,46963
1702 set alt 40
1703 set yaw 0
1704 set pitch -89
1850 mouse pos 640 360
1860 hints at 640 360
1870 mouse down right
1872 mouse up right
2300 dump chars
2310 screenshot $OUT/A_in.png
2320 select id=@char:Wanderer@
2330 interact id=@char:Sleeper2@ 8
2700 mouse pos 640 360
2710 mouse down right
2712 mouse up right
2800 screenshot $OUT/A_full.png
2820 quit
EOS
		run_case A "$TREE/scenarios/cage_outdoor.kscen" "$OUT/A.txt"
		grep -q 'Put in .*Cage' "$OUT/A.log" || fail "A: no \"Put in <cage>\" hint at the cage"
		grep -q 'click hint: put_in_cage' "$OUT/A.log" || fail "A: the right click was not the put-in row"
		grep -Eq "CAGES decoded: 1 $(sleeper_id "$OUT/A.log")->[0-9]+ locked" "$OUT/A.log" || fail "A: the body is not in the cage (no CAGES entry for it)"
		grep -q '^message: The cage is full\.' "$OUT/A.log" || fail "A: the full cage's refusal is not worded (see A.log)"
		grep -E 'put in [0-9]+ REJECTED' "$OUT/A.log" | grep -qv 'REJECTED: occupied' && fail "A: a put-in refusal other than occupied"
		echo "cage_putin_check: case A PASS (outdoor cage: hint, one right click puts the body in, the full cage says \"The cage is full.\")";;
	B)	cat > "$OUT/B.txt" <<EOS
1500 select id=@char:Wanderer@
1510 interact id=@char:Sleeper@ 8
1511 echo sleeper=@char:Sleeper@
1701 set pos 68356,-71101
1702 set alt 40
1703 set yaw 0
1704 set pitch -89
2400 mouse pos 640 360
2410 hints at 640 360
2420 mouse down right
2422 mouse up right
3000 dump chars
3010 screenshot $OUT/B_in.png
3020 quit
EOS
		run_case B "$TREE/scenarios/cage_shop.kscen" "$OUT/B.txt"
		grep -q 'click hint: put_in_cage' "$OUT/B.log" || fail "B: the right click on the shop's cage piece was not the put-in row"
		grep -Eq "CAGES decoded: [0-9]+ .*$(sleeper_id "$OUT/B.log")->[0-9]+ locked" "$OUT/B.log" || fail "B: the body is not in the cage (no CAGES entry for it)"
		echo "cage_putin_check: case B PASS (shop cage piece)";;
	C)	cat > "$OUT/C.txt" <<EOS
1500 select id=@char:Wanderer@
1510 interact id=@char:Sleeper@ 8
1511 echo sleeper=@char:Sleeper@
1701 set pos -47084,-56225
1702 set alt 40
1703 set yaw 0
1704 set pitch -89
1850 mouse pos 640 360
1860 hints at 640 360
1870 mouse down right
1872 mouse up right
2300 dump chars
2310 screenshot $OUT/C_in.png
2320 quit
EOS
		run_case C "$TREE/scenarios/cage_pole.kscen" "$OUT/C.txt"
		grep -q 'Put in Prisoner Pole' "$OUT/C.log" || fail "C: no \"Put in Prisoner Pole\" hint at the zone-placed pole"
		grep -q 'click hint: put_in_cage' "$OUT/C.log" || fail "C: the right click was not the put-in row"
		grep -Eq "CAGES decoded: 1 $(sleeper_id "$OUT/C.log")->[0-9]+ locked" "$OUT/C.log" || fail "C: the body is not on the pole (no CAGES entry for it)"
		echo "cage_putin_check: case C PASS (zone-placed Prisoner Pole)";;
	D)	for v in D1 D2; do
		{
			if [ $v = D2 ]; then cat <<EOS
200 key F5 down
202 key F5 up
400 key CTRL down
402 key F9 down
404 key F9 up
406 key CTRL up
EOS
			fi
			cat <<EOS
1500 select id=@char:Wanderer@
1510 interact id=@char:Sleeper@ 8
1511 echo sleeper=@char:Sleeper@
1701 set pos -47030,-56225
1702 set alt 40
1703 set yaw 0
1704 set pitch -89
1850 mouse pos 640 360
1860 hints at 640 360
1870 mouse down right
1872 mouse up right
2300 dump chars
2310 screenshot $OUT/${v}_in.png
2320 select id=@char:Wanderer@
2330 interact id=@char:Sleeper2@ 8
2700 mouse pos 640 250
2710 hints at 640 250
2720 mouse down right
2722 mouse up right
2800 screenshot $OUT/${v}_full.png
2820 quit
EOS
		} > "$OUT/$v.txt"
		run_case $v "$TREE/scenarios/cage_pole_built.kscen" "$OUT/$v.txt"
		grep -q 'Put in Prisoner Pole' "$OUT/$v.log" || fail "$v: no \"Put in Prisoner Pole\" hint at the built pole"
		grep -q 'click hint: put_in_cage' "$OUT/$v.log" || fail "$v: the right click was not the put-in row"
		grep -Eq "CAGES decoded: 1 $(sleeper_id "$OUT/$v.log")->[0-9]+ locked" "$OUT/$v.log" || fail "$v: the body is not on the pole (no CAGES entry for it)"
		grep -q 'Put in Prisoner Pole (occupied)' "$OUT/$v.log" || fail "$v: the full pole's hint does not say (occupied) (see $v.log)"
		grep -q 'REJECTED: occupied' "$OUT/$v.log" || fail "$v: the second body's put-in was not refused as occupied"
		grep -q '^message: The cage is full\.' "$OUT/$v.log" || fail "$v: the full pole's refusal is not worded (see $v.log)"
		grep -E 'put in [0-9]+ REJECTED' "$OUT/$v.log" | grep -qv 'REJECTED: occupied' && fail "$v: a put-in refusal other than occupied"
		wid=$(grep -oE 'put in cage [0-9]+' "$OUT/$v.log" | head -1 | grep -oE '[0-9]+$')
		[ -n "$wid" ] || fail "$v: the hint prints no \"put in cage <id>\""
		grep -Eq "CAGES decoded: [0-9]+ .*$(sleeper_id "$OUT/$v.log")->$wid locked" "$OUT/$v.log" || fail "$v: CAGES does not name the pole by its wire BUILDING id $wid (see $v.log)"
		done
		echo "cage_putin_check: case D PASS (player-built Prisoner Pole, wire BUILDING id: as stood and after a quickload)";;
	esac
done
echo "cage_putin_check: PASS"
