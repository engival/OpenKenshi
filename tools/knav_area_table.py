#!/usr/bin/env python3
"""The area table (kenshi-k16.7.293): knav_area_table's lines as a markdown report.

  tools/knav_area_table.py AFTER.tsv [--base BASE.tsv] [--trace SOME.tsv] [--zones "x,z x,z ..."]

Per zone: our walkable area (outdoor + interiors, xz u2) against the shipped navtiles' (outdoor + every interior), the town window
(the zone's building boxes), the tops no link joins to ground, and the list outside 10 %, each zone classed by where its difference
sits. A zone whose shipped zone hash is stale is no reference (the original rebakes it on load): named, not compared.
With --base (the same tool's lines from the base build): what moved in or out of 10 %, and the bake time of both.
"""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import sys


def read(path):
	zones, interiors, errors = {}, [], []
	for line in open(path):
		f = line.rstrip("\n").split("\t")
		if f[0] == "Z":
			z = dict(x=int(f[1]), z=int(f[2]), ours=float(f[3]), tops=float(f[4]), interiors=float(f[5]), floatClosed=float(f[6]), floatRim=float(f[7]),
				shipOut=float(f[8]), shipInt=float(f[9]), ship=float(f[10]), verdict=f[12], townOurs=float(f[13]), townShip=float(f[14]), boxes=int(f[15]),
				polys=int(f[16]), cullFaces=int(f[17]), cullTops=float(f[18]), cullGround=float(f[19]), cullWindows=int(f[20]), capped=int(f[21]),
				cutPolys=int(f[22]) if len(f) > 23 else 0, cutArea=float(f[23]) if len(f) > 23 else 0.0, deepOurs=float(f[24]) if len(f) > 27 else 0.0,
				deepShip=float(f[25]) if len(f) > 27 else 0.0, joined=float(f[26]) if len(f) > 27 else -1.0, ms=float(f[-1]))
			z["ratio"] = z["ours"] / z["ship"] if z["ship"] > 0 else 0.0
			zones[(z["x"], z["z"])] = z
		elif f[0] == "I":
			interiors.append(dict(x=int(f[1]), z=int(f[2]), id=f[3], ours=float(f[4]), info=f[5], ship=float(f[6])))
		elif f[0] == "E":
			errors.append(line.rstrip("\n"))
	return zones, interiors, errors


KEPT = {}


def classed(z):
	"""Where the difference sits, from the zone's own figures."""
	outdoor = z["ours"] - z["interiors"]
	if z["ship"] <= 0:
		return "no shipped area"
	if abs(z["ratio"] - 1) <= 0.10:
		return "inside 10 %"
	notes = []
	if z["deepOurs"] > 0.5 * z["ours"] and z["deepShip"] < 0.05 * z["ship"]:
		notes.append("sea: the shipped mesh lies on the sea surface (%.2f M u2 of it under the sea level), ours on the sea floor (%.2f M u2 more than 4 u under) and without"
			" its steep slopes" % (z["deepShip"] / 1e6, z["deepOurs"] / 1e6))
	elif z["ratio"] > 1.10 and abs((z["ours"] - z["tops"]) / z["ship"] - 1) <= 0.10:
		notes.append("tops: object tops linked to the ground that the shipped mesh lacks (%.2f M u2 of tops; Gen::tops, review item A)" % (z["tops"] / 1e6))
	elif z["ratio"] > 1.10:
		notes.append("ground: %.2f M u2 more outdoor area than shipped (tops %.2f M); the original keeps a region only with a seed of the zone's own" % ((outdoor - z["shipOut"]) / 1e6,
			z["tops"] / 1e6))
		if (z["x"], z["z"]) in KEPT:
			notes.append("%.2f M u2 of ours holds no seed of this zone and stays through a neighbour's" % (KEPT[(z["x"], z["z"])] / 1e6))
	else:
		notes.append("ground: %.2f M u2 less outdoor area than shipped; not traced" % ((z["shipOut"] - outdoor) / 1e6))
	if z["shipInt"] > 0 and abs(z["interiors"] / z["shipInt"] - 1) > 0.10 and abs(z["interiors"] - z["shipInt"]) > 0.02 * z["ship"]:
		notes.append("interiors %.2f of shipped" % (z["interiors"] / z["shipInt"]))
	return "; ".join(notes)


