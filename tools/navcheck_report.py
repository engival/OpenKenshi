#!/usr/bin/env python3
"""Whole-world navmesh check, the report half (kenshi-k16.7.329): knav_navcheck rows -> report.tsv, summary.md, verdict, bead text.

  tools/navcheck_report.py --rows ROWS.tsv --label w106 --out DIR [--base BASE_ROWS.tsv --base-label w103] [--thresholds FILE]
      [--routes ROUTES.tsv [--base-routes BASE_ROUTES.tsv]]      (knav_navroutes rows: the named routes, kenshi-k16.7.340)
      [--footprint "x,z x,z ..."]      (the change's footprint zones; tools/navcheck_footprint.py derives it from a building type)

Gate / info split (kenshi-k16.7.736, the call of kenshi-k16.7.735): only the rows the thresholds file names with a `gate` row decide the verdict. `gate METRIC world`:
the world row of METRIC; `gate METRIC *`: the per-zone row, every zone; `gate METRIC footprint`: the per-zone row in the --footprint zones only. Every other failing
row (and a footprint row outside the footprint) is printed as INFO, never FAIL. The zones outside the footprint whose counts moved at all are listed apart.

ROWS.tsv is knav_navcheck's output over a cache tree (one Z row per zone, I rows per shipped interior). Without --base only the absolute
rows of the thresholds file are checked; with it the ratchet rows too: no zone worse than the baseline in a metric by more than its tolerance.
Thresholds (cpp/tests/navcheck_thresholds.tsv, owned by the sim lead; format in its header). A `ratchet` row compares two bakes of one zone, so a zone the baseline did not bake has none; a zone baked in the baseline and not now is
worse. Exit 0 whatever the verdict (the verdict is in
verdict.txt and the bead files); exit 2 on a usage or input error.

Doodad class (kenshi-k16.7.387): the reader splits the top-related counts DD_SPLIT into the plain columns (the rest: off the footprints of the small
wilderness objects of cpp/tests/navcheck_doodads.tsv) and dd_<metric> (on them). Every ratchet row on a split metric fails the zone on the rest only; the same
row read on dd_<metric> puts the zone under JUDGE (listed with the doodad records and sites, not a FAIL). A `ratchet dd_<metric> world` row is the sanity row: a
class-wide jump still fails. D rows (one per doodad placement holding counts) name the doodads.
"""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import os
import sys

CLASSES = "sl_ground sl_top sl_int st_ground st_top st_int".split()  # slivers / straight corners by class (kenshi-k16.7.348); ship_<name> = the shipped side
DD_SPLIT = "slivers straight sl_ground sl_top sl_int st_ground st_top st_int fold_pairs fold_area open_edges tile_open steps links comps island_area cut_area".split()
DD_INTS = set(DD_SPLIT) - {"fold_area", "island_area", "cut_area"}
INTS = set(CLASSES + ["ship_" + c for c in CLASSES]) | {"dd_" + c for c in DD_INTS} | {"slivers", "ship_slivers", "straight", "ship_straight", "fold_pairs", "open_edges", "tile_open", "steps", "links", "comps", "ship_comps", "int_n", "int_ref", "int_off", "offmesh", "straight_poly", "ship_straight_poly", "one_way", "fold_int",
	"int_cut", "int_sealed", "height_gap", "use_n", "use_edge", "use_none", "use_island", "use_off", "use_sealed", "ship_use_off"}
# lower is better for these (the ratchet reads "worse" as "larger"); every other metric is worse when smaller
LOWER = {"dd_" + c for c in DD_SPLIT} | set("sl_ground sl_top sl_int st_ground st_top st_int slivers straight fold_pairs fold_area fold_worst open_edges tile_open steps comps island_area cut_area height_gap int_off area_dev int_cut use_none use_island use_off routes_bad one_way".split())
# a world row sums these over the zones baked in both trees; area_ratio / area_dev are then taken from the summed areas of the live zones
SUMS = ["dd_" + c for c in DD_SPLIT] + "sl_ground sl_top sl_int st_ground st_top st_int ours ours_int ours_sea ours_shallow ours_swim cut_area fold_pairs fold_area slivers straight open_edges tile_open steps links island_area height_gap int_ref int_off offmesh int_cut int_sealed use_n use_edge use_none use_island use_off use_sealed ship_use_off one_way fold_int fold_int_area".split()
BAKED = ("ok", "noship")  # states with a mesh of ours


class Bad(Exception):
	pass


