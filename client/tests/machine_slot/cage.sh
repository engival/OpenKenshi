#!/bin/bash
# machine_slot cage put-in run (kenshi-29wcw.1; ksim 5250f90ba, kenshi-k16.6.929): cage.sh A|B|C OUT PORT. The Wanderer carries the KO'd Sleeper and a real right click on the cage puts it in
# (the cage_putin_check.sh cases: A outdoor Prisoner Cage, B Heft shop cage piece, C zone-placed Prisoner Pole). Then `dump chars` (the body's machine tail: slot 0xFF expected),
# `dump machine @char:Sleeper@` (machine-nodes: the record's nodes + the slot sent; machine: slot resolved, drawn node; machine-check) and a top-down shot of the cage.
# Env: KSIM_SERVER (a sim at ksim 5250f90ba or later; default this tree's build).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); TREE=$(cd "$HERE/../../.." && pwd)
CASE=$1; OUT=$2; PORT=$3; mkdir -p "$OUT"
case $CASE in A) SC=cage_outdoor; CX=81808; CZ=46963; WT=2400;; B) SC=cage_shop; CX=68356; CZ=-71101; WT=2400;; C) SC=cage_pole; CX=-47084; CZ=-56225; WT=1850;; *) echo "A, B or C"; exit 2;; esac
cat > "$OUT/cage$CASE.txt" <<EOS
1500 select id=@char:Wanderer@
1510 interact id=@char:Sleeper@ 8
1701 set pos $CX,$CZ
1702 set alt ${ALT:-40}
1703 set yaw 0
1704 set pitch -89
$WT mouse pos 640 360
$((WT+10)) mouse down right
$((WT+12)) mouse up right
$((WT+700)) dump chars
$((WT+710)) dump machine @char:Sleeper@
$((WT+720)) screenshot $OUT/cage$CASE.png
$((WT+740)) camera char Sleeper
$((WT+760)) screenshot $OUT/cage${CASE}_close.png
$((WT+770)) set pos ${SX:-$CX},${SZ:-$CZ}
$((WT+771)) set alt ${SALT:-30}
$((WT+772)) set yaw ${SYAW:-0}
$((WT+773)) set pitch ${SPITCH:--20}
$((WT+800)) screenshot $OUT/cage${CASE}_side.png
$((WT+830)) quit
EOS
HEADLESS_TIMEOUT=600 nice -n 10 "$TREE/client/tools/headless.sh" -W 1280 -H 720 -- "$TREE/client/tools/demo.sh" --port "$PORT" --scenario-file "$TREE/scenarios/$SC.kscen" -- --debug --size 1280x720 --script "$OUT/cage$CASE.txt" > "$OUT/cage$CASE.log" 2>&1 || true
grep -E '^machine|Sleeper|CAGES decoded|put in|bad script|unresolved' "$OUT/cage$CASE.log" | cut -c1-600 | tee "$OUT/cage$CASE.dump"
