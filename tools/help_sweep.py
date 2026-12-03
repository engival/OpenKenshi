#!/usr/bin/env python3
"""Every hand-run utility answers --help (kenshi-k16.15.98).

Usage: help_sweep.py EXES_FILE [TOOLS_DIR]
EXES_FILE lists the built C++ tools (one path per line, written by CMake from every executable whose source is in cpp/tools/ or
cpp/src/ksim/dev/); TOOLS_DIR (default: this script's directory) is globbed for every .sh / .py / .lua script. In an empty temp working directory:
  - each script and each tool with --help (and -h): exit 0, non-empty stdout, nothing created;
  - each C++ tool with an unknown --bogus option: exit 2, nothing created.
ksim_navcache_bake --help in particular must create nothing (it once took --help as CACHEDIR and started a whole-world bake).
"""
if __name__ == "__main__" and __import__("sys").argv[1:2] in (["-h"], ["--help"]):
	print("usage: " + __import__("os").path.basename(__file__) + " [args]\n" + (__doc__ or "").strip())
	raise SystemExit(0)
import os, shutil, subprocess, sys, tempfile

TIMEOUT = 30

def interpreter(path):
	with open(path) as f:
		first = f.readline()
	if "python" in first or path.endswith(".py"):
		return ["python3", "-I"]
	if "rlua" in first or path.endswith(".lua"):
		return ["rlua"]
	return ["bash"] if "bash" in first else ["sh"]

def run(cmd, cwd):
	try:
		p = subprocess.run(cmd, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=TIMEOUT, env=dict(os.environ, HOME=cwd))
		return p.returncode, p.stdout, p.stderr
	except subprocess.TimeoutExpired:
		return None, "", "timeout after %d s" % TIMEOUT

def main():
	exes = [l.strip() for l in open(sys.argv[1]) if l.strip()]
	tools = os.path.abspath(sys.argv[2] if len(sys.argv) > 2 else os.path.dirname(os.path.abspath(__file__)))
	scripts = []
	for root, dirs, names in os.walk(tools):
		dirs[:] = [d for d in dirs if d != "__pycache__"]
		scripts += [os.path.join(root, n) for n in names if n.endswith((".sh", ".py", ".lua")) or (os.path.basename(root) == "hooks" and not n.endswith(".sample"))]
	scripts.sort()
	failures = []
	work = tempfile.mkdtemp(prefix="help_sweep_")
	try:
		def check(what, cmd, want_rc):
			rc, out, err = run(cmd, work)
			made = os.listdir(work)
			if rc != want_rc:
				failures.append("%s: exit %s, want %d (%s)" % (what, rc, want_rc, err.strip()[:120]))
			elif want_rc == 0 and not out.strip():
				failures.append("%s: no output on stdout" % what)
			if made:
				failures.append("%s: created %s" % (what, made))
				for n in made:
					p = os.path.join(work, n)
					shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
		if not exes:
			failures.append("no built tools listed in " + sys.argv[1])
		for exe in exes:
			name = os.path.basename(exe)
			if not os.path.isfile(exe):
				failures.append("%s: not built (%s)" % (name, exe))
				continue
			check(name + " --help", [exe, "--help"], 0)
			check(name + " -h", [exe, "-h"], 0)
			check(name + " --bogus", [exe, "--bogus"], 2)
		for s in scripts:
			rel = os.path.relpath(s, tools)
			check(rel + " --help", interpreter(s) + [s, "--help"], 0)
			check(rel + " -h", interpreter(s) + [s, "-h"], 0)
	finally:
		shutil.rmtree(work, ignore_errors=True)
	for f in failures:
		print("FAIL", f)
	print("help_sweep: %d tools, %d scripts, %d failures" % (len(exes), len(scripts), len(failures)))
	return 1 if failures else 0

if __name__ == "__main__":
	sys.exit(main())
