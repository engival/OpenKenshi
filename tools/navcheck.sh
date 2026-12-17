#!/bin/sh
case "${1:-}" in -h|--help) echo "usage: ${0##*/} [args]"; sed -n '2,9{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# Whole-world navmesh check (kenshi-k16.7.329): a baked cache tree against the shipped navtiles, zone by zone, plus the ratchet against a baseline tree.
# Reads the trees, never bakes and never writes into them. Docs: docs/formats/NAVMESH_CACHE.md "Whole-world navmesh check".
# Usage: tools/navcheck.sh TREE [BASELINE_TREE]       TREE = .../w<recipe>_<worldKey>
#   Report dir: $NAVCHECK_OUT (default navcheck_out/ in this checkout; CI sets its own)/<tree name>/: rows.tsv (the reader's rows), report.tsv,
#   interiors.tsv, summary.md, verdict.txt, bead_title.txt, bead_body.md (the bead for the sim lead; tools/ci_navcheck.sh files it).
#   A tree's rows are kept beside a stamp (the reader binary, the tree's file count and newest file) and made again when the stamp differs.
# Env: NAVCHECK_BIN (knav_navcheck; default cpp/build beside this checkout), NAVCHECK_JOBS (default 4), NAVCHECK_THRESHOLDS (default
#   cpp/tests/navcheck_thresholds.tsv), NAVCHECK_ROUTES_BIN (knav_navroutes beside the reader) and NAVCHECK_ROUTES (the named routes' list, default
#   cpp/tests/navcheck_routes.tsv; kenshi-k16.7.340: no list or no binary = no route rows), NAVCHECK_NAVTILES (a shipped-tile directory in place of the game data's: the tree test),
#   NAVCHECK_REF (a knav_refpack file: the original's regenerated meshes as the reference in place of the shipped tiles; kenshi-k16.7.337;
#   point NAVCHECK_OUT elsewhere so the two reports do not share a rows stamp).
# NAVCHECK_DOODADS: the doodad class's records (default cpp/tests/navcheck_doodads.tsv, kenshi-k16.7.387; a missing file = no doodads, every dd_ column 0), NAVCHECK_DOODAD_SITES: extra
#   footprints "x z r name" for the data-free tree test, NAVCHECK_USE_SITES: extra interactables "x y z range" (same).
# NAVCHECK_FOOTPRINT: the change's footprint zones "x,z x,z ..." (kenshi-k16.7.736; tools/navcheck_footprint.py NAME derives it from a building type): the per-zone
#   footprint gate rows apply there only, and the zones outside it that moved at all are listed. Without it the footprint gates do not run.
# Runs the reader in bands of zone rows under nice -n 10; blocking, so run it in the background. Exit 0 whatever the verdict (verdict.txt), 1 / 2 on an error.
set -e
[ -d "$1" ] || { echo "usage: tools/navcheck.sh TREE [BASELINE_TREE]" >&2; exit 2; }
here="$(cd "$(dirname "$0")/.." && pwd)"
bin="${NAVCHECK_BIN:-$here/cpp/build/knav_navcheck}"
jobs="${NAVCHECK_JOBS:-4}"
fpopt=""
[ -n "$NAVCHECK_FOOTPRINT" ] && fpopt="--footprint"
thr="${NAVCHECK_THRESHOLDS:-$here/cpp/tests/navcheck_thresholds.tsv}"
root="${NAVCHECK_OUT:-$here/navcheck_out}"
[ -x "$bin" ] || { echo "navcheck: no $bin (build target knav_navcheck)" >&2; exit 2; }
dds="${NAVCHECK_DOODADS-$here/cpp/tests/navcheck_doodads.tsv}"
ddopt=""
[ -n "$dds" ] && [ -f "$dds" ] && ddopt="--doodads $dds"
[ -n "$NAVCHECK_DOODAD_SITES" ] && ddopt="$ddopt --doodad-sites $NAVCHECK_DOODAD_SITES"
[ -n "$NAVCHECK_USE_SITES" ] && ddopt="$ddopt --use-sites $NAVCHECK_USE_SITES"
[ -f "$thr" ] || { echo "navcheck: no thresholds file $thr" >&2; exit 2; }