def read_rows(path):
	"""(columns, {(x, z): zone}, [interior], [unreached interactable], [doodad placement]) of a knav_navcheck rows file; Bad when it is not this reader's format."""
	cols, zones, interiors, uses, doodads = None, {}, [], [], []
	for line in open(path):
		f = line.rstrip("\n").split("\t")
		if f[0] == "#Z":
			cols = f[5:]
		elif f[0] == "D":
			if len(f) != 7 + len(DD_SPLIT):
				raise Bad("%s: a D row of %d fields does not fit the doodad columns (rows of another reader version?)" % (path, len(f)))
			doodads.append(dict(x=int(f[1]), z=int(f[2]), source=f[3], name=f[4], px=f[5], pz=f[6], counts={c: float(v) for c, v in zip(DD_SPLIT, f[7:])}))
		elif f[0] == "Z":
			if cols is None or len(f) != 5 + len(cols):
				raise Bad("%s: a Z row of %d fields does not fit its header (rows of another reader version?)" % (path, len(f)))
			z = dict(x=int(f[1]), z=int(f[2]), state=f[3], hash=f[4])
			for name, v in zip(cols, f[5:]):
				z[name] = int(v) if name in INTS else float(v)
			zones[(z["x"], z["z"])] = z
		elif f[0] == "I" and len(f) == 10:
			interiors.append(dict(x=int(f[1]), z=int(f[2]), id=f[3], hash=f[4], ours=float(f[5]), ship=float(f[6]), ratio=float(f[7]), reach=float(f[8]), shut=float(f[9])))
		elif f[0] == "U" and len(f) == 12:
			uses.append(f[1:])
	if cols is None:
		raise Bad("%s: no #Z header" % path)
	return cols, zones, interiors, uses, doodads


def read_routes(path):
	"""[route] of a knav_navroutes rows file (kenshi-k16.7.340): dicts with name, doors, expect, result (pass | FAIL), found, length, straight, points, end_dxz, end_dy, stop, zones, check, note."""
	out = []
	for line in open(path):
		f = line.rstrip("\n").split("\t")
		if f[0] == "R":
			if len(f) < 16:
				raise Bad("%s: an R row of %d fields (rows of another reader version?)" % (path, len(f)))
			out.append(dict(name=f[1], doors=f[2], expect=f[3], result=f[4], found=f[5] == "1", length=float(f[6]), straight=float(f[7]), points=int(f[8]), end_dxz=float(f[9]),
				end_dy=float(f[10]), stop=(f[11], f[12], f[13]), zones=f[14], check=f[15], note=f[16] if len(f) > 16 else ""))
	return out


def route_world(routes):
	"""The world metrics of the named routes: how many, how many break their expectation."""
	return dict(routes_n=len(routes), routes_bad=sum(r["result"] != "pass" for r in routes))


def derive(z):
	"""The figures the thresholds read. A zone is a reference ("live") when it is baked, has shipped area and its shipped hash is not STALE."""
	z["live"] = z["state"] == "ok" and z["hash"] != "STALE" and z["ship"] > 0
	z["area_ratio"] = z["ours"] / z["ship"] if z["live"] else None
	z["area_dev"] = abs(z["area_ratio"] - 1.0) if z["live"] else None
	return z


def world(zones, keys):
	"""The world row over `keys`: sums of our counts, and the area ratio over the live zones among them."""
	w = {name: sum(zones[k].get(name, 0) for k in keys) for name in SUMS}
	live = [zones[k] for k in keys if zones[k]["live"]]
	for name in ("ours", "ship", "ours_sea", "ship_sea", "ours_int", "ship_int"):
		w["live_" + name] = sum(z[name] for z in live)
	w["area_ratio"] = w["live_ours"] / w["live_ship"] if w["live_ship"] > 0 else None
	w["area_dev"] = abs(w["area_ratio"] - 1.0) if w["area_ratio"] is not None else None
	return w


def read_thresholds(path):
	"""Rows: kind metric scope limit note (the file's header explains them)."""
	rows = []
	if not path:
		return rows
	for line in open(path):
		if line.startswith("#") or not line.strip():
			continue
		f = line.rstrip("\n").split("\t")
		f += [""] * (5 - len(f))
		if f[0] not in ("ratchet", "abs", "except", "gate"):
			raise Bad("%s: unknown row kind '%s'" % (path, f[0]))
		limits = dict(kv.split("=") for kv in f[3].split(",") if "=" in kv)
		if f[0] == "gate":
			if f[2] not in ("world", "*", "footprint"):
				raise Bad("%s: gate row scope must be world, * or footprint, not '%s'" % (path, f[2]))
			rows.append(dict(kind="gate", metric=f[1], scope=f[2]))
			continue
		rows.append(dict(kind=f[0], metric=f[1], world=f[2] == "world",
			zones=None if f[2] in ("*", "world") else {tuple(int(v) for v in p.split(",")) for p in f[2].split()},
			limits={k: float(v) for k, v in limits.items()}, note=f[4]))
	return rows


