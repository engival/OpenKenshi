#!/bin/sh
case "${1:-}" in -h|--help) echo "usage: ${0##*/} CACHEDIR|TABLEFILE"; sed -n '3,9{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# Copies the bake reference table a whole-world ksim_navcache_bake wrote beside the tree into cpp/data/nav_bake_reference.tsv
# (docs/formats/NAVMESH_CACHE.md "Cold start"). Commit it with the recipe's NAVCHECK.
#   tools/navcache_reference.sh CACHEDIR | TABLEFILE
# CACHEDIR: the table of the newest tree there (w<recipe>_<hash>.bake_reference.tsv); the recipe line must match the tree's.
set -eu
src=${1:?usage: navcache_reference.sh CACHEDIR|TABLEFILE}
if [ -d "$src" ]; then
	src=$(ls -t "$src"/w*.bake_reference.tsv 2>/dev/null | head -n 1)
	[ -n "$src" ] || { echo "navcache_reference: no w*.bake_reference.tsv in $1" >&2; exit 1; }
fi
[ -f "$src" ] || { echo "navcache_reference: $src not found" >&2; exit 1; }
grep -q '^zone ' "$src" || { echo "navcache_reference: $src has no zone rows" >&2; exit 1; }
dest=$(dirname "$0")/../cpp/data/nav_bake_reference.tsv
cp -- "$src" "$dest"
echo "navcache_reference: $src -> $dest ($(grep -c '^zone ' "$src") zones, $(grep '^recipe ' "$src"))"
