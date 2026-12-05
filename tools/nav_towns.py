#!/usr/bin/env python3
"""nav_towns.py: the town record database of the navmesh validation (NAV_VALIDATION.md "Phase 0"; kenshi-k16.7.455).

	tools/nav_towns.py [--data DIR] [--gate-at X Z] OUT.tsv   (install found by kenshi_install.py)
	tools/nav_towns.py [--data DIR] --check                   (the ctest: run, re-read, compare with the townlist; exit 77 without the data)

One row per town of the townlist, generated from the install (game derived: write OUT.tsv outside the repo). Columns:
  town_id (TOWN sid; a repeat of one record at another place gets `#n`), name, x, z, faction, type, radius, overrides;
  gates_n, gateways_n, gates: `placement|record|kind|in x,z|out x,z|nearest-centre town|radius-rule town|inner or ring|door or nodoor` joined by ` ; `
    (in / out stand 15 u either side of the door slab's centre: the bounding-box centre of the first door's collision placed with the
    gate's transform, as World::gateSites does; the placement origin lies 97-119 u off it on Squin's gates, kenshi-k16.7.463; a gate
    whose door has no collision falls back to the origin);
    (inner: a wall gate whose out point lies 100 u or more inside the polygon of the town's wall pieces, sorted by angle round their centroid,
    measured along the ray centroid -> out point; needs 4+ wall pieces; gateways are always `ring`; kenshi-k16.7.471;
    nodoor: the gate record has no `doors` list (Ancient Lab Ramp, Wall B Solo Gate, Lagoon Platform): no door shape, nothing to shut, in / out stand at the placement origin; kenshi-k16.7.478);
  buildings_n, interior_n, doors_n, use_n, buildings: `placement|record|x,z|doors|layout|use` (the placements the sim's radius rule
    gives the town: a record with doors, not a gate or wall piece, not ruined);
  walls_n, wall_cx, wall_cz, wall_rmax, wall_sectors (of 16 around the centroid), walls: `placement|record|x,z`;
  enclosed_proposed, gates_expected_proposed, shares_walls_with_proposed (the reviewed columns' proposals), flags.
Binding rules, as the sim has them (reported, not changed): a gate belongs to the nearest town centre by xz, no cutoff
(cpp/include/ksim/ai/gatebind.hpp); a building or wall piece to the nearest centre among towns whose radius covers it (type base x
`town radius mult`, a type 8 marker town skipped), else the nearest within 10000 u when the record has an `interior` (spawn.cpp
bindTownHands). The exe's rule is oracle kenshi-rwh.397, town variants kenshi-rwh.398.
Wall pieces: BUILDING records of `building category` WALLS that are not gates (the data has no per-piece flag; the category does).
Flags: twin_centres:<id> (both towns have gates or walls and their centres lie within the larger of the two gate reaches and town radii, or closer than the two wall rings' radii together; reach = farthest nearest-rule gate of a town),
gate_nearer_other:<placement>:<id> (a gate's nearest building belongs to another town), walls_no_gate, gate_no_buildings:<placement>.
Standard library only; needs kmod.py, building_geometry.py, name_site.py, kenshi_install.py.
"""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import argparse, collections, math, os, re, struct, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kmod, kenshi_install, name_site
from building_geometry import load_records, field, refs, f32, select_parts, Geometry, ZONE_DIRS
import collision
import layout_census

COLUMNS = ['town_id', 'name', 'x', 'z', 'faction', 'type', 'radius', 'overrides', 'gates_n', 'gateways_n', 'gates',
	'buildings_n', 'interior_n', 'doors_n', 'use_n', 'buildings', 'walls_n', 'wall_cx', 'wall_cz', 'wall_rmax', 'wall_sectors', 'walls',
	'enclosed_proposed', 'gates_expected_proposed', 'shares_walls_with_proposed', 'flags']