def over(r, m, v, b):
	"""Why value v of metric m breaks row r (b: the baseline's value, a ratchet row), or None."""
	if v is None:
		return None
	if r["kind"] == "abs":
		if "max" in r["limits"] and v > r["limits"]["max"] + 1e-12:
			return "%s %.4g > %g" % (m, v, r["limits"]["max"])
		if "min" in r["limits"] and v < r["limits"]["min"] - 1e-12:
			return "%s %.4g < %g" % (m, v, r["limits"]["min"])
	elif b is not None:
		tol = r["limits"].get("abs", 0.0) + r["limits"].get("rel", 0.0) * abs(b)
		if (v - b if m in LOWER else b - v) > tol + 1e-12:
			return "%s %.4g vs baseline %.4g (tolerance %.3g)" % (m, v, b, tol)
	return None


def check(zones, base, rows, routes=None, base_routes=None, footprint=()):
	"""(gate, info, world_gate, world_info, judge): {(x,z): [reason, ...]} of the zones worse than their rows that GATE (a `gate` row of the metric: scope * or, in the
	footprint, footprint), the same for the rows that are INFO, the same two as [reason, ...] for the world rows, and {(x,z): [reason, ...]} of the zones whose
	doodad counts are worse by a ratchet row (JUDGE: not a failure). Without gate rows only a zone lost since the baseline and a named route that passed before and fails now gate."""
	bad, info, world_bad, world_info, skip, judge = {}, {}, [], [], {}, {}
	gates = {}
	for r in rows:
		if r["kind"] == "gate":
			gates.setdefault(r["metric"], set()).add(r["scope"])

	def put(key, m, why):
		(bad if "*" in gates.get(m, ()) or ("footprint" in gates.get(m, ()) and key in footprint) else info).setdefault(key, []).append(why)
	for r in rows:
		if r["kind"] == "except":
			skip.setdefault(r["metric"], set()).update(r["zones"] or ())
	base = base or {}
	for key, b in base.items():
		# a zone baked in the baseline and not now is worse, whatever its row says now
		if b["state"] in BAKED and (key not in zones or zones[key]["state"] not in BAKED):
			bad.setdefault(key, []).append("state %s (baseline %s)" % (zones[key]["state"] if key in zones else "no row", b["state"]))
	both = [k for k, z in zones.items() if z["state"] in BAKED and k in base and base[k]["state"] in BAKED]
	now, then = world(zones, both), world(base, both) if base else None
	every = world(zones, [k for k, z in zones.items() if z["state"] in BAKED])
	if routes is not None:
		now.update(route_world(routes))
		every.update(route_world(routes))
		if then is not None and base_routes is not None:
			then.update(route_world(base_routes))
		for r in routes:
			was = [b for b in (base_routes or []) if b["name"] == r["name"] and b["doors"] == r["doors"]]
			if r["result"] != "pass" and was and was[0]["result"] == "pass":
				world_bad.append("route %s (%s doors, expect %s): passed on the baseline, now %s" % (r["name"], r["doors"], r["expect"], r["check"] or "ends %.0f u off" % r["end_dxz"]))
	for r in rows:
		if r["kind"] in ("except", "gate"):
			continue
		m = r["metric"]
		if r["world"]:
			why = over(r, m, now.get(m) if r["kind"] == "ratchet" else every.get(m), then.get(m) if then else None)
			if why:
				(world_bad if "world" in gates.get(m, ()) else world_info).append("world " + why)
			continue
		for key, z in zones.items():
			if r["zones"] is not None and key not in r["zones"] or z["state"] not in BAKED:
				continue
			if r["kind"] == "abs" and key in skip.get(m, ()):
				continue
			b = base.get(key)
			# the ratchet compares two bakes of the zone: a zone the baseline did not bake has no "before"
			why = over(r, m, z.get(m), b.get(m) if b is not None and b["state"] in BAKED else None)
			if why:
				put(key, m, why)
			if r["kind"] == "ratchet" and m in DD_SPLIT and b is not None and b["state"] in BAKED:
				why = over(r, "dd_" + m, z.get("dd_" + m), b.get("dd_" + m))
				if why:
					judge.setdefault(key, []).append(why)
	return bad, info, world_bad, world_info, judge


