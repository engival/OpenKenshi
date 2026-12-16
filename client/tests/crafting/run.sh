#!/bin/bash
# crafting (kenshi-k16.2.604.1): run.sh OUT. The crafting wire against ksim 121bf3fc0+ (KSIM_SERVER): crafting.kscen, a script of `dump crafting` and `craft ...` ops. Port: PORT. SCRIPT=name.txt picks the script (default probe.txt).
. "$(dirname "${BASH_SOURCE[0]}")/../../tools/help.sh"; help_flag "$@"
set -u
. "$(dirname "${BASH_SOURCE[0]}")/../need_data.sh"
. "$(dirname "${BASH_SOURCE[0]}")/../runcheck.sh"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd "$here/../../.." && pwd)
. "$tree/client/tools/server_bin.sh"	# pick_server: KSIM_SERVER, else the shared master build, else this build dir's (kenshi-k16.2.306.1)
pick_server "$tree" "$tree/client/build/cpp/OpenKenshi-server"	# 'server: shared PATH' / 'server: built (reason)'
server=$SERVER
out=$(mkdir -p "${1:?out dir}" && cd "$1" && pwd)
. "$(dirname "${BASH_SOURCE[0]}")/../../tools/ports.sh"
port=$(pick_port "${PORT:-}") || exit 3
script="$here/${SCRIPT:-probe.txt}"
[ -f "$script" ] || { echo "run.sh: no script $script" >&2; exit 2; }
"$server" ${SRV_ARGS[@]+"${SRV_ARGS[@]}"} --listen 127.0.0.1:$port --scenario-file "${KSCEN:-$here/crafting.kscen}" --debug-view > "$out/server.log" 2>&1 &
pid=$!
for i in $(seq 240); do grep -q "^listening" "$out/server.log" && break; ps -p $pid > /dev/null || break; sleep 0.5; done
server_listening "$out/server.log" $pid $port
sed "s|OUTDIR|$out|g" "$script" > "$out/script.txt"
cd "$tree" && timeout ${TIMEOUT:-300} client/tools/headless.sh -- stdbuf -oL "$tree/client/build/kclient" --simlink 127.0.0.1:$port --debug --script "$out/script.txt" > "$out/client.log" 2>&1
rc=$?
ps -o args= -p "$pid" 2>/dev/null | grep -q -- "--listen 127.0.0.1:$port" && kill "$pid"
echo "client rc $rc; log $out/client.log"
run_status "$rc" "$out/script.txt" 1 || exit 1
exit $rc