INTERIOR_REACH = 10000.0	# Q1 step 5
GATE_SIDE = 15.0		# the inside / outside points: centre -/+ 15 n (GATE_CREWS_LIVE.md 1)
TOWN_BASE = {2: 2500.0, 3: 937.5, 4: 875.0, 9: 437.5, 8: 0.0, 10: 0.0}	# townbind_static.md C15; every other type 1250
BUILDING = kmod.ITEMTYPES.index('BUILDING')

def town_radius(rec):
	m = struct.unpack('<f', field(rec, 'float', 'town radius mult', b'\x00\x00\x80?'))[0]
	m = 1.0 if m < 0.1 else min(m, 5.0)
	return TOWN_BASE.get(field(rec, 'int', 'type', 0), 1250.0) * m

def load_towns(data, recs):
	"""[{id, sid, name, x, z, ...}] in townlist order (name_site.towns' dedupe: record and rounded place)."""
	seen = {}
	for name in name_site.LEVELS:
		path = os.path.join(data, name)
		if not os.path.exists(path):
			continue
		for r in kmod.parse(path)[0]['records']:
			for inst in r['inst']:
				rec = recs.get(inst['ref'])
				if rec is None or rec['type'] != kmod.ITEMTYPES.index('TOWN'):
					continue
				x, _, z = struct.unpack('<3f', inst['xform'][:12])
				seen[(inst['ref'], round(x), round(z))] = (inst['ref'], x, z)
	towns, used = [], collections.Counter()
	for sid, x, z in seen.values():
		rec = recs[sid]
		used[sid] += 1
		faction = refs(rec, 'faction')
		towns.append({'id': sid if used[sid] == 1 else '%s#%d' % (sid, used[sid]), 'sid': sid, 'name': rec['name'], 'x': x, 'z': z,
			'faction': recs[faction[0]]['name'] if faction and faction[0] in recs else (faction[0] if faction else ''),
			'type': field(rec, 'int', 'type', 0), 'radius': town_radius(rec), 'overrides': refs(rec, 'override town')})
	return towns

def load_layout_use(layouts, recs):
	"""{layout sid: (interactables, nodes)}: a layout child with `functionality` is an interactable (bed, stool, table, machine, ...)."""
	out = {}
	for sid, (_, items) in layouts.items():
		use = nodes = 0
		for ref, _, _ in items:
			child = recs.get(ref)
			if child is None:
				continue
			if refs(child, 'functionality'):
				use += 1
			elif field(child, 'bool', 'is node'):
				nodes += 1
		out[sid] = (use, nodes)
	return out

def load_placements(data, recs):
	"""[(cell, instance id, building sid, x, z, destroyed, squad template, layout name)]: zone layers overlaid per cell by instance id."""
	cells = collections.defaultdict(dict)
	root = os.path.join(data, 'newland', 'leveldata')
	GSB = kmod.ITEMTYPES.index('GAMESTATE_BUILDING')
	for layer in ZONE_DIRS:
		d = os.path.join(root, layer)
		if not os.path.isdir(d):
			continue
		for f in sorted(os.listdir(d)):
			m = re.match(r'zone\.(\d+)\.(\d+)\.zone$', f)
			if not m:
				continue
			cell = (int(m.group(1)), int(m.group(2)))
			zrecs = kmod.parse(os.path.join(d, f))[0]['records']
			states = {r['sid']: r for r in zrecs if r['type'] == GSB}
			for r in zrecs:
				if r['sid'] != '0-buildinglist':
					continue
				for inst in r['inst']:
					ref = inst['ref']
					if ref and ref.rsplit('.', 1)[-1].lower() in ('base', 'mod'):
						v = struct.unpack('<7f', inst['xform'])
						destroyed, squad, layout = False, '', ''
						for s in inst['states']:
							g = states.get(s)
							if g and not squad and not layout:
								destroyed = bool(field(g, 'bool', 'destroyed', 0))
								squad = field(g, 'string', 'squad template', '')
								layout = field(g, 'string', 'interior layout name', '')
						cells[cell][inst['id']] = (ref, v[0], v[2], v[3:], destroyed, squad, layout)
					elif not ref:
						cells[cell].pop(inst['id'], None)	# tombstone
	return [(c, i, v[0], v[1], v[2], v[3], v[4], v[5], v[6]) for c, insts in sorted(cells.items()) for i, v in insts.items()]