def moved_outside(zones, base, cols, footprint):
	"""[(zone, [column now / before, ...])] of the zones baked in both trees, outside the footprint, whose counts moved at all: a non-local change, or another merge between the baselines."""
	out = []
	for key, z in sorted(zones.items(), key=lambda kv: (kv[0][1], kv[0][0])):
		b = base.get(key)
		if key in footprint or b is None or z["state"] not in BAKED or b["state"] not in BAKED:
			continue
		diff = ["%s %s / %s" % (c, fmt(z[c]), fmt(b[c])) for c in cols if isinstance(z.get(c), (int, float)) and c in b and abs(z[c] - b[c]) > 1e-9]
		if diff:
			out.append((key, diff))
	return out


def fmt(v):
	return "" if v is None else ("%.4f" % v if isinstance(v, float) and abs(v) < 100 else "%.0f" % v if isinstance(v, float) else str(v))


BASE_COLS = ["area_ratio", "fold_area", "open_edges", "steps", "slivers", "int_off", "int_cut", "use_off"]


def write_report(out, label, cols, zones, interiors, uses, base, base_label, rows, routes=None, base_routes=None, doodads=None, base_doodads=None, footprint=None):
	os.makedirs(out, exist_ok=True)
	for z in zones.values():
		derive(z)
	for z in (base or {}).values():
		derive(z)
	foot = set(footprint or ())
	bad, info, world_bad, world_info, judge = check(zones, base, rows, routes, base_routes, foot)
	nonlocal_zones = moved_outside(zones, base, cols, foot) if base and foot else []
	own = ["x", "z", "state", "hash"] + cols + ["area_ratio"]
	with open(os.path.join(out, "report.tsv"), "w") as f:
		f.write("\t".join(own + (["base_" + c for c in BASE_COLS] if base else []) + ["gate", "info", "judge"]) + "\n")
		for key in sorted(set(zones) | set(bad) | set(info), key=lambda k: (k[1], k[0])):
			z, b = zones.get(key), (base or {}).get(key)
			vals = [fmt(z.get(c)) for c in own] if z else [str(key[0]), str(key[1]), "norow"] + [""] * (len(own) - 3)
			if base:
				vals += [fmt(b.get(c)) if b else "" for c in BASE_COLS]
			vals.append("; ".join(bad.get(key, [])))
			vals.append("; ".join(info.get(key, [])))
			vals.append("; ".join(judge.get(key, [])))
			f.write("\t".join(vals) + "\n")
	ref = [i for i in interiors if i["ship"] >= 50.0 and i["hash"] != "STALE"]
	with open(os.path.join(out, "interiors.tsv"), "w") as f:
		f.write("x\tz\tid\thash\tours\tship\tratio\treach\tshut\n")
		for i in interiors:
			f.write("%d\t%d\t%s\t%s\t%.0f\t%.0f\t%.3f\t%.3f\t%.3f\n" % (i["x"], i["z"], i["id"], i["hash"], i["ours"], i["ship"], i["ratio"], i["reach"], i["shut"]))
	with open(os.path.join(out, "uses.tsv"), "w") as f:
		f.write("x\tz\tinstance\trecord\tfunction\tuse_range\tux\tuy\tuz\tours\tship\tzone_hash\n")
		for u in uses:
			f.write("\t".join(u + [zones[(int(u[0]), int(u[1]))]["hash"]]) + "\n")

	n = len(bad)
	title = "NAVCHECK %s: %s" % (label, "PASS" if n == 0 and not world_bad else "FAIL (%d gate zones, %d gate world rows)" % (n, len(world_bad)))
	title += " (footprint %d zones)" % len(foot) if foot else " (no footprint)"
	if judge:
		title += " (JUDGE %d doodad zones)" % len(judge)
	every = list(zones.values())
	baked = [z for z in every if z["state"] in BAKED]
	live = [z for z in every if z["live"]]
	stale = [z for z in every if z["state"] == "ok" and z["hash"] == "STALE"]
	md = ["# %s\n" % title]
	md.append("Tree rows: %d zones; baseline %s%s.\n" % (len(zones), base_label if base else "none", "" if base else " (ratchet rows not checked)"))
	md.append("Verdict = the gate rows only (kenshi-k16.7.735): %d gate zones, %d gate world rows; %d zones and %d world rows worse on INFO rows (shape statistics: not a verdict). "
		"Footprint (the per-zone footprint gates apply here only): %s.\n" % (n, len(world_bad), len(info), len(world_info), ("%d zones: %s" % (len(foot), " ".join("%d,%d" % k for k in sorted(foot, key=lambda k: (k[1], k[0]))))) if foot else "none given (--footprint), so the footprint gates did not run"))

	def tally(name):
		count = {}
		for z in every:
			count[z[name]] = count.get(z[name], 0) + 1
		return ", ".join("%s %d" % kv for kv in sorted(count.items()))

	md.append("States: %s. Shipped zone hash: %s.\n" % (tally("state"), tally("hash")))
	w = world(zones, [k for k, z in zones.items() if z["state"] in BAKED])
	md.append("Compared zones (baked, shipped hash not STALE): %d; walkable area ours %.1f M u2, shipped %.1f M u2, ratio %s; within 10 %%: %d, over: %d, under: %d.\n" % (
		len(live), w["live_ours"] / 1e6, w["live_ship"] / 1e6, fmt(w["area_ratio"]), sum(z["area_dev"] <= 0.1 for z in live), sum(z["area_ratio"] > 1.1 for z in live), sum(z["area_ratio"] < 0.9 for z in live)))
	md.append("Of that: interiors (ours over the shipped interiors' faces / shipped) %.2f / %.2f M u2; flat on the sea plane %.1f / %.1f M u2 (for the record: a shore polygon with one corner off the plane "
		"is not counted, and ours are cut differently); ours Shallow %.1f, Swim %.1f M u2. Ground against object tops is not split: the cache does not store which polygons are tops.\n" % (
		w["live_ours_int"] / 1e6, w["live_ship_int"] / 1e6, w["live_ours_sea"] / 1e6, w["live_ship_sea"] / 1e6, sum(z["ours_shallow"] for z in live) / 1e6, sum(z["ours_swim"] for z in live) / 1e6))
	if stale:
		so, ss = sum(z["ours"] for z in stale), sum(z["ship"] for z in stale)
		md.append("STALE zones (the original rebakes them on load: the shipped tile is no reference, no area row applies): %d; ours %.1f M u2 against the stale tiles' %.1f M u2 (%.4f), for the record.\n" % (len(stale), so / 1e6, ss / 1e6, so / ss if ss else 0))
	md.append("Interiors: %d shipped, %d checked (50 u2 or more, hash not STALE); our mesh covers 90 %% or more of the shipped faces in %d, less in %d.\n" % (
		len(interiors), len(ref), sum(i["ratio"] >= 0.9 for i in ref), sum(i["ratio"] < 0.9 for i in ref)))
	md.append("Our totals over baked zones: fold pairs %d (%.0f u2; plus %d interior fold pairs under 0.3 u2, %.1f u2, counted apart as one known class, kenshi-ffmi.53), open shared edges %d, tile-line edges unlinked %d, riser steps %d of %d links, slivers %d (shipped %d), near-straight wall-chain vertices %d (shipped %d; the old in-polygon count: ours %d, shipped %d), "
		"area the bake cut %.2f M u2, area outside each zone's largest component %.1f M u2 (shipped %.1f), off-mesh use nodes %s.\n" % (
		w["fold_pairs"], w["fold_area"], w["fold_int"], w["fold_int_area"], w["open_edges"], w["tile_open"], w["steps"], w["links"], w["slivers"], sum(z["ship_slivers"] for z in baked), w["straight"], sum(z["ship_straight"] for z in baked),
		sum(z.get("straight_poly", 0) for z in baked), sum(z.get("ship_straight_poly", 0) for z in baked),
		w["cut_area"] / 1e6, w["island_area"] / 1e6, sum(z["ship_island"] for z in baked) / 1e6, w["offmesh"] if w["offmesh"] else "n/a (none baked: kenshi-k16.7.316)"))
	if "dd_slivers" in cols:
		md.append("Doodad class (small wilderness objects, cpp/tests/navcheck_doodads.tsv; their counts are the dd_ columns and the columns above are the rest, off their footprints): "
			"%d zones hold any, riser steps %d of %d links, slivers %d, near-straight vertices %d, open shared edges %d, fold pairs %d, components %d (%.2f M u2 off the ground's), area the bake cut %.2f M u2. "
			"A ratchet row that trips on these puts the zone under JUDGE, not FAIL; the world sanity rows (`ratchet dd_<metric> world`) still fail.\n" % (
			sum(any(z.get("dd_" + c) for c in DD_SPLIT if c != "links") for z in baked), w["dd_steps"], w["dd_links"], w["dd_slivers"], w["dd_straight"], w["dd_open_edges"], w["dd_fold_pairs"],
			w["dd_comps"], w["dd_island_area"] / 1e6, w["dd_cut_area"] / 1e6))
	if "sl_ground" in cols:
		md.append("Slivers / straight boundary vertices by class (ours: the bake's polygon tags, a door counts as a top, a cache baked before kenshi-k16.7.348 reads all ground; shipped: face data -1 = ground, other = top, an interior's mesh = interior):\n")
		md.append("| class | slivers ours | slivers shipped | straight ours | straight shipped |\n|---|---|---|---|---|")
		for name, key in (("ground", "ground"), ("top", "top"), ("interior", "int")):
			md.append("| %s | %d | %d | %d | %d |" % (name, w["sl_" + key], sum(z["ship_sl_" + key] for z in baked), w["st_" + key], sum(z["ship_st_" + key] for z in baked)))
		md.append("")
	cut = [i for i in ref if i["ours"] > 0 and i["reach"] < 0.95]
	sealed = [i for i in ref if i["ours"] > 0 and i["reach"] >= 0.95 and i["shut"] < 0.05]
	md.append("Routes (per zone file; reach = joined by links to the zone's largest component, its ground): interiors with floor of ours %d, of them not wholly joined to the ground %d (`int_cut`), "
		"joined only through keyed doors %d (`int_sealed`: with every door shut they are cut off, as they must be). Interactables (placed buildings with a functionality: containers, cages, beds, machines) "
		"checked %d (%d more too near a zone edge to judge): the mesh nearest the object within its use range is on the ground's component for all but %d (no mesh in range %d, on an island %d); "
		"of those the shipped mesh reaches %d (`use_off`: uses.tsv, ours not ok and ship ok) and does not reach %d either. Shipped itself leaves %d out of reach. With every keyed door shut %d of the reached are cut off (`use_sealed`).\n" % (
		sum(i["ours"] > 0 for i in ref), len(cut), len(sealed), w["use_n"], w["use_edge"], w["use_none"] + w["use_island"], w["use_none"], w["use_island"],
		w["use_off"], w["use_none"] + w["use_island"] - w["use_off"], w["ship_use_off"], w["use_sealed"]))
	if routes is not None:
		with open(os.path.join(out, "routes.tsv"), "w") as f:
			f.write("name\tdoors\texpect\tresult\tfound\tlength\tstraight\tpoints\tend_dxz\tend_dy\tstops_at\tzones\tcheck\tnote\n")
			for r in routes:
				f.write("\t".join([r["name"], r["doors"], r["expect"], r["result"], "1" if r["found"] else "0", "%.1f" % r["length"], "%.1f" % r["straight"], str(r["points"]), "%.1f" % r["end_dxz"],
					"%.1f" % r["end_dy"], " ".join(r["stop"]), r["zones"], r["check"], r["note"]]) + "\n")
		rw = route_world(routes)
		md.append("Named routes (cpp/tests/navcheck_routes.tsv, planned on the tree's runtime mesh across zones): %d, %d break their expectation (`routes_bad`).\n" % (rw["routes_n"], rw["routes_bad"]))
		md.append("| route | doors | expect | result | length / straight | points | ends | check |\n|---|---|---|---|---|---|---|---|")
		for r in routes:
			md.append("| %s | %s | %s | %s | %.0f / %.0f | %d | %s | %s |" % (r["name"], r["doors"], r["expect"], r["result"], r["length"], r["straight"], r["points"],
				"%.1f u off (dy %.1f) at %s" % (r["end_dxz"], r["end_dy"], " ".join(r["stop"])) if r["found"] else "-", r["check"]))
		md.append("")
	if world_bad:
		md.append("## GATE: world rows worse\n")
		md += ["- " + why for why in world_bad] + [""]

	def zone_table(heading, table, column):
		md.append("## %s (%d)\n" % (heading, len(table)))
		md.append("| zone | reasons |\n|---|---|")
		for key in sorted(table, key=lambda k: (k[1], k[0]))[:60]:
			md.append("| %d,%d | %s |" % (key[0], key[1], "; ".join(table[key])))
		if len(table) > 60:
			md.append("\n... and %d more in report.tsv (column %s)." % (len(table) - 60, column))
		md.append("")

	if bad:
		zone_table("GATE: zones worse", bad, "gate")
	if nonlocal_zones:
		md.append("## Zones outside the footprint that moved at all (%d)\n" % len(nonlocal_zones))
		md.append("A non-local change, or another merge between the baselines. Column now / baseline.\n")
		md.append("| zone | columns moved |\n|---|---|")
		for key, diff in nonlocal_zones[:60]:
			md.append("| %d,%d | %s%s |" % (key[0], key[1], "; ".join(diff[:6]), " (+%d more)" % (len(diff) - 6) if len(diff) > 6 else ""))
		if len(nonlocal_zones) > 60:
			md.append("\n... and %d more." % (len(nonlocal_zones) - 60))
		md.append("")
	if world_info:
		md.append("## INFO: world rows worse (not a verdict)\n")
		md += ["- " + why for why in world_info] + [""]
	if info:
		zone_table("INFO: zones worse (not a verdict)", info, "info")

	def worst(metric, rows_, key, extra=()):
		have = sorted((z for z in rows_ if z.get(key)), key=lambda z: z[key], reverse=True)
		if not have:
			return
		md.append("### Worst 20: %s\n" % metric)
		md.append("| zone | %s |%s hash |\n|---|---|%s---|" % (metric, "".join(" %s |" % e for e in extra), "---|" * len(extra)))
		for z in have[:20]:
			md.append("| %d,%d | %s |%s %s |" % (z["x"], z["z"], fmt(z[key]), "".join(" %s |" % fmt(z.get(e)) for e in extra), z["hash"]))
		md.append("")

	if judge:
		md.append("## JUDGE: doodad counts worse (%d zones)\n" % len(judge))
		md.append("Small wilderness objects (cpp/tests/navcheck_doodads.tsv) hold these counts; the ratchet rows read them as dd_<metric>. Not a failure: someone decides whether it matters "
			"(a fallen tree you cannot climb is not a regression). Doodads named are the placements whose count rose, with the baseline's.\n")
		md.append("| zone | reasons | doodads (record, site: count now / baseline) |\n|---|---|---|")
		before = {}
		for d in base_doodads or []:
			before[(d["x"], d["z"], d["source"], d["name"], d["px"], d["pz"])] = d["counts"]
		for key in sorted(judge, key=lambda k: (k[1], k[0]))[:60]:
			tripped = [why.split()[0][3:] for why in judge[key]]
			named = []
			for d in doodads or []:
				if (d["x"], d["z"]) != key:
					continue
				was = before.get((d["x"], d["z"], d["source"], d["name"], d["px"], d["pz"]), {})
				rise = sum(d["counts"][c] - was.get(c, 0) for c in tripped)
				if rise > 0:
					named.append((rise, "%s %s (%s, %s): %s" % (d["source"], d["name"], d["px"], d["pz"], ", ".join("%s %g / %g" % (c, d["counts"][c], was.get(c, 0)) for c in tripped if d["counts"][c] != was.get(c, 0)))))
			named.sort(key=lambda t: -t[0])
			md.append("| %d,%d | %s | %s%s |" % (key[0], key[1], "; ".join(judge[key]), "; ".join(t for _, t in named[:4]) or "(counts moved with no single placement: the footprint set changed)", " (+%d more)" % (len(named) - 4) if len(named) > 4 else ""))
		if len(judge) > 60:
			md.append("\n... and %d more in report.tsv (column judge)." % (len(judge) - 60))
		md.append("")
	md.append("## Worst zones per metric\n")
	worst("area off shipped (abs(ours/shipped - 1))", live, "area_dev", ("ours", "ship"))
	worst("fold area u2", baked, "fold_area", ("fold_pairs",))
	worst("open shared edges", baked, "open_edges")
	worst("tile-line edges unlinked", baked, "tile_open")
	worst("riser steps", baked, "steps", ("links",))
	worst("area outside the largest component u2", baked, "island_area", ("comps", "ship_island", "ship_comps"))
	worst("area the bake cut u2", baked, "cut_area")
	worst("sliver polygons (under 0.5 u2 or a corner under 1 deg)", baked, "slivers", ("ship_slivers",))
	worst("near-straight boundary vertices (within 0.05 u of the chord)", baked, "straight", ("ship_straight",))
	if "sl_ground" in cols:
		worst("ground slivers", baked, "sl_ground", ("ship_sl_ground", "sl_top", "ship_sl_top"))
		worst("ground near-straight boundary vertices", baked, "st_ground", ("ship_st_ground", "st_top", "ship_st_top"))
	worst("interiors under 90 % covered (count)", baked, "int_off", ("int_ref",))
	worst("interiors not wholly joined to the ground (count)", baked, "int_cut", ("int_ref", "int_sealed"))
	worst("interactables out of reach that shipped reaches (count)", baked, "use_off", ("use_n", "use_none", "use_island", "ship_use_off"))
	if cut:
		md.append("### Interiors not joined to the ground: the 20 largest\n")
		md.append("| zone | interior | ours u2 | share joined | hash |\n|---|---|---|---|---|")
		for i in sorted(cut, key=lambda i: i["ours"] * (1 - i["reach"]), reverse=True)[:20]:
			md.append("| %d,%d | %s | %.0f | %.3f | %s |" % (i["x"], i["z"], i["id"], i["ours"], i["reach"], i["hash"]))
		md.append("")
	off = [u for u in uses if u[10] == "ok"]
	if off:
		kinds = {}
		for u in off:
			kinds[u[3]] = kinds.get(u[3], 0) + 1
		md.append("### Interactables out of reach that shipped reaches, by record (top 20 of %d kinds)\n" % len(kinds))
		md.append("| record | count |\n|---|---|")
		for name, count in sorted(kinds.items(), key=lambda kv: -kv[1])[:20]:
			md.append("| %s | %d |" % (name, count))
		md.append("")
	if ref:
		md.append("### Worst 20: interiors by cover of the shipped faces\n")
		md.append("| zone | interior | ours u2 | shipped u2 | cover | hash |\n|---|---|---|---|---|---|")
		for i in sorted(ref, key=lambda i: i["ratio"])[:20]:
			md.append("| %d,%d | %s | %.0f | %.0f | %.3f | %s |" % (i["x"], i["z"], i["id"], i["ours"], i["ship"], i["ratio"], i["hash"]))
		md.append("")
	if base:
		both = [k for k, z in zones.items() if z["state"] in BAKED and k in base and base[k]["state"] in BAKED]
		a, b = world(zones, both), world(base, both)
		md.append("## Diff against %s\n" % base_label)
		md.append("Zones baked in both: %d.\n" % len(both))
		md.append("| world total | %s | %s |\n|---|---|---|" % (base_label, label))
		for name in ["area_ratio"] + SUMS:
			md.append("| %s | %s | %s |" % (name, fmt(b.get(name)), fmt(a.get(name))))
		md.append("")
		moved = [(zones[k], base[k]) for k in both if zones[k]["area_dev"] is not None and base[k]["area_dev"] is not None]
		moved.sort(key=lambda p: p[0]["area_dev"] - p[1]["area_dev"], reverse=True)
		md.append("Area ratio further from 1 than before (by more than 0.001): %d zones; closer: %d. The 20 that moved away most:\n" % (
			sum(x["area_dev"] - y["area_dev"] > 0.001 for x, y in moved), sum(y["area_dev"] - x["area_dev"] > 0.001 for x, y in moved)))
		md.append("| zone | ratio %s | ratio %s | fold area | open edges | steps |\n|---|---|---|---|---|---|" % (base_label, label))
		for x, y in moved[:20]:
			md.append("| %d,%d | %.4f | %.4f | %.0f -> %.0f | %d -> %d | %d -> %d |" % (x["x"], x["z"], y["area_ratio"], x["area_ratio"], y["fold_area"], x["fold_area"], y["open_edges"], x["open_edges"], y["steps"], x["steps"]))
		md.append("")
	md.append("## Not seen\n\nSee docs/formats/NAVMESH_CACHE.md \"Whole-world navmesh check\": a walker getting through (doors, stairs, risers, narrow gaps), mesh against the drawn render, "
		"stale or wrong shipped zones (STALE zones have no area reference at all: most towns), seams between two zones' files, runtime-placed buildings, AI behaviour on the mesh.\n")
	open(os.path.join(out, "summary.md"), "w").write("\n".join(md))
	open(os.path.join(out, "verdict.txt"), "w").write(title + "\n")
	open(os.path.join(out, "bead_title.txt"), "w").write(title + "\n")
	open(os.path.join(out, "bead_body.md"), "w").write("\n".join(md[1:]) + "\nReport dir: %s\n" % os.path.abspath(out))
	return title, n


