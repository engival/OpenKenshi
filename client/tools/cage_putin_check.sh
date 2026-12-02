#!/bin/bash
# The cage carry layer (kenshi-ogqkv; kb881 defects b and c). A selected character carries a KO'd body; a REAL right click on the cage (the free camera aims the
# screen centre at it, no `groundclick`, no `interact`) is the sim's put-in:
#   A. the outdoor Prisoner Cage (scenarios/cage_outdoor.kscen): `hints at` the centre lists "Put in <name>" (cursor use); one right click sends order 60 action 9
#      (`click hint: put_in_cage`, `sim click ...: put in cage KEY`, `put in KEY applied`), CAGES holds the body (`dump chars` shows it caged);
#      a second carried body right clicked in the full cage: the sim refuses (occupied) and the HUD says "The cage is full." (the `message:` line, a shot).
#   B. the shop cage piece (Heft slave shop, scenarios/cage_shop.kscen): the same click puts the body in.
# Needs a server with ksim 617dc6718 (the put-in rework, k16.6.765; on master).
# Exit 0 PASS, 1 FAIL.  usage: cage_putin_check.sh OUT_DIR [PORT]   (CASES="A B": the subset)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
TREE=$(cd "$HERE/../.." && pwd)
OUT=${1:?usage: cage_putin_check.sh OUT_DIR [PORT]}
PORTARG=(); [ -n "${2:-}" ] && PORTARG=(--port "$2")
CASES=${CASES:-"A B"}
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
fail() { echo "cage_putin_check: FAIL ($*)"; exit 1; }
run_case() {	# name scenario script
	HEADLESS_TIMEOUT=300 nice -n 10 "$HERE/headless.sh" -W 1280 -H 720 -- "$HERE/demo.sh" ${PORTARG[@]+"${PORTARG[@]}"} --navworld "$HOME/git/kenshi/navworld" \
		--scenario-file "$2" -- --size 1280x720 --script "$3" > "$OUT/$1.log" 2>&1 || true
	grep -q 'simlink: server: HELLO timeout' "$OUT/$1.log" && fail "case $1: HELLO timeout: rerun when the machine is quiet"
	return 0
}
for c in $CASES; do
	case $c in
	A)	cat > "$OUT/A.txt" <<EOS
1500 select id=51520
1510 interact id=51521 8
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
2320 select id=51520
2330 interact id=51522 8
2700 mouse pos 640 360
2710 mouse down right
2712 mouse up right
2800 screenshot $OUT/A_full.png
2820 quit
EOS
		run_case A "$TREE/scenarios/cage_outdoor.kscen" "$OUT/A.txt"
		grep -q 'Put in .*Cage' "$OUT/A.log" || fail "A: no \"Put in <cage>\" hint at the cage"
		grep -q 'click hint: put_in_cage' "$OUT/A.log" || fail "A: the right click was not the put-in row"
		grep -Eq 'CAGES decoded: 1 51521->[0-9]+ locked' "$OUT/A.log" || fail "A: the body is not in the cage (no CAGES entry for it)"
		grep -q '^message: The cage is full\.' "$OUT/A.log" || fail "A: the full cage's refusal is not worded (see A.log)"
		grep -E 'put in [0-9]+ REJECTED' "$OUT/A.log" | grep -qv 'REJECTED: occupied' && fail "A: a put-in refusal other than occupied"
		echo "cage_putin_check: case A PASS (outdoor cage: hint, one right click puts the body in, the full cage says \"The cage is full.\")";;
	B)	cat > "$OUT/B.txt" <<EOS
1500 select id=51521
1510 interact id=51523 8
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
		grep -Eq 'CAGES decoded: [0-9]+ .*51523->[0-9]+ locked' "$OUT/B.log" || fail "B: the body is not in the cage (no CAGES entry for it)"
		echo "cage_putin_check: case B PASS (shop cage piece)";;
	esac
done
echo "cage_putin_check: PASS"