def gate_normal(q, door, wall_gate_axis):
	"""The slab's horizontal normal as world.cpp gateNormal reads it (a column of the orientation by `door navmesh axis`)."""
	w, x, y, z = q
	if wall_gate_axis == 1:
		cx, cz = 1 - 2 * (y * y + z * z), 2 * (x * z - w * y)
	else:
		cx, cz = 2 * (x * z + w * y), 1 - 2 * (x * x + y * y)
	n = math.hypot(cx, cz)
	return (cx / n, cz / n) if n > 1e-6 else (0.0, 0.0)

def door_centre(geo, rec, door, iid, x, z, q):
	"""xz of the door slab's bounding-box centre (the sim's gate site), or None when the door has no collision."""
	pts = []
	for psid in select_parts(door, iid):
		tris, _ = geo.part(psid)
		pts += [v for tri in collision.place(tris, (x, 0.0, z), q, f32(field(rec, 'float', 'scale'))) for v in tri]
	if not pts:
		return None
	return ((min(v[0] for v in pts) + max(v[0] for v in pts)) / 2, (min(v[2] for v in pts) + max(v[2] for v in pts)) / 2)

def nearest(towns, x, z):
	best, bd = None, float('inf')
	for t in towns:
		d = math.hypot(x - t['x'], z - t['z'])
		if d < bd:
			best, bd = t, d
	return best

def bind_radius(towns, x, z, interior):
	best, bd = None, float('inf')
	for t in towns:
		d = math.hypot(x - t['x'], z - t['z'])
		if t['type'] != 8 and d <= t['radius'] and d < bd:
			best, bd = t, d
	if best is None and interior:
		for t in towns:
			d = math.hypot(x - t['x'], z - t['z'])
			if d <= INTERIOR_REACH and d < bd:
				best, bd = t, d
	return best

def fmt(v):
	return '%.0f' % v

INNER_MARGIN = 100.0   # a gate is inner when its out point lies at least this far inside the wall ring (ring gates measure <= 67 u, inner ones >= 140 u)

def ring_radius(walls, centre, theta):
	"""Distance from `centre` to the polygon of the wall pieces (sorted by angle round the centre) along direction `theta`; 0 when it is not hit."""
	cx, cz = centre
	ring = sorted(walls, key=lambda w: math.atan2(w[3] - cz, w[2] - cx))
	dx, dz = math.cos(theta), math.sin(theta)
	best = 0.0
	for a, b in zip(ring[-1:] + ring[:-1], ring):
		ax, az, ex, ez = a[2] - cx, a[3] - cz, b[2] - a[2], b[3] - a[3]
		den = dx * ez - dz * ex
		if abs(den) < 1e-9: continue
		t, u = (ax * ez - az * ex) / den, (ax * dz - az * dx) / den
		if t > 0 and -1e-9 <= u <= 1 + 1e-9: best = max(best, t)
	return best

def is_inner(t, g):
	"""A wall gate of a town with a wall ring (4+ pieces) whose out point lies INNER_MARGIN or more inside the ring."""
	if g['kind'] != 'wall gate' or len(t['walls']) < 4: return False
	cx, cz = t['wall_c']
	ox, oz = g['out'][0] - cx, g['out'][1] - cz
	return ring_radius(t['walls'], t['wall_c'], math.atan2(oz, ox)) - math.hypot(ox, oz) >= INNER_MARGIN