def main():
	args = sys.argv[1:]

	def opt(name, default=None):
		return args[args.index(name) + 1] if name in args else default

	rows_path, out, label = opt("--rows"), opt("--out"), opt("--label")
	if not (rows_path and out and label):
		print(__doc__)
		return 2
	try:
		cols, zones, interiors, uses, doodads = read_rows(rows_path)
		if not zones:
			raise Bad("no zone rows in %s" % rows_path)
		base, base_doodads = None, None
		if opt("--base"):
			base_cols, base, _, _, base_doodads = read_rows(opt("--base"))
			if base_cols != cols:
				raise Bad("%s and %s have different columns (rows of two reader versions)" % (rows_path, opt("--base")))
		routes = read_routes(opt("--routes")) if opt("--routes") else None
		base_routes = read_routes(opt("--base-routes")) if opt("--base-routes") else None
		foot = {tuple(int(v) for v in p.split(",")) for p in opt("--footprint", "").split()}
		title, n = write_report(out, label, cols, zones, interiors, uses, base, opt("--base-label", "baseline"), read_thresholds(opt("--thresholds")), routes, base_routes, doodads, base_doodads, foot)
	except (Bad, OSError, ValueError) as e:
		print("navcheck_report: %s" % e, file=sys.stderr)
		return 2
	print(title)
	return 0


if __name__ == "__main__":
	sys.exit(main())
