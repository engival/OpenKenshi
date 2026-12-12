#!/bin/bash
case "${1:-}" in -h|--help) echo "usage: ${0##*/} [args]"; sed -n '2,10{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# Prune a shared nav cache root (navcache_shared: one tree w<recipe>_<data hash> per recipe; kenshi-k16.7.605).
# Usage: tools/navcache_shared_prune.sh ROOT [KEEP=4] [GIT_DIR]
# Keeps the trees of the recipe on master and on ksim (read from GIT_DIR's refs when given; a tree a deployed server
# reads stays, kenshi-tf85) and the KEEP highest recipe numbers; deletes every other w<N>_* tree that nothing wrote to
# in the last 6 hours (a bake may be filling it). Run from cron on dev and the desktop; prints what it deleted.
# A tree is deleted whole, so its resident.knimg (the bake's navmesh image, about 2.1 GB: each kept tree is that much larger) goes with it;
# check the host's free space for KEEP trees + their images (NAVMESH_CACHE.md "Linked navmesh image").
root=${1:?usage: navcache_shared_prune.sh ROOT [KEEP] [GIT_DIR]}
keep=${2:-4}
gitdir=${3:-}
[ -d "$root" ] || exit 0
cd -- "$root" || exit 1

declare -A kept
if [ -n "$gitdir" ]
then
	for ref in master ksim
	do
		n=$(git --git-dir="$gitdir" show "$ref:cpp/src/ksim/nav/navigator.cpp" 2>/dev/null | grep -m1 -o 'kNativeCacheRecipe = [0-9]*' | grep -o '[0-9]*$')
		[ -n "$n" ] && kept[$n]=1
	done
fi
for n in $(ls -d w[0-9]*_* 2>/dev/null | sed 's/^w\([0-9]*\)_.*/\1/' | sort -un | tail -n "$keep")
do
	kept[$n]=1
done

for d in w[0-9]*_*
do
	[ -d "$d" ] || continue
	n=${d#w}
	n=${n%%_*}
	[ -n "${kept[$n]:-}" ] && continue
	[ -n "$(find "$d" -newermt '-6 hours' -print -quit 2>/dev/null)" ] && continue
	echo "$(date '+%F %T') navcache_shared_prune: $root/$d"
	rm -rf -- "./$d"
done
