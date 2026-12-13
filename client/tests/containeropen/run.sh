#!/bin/bash
# Usage: run.sh SCRIPT OUT (SCRIPT: a .txt here without .txt). PORT (default 47838). Runs scenarios/order_sounds against a headless kclient (client/tests/containeropen/double_open.txt).
#
# Ids move with the build's world data (kenshi-k16.2.304.2): the scripts name characters and things by run-time tokens (client/README.md "Id tokens").
. "$(dirname "${BASH_SOURCE[0]}")/../../tools/help.sh"; help_flag "$@"
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd "$here/../../.." && pwd)
out=$(mkdir -p "${2:?out dir}" && cd "$2" && pwd)
script="$here/${1:?script name}.txt"

run()	# run SCRIPTFILE LOG: one headless session against the order_sounds scenario
{
	cd "$tree" && HEADLESS_TIMEOUT=300 nice -n 10 timeout 300 client/tools/headless.sh -W 1280 -H 720 -- client/tools/demo.sh --port "${PORT:-47838}" \
		--scenario-file "$tree/scenarios/order_sounds.kscen" -- --play order_sounds --script "$1" > "$2" 2>&1
	echo "rc $?"
}

sed -e "s#OUTDIR#$out#g" "$script" > "$out/script.txt"
run "$out/script.txt" "$out/run.log"
grep -E "^(container|body|trade):|sim click|window" "$out/run.log" | cut -c1-200
