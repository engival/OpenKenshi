#!/bin/bash
case "${1:-}" in -h|--help) echo "usage: ${0##*/} [args]"; sed -n '2,9{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# travel_run.sh NAME PORT WALLSECS SPEED DX: a KSIM_PROFILE server on a new game "Guy with a dog" driven by travel_probe.py (one far move_to DX
# units east, the view following the leader), kenshi-k16.6.604. Writes NAME.{ticks.csv,server.log,probe.txt,meta} in the current directory.
# Run in the heavy lane: tools/wheavy.sh tools/travel_run.sh ...
# The server runs the runtime mesh (shipped navtiles + the recipe bake), as a player's does; set KENSHI_NAV_CACHE_SHARED to the shared cache
# or the first run bakes the world cold. KSIM_NAVWORLD=DIR runs an old knav_bake --world bake instead (kenshi-ffmi.85: the default used to
# be the 2026-11-17 world bake, so hub5x runs never walked the current mesh).
N=$1; P=$2; S=$3; V=$4; DX=$5
T=$(cd "$(dirname "$0")/.." && pwd)
KSIM_PROFILE_TICKS=$PWD/$N.ticks.csv KSIM_PROFILE_JSON=30 $T/cpp/build-prof/OpenKenshi-server --listen 127.0.0.1:$P \
	--scenario newgame --start "${KSIM_START:-47924-rebirth.mod}" ${KSIM_NAVWORLD:+--navworld "$KSIM_NAVWORLD"} ${KSIM_SERVER_ARGS} > $N.server.log 2>&1 &
SP=$!
# the world load: wait for the listen port (a fixed sleep failed once the load took ~51 s), bounded, stop if the server dies
while kill -0 $SP 2>/dev/null && ! (exec 3<>/dev/tcp/127.0.0.1/$P) 2>/dev/null && [ $SECONDS -lt 300 ]; do sleep 2; done
echo "load before: $(cat /proc/loadavg)" > $N.meta
C0=$(awk '{print $14+$15}' /proc/$SP/stat)
python3 -I $T/tools/travel_probe.py $P $S $V $DX > $N.probe.txt 2>&1
C1=$(awk '{print $14+$15}' /proc/$SP/stat)
echo "load after: $(cat /proc/loadavg)" >> $N.meta
echo "server cpu (1/100 s) during the run: $((C1-C0)), wall $S s" >> $N.meta
kill -TERM $SP
