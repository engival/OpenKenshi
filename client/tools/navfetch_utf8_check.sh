#!/bin/bash
# navfetch installs into a root whose name holds non-ASCII letters (kenshi-glhwg): a fake tree + manifest served by python's http.server on
# loopback, knavfetch_test installs it into "<scratch>/nävcache". Usage: navfetch_utf8_check.sh <build-dir> [port]
set -eu
case "${1:-}" in -h|--help) sed -n '2,3p' "$0" | sed 's/^# \{0,1\}//'; exit 0;; esac
B=$(realpath "${1:?build dir}")
PORT=${2:-47835}
W=$(mktemp -d "${TMPDIR:-/tmp}/navfetch_utf8.XXXXXX")
trap 'kill ${SRV:-0} 2>/dev/null || true; rm -rf -- "${TMPDIR:-/tmp}/navfetch_utf8.${W##*.}"' EXIT
mkdir -p "$W/srv"
python3 -I - "$W/srv" <<'PY'
import hashlib, sys, zipfile
d = sys.argv[1]
tree = "wtest_0123abcd"
asset = "navmesh-%s.zip" % tree
body = {"zone_%d_%d.knav" % (i, j): bytes([(i * 7 + j) & 255]) * (5000 + i * 100 + j) for i in range(3) for j in range(2)}
with zipfile.ZipFile(d + "/" + asset, "w", zipfile.ZIP_DEFLATED) as z:
    for k, v in body.items(): z.writestr(tree + "/" + k, v)
data = open(d + "/" + asset, "rb").read()
open(d + "/navmesh-manifest.txt", "w").write("tree %s\nrecipe test\ndatahash 0123abcd\nfiles %d\nbytes %d\nsource test\nasset %s %d %s\n" % (tree, len(body), sum(map(len, body.values())), asset, len(data), hashlib.sha256(data).hexdigest()))
PY
(cd "$W/srv" && exec python3 -I -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1) &
SRV=$!
for _ in $(seq 50); do curl -sf "http://127.0.0.1:$PORT/navmesh-manifest.txt" >/dev/null && break; sleep 0.1; done
ROOT="$W/nävcache"
timeout 60 "$B/knavfetch_test" "http://127.0.0.1:$PORT/" "$ROOT"
ls "$ROOT/wtest_0123abcd" | wc -l | grep -qx 6
[ ! -e "$ROOT/navmesh-wtest_0123abcd.zip.part" ]
echo "navfetch_utf8_check ok"