def build(data, gate_at=None):
	recs = load_records(data)
	towns = load_towns(data, recs)
	layouts = layout_census.load_layouts(data)
	layout_use = load_layout_use(layouts, recs)
	placed = load_placements(data, recs)
	for t in towns:
		t.update(gates=[], gateways=[], buildings=[], walls=[], flags=[])
	stray = collections.Counter()
	gates = []
	geo = Geometry(data, recs)
	for cell, iid, sid, x, z, q, destroyed, squad, layout in placed:
		rec = recs.get(sid)
		if rec is None or rec['type'] != BUILDING or field(rec, 'bool', 'is foliage'):
			continue
		pid = '%d,%d/%s' % (cell[0], cell[1], iid)
		ruined = destroyed or (squad in recs and field(recs[squad], 'bool', 'building ruined'))
		wall_gate, gateway = bool(field(rec, 'bool', 'is wall gate')), bool(field(rec, 'bool', 'is gateway'))
		if wall_gate or gateway:
			if ruined:
				stray['ruined gate'] += 1
				continue
			doors = refs(rec, 'doors')
			door = recs.get(doors[0]) if doors else None
			nx, nz = gate_normal(q, door, field(door, 'int', 'door navmesh axis', 0) if door else 0)
			cx, cz = (door_centre(geo, rec, door, iid, x, z, q) if door else None) or (x, z)
			gates.append({'pid': pid, 'rec': rec['name'], 'sid': sid, 'kind': 'wall gate' if wall_gate else 'gateway', 'x': x, 'z': z,
				'in': (cx - GATE_SIDE * nx, cz - GATE_SIDE * nz), 'out': (cx + GATE_SIDE * nx, cz + GATE_SIDE * nz), 'nodoor': not doors})
			continue
		if field(rec, 'string', 'building category') == 'WALLS':
			owner = bind_radius(towns, x, z, False)
			if owner is None:
				stray['wall piece in no town radius'] += 1
			else:
				owner['walls'].append((pid, rec['name'], x, z))
			continue
		doors = refs(rec, 'doors')
		if not doors or ruined:
			continue
		interior = bool(refs(rec, 'interior'))
		owner = bind_radius(towns, x, z, interior)
		if owner is None:
			stray['building in no town'] += 1
			continue
		use, nodes = layout_use.get(sid + '-' + layout, (0, 0)) if layout else (0, 0)
		owner['buildings'].append((pid, rec['name'], x, z, len(doors), layout, use, interior))
	by_id = {t['id']: t for t in towns}
	for g in gates:
		g['near'] = nearest(towns, g['x'], g['z'])
		g['radius_town'] = bind_radius(towns, g['x'], g['z'], False)
		(g['near']['gates'] if g['kind'] == 'wall gate' else g['near']['gateways']).append(g)
	for t in towns:
		reach = [math.hypot(g['x'] - t['x'], g['z'] - t['z']) for g in t['gates']]
		t['reach'] = max(reach) if reach else 0.0
		walls = t['walls']
		t['wall_c'] = (sum(w[2] for w in walls) / len(walls), sum(w[3] for w in walls) / len(walls)) if walls else (0.0, 0.0)
		t['wall_r'] = max((math.hypot(w[2] - t['wall_c'][0], w[3] - t['wall_c'][1]) for w in walls), default=0.0)
		sectors = {int(((math.atan2(w[3] - t['wall_c'][1], w[2] - t['wall_c'][0]) + math.pi) / (2 * math.pi)) * 16) % 16 for w in walls}
		t['sectors'] = len(sectors)
	for t in towns:
		for g in t['gates'] + t['gateways']:
			g['inner'] = is_inner(t, g)
	for i, a in enumerate(towns):
		for b in towns[i + 1:]:
			d = math.hypot(a['x'] - b['x'], a['z'] - b['z'])
			if (a['gates'] or a['walls']) and (b['gates'] or b['walls']) and (d <= max(a['reach'], b['reach'], a['radius'], b['radius']) or d < a['wall_r'] + b['wall_r']):
				a['flags'].append('twin_centres:' + b['id'])
				b['flags'].append('twin_centres:' + a['id'])
	for t in towns:
		for g in t['gates'] + t['gateways']:
			def nearest_building(owner):
				return min((math.hypot(g['x'] - b[2], g['z'] - b[3]) for b in owner['buildings']), default=float('inf'))
			own = nearest_building(t)
			if not t['buildings']:
				t['flags'].append('gate_no_buildings:' + g['pid'])
				continue
			other = min(((nearest_building(u), u) for u in towns if u is not t), key=lambda p: p[0], default=(float('inf'), None))
			if other[0] < own:
				t['flags'].append('gate_nearer_other:%s:%s' % (g['pid'], other[1]['id']))
		if t['walls'] and not t['gates']:
			t['flags'].append('walls_no_gate')
	rows = []
	for t in towns:
		walls_n, gates_n = len(t['walls']), len(t['gates'])
		sharing = [f.split(':', 1)[1] for f in t['flags'] if f.startswith('twin_centres:')]
		if walls_n >= 8 and t['sectors'] >= 14 and gates_n:
			enclosed = 'yes'
		elif walls_n >= 4:
			enclosed = 'partly'
		else:
			enclosed = 'no'
		use = sum(b[6] for b in t['buildings'])
		rows.append({
			'town_id': t['id'], 'name': t['name'], 'x': fmt(t['x']), 'z': fmt(t['z']), 'faction': t['faction'], 'type': t['type'],
			'radius': fmt(t['radius']), 'overrides': len(t['overrides']), 'gates_n': gates_n, 'gateways_n': len(t['gateways']),
			'gates': ' ; '.join('%s|%s|%s|%s,%s|%s,%s|%s|%s|%s|%s' % (g['pid'], g['rec'], g['kind'], fmt(g['in'][0]), fmt(g['in'][1]),
				fmt(g['out'][0]), fmt(g['out'][1]), g['near']['id'], g['radius_town']['id'] if g['radius_town'] else '-', 'inner' if g['inner'] else 'ring', 'nodoor' if g['nodoor'] else 'door') for g in t['gates'] + t['gateways']),
			'buildings_n': len(t['buildings']), 'interior_n': sum(1 for b in t['buildings'] if b[7]), 'doors_n': sum(b[4] for b in t['buildings']),
			'use_n': use,
			'buildings': ' ; '.join('%s|%s|%s,%s|%d|%s|%d' % (b[0], b[1], fmt(b[2]), fmt(b[3]), b[4], b[5], b[6]) for b in t['buildings']),
			'walls_n': walls_n, 'wall_cx': fmt(t['wall_c'][0]), 'wall_cz': fmt(t['wall_c'][1]), 'wall_rmax': fmt(t['wall_r']),
			'wall_sectors': t['sectors'], 'walls': ' ; '.join('%s|%s|%s,%s' % (w[0], w[1], fmt(w[2]), fmt(w[3])) for w in t['walls']),
			'enclosed_proposed': enclosed, 'gates_expected_proposed': gates_n, 'shares_walls_with_proposed': ','.join(sharing),
			'flags': ' ; '.join(t['flags'])})
	if gate_at is not None:
		report_gate(towns, gates, gate_at)
	return rows, towns, gates, stray