def inside(z):
	return abs(z["ratio"] - 1) <= 0.10


def M(v):
	return "%.3f" % (v / 1e6)


def main():
	args = sys.argv[1:]
	base = None
	named = []
	if "--base" in args:
		base = read(args[args.index("--base") + 1])[0]
		del args[args.index("--base"):args.index("--base") + 2]
	if "--trace" in args:  # T lines of a later run of the tool over some zones: the area kept through a neighbour's seed
		for line in open(args[args.index("--trace") + 1]):
			f = line.rstrip("\n").split("\t")
			if f[0] == "T" and len(f) > 8:
				KEPT[(int(f[1]), int(f[2]))] = float(f[8])
		del args[args.index("--trace"):args.index("--trace") + 2]
	if "--zones" in args:
		named = [tuple(int(v) for v in pair.split(",")) for pair in args[args.index("--zones") + 1].split()]
		del args[args.index("--zones"):args.index("--zones") + 2]
	zones, interiors, errors = read(args[0])
	live = [z for z in zones.values() if z["verdict"] in ("CURRENT", "unverifiable") and z["ship"] > 0]
	stale = [z for z in zones.values() if z["verdict"] == "STALE"]
	none = [z for z in zones.values() if z["verdict"] == "none"]
	out = [z for z in live if not inside(z)]
	print("## World table\n")
	print("%d zones baked (%d errors). Shipped tile: %d compared (zone hash CURRENT %d, unverifiable %d), %d stale (not compared), %d with no shipped tile.\n" % (len(zones),
		len(errors), len(live), sum(z["verdict"] == "CURRENT" for z in live), sum(z["verdict"] == "unverifiable" for z in live), len(stale), len(none)))
	print("| | ours M u2 | shipped M u2 | ours / shipped |\n|---|---|---|---|")
	for name, rows in (("compared zones", live), ("stale zones", stale)):
		ours, ship = sum(z["ours"] for z in rows), sum(z["ship"] for z in rows)
		print("| %s (%d) | %.1f | %.1f | %.4f |" % (name, len(rows), ours / 1e6, ship / 1e6, ours / ship if ship else 0))
	print("\nCompared zones within 10 %%: %d of %d. Outside: %d (over %d, under %d).\n" % (len(live) - len(out), len(live), len(out), sum(z["ratio"] > 1.1 for z in out),
		sum(z["ratio"] < 0.9 for z in out)))
	every = list(zones.values())
	print("Tops in a component no link joins to ground (all zones): closed inside the zone %.0f u2, reaching the zone rim %.0f u2. The world cull dropped %.2f M u2 of tops and"
		" %.2f M u2 of ground (%d faces; %d components left undecided); the last cut took %.2f M u2 of top polygons (%d).\n" % (sum(z["floatClosed"] for z in every),
		sum(z["floatRim"] for z in every), sum(z["cullTops"] for z in every) / 1e6, sum(z["cullGround"] for z in every) / 1e6, sum(z["cullFaces"] for z in every),
		sum(z["capped"] for z in every), sum(z["cutArea"] for z in every) / 1e6, sum(z["cutPolys"] for z in every)))
	print("Bake: %.0f s over all zones (one thread each), mean %.1f s, worst %.0f s.\n" % (sum(z["ms"] for z in every) / 1e3, sum(z["ms"] for z in every) / 1e3 / max(len(every), 1),
		max(z["ms"] for z in every) / 1e3))

	def row(z):
		b = base.get((z["x"], z["z"])) if base else None
		return "| %d,%d | %s | %s | %.3f | %s | %s | %s | %s | %s | %s | %s |" % (z["x"], z["z"], M(z["ours"]), M(z["ship"]), z["ratio"], "%.3f" % b["ratio"] if b else "",
			M(z["tops"]), M(z["interiors"]) + " / " + M(z["shipInt"]), "%.0f / %.0f" % (z["floatClosed"], z["floatRim"]),
			(M(z["townOurs"]) + " / " + M(z["townShip"])) if z["boxes"] else "-", z["verdict"], classed(z))

	head = "| zone | ours | shipped | ours / shipped | base | tops | interiors ours / shipped | tops unlinked: closed / at rim (u2) | town window ours / shipped | hash | class |\n|---|---|---|---|---|---|---|---|---|---|---|"
	if named:
		print("### Named zones (M u2)\n\n" + head)
		for key in named:
			if key in zones:
				print(row(zones[key]))
		print()
	print("### Compared zones outside 10 %% (%d; M u2)\n\n%s" % (len(out), head))
	for z in sorted(out, key=lambda z: -abs(z["ratio"] - 1)):
		print(row(z))
	print("\n### Stale shipped zones (not compared: the original rebakes them on load)\n")
	print(" ".join("%d,%d(%.2f)" % (z["x"], z["z"], z["ratio"]) for z in sorted(stale, key=lambda z: (z["z"], z["x"]))) + "\n")
	print("### Zones with no shipped tile (%d)\n" % len(none))
	print("Ours bakes %d of them with walkable area, %.1f M u2 in all; %d come out empty.\n" % (sum(z["ours"] > 0 for z in none), sum(z["ours"] for z in none) / 1e6,
		sum(z["ours"] <= 0 for z in none)))
	print(" ".join("%d,%d(%s)" % (z["x"], z["z"], M(z["ours"])) for z in sorted(none, key=lambda z: (z["z"], z["x"])) if z["ours"] > 0) + "\n")

	paired = [i for i in interiors if i["id"] != "-" and i["info"] != "-"]
	off = [i for i in paired if i["ship"] > 0 and abs(i["ours"] / i["ship"] - 1) > 0.10]
	print("### Interiors\n")
	print("%d of ours, %d shipped; %d paired (nearest shipped interior to our building's box centre, within 400 u), %d of ours unpaired, %d shipped unpaired. Paired area: ours %.2f M u2,"
		" shipped %.2f M u2. Pairs outside 10 %%: %d. The 30 with the largest difference:\n" % (sum(i["id"] != "-" for i in interiors), sum(i["info"] != "-" for i in interiors),
		len(paired), sum(i["info"] == "-" for i in interiors), sum(i["id"] == "-" for i in interiors), sum(i["ours"] for i in paired) / 1e6, sum(i["ship"] for i in paired) / 1e6, len(off)))
	print("| zone | ours (building id) | u2 | shipped (info) | u2 | ours / shipped |\n|---|---|---|---|---|---|")
	for i in sorted(off, key=lambda i: -abs(i["ours"] - i["ship"]))[:30]:
		print("| %d,%d | %s | %.0f | %s | %.0f | %.2f |" % (i["x"], i["z"], i["id"], i["ours"], i["info"].split(";")[0], i["ship"], i["ours"] / i["ship"]))

	if base:
		both = [(base[k], zones[k]) for k in zones if k in base and zones[k]["verdict"] in ("CURRENT", "unverifiable") and zones[k]["ship"] > 0]
		print("\n### Against the base build\n")
		print("Inside 10 %% on the base and outside now: %s. Outside on the base and inside now: %s.\n" % (
			" ".join("%d,%d(%.3f->%.3f)" % (a["x"], a["z"], b["ratio"], a["ratio"]) for b, a in both if inside(b) and not inside(a)) or "none",
			" ".join("%d,%d(%.3f->%.3f)" % (a["x"], a["z"], b["ratio"], a["ratio"]) for b, a in both if not inside(b) and inside(a)) or "none"))
		shared = [(base[k], zones[k]) for k in zones if k in base]
		print("Tops no link joins to ground, base -> now: closed %.0f -> %.0f u2, at the rim %.0f -> %.0f u2. Bake time over the %d zones both runs hold: %.0f s -> %.0f s.\n" % (
			sum(b["floatClosed"] for b, a in shared), sum(a["floatClosed"] for b, a in shared), sum(b["floatRim"] for b, a in shared), sum(a["floatRim"] for b, a in shared),
			len(shared), sum(b["ms"] for b, a in shared) / 1e3, sum(a["ms"] for b, a in shared) / 1e3))
	for line in errors:
		print("ERROR " + line)


main()