# rows TREE OUTDIR: the reader over the whole world in $jobs bands (zone rows), merged in row order into OUTDIR/rows.tsv
rows() {
	tree="$1"; out="$2"
	mkdir -p "$out"
	stamp="$(md5sum < "$bin" | cut -c1-32) $(ls "$tree" | grep -c '^zone_.*\.knav$') $(ls -t "$tree" | head -n 1) ${NAVCHECK_NAVTILES:-} ${NAVCHECK_REF:-} $ddopt $(cat /dev/null ${dds:+"$dds"} ${NAVCHECK_DOODAD_SITES:+"$NAVCHECK_DOODAD_SITES"} ${NAVCHECK_USE_SITES:+"$NAVCHECK_USE_SITES"} 2>/dev/null | md5sum | cut -c1-8)"
	[ -s "$out/rows.tsv" ] && [ "$(cat "$out/rows.stamp" 2>/dev/null)" = "$stamp" ] && return 0
	part="$out/.part.$$"
	mkdir -p "$part"
	band=$((64 / jobs)); [ $((band * jobs)) -ge 64 ] || band=$((band + 1))
	pids=""; i=0; z0=0
	while [ "$z0" -lt 64 ]
	do
		z1=$((z0 + band - 1)); [ "$z1" -le 63 ] || z1=63
		if [ -n "$NAVCHECK_REF" ]
		then nice -n 10 "$bin" --ref "$NAVCHECK_REF" $ddopt "$tree" 0 "$z0" 63 "$z1" > "$part/$(printf %02d $i).tsv" 2> "$part/$(printf %02d $i).err" &
		elif [ -n "$NAVCHECK_NAVTILES" ]
		then nice -n 10 "$bin" --navtiles "$NAVCHECK_NAVTILES" $ddopt "$tree" 0 "$z0" 63 "$z1" > "$part/$(printf %02d $i).tsv" 2> "$part/$(printf %02d $i).err" &
		else nice -n 10 "$bin" $ddopt "$tree" 0 "$z0" 63 "$z1" > "$part/$(printf %02d $i).tsv" 2> "$part/$(printf %02d $i).err" &
		fi
		pids="$pids $!"
		i=$((i + 1)); z0=$((z1 + 1))
	done
	failed=0
	for p in $pids; do wait "$p" || failed=1; done
	if [ "$failed" != 0 ]; then cat "$part"/*.err >&2; rm -rf -- "$out/.part.$$"; echo "navcheck: the reader failed on $tree" >&2; return 1; fi
	{ "$bin" --header; for f in "$part"/*.tsv; do grep -v '^#' "$f" || true; done; } > "$out/rows.tsv"
	cat "$part"/*.err > "$out/reader.err"
	rm -rf -- "$out/.part.$$"
	echo "$stamp" > "$out/rows.stamp"
}

# routes TREE OUTDIR: the named routes (knav_navroutes) over the tree into OUTDIR/routes.rows.tsv; nothing when there is no list or no binary
rbin="${NAVCHECK_ROUTES_BIN:-$(dirname "$bin")/knav_navroutes}"
rlist="${NAVCHECK_ROUTES:-$here/cpp/tests/navcheck_routes.tsv}"
routes() {
	[ -x "$rbin" ] && [ -f "$rlist" ] || { rm -f -- "$2/routes.rows.tsv"; return 0; }
	nice -n 10 "$rbin" "$1" "$rlist" > "$2/routes.rows.tsv" 2> "$2/routes.err" || { cat "$2/routes.err" >&2; echo "navcheck: the route runner failed on $1" >&2; return 1; }
}

name="$(basename "$1")"
rows "$1" "$root/$name"
routes "$1" "$root/$name"
extra=""
[ -s "$root/$name/routes.rows.tsv" ] && extra="--routes $root/$name/routes.rows.tsv"
if [ -n "$2" ]
then
	bname="$(basename "$2")"
	rows "$2" "$root/$bname"
	routes "$2" "$root/$bname"
	[ -s "$root/$bname/routes.rows.tsv" ] && extra="$extra --base-routes $root/$bname/routes.rows.tsv"
	python3 -I "$here/tools/navcheck_report.py" --rows "$root/$name/rows.tsv" --label "${name%%_*}" --out "$root/$name" --base "$root/$bname/rows.tsv" --base-label "${bname%%_*}" --thresholds "$thr" $extra ${fpopt:+"$fpopt" "$NAVCHECK_FOOTPRINT"}
else
	python3 -I "$here/tools/navcheck_report.py" --rows "$root/$name/rows.tsv" --label "${name%%_*}" --out "$root/$name" --thresholds "$thr" $extra ${fpopt:+"$fpopt" "$NAVCHECK_FOOTPRINT"}
fi
echo "navcheck: report in $root/$name (summary.md, report.tsv); bead text in bead_title.txt / bead_body.md"