def report_gate(towns, gates, at):
	g = min(gates, key=lambda g: math.hypot(g['x'] - at[0], g['z'] - at[1]))
	print('gate nearest (%.0f, %.0f): %s %s [%s] at (%.0f, %.0f), %.0f u away' % (at[0], at[1], g['pid'], g['rec'], g['kind'], g['x'], g['z'],
		math.hypot(g['x'] - at[0], g['z'] - at[1])), file=sys.stderr)
	print('  nearest-centre town: %s; radius-rule town: %s' % (g['near']['id'] + ' ' + g['near']['name'],
		(g['radius_town']['id'] + ' ' + g['radius_town']['name']) if g['radius_town'] else 'none'), file=sys.stderr)
	for t in sorted(towns, key=lambda t: math.hypot(g['x'] - t['x'], g['z'] - t['z']))[:5]:
		print('  %8.0f u  %s %s (type %s, radius %.0f; %d gates, %d buildings, %d wall pieces)' % (math.hypot(g['x'] - t['x'], g['z'] - t['z']),
			t['id'], t['name'], t['type'], t['radius'], len(t['gates']), len(t['buildings']), len(t['walls'])), file=sys.stderr)

def write(path, rows):
	with open(path, 'w') as f:
		f.write('\t'.join(COLUMNS) + '\n')
		for r in rows:
			f.write('\t'.join(str(r[c]).replace('\t', ' ').replace('\n', ' ') for c in COLUMNS) + '\n')

