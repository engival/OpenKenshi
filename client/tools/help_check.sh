#!/bin/bash
# Every client utility answers --help and -h (kenshi-veb4t / kenshi-2dbyx; user 2026-12-03: "Every single utility in our repo should support
# --help ; even if it's just to say 'There's no helping you'."): usage on stdout, exit 0, no work. This runs each tool with both flags in
# a temp cwd with a temp HOME and no display (a window attempt fails: no DISPLAY, no WAYLAND_DISPLAY, no gamescope above it, so the
# launch guard refuses it), and checks exit 0, non-empty stdout, and that no file appeared in the temp dir or in the git tree.
# usage: client/tools/help_check.sh            (the binaries under BUILD, default client/build, are checked when they exist)
#   BUILD=DIR               the build directory of the binaries
#   HELP_CHECK_NEED_BINS=1  a binary missing from BUILD is a FAIL, not a SKIP (the default when BUILD has a CMakeCache.txt)
# Tools: the binaries below, client/tools/*.sh and *.py, client/tests/**/*.sh and *.py; the *.cmake files are not tools. A new script is
# picked up by the globs; a new binary is added to BINARIES.
. "$(dirname "${BASH_SOURCE[0]}")/help.sh"; help_flag "$@"
set -u
case "${1:-}" in "") ;; *) echo "help_check.sh: unknown argument '$1' (see --help)" >&2; exit 2 ;; esac
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)	# client/
BUILD=${BUILD:-$HERE/build}
NEED=${HELP_CHECK_NEED_BINS:-}
[ -z "$NEED" ] && [ -f "$BUILD/CMakeCache.txt" ] && NEED=1
BINARIES="kclient OpenKenshi kui_demo kmeshdump ksimlink_dump kaudio_dump kimagewrite_test kwindowgeom_test krq_test kdl_test kfloor_test kfollowparse_test kskillrow_test"
T=$(mktemp -d "${TMPDIR:-/tmp}/help_check.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/cwd" "$T/home"
fails=0 passes=0 skips=0
tree_state() { git -C "$HERE" status --porcelain --untracked-files=all -- . 2>/dev/null | grep -v '^.. build/' | sort; }
before=$(tree_state)

check()	# NAME CMD...: both flags
{
	local name=$1; shift
	local flag out rc files
	for flag in --help -h; do
		out=$(cd "$T/cwd" && env -u DISPLAY -u WAYLAND_DISPLAY -u KCLIENT_ALLOW_DESKTOP HOME="$T/home" XDG_CONFIG_HOME="$T/home/.config" timeout 60 "$@" "$flag" 2>"$T/err" </dev/null)
		rc=$?
		files=$(find "$T/cwd" "$T/home" -mindepth 1 | head -3)
		[ -n "$files" ] && { rm -rf "$T/cwd" "$T/home"; mkdir -p "$T/cwd" "$T/home"; }	# whatever this run left is its own, never the next tool's
		if [ $rc -ne 0 ]; then echo "FAIL $name $flag: exit $rc ($(head -c 200 "$T/err" | tr '\n' ' '))${files:+; created files: $(echo $files)}"; fails=$((fails + 1)); continue; fi
		if [ -z "$out" ]; then echo "FAIL $name $flag: no output on stdout"; fails=$((fails + 1)); continue; fi
		if [ -n "$files" ]; then echo "FAIL $name $flag: created files: $(echo $files)"; fails=$((fails + 1)); continue; fi
		passes=$((passes + 1))
	done
	echo "ok   $name"
}

for b in $BINARIES; do
	if [ -x "$BUILD/$b" ]; then check "$b" "$BUILD/$b"
	elif [ "$b" = OpenKenshi ] || [ "$b" = datapicker_test ] || [ -z "$NEED" ]; then echo "SKIP $b (not built in $BUILD)"; skips=$((skips + 1))
	else echo "FAIL $b: not built in $BUILD"; fails=$((fails + 1)); fi
done
# datapicker_test is not a CMake target: tests/datapicker_check.sh compiles tests/datapicker_main.cpp the same way (needs libkdata.a)
LIBKDATA=${KDATA_LIB:-$BUILD/cpp/libkdata.a}
if [ -f "$LIBKDATA" ]; then
	if c++ -std=c++20 -w -I"$HERE/src" -I"$HERE/../cpp/include" -I"$HERE/third_party" -x c++ "$HERE/third_party/tinyfiledialogs/tinyfiledialogs.c" -x c++ "$HERE/src/app/datapicker.cpp" \
		"$HERE/src/platform/datasetting.cpp" "$HERE/src/platform/$([ "$(uname)" = Darwin ] && echo macos || echo linux)/userdirs.cpp" "$HERE/tests/datapicker_main.cpp" -x none "$LIBKDATA" -o "$T/datapicker_test"; then
		check datapicker_test "$T/datapicker_test"
	else echo "FAIL datapicker_test: build"; fails=$((fails + 1)); fi
else echo "SKIP datapicker_test (no $LIBKDATA)"; skips=$((skips + 1)); fi
for f in "$HERE"/tools/*.sh "$HERE"/tests/*.sh "$HERE"/tests/*/*.sh "$HERE"/tests/*/*/*.sh; do
	[ -f "$f" ] || continue
	[ "$f" = "$HERE/tools/help_check.sh" ] && continue
	check "${f#$HERE/}" bash "$f"
done
for f in "$HERE"/tools/*.py "$HERE"/tests/*/*.py; do
	[ -f "$f" ] || continue
	check "${f#$HERE/}" python3 -I "$f"
done
[ "$(tree_state)" = "$before" ] || { echo "FAIL: the git tree changed during the run:"; diff <(echo "$before") <(tree_state); fails=$((fails + 1)); }
echo "help_check: $passes passed, $fails failed, $skips skipped"
[ $fails -eq 0 ] && echo PASS || echo FAIL
[ $fails -eq 0 ]
