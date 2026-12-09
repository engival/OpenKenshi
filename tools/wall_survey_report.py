#!/usr/bin/env python3
"""wall_survey_report.py: the table of knav_wall_building_survey (kenshi-ffmi.89) with site names, totals per class and per town,
the gap distribution and the passage cases.

	tools/wall_survey_report.py [--data DIR] [--cutoff U] PAIRS_TSV OUT_DIR

Writes OUT_DIR/table.tsv (pairs.tsv's rows within the cutoff or a hull intersection, a site column from tools/name_site.py in front) and
OUT_DIR/report.md (totals, the planner cross-check, the gap distribution up to the survey's reach in 10 u bins, passage widths, the
short list of buildings with a narrow through passage, the full passage list, the unclassed list).
The town of a row is the nearest town name_site.py gives for it.
"""
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print(__doc__.strip())
	raise SystemExit(0)
import argparse, collections, csv, os, subprocess, sys

def main():
	ap = argparse.ArgumentParser()
	ap.add_argument('--data', default=None)
	ap.add_argument('--cutoff', type=float, default=60)
	ap.add_argument('pairs')
	ap.add_argument('out')
	a = ap.parse_args()
	with open(a.pairs) as f:
		rows = list(csv.DictReader(f, delimiter='\t'))
	keep = [r for r in rows if r['class'] != 'far']
	# one name_site call for every kept row's point
	cmd = [sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'name_site.py'), '--towns', '1']
	if a.data:
		cmd += ['--data', a.data]
	for r in keep:
		cmd += [r['x'], r['z']]
	sites, towns = [], []
	if keep:
		lines = subprocess.run(cmd, check=True, capture_output=True, text=True).stdout.splitlines()
		for i, line in enumerate(lines):
			if not line.startswith(' '):
				sites.append(line.split(': ', 1)[1].strip('"'))
			elif line.startswith('  zone'):
				continue
			else:
				towns.append(line.split(None, 3)[3].rsplit('  (', 1)[0])
	for r, s, t in zip(keep, sites, towns):
		r['site'] = s
		r['town'] = t
	cols = ['zone', 'site', 'class', 'depth', 'gap', 'passage_width', 'wall_instance', 'wall_record', 'wall_name', 'wall_gate', 'bldg_instance',
		'bldg_record', 'bldg_name', 'bldg_carver', 'route', 'covered', 'side_reach', 'route_check', 'x', 'z', 'wall_x', 'wall_z', 'bldg_x', 'bldg_z', 'note']
	with open(os.path.join(a.out, 'table.tsv'), 'w') as f:
		f.write('\t'.join(cols) + '\n')
		for r in keep:
			f.write('\t'.join(r[c] for c in cols) + '\n')

	def label(r):
		return r['class'] if r['class'] != 'intersects' else 'intersects (' + r['route'] + ')'
	out = ['# Town walls against buildings with an interior mask (kenshi-ffmi.89)', '',
		f'{len(rows)} pairs within the survey reach; {len(keep)} intersect a hull or have a gap under {a.cutoff:g} u.', '', '## Totals per class', '']
	for k, n in sorted(collections.Counter(label(r) for r in keep).items()):
		out.append(f'- {k}: {n}')
	out += ['', '## Cross-check: the route planner across each gap (route_check; through / stub / around / none / -)', '',
		'| class | route_check | pairs |', '|---|---|---|']
	for (k, c), n in sorted(collections.Counter((label(r), r['route_check'].split(' ')[0]) for r in keep).items()):
		out.append(f'| {k} | {c} | {n} |')
	out += ['', '## Totals per town (nearest town)', '', '| town | intersects | close sealed | close passage | unclassed |', '|---|---|---|---|---|']
	per = collections.defaultdict(collections.Counter)
	for r in keep:
		per[r['town']][r['class'] if r['route'] != 'unclassed' else 'unclassed'] += 1
	for t in sorted(per, key=lambda t: -sum(per[t].values())):
		c = per[t]
		out.append(f"| {t} | {c['intersects']} | {c['close sealed']} | {c['close passage']} | {c['unclassed']} |")
	out += ['', '## Gap distribution (pairs that do not intersect a hull, 10 u bins)', '']
	bins = collections.Counter()
	for r in rows:
		if r['class'] != 'intersects' and r['gap'] != '-':
			bins[int(float(r['gap']) // 10)] += 1
	for b in sorted(bins):
		out.append(f'- {b * 10:3d}..{b * 10 + 10:3d} u: {bins[b]}')
	out += ['', '## Passage widths (close passage rows, 8 u bins; a 4 u body needs 8 u)', '']
	wb = collections.Counter(int(float(r['passage_width']) // 8) for r in keep if r['route'] == 'passage')
	for b in sorted(wb):
		out.append(f'- {b * 8:3d}..{b * 8 + 8:3d} u: {wb[b]}')
	alc = sum(1 for r in keep if r['route'] == 'passage' and 'alcove' in r['note'])
	out.append(f'- of these, one side ends within 40 u of the gap (a possible alcove, not a through route): {alc}')
	# the short list: per building, its narrowest gap with a real through route (the planner crosses it, a 4 u body fits, neither side an
	# alcove) under 20 u: where running a wall on into the building or culling inside its hull is most likely to close a route used today
	short = {}
	for r in keep:
		if r['route'] == 'passage' and float(r['gap']) < 20 and float(r['passage_width']) >= 8 and r['route_check'].startswith('through') and 'alcove' not in r['note']:
			k = (r['zone'], r['bldg_instance'])
			if k not in short or float(r['gap']) < float(short[k]['gap']):
				short[k] = r
	out += ['', f'## Short list: buildings with a through passage under 20 u wide to a wall piece ({len(short)} buildings; the narrowest per building)', '',
		'| zone | site | building | wall piece | gap | width |', '|---|---|---|---|---|---|']
	for r in sorted(short.values(), key=lambda r: float(r['gap'])):
		out.append(f"| {r['zone']} | {r['site']} | {r['bldg_instance']} {r['bldg_name']} | {r['wall_instance']} {r['wall_name']} | {r['gap']} | {r['passage_width']} |")
	out += ['', '## Passage cases (a route on the bake passes between the piece and the building)', '',
		'| zone | site | gap | width | side reach | wall piece | building | note |', '|---|---|---|---|---|---|---|---|']
	for r in keep:
		if r['route'] == 'passage':
			out.append(f"| {r['zone']} | {r['site']} | {r['gap']} | {r['passage_width']} | {r['side_reach']} | {r['wall_instance']} {r['wall_name']} | {r['bldg_instance']} {r['bldg_name']} | {r['note']} |")
	un = [r for r in keep if r['route'] == 'unclassed' or (r['class'] == 'intersects' and r['route'] == '-')]
	out += ['', '## Not classed', '']
	if not un:
		out.append('none')
	for r in un:
		out.append(f"- {r['zone']} {r['site']}: {r['wall_instance']} / {r['bldg_instance']}: " + (r['note'] or f"route not run (gap {r['gap']} u at or over the cutoff)"))
	with open(os.path.join(a.out, 'report.md'), 'w') as f:
		f.write('\n'.join(out) + '\n')

if __name__ == '__main__':
	main()
