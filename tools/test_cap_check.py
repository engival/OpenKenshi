#!/usr/bin/env python3
"""The 15 s test cap (kenshi-k16.15.55; user 2026-11-23, docs/INTENT.md). Run by hand after a run (no longer a ctest).
  test_cap_check.py --log test_cpu.tsv --slow test_slow_names.txt --names ctest_names.txt
The log (tools/test_cpu_wrap.py, "<test>\t<cpu_s>\t<ctest pid>" per run) holds CPU seconds; only lines of this ctest's pid count, so a
reused build dir's old lines never fail a later run. Fails on:
  - a test over 15 CPU-s that is not in the slow list (the `slow` label, nightly only; kenshi-k16.15.175: the rule replaced the exceptions file)
    AND is in the touched set (rewrite it, or add it to KSIM_SLOW_TESTS in cpp/CMakeLists.txt);
  - a slow-list line naming no ctest.
The touched set (kenshi-k16.15.74) is the new or changed tests of the change under test: a file of ctest names, one per line, named by
the env var KSIM_CAP_TOUCHED (the test queue sets it from its changed files). An unlisted test over the cap that is NOT in the set (a cold
nav cache made untouched tests slow) is only a "NOTE <test> ... over the cap"; with no set (CI's full run, a manual ctest) nothing
over the cap fails, notes only.
--selftest runs the cases below against temp files."""
# early --help / -h (kenshi-k16.15.98)
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "(no further help: see the comments at the top of the script)").strip())
	raise SystemExit(0)
import argparse, os, sys

CAP = 15.0
if "--selftest" in sys.argv:
	import subprocess, tempfile
	with tempfile.TemporaryDirectory(prefix="capcheck") as d:
		def run(log, exc, touched):
			for n, t in (("log", log), ("slow", exc), ("names", "slow\nfast\n")):
				open(os.path.join(d, n), "w").write(t)
			env = dict(os.environ, KSIM_CTEST_PID="7")
			env.pop("KSIM_CAP_TOUCHED", None)
			if touched is not None:
				open(os.path.join(d, "touched"), "w").write(touched)
				env["KSIM_CAP_TOUCHED"] = os.path.join(d, "touched")
			r = subprocess.run([sys.executable, "-I", os.path.abspath(__file__), "--log", os.path.join(d, "log"), "--slow", os.path.join(d, "slow"), "--names", os.path.join(d, "names")],
				env=env, capture_output=True, text=True)
			return r.returncode, r.stdout
		cases = [("touched, over the cap, unlisted fails", "slow\t20.0\t7\n", "", "slow\n", 1, "FAIL slow"),
			("untouched, over the cap is a note", "slow\t20.0\t7\n", "", "fast\n", 0, "NOTE slow took 20.0"),
			("no set given: notes only", "slow\t20.0\t7\n", "", None, 0, "NOTE slow took 20.0"),
			("touched, over the cap, labelled slow passes", "slow\t20.0\t7\n", "slow\n", "slow\n", 0, ""),
			("labelled slow and fast is fine", "slow\t0.1\t7\n", "slow\n", None, 0, ""),
			("a stale line of another ctest run is ignored", "slow\t99.0\t3\n", "", "slow\n", 0, ""),
			("a slow line naming no ctest fails", "", "gone\n", None, 1, "no ctest")]
		bad_cases = 0
		for what, log, exc, touched, rc, text in cases:
			got, out = run(log, exc, touched)
			ok = got == rc and text in out
			bad_cases += not ok
			print("selftest %s: %s" % ("ok" if ok else "FAILED", what))
		sys.exit(1 if bad_cases else 0)
ap = argparse.ArgumentParser()
ap.add_argument("--log", required=True)
ap.add_argument("--slow", required=True)
ap.add_argument("--names", required=True)
a = ap.parse_args()
names = set(open(a.names).read().split())
slow = set(x for x in open(a.slow).read().split() if not x.startswith("#"))
bad, notes = [], []
for t in sorted(slow - names):
	bad.append("%s: slow list names no ctest (%s)" % (a.slow, t))
cpu = {}
me = os.environ.get("KSIM_CTEST_PID", "")	# set by test_cpu_wrap.py: only the lines of this ctest run count
touched = None	# None: no set given, nothing over the cap fails
if os.environ.get("KSIM_CAP_TOUCHED"):
	try:
		touched = set(open(os.environ["KSIM_CAP_TOUCHED"]).read().split())
	except OSError as e:
		bad.append("KSIM_CAP_TOUCHED unreadable: %s" % e)
try:
	for l in open(a.log):
		c = l.rstrip("\n").split("\t")
		if len(c) == 3 and c[2] == me:
			cpu[c[0]] = float(c[1])
except OSError:
	pass
for t, s in sorted(cpu.items()):
	if s > CAP and t not in slow and (touched is None or t not in touched):
		notes.append("NOTE %s took %.1f CPU-s over the cap %g, untouched by this change (not a failure; a cold nav cache is the usual cause)" % (t, s, CAP))
	elif s > CAP and t not in slow:
		bad.append("%s took %.1f CPU-s (cap %g): rewrite it, or add it to KSIM_SLOW_TESTS in cpp/CMakeLists.txt (nightly only)" % (t, s, CAP))
print("test cap: %d tests timed, %d slow-labelled, %d problems" % (len(cpu), len(slow), len(bad)))
for b in notes + ["FAIL " + b for b in bad]:
	print(b)
sys.exit(1 if bad else 0)
