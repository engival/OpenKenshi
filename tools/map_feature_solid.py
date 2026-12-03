#!/usr/bin/env python3
"""map_feature_solid.py: where a collision-less map feature stands solid, and what the shipped navmesh has there (kenshi-k16.7.434).

	tools/map_feature_solid.py CENSUS_PLACEMENTS.tsv OUT.tsv [--records N] [--also NAME]

For each blocking placement of the census (map_feature_census.py), a grid over its xz box (<= 80 x 80); a grid point is SOLID when a
vertical ray up from the terrain + 0.5 u crosses the placed mesh an odd number of times (a closed mesh: the walker stands inside the
rock). Records are ranked by their largest solid area; the N largest (and --also names) go through knav_shipped_footprint in point
mode. Per point: shipped world faces over it and the face height against the terrain (a face within 3 u of the terrain = ground
walked through the rock; a face above it = a top; none = a hole).
"""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import argparse, collections, math, os, subprocess, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kmod, collision, ogre_mesh, terrain, kenshi_install
import building_geometry as bg

def main():
	ap = argparse.ArgumentParser()
	ap.add_argument('census')
	ap.add_argument('out')
	ap.add_argument('--data')
	ap.add_argument('--records', type=int, default=5)
	ap.add_argument('--also', action='append', default=[])
	ap.add_argument('--tool', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'cpp', 'build', 'knav_shipped_footprint'))
	a = ap.parse_args()
	data = kenshi_install.data_dir(a.data)
	geo = bg.Geometry(data)
	hm = bg.add_bilinear(terrain.Heightmap(os.path.join(data, 'newland', 'land', 'fullmap.tif')))
	feats = terrain.read_features(os.path.join(data, 'newland', 'land', 'features.dat'))
	pl = collections.defaultdict(list)
	for z, lst in feats.items():
		for name, pos, scl, rot in lst:
			pl[name].append((pos, scl, rot))
	rows = [l.rstrip('\n').split('\t') for l in open(a.census)][1:]
	tris_cache = {}
	solid = []	# (name, idx, pts[(x,z,terrain)], cell_area)
	for r in rows:
		if r[-1] != '1':
			continue
		sid, idx = r[1], int(r[2])
		if sid not in tris_cache:
			m = ogre_mesh.parse(geo.files.find(bg.field(geo.recs[sid], 'file', 'mesh')))
			tris_cache[sid] = np.array(ogre_mesh.triangles(m), dtype=np.float64)
		pos, scl, rot = pl[sid][idx]
		T = tris_cache[sid]
		P = np.array([[collision.quat_rotate(rot, (v[0] * scl[0], v[1] * scl[1], v[2] * scl[2])) for v in t] for t in T.tolist()]) + np.array(pos)
		x0, z0, x1, z1 = map(float, r[11].split(','))
		n = 80
		gx = np.linspace(x0, x1, n, endpoint=False) + (x1 - x0) / n / 2
		gz = np.linspace(z0, z1, n, endpoint=False) + (z1 - z0) / n / 2
		A, B, C = P[:, 0], P[:, 1], P[:, 2]
		pts = []
		for z in gz:
			for x in gx:
				d = (B[:, 2] - C[:, 2]) * (A[:, 0] - C[:, 0]) + (C[:, 0] - B[:, 0]) * (A[:, 2] - C[:, 2])
				ok = np.abs(d) > 1e-9
				l1 = np.where(ok, ((B[:, 2] - C[:, 2]) * (x - C[:, 0]) + (C[:, 0] - B[:, 0]) * (z - C[:, 2])) / np.where(ok, d, 1), -1)
				l2 = np.where(ok, ((C[:, 2] - A[:, 2]) * (x - C[:, 0]) + (A[:, 0] - C[:, 0]) * (z - C[:, 2])) / np.where(ok, d, 1), -1)
				l3 = 1 - l1 - l2
				hit = ok & (l1 >= 0) & (l2 >= 0) & (l3 >= 0)
				if not hit.any():
					continue
				y = l1[hit] * A[hit, 1] + l2[hit] * B[hit, 1] + l3[hit] * C[hit, 1]
				t = hm.height_bilinear(x, z)
				if int((y > t + 0.5).sum()) % 2 == 1:
					pts.append((x, z, t))
		solid.append((r[0], idx, r[1], pts, (x1 - x0) / n * (z1 - z0) / n, (x0, z0, x1, z1)))
	best = collections.defaultdict(float)
	for name, idx, sid, pts, cell, box in solid:
		best[name] = max(best[name], len(pts) * cell)
	rank = sorted(best, key=lambda k: -best[k])
	print('records by largest solid area (u2, grid estimate):')
	for k in rank[:20]:
		print(f'  {best[k]:10.0f}  {k}')
	pick = rank[:a.records] + [n for n in a.also if n not in rank[:a.records]]
	inp = []
	for name, idx, sid, pts, cell, box in solid:
		if name in pick:
			zi, zj = terrain.zone_of((box[0] + box[2]) / 2, (box[1] + box[3]) / 2)
			for x, z, t in pts:
				zi, zj = terrain.zone_of(x, z)
				sl = math.degrees(math.atan(math.hypot(hm.height_bilinear(x + 9, z) - hm.height_bilinear(x - 9, z), hm.height_bilinear(x, z + 9) - hm.height_bilinear(x, z - 9)) / 36.0))
				inp.append((name, idx, x, z, t, sl, f'P {name.replace(" ", "_")}#{idx} {zi} {zj} {x:.2f} {z:.2f}'))
	res = subprocess.run([a.tool], input='\n'.join(i[6] for i in inp) + '\n', capture_output=True, text=True, check=True).stdout.splitlines()[1:]
	agg = collections.OrderedDict()
	with open(a.out, 'w') as f:
		f.write('record\tplacement\tsolid_points\tcell_area\twith_no_face\twith_ground_face(|dy|<=3)\twith_top_face(dy>3)\twith_face_below(dy<-3)\twith_interior_face\tflat_points(slope<30)\tflat_with_ground_face\tflat_with_no_face\n')
		for name in pick:
			for sname, idx, sid, pts, cell, box in solid:
				if sname != name:
					continue
				sub = [(i, r) for i, r in zip(inp, res) if i[0] == name and i[1] == idx]
				c = collections.Counter()
				for i, r in sub:
					fld = r.split('\t')
					ys = [float(v) for v in fld[6].split(',')] if fld[6] else []
					c['none'] += not ys
					c['ground'] += any(abs(y - i[4]) <= 3 for y in ys)
					c['top'] += any(y - i[4] > 3 for y in ys)
					c['below'] += any(y - i[4] < -3 for y in ys)
					c['int'] += int(fld[5]) > 0
					if i[5] < 30:
						c['flat'] += 1
						c['flatground'] += any(abs(y - i[4]) <= 3 for y in ys)
						c['flatnone'] += not ys
				f.write(f'{name}\t{idx}\t{len(pts)}\t{cell:.2f}\t{c["none"]}\t{c["ground"]}\t{c["top"]}\t{c["below"]}\t{c["int"]}\t{c["flat"]}\t{c["flatground"]}\t{c["flatnone"]}\n')
	print(open(a.out).read())

if __name__ == '__main__':
	main()
