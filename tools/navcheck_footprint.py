#!/usr/bin/env python3
"""navcheck_footprint.py: the zones holding a placement of a building type, for `navcheck_report.py --footprint` (kenshi-k16.7.736).

	tools/navcheck_footprint.py [--data DIR] [--names] NAME_OR_SID [NAME_OR_SID ...]    (install found by kenshi_install.py)
	tools/navcheck_footprint.py "Storm House"

A BUILDING record matches when its sid equals the argument or its name contains it (case-insensitive). Prints one line, the zones as
"x,z x,z ..." (the cell of the zone file; the layers overlay per cell by instance id, building_geometry.load_placements), ready for
`--footprint "$(tools/navcheck_footprint.py ...)"`. --names also prints the matched records and the placement counts on stderr.
Zones are the footprint of a made-nav change: the zones holding a placement whose nav the change produces (kenshi-k16.7.735).
"""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import collections, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kenshi_install
BUILDING = 0	# record type of BUILDING (building_catalogue.py)
from building_geometry import load_records, load_placements


def main():
	args, data, names = sys.argv[1:], None, False
	if "--data" in args:
		i = args.index("--data")
		data = args[i + 1]
		del args[i:i + 2]
	if "--names" in args:
		args.remove("--names")
		names = True
	if not args:
		print(__doc__)
		return 2
	data = kenshi_install.data_dir(data)
	recs = load_records(data)
	want = {sid for sid, r in recs.items() if r.get("type") == BUILDING and any(a == sid or a.lower() in r["name"].lower() for a in args)}
	if not want:
		print("navcheck_footprint: no BUILDING record matches %s" % " ".join(args), file=sys.stderr)
		return 1
	zones = collections.Counter(cell for cell, _, ref, _, _ in load_placements(data) if ref in want)
	if names:
		for sid in sorted(want):
			print("record %s %s" % (sid, recs[sid]["name"]), file=sys.stderr)
		print("%d placements in %d zones" % (sum(zones.values()), len(zones)), file=sys.stderr)
	print(" ".join("%d,%d" % c for c in sorted(zones, key=lambda c: (c[1], c[0]))))
	return 0


if __name__ == "__main__":
	sys.exit(main())
