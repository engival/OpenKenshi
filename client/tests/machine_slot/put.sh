#!/bin/bash
# machine_slot put-in run (kenshi-k16.2.587): put.sh B|C OUT_DIR PORT. B: the Storm House roof bed at -51187,2598 (use node 1 is the order's arrival point);
# C: the bed at -51219,2627 (node 0 is). Each scenario starts the Carrier beside that bed (sideB.kscen, sideC.kscen: bed_putin with the pair moved).
# Env: KSIM_SERVER (a sim at ksim d0efbf309 or later); KCLIENT (default: headless.sh -- this tree's kclient).
# Prints the dump machine lines: machine-nodes (the record's nodes in its own order + the slot sent), machine (slot resolved, drawn node, Bip01), machine-check.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); TREE=$(cd "$HERE/../../.." && pwd)
export KCLIENT=${KCLIENT:-"$TREE/client/tools/headless.sh -- $TREE/client/build/kclient"}
SIDE=$1; OUT=$2; PORT=$3; mkdir -p "$OUT"
case $SIDE in B) BX=-51187; BZ=2598; CX=-51196; CZ=2606;; C) BX=-51219; BZ=2627; CX=-51210; CZ=2619;; *) echo "B or C"; exit 2;; esac
BED="@thing:bed:~$BX,$BZ@"
cat > "$OUT/script$SIDE.txt" <<EOS
400 select id=@char:Carrier@
410 echo bed=$BED
420 interact id=@char:Sleeper@ 8
1200 interact id=$BED 9
2200 dump chars
2210 dump machine @char:Sleeper@
2300 set pos $CX,$CZ
2301 set alt ${ALT:-190}
2302 set yaw 0
2303 set pitch -89
2400 screenshot $OUT/side$SIDE.png
2500 quit
EOS
HEADLESS_TIMEOUT=300 nice -n 10 "$TREE/client/tools/demo.sh" --port "$PORT" --scenario-file "$HERE/side$SIDE.kscen" -- --debug --size 1280x720 --script "$OUT/script$SIDE.txt" > "$OUT/run$SIDE.log" 2>&1 || true
grep -E '^machine|^script echo|bad script' "$OUT/run$SIDE.log" | cut -c1-600
