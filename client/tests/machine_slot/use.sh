#!/bin/bash
# machine_slot use run (kenshi-29wcw.1): use.sh NAME OUT PORT TX TZ TY SX SZ [ALT]. The Wanderer starts at SX,SZ (y TY), the machine thing nearest TX,TZ is ordered `interact 4` (use),
# then `dump machine @char:Wanderer@` (machine-nodes: the record's nodes + the slot sent; machine: slot resolved, drawn node; machine-check) and a top-down shot of the machine.
# One user per run: two users on a two-node piece would take both nodes, the second the free one whatever its side. Env: KSIM_SERVER (a sim at ksim d32e5100f or later; default this tree's build).
# Wait (frames) WAIT_F default 2200. The scenario is a copy of machine_camp's start with the Wanderer moved: OUT/NAME.kscen.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); TREE=$(cd "$HERE/../../.." && pwd)
NAME=$1; OUT=$2; PORT=$3; TX=$4; TZ=$5; TY=$6; SX=$7; SZ=$8; ALT=${9:-60}; mkdir -p "$OUT"
sed -e "s|x=64742 y=800 z=-49440|x=$SX y=$TY z=$SZ|" "$TREE/scenarios/machine_camp.kscen" | sed -e "s|centre=64742,-49500|centre=$TX,$TZ|" > "$OUT/$NAME.kscen"
cat > "$OUT/$NAME.txt" <<EOS
300 select id=@char:Wanderer@
310 echo target=@thing:machine:~$TX,$TZ@
320 interact id=@thing:machine:~$TX,$TZ@ 4
${WAIT_F:-1800} dump chars
$((${WAIT_F:-1800}+10)) dump machine @char:Wanderer@
$((${WAIT_F:-1800}+15)) dump machine all
$((${WAIT_F:-1800}+20)) set pos $TX,$TZ
$((${WAIT_F:-1800}+21)) set alt $ALT
$((${WAIT_F:-1800}+22)) set yaw 0
$((${WAIT_F:-1800}+23)) set pitch -89
$((${WAIT_F:-1800}+60)) screenshot $OUT/$NAME.png
$((${WAIT_F:-1800}+100)) quit
EOS
HEADLESS_TIMEOUT=600 nice -n 10 "$TREE/client/tools/headless.sh" -W 1280 -H 720 -- "$TREE/client/tools/demo.sh" --port "$PORT" --scenario-file "$OUT/$NAME.kscen" -- --debug --size 1280x720 --script "$OUT/$NAME.txt" > "$OUT/$NAME.log" 2>&1 || true
grep -E '^machine|^script echo|bad script|MACHINE|unresolved' "$OUT/$NAME.log" | cut -c1-700 | tee "$OUT/$NAME.dump"
