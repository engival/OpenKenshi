#!/usr/bin/env python3
"""map_feature_census.py: MAP_FEATURES records with a mesh and no collision file (kenshi-k16.7.434).

	tools/map_feature_census.py [--data DIR] [--out PREFIX]

Records come from the sim's layer order (building_geometry.LAYERS: gamedata.base, Newwworld, Dialogue, rebirth; later wins, field by
field, as kworld resolves it). For each record with a mesh and no usable collision file: every features.dat placement, the mesh placed
under its scale and rotation, and the height it stands above the terrain (max over the placed vertices of vertex y - terrain y under
that vertex). Writes PREFIX.tsv (per record) and PREFIX_placements.tsv (per placement); a sibling is a record that has a collision file
and a mesh with the same vertex bounds (to 1%).
"""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import argparse, collections, math, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kmod, collision, ogre_mesh, terrain, kenshi_install
import building_geometry as bg

BAND, MIN_H, MIN_W = 3.0, 2.0, 2.0	# a walker blocker: mesh vertices within BAND of the terrain spanning MIN_W, and rising MIN_H above it

def main():
	ap = argparse.ArgumentParser()
	ap.add_argument('--data', default=None)
	ap.add_argument('--out', default='map_feature_census')
	a = ap.parse_args()
	data = kenshi_install.data_dir(a.data)
	geo = bg.Geometry(data)
	hm = bg.add_bilinear(terrain.Heightmap(os.path.join(data, 'newland', 'land', 'fullmap.tif')))
	feats = terrain.read_features(os.path.join(data, 'newland', 'land', 'features.dat'))
	placements = collections.defaultdict(list)
	for z, lst in feats.items():
		for name, pos, scl, rot in lst:
			placements[name].append((pos, scl, rot))
	mf = kmod.ITEMTYPES.index('MAP_FEATURES')
	recs = {s: r for s, r in geo.recs.items() if r['type'] == mf}
	info = {}
	for sid, r in recs.items():
		colname = bg.field(r, 'file', 'collision')
		col = geo.files.find(colname)
		meshname = bg.field(r, 'file', 'mesh')
		mesh = geo.files.find(meshname)
		mb = None
		verts = []
		if mesh and mesh.lower().endswith('.mesh'):
			m = ogre_mesh.parse(mesh)
			mb = ogre_mesh.vertex_bounds(m)
			verts = list({v for sm in m.submeshes for v in ogre_mesh.submesh_positions(m, sm)})
		info[sid] = dict(name=r['name'], col=colname or '', colfound=bool(col), meshname=meshname or '', mesh=bool(verts), bounds=mb, verts=verts, n=len(placements.get(sid, [])))
	print(f'{len(recs)} MAP_FEATURES records; {sum(1 for i in info.values() if i["col"])} name a collision file; {sum(1 for i in info.values() if i["col"] and not i["colfound"])} of those missing on disk')
	def sibs(b):
		out = []
		for s, i in info.items():
			if i['col'] and i['colfound'] and i['bounds'] and all(abs(x - y) <= 0.01 * max(1.0, abs(y)) for x, y in zip(sum(b, ()), sum(i['bounds'], ()))):
				out.append(i['name'])
		return out
	rows, prows = [], []
	for sid, i in info.items():
		if i['col'] or not i['mesh']:
			continue
		best = None
		for k, (pos, scl, rot) in enumerate(placements.get(sid, [])):
			xs, ys, zs, above = [], [], [], -1e9
			gx, gz = [], []		# samples in the ground band: the part of the mesh a walker meets
			for v in i['verts']:
				d = collision.quat_rotate(rot, (v[0] * scl[0], v[1] * scl[1], v[2] * scl[2]))
				x, y, zz = pos[0] + d[0], pos[1] + d[1], pos[2] + d[2]
				xs.append(x); ys.append(y); zs.append(zz)
				e = y - hm.height_bilinear(x, zz)
				above = max(above, e)
				if abs(e) <= BAND:
					gx.append(x); gz.append(zz)
			contact = max(max(gx) - min(gx), max(gz) - min(gz)) if gx else 0.0
			blocks = above >= MIN_H and contact >= MIN_W
			w, dpt, h = max(xs) - min(xs), max(zs) - min(zs), max(ys) - min(ys)
			cx, cz = (max(xs) + min(xs)) / 2, (max(zs) + min(zs)) / 2
			prows.append((i['name'], sid, k, pos[0], pos[1], pos[2], scl, w, dpt, h, above, (min(xs), min(zs), max(xs), max(zs)), terrain.zone_of(pos[0], pos[2]), contact, blocks))
			if best is None or above > best:
				best = above
		b = i['bounds']
		ext = tuple(round(b[1][t] - b[0][t], 1) for t in range(3)) if b else None
		nb = sum(1 for r in prows if r[1] == sid and r[14])
		rows.append((i['name'], sid, i['meshname'], i['n'], best, ext, sibs(b) if b else [], nb))
	rows.sort(key=lambda r: -(r[4] if r[4] is not None else -1e9))
	with open(a.out + '.tsv', 'w') as f:
		f.write('name\tsid\tmesh\tplacements\tmax_above_terrain\tmesh_extent_xyz\tcollision_siblings_same_bounds\tblocking_placements\n')
		for r in rows:
			f.write(f'{r[0]}\t{r[1]}\t{r[2]}\t{r[3]}\t{"" if r[4] is None else "%.1f" % r[4]}\t{r[5]}\t{",".join(r[6])}\t{r[7]}\n')
	prows.sort(key=lambda r: -r[10])
	with open(a.out + '_placements.tsv', 'w') as f:
		f.write('name\tsid\tidx\tx\ty\tz\tscale\twidth_x\twidth_z\theight\tabove_terrain\tbox_x0_z0_x1_z1\tzone\tground_contact_extent\tblocks\n')
		for r in prows:
			f.write('\t'.join([r[0], r[1], str(r[2])] + ['%.1f' % v for v in r[3:6]] + [','.join('%.2f' % v for v in r[6])] + ['%.1f' % v for v in r[7:11]] + [','.join('%.1f' % v for v in r[11]), '%d,%d' % r[12], '%.1f' % r[13], str(int(r[14]))]) + '\n')
	print(f'{len(rows)} records with mesh and no collision file; {sum(r[3] for r in rows)} placements')

if __name__ == '__main__':
	main()
