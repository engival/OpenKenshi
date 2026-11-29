#!/usr/bin/env python3
# census.py SRC   (review kenshi-k16.7.334)
# A sliver / straight-corner census of one zone's navmesh, by class, with the whole-world check's rules (knav_navcheck: a sliver is a face under
# 0.5 u2 or with a corner under 1 degree; a straight corner lies within 0.05 u of the chord of its neighbours).
#   SRC = DUMP:SECTION   our mesh, from `knav_bake --no-cache --zones X Z X Z --out F --dump-faces -1e9 -1e9 1e9 1e9 > DUMP`;
#                        SECTION is "before the weld" (the generator's faces) or "given to nativeTiles" (after the lattice pass)
#   SRC = FILE.tsv       the shipped mesh, from `knav_hkt_dump mesh X Z > FILE.tsv` (ground = face data -1, top = any other data of the world
#                        mesh, interior = an interior's mesh)
# Columns: area (u2, xz), faces, corners, verts, slivers (sl_area: under 0.5 u2, sl_angle: a corner under 1 degree only), thin5 (under 0.5 u2 or
# a corner under 5 degrees), fan8 (vertices that 8 or more faces of the class use), cstr (straight corners of any kind), rimc / rimstr (corners on
# the zone's box, and the straight ones: no walls), wallc (corners between two edges with no face across, the rim left out) and how many of those
# lie within 0.05 / 0.25 / 1 u of the chord.
import sys, re, math, collections
def load_ours(path, section):
	faces = []; on = False
	for line in open(path):
		if not line.startswith('  face'):
			on = line.startswith(section)
			continue
		if not on: continue
		top = ' top:' in line
		pts = []
		for a, b, c, o in re.findall(r'\((-?[\d.]+) (-?[\d.]+) (-?[\d.]+)( >\d+)?\)', line):
			pts.append((float(a), float(b), float(c), 0 if o else 1))
		faces.append(('top' if top else 'ground', pts))
	return faces
def load_ship(path):
	faces = []
	for line in open(path):
		if line.startswith('#'): continue
		f = line.rstrip('\n').split('\t')
		n = int(f[2]); v = f[3:3 + 4 * n]
		c = ('ground' if f[1] == '-1' else 'top') if f[0] == 'world' else 'interior'
		faces.append((c, [(float(v[4 * i]), float(v[4 * i + 1]), float(v[4 * i + 2]), int(v[4 * i + 3])) for i in range(n)]))
	return faces
def area(p):
	return sum(p[i][0] * p[(i + 1) % len(p)][2] - p[(i + 1) % len(p)][0] * p[i][2] for i in range(len(p))) / 2
def minang(p):
	m = 180
	for k in range(len(p)):
		a, b, c = p[k - 1], p[k], p[(k + 1) % len(p)]
		ux, uz, vx, vz = a[0] - b[0], a[2] - b[2], c[0] - b[0], c[2] - b[2]
		if math.hypot(ux, uz) * math.hypot(vx, vz) > 0:
			m = min(m, math.degrees(math.atan2(abs(ux * vz - uz * vx), ux * vx + uz * vz)))
	return m
def census(faces):
	tot = collections.Counter(); A = collections.Counter()
	X0 = min(p[0] for c, f in faces for p in f); X1 = max(p[0] for c, f in faces for p in f)
	Z0 = min(p[2] for c, f in faces for p in f); Z1 = max(p[2] for c, f in faces for p in f)
	def rim(p):
		return abs(p[0] - X0) < 0.02 or abs(p[0] - X1) < 0.02 or abs(p[2] - Z0) < 0.02 or abs(p[2] - Z1) < 0.02
	fanv = collections.defaultdict(collections.Counter)
	for c, p in faces:
		a = abs(area(p)); tot[c, 'faces'] += 1; A[c] += a
		ang = minang(p)
		tot[c, 'slivers'] += a < 0.5 or ang < 1
		tot[c, 'sl_area'] += a < 0.5
		tot[c, 'sl_angle'] += (a >= 0.5 and ang < 1)
		tot[c, 'thin5'] += (a < 0.5 or ang < 5)
		tot[c, 'corners'] += len(p)
		for i in range(len(p)):
			b, v, n = p[i - 1], p[i], p[(i + 1) % len(p)]
			fanv[c][(round(v[0] * 64), round(v[2] * 64), round(v[1] * 2))] += 1
			ch = math.hypot(n[0] - b[0], n[2] - b[2])
			d = abs((n[0] - b[0]) * (v[2] - b[2]) - (n[2] - b[2]) * (v[0] - b[0])) / ch if ch > 0 else 9
			tot[c, 'cstr'] += d < 0.05
			if rim(v) and (rim(b) or rim(n)):
				tot[c, 'rimc'] += 1
				tot[c, 'rimstr'] += d < 0.05
			elif b[3] and v[3]:
				if ch > 0:
					tot[c, 'wallc'] += 1
					tot[c, 'str.05'] += d < 0.05
					tot[c, 'str.25'] += d < 0.25
					tot[c, 'str1'] += d < 1.0
	out = {}
	for c in ('ground', 'top', 'interior'):
		if not tot[c, 'faces']: continue
		d = {k[1]: v for k, v in tot.items() if k[0] == c}
		d['area'] = A[c]; d['verts'] = len(fanv[c]); d['fan8'] = sum(1 for v in fanv[c].values() if v >= 8)
		out[c] = d
	return out
if __name__ == '__main__':
	src = sys.argv[1]
	faces = load_ours(*src.split(':', 1)) if ':' in src else load_ship(src)
	cols = ['area', 'faces', 'corners', 'verts', 'slivers', 'sl_area', 'sl_angle', 'thin5', 'fan8', 'cstr', 'rimc', 'rimstr', 'wallc', 'str.05', 'str.25', 'str1']
	print('class\t' + '\t'.join(cols))
	for c, d in census(faces).items():
		print(c + '\t' + '\t'.join('%.0f' % d.get(k, 0) for k in cols))