def read(path):
	with open(path) as f:
		head = f.readline().rstrip('\n').split('\t')
		return head, [dict(zip(head, line.rstrip('\n').split('\t'))) for line in f]

def summary(rows, towns, gates, stray):
	walled = [r for r in rows if r['enclosed_proposed'] != 'no']
	print('%d towns, %d gate placements (%d wall gates), %d with a gate, %d with wall pieces, %d proposed enclosed' % (
		len(rows), len(gates), sum(1 for g in gates if g['kind'] == 'wall gate'), sum(1 for r in rows if r['gates_n']),
		sum(1 for r in rows if r['walls_n']), sum(1 for r in rows if r['enclosed_proposed'] == 'yes')), file=sys.stderr)
	for r in walled:
		print('  walled: %s %s: %s, %s gates, %s pieces, %s of 16 sectors%s' % (r['town_id'], r['name'], r['enclosed_proposed'], r['gates_n'], r['walls_n'],
			r['wall_sectors'], (', shares with ' + r['shares_walls_with_proposed']) if r['shares_walls_with_proposed'] else ''), file=sys.stderr)
	for r in rows:
		if r['flags']:
			print('  FLAG %s %s (%s, %s): %s' % (r['town_id'], r['name'], r['x'], r['z'], r['flags']), file=sys.stderr)
	for t in towns:
		for g in t['gates']:
			if g['inner']:
				print('  INNER gate %s %s (%s): %s, out point (%s, %s)' % (g['pid'], g['rec'], t['id'], t['name'], fmt(g['out'][0]), fmt(g['out'][1])), file=sys.stderr)
	for k, v in sorted(stray.items()):
		print('  not placed in a town: %s: %d' % (k, v), file=sys.stderr)

def check(data):
	recs = load_records(data)
	expected = load_towns(data, recs)
	with tempfile.TemporaryDirectory(prefix='nav_towns_') as tmp:
		out = os.path.join(tmp, 'towns.tsv')
		rows, towns, gates, stray = build(data)
		write(out, rows)
		head, back = read(out)
		if head != COLUMNS:
			sys.exit('FAIL: header %r' % head)
		if len(back) != len(expected) or {r['town_id'] for r in back} != {t['id'] for t in expected} or not expected:
			sys.exit('FAIL: %d rows, the townlist has %d towns' % (len(back), len(expected)))
		for r in back:
			if len(r) != len(COLUMNS) or not r['name'] or int(r['gates_n']) < 0 or int(r['buildings_n']) < 0:
				sys.exit('FAIL: malformed row %r' % r['town_id'])
		if sum(int(r['gates_n']) + int(r['gateways_n']) for r in back) != len(gates):
			sys.exit('FAIL: gates in rows != gate placements')
	print('nav_towns: %d towns, %d gates' % (len(back), len(gates)))

def main():
	ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
	ap.add_argument('--data', default=None, help='the install data/ dir (default: kenshi_install.py finds it)')
	ap.add_argument('--check', action='store_true', help='the ctest: run the tool and verify its output (exit 77 without the install)')
	ap.add_argument('--gate-at', nargs=2, type=float, metavar=('X', 'Z'), help='describe the gate nearest this point on stderr')
	ap.add_argument('out', nargs='?', help='the TSV to write (outside the repo)')
	a = ap.parse_args()
	if a.check:
		try:
			data = os.path.join(kenshi_install.install(a.data), 'data')
		except SystemExit:
			print('nav_towns: no Kenshi install, skipping')
			raise SystemExit(77)
		check(data)
		return
	if not a.out:
		ap.error('OUT.tsv is required')
	data = kenshi_install.data_dir(a.data)
	rows, towns, gates, stray = build(data, a.gate_at)
	write(a.out, rows)
	summary(rows, towns, gates, stray)

if __name__ == '__main__':
	main()
