#!/bin/sh
case "${1:-}" in -h|--help) echo "usage: ${0##*/} [args]"; sed -n '2,9{/^#/s/^# \{0,1\}//p}' "$0"; exit 0 ;; esac # early --help / -h (kenshi-k16.15.98)
# Publish one baked world navmesh tree as the rolling release of the navmesh repo (kenshi-379.40.3, user 2026-11-30: "Create a new github repo
# to hold the world mesh; Commit our currently usable bake ... Allow the windows client to use the world bake"; a release asset replaced on each
# update, repo public). Run by hand only when the user asks for a new bake upload (user 2026-11-30: "Please don't upload 1 GiB daily to
# this."), never on a schedule or after every recipe merge; the coordinator may propose one when a recipe change matters to Windows players.
#
#   tools/navcache_publish.sh [-n] TREE
#     TREE  a finished shared tree, w<recipe>_<datahash> (docs/formats/NAVMESH_CACHE.md "Publishing the world bake")
#     -n    pack and write the manifest only, no upload (the zip stays in the work dir for a look)
#
# Env: NAVPUB_REPO (default engival/OpenKenshi-navmesh), NAVPUB_TAG (default navmesh), NAVPUB_WORK (default $XDG_CACHE_HOME or ~/.cache,
#   + /kenshi/navpublish). Needs gh (authed), zip, sha256sum.
#
# The assets: navmesh-w<recipe>_<datahash>.zip (one plain zip: Windows opens it natively and any zip library reads it; w122 is 693 MB from
# 3.39 GB, where zstd would give 637 MB) and navmesh-manifest.txt. The zip holds the tree's directory itself, so it unzips into a cache root.
# A zip of 1800 MiB or more stops the run (GitHub refuses assets of 2 GiB and parts near it fail; a split needs a format decision first).
# The release keeps one tree: the assets of an older tree are deleted after the new ones are up.
set -e
dry=0
[ "$1" = "-n" ] && { dry=1; shift; }
tree="${1%/}"
[ -d "$tree" ] || { echo "usage: tools/navcache_publish.sh [-n] TREE   (TREE = a w<recipe>_<datahash> directory)" >&2; exit 2; }
name="$(basename "$tree")"
case "$name" in
	w[0-9]*_src12_*) echo "navpublish: '$name' is a _src12 tree, not published" >&2; exit 2 ;;
	w[0-9]*_[0-9a-f]*) ;;
	*) echo "navpublish: '$name' is not a w<recipe>_<datahash> tree" >&2; exit 2 ;;
esac
recipe="${name%%_*}"; recipe="${recipe#w}"
datahash="${name#*_}"
files="$(find "$tree" -maxdepth 1 -name 'zone_*.knav' | wc -l)"
[ "$files" -eq 4096 ] || { echo "navpublish: $name holds $files zone files, not 4096: not a whole-world bake" >&2; exit 1; }
bytes="$(du -sb "$tree" | cut -f1)"
here="$(cd "$(dirname "$0")/.." && pwd)"
source="$(git -C "$here" rev-parse --short=9 HEAD 2>/dev/null || echo unknown)"
repo="${NAVPUB_REPO:-engival/OpenKenshi-navmesh}"
tag="${NAVPUB_TAG:-navmesh}"
work="${NAVPUB_WORK:-${XDG_CACHE_HOME:-$HOME/.cache}/kenshi/navpublish}"
mkdir -p "$work"
out="$work/$name"
[ -e "$out" ] && { echo "navpublish: $out exists (an earlier run's): remove it first" >&2; exit 1; }
mkdir "$out"
asset="navmesh-$name.zip"

echo "navpublish: packing $name ($files files, $bytes bytes) into $out"
(cd "$(dirname "$tree")" && nice -n 10 zip -q -r -6 "$out/$asset" "$name")
size="$(stat -c %s "$out/$asset")"
[ "$size" -lt $((1800 * 1024 * 1024)) ] || { echo "navpublish: $asset is $size bytes, over the 1800 MiB asset margin: needs a split format (kenshi-379.40.3)" >&2; exit 1; }
manifest="$out/navmesh-manifest.txt"
{
	echo "# OpenKenshi world navmesh bake (kenshi-379.40.3)"
	echo "tree $name"
	echo "recipe $recipe"
	echo "datahash $datahash"
	echo "files $files"
	echo "bytes $bytes"
	echo "source $source"
	echo "asset $asset $size $(sha256sum "$out/$asset" | cut -c1-64)"
} > "$manifest"
cat "$manifest"
[ "$dry" = 1 ] && { echo "navpublish: -n, nothing uploaded; the zip is in $out"; exit 0; }

notes="$out/notes.md"
cat > "$notes" <<EOF
World navmesh bake **$name**: recipe $recipe, game data hash $datahash, $files zone files, built from OpenKenshi $source.

Unzip $asset into the server's navmesh cache root (the directory \`KENSHI_NAV_CACHE_SHARED\` names); it then holds \`$name/\`.

The data hash is that of the game data the bake was made from. A server whose game data hashes differently, or whose build has another
recipe, finds no tree here: it bakes a missing zone when it needs it, and refuses a start that would bake the whole world unless it is
given \`--nav-bake-world\` (a world bake takes hours of every core). navmesh-manifest.txt has the zip's sha256.
EOF
if ! gh release view "$tag" --repo "$repo" >/dev/null 2>&1
then
	gh release create "$tag" --repo "$repo" --title "World navmesh bake" --notes-file "$notes"
fi
old="$(gh release view "$tag" --repo "$repo" --json assets -q '.assets[].name')"
gh release upload "$tag" "$out/$asset" "$manifest" --repo "$repo" --clobber
for a in $old
do
	case "$a" in
		"$asset"|navmesh-manifest.txt) ;;
		*) gh release delete-asset "$tag" "$a" --repo "$repo" -y ;;
	esac
done
gh release edit "$tag" --repo "$repo" --title "World navmesh bake $name" --notes-file "$notes"
rm -f -- "$out/$asset" "$manifest" "$notes"
rmdir -- "$out"
echo "navpublish: $name published on $repo, release $tag"
