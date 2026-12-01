# OpenKenshi world navmesh bake

The walkable mesh of the whole Kenshi world as OpenKenshi's server builds it: 4096 zone files, one per 4608-unit zone, about 3.4 GB
unpacked. The release **navmesh** holds one bake at a time, as a single zip plus `navmesh-manifest.txt`.

This is the mesh OpenKenshi bakes from your own copy of Kenshi's collision data. It contains no art, textures or models. You still need
to own Kenshi to play.

## Why you want it

Without it, a server that would bake the whole world refuses to start (that bake takes most of a machine for a long time). It still bakes
a single missing zone when it needs one. With the bake in place, a server starts at once.

## Which bake fits your build

The tree inside the zip is named `w<recipe>_<datahash>`, e.g. `w122_470b5ec3c7e167e2`:

- **recipe**: the version of OpenKenshi's mesh rules (`kNativeCacheRecipe` in `cpp/src/ksim/nav/navigator.cpp`). It changes whenever the
  rules change the mesh. A build reads only a tree of its own recipe.
- **datahash**: a hash of the game data the bake was made from (Kenshi's data directory in its load order). A different game version or
  a mod that changes the world gives another hash, and the server will not read a tree with the wrong one.

If the release's recipe or data hash differs from your build or game, bake it yourself (below).

## Install

Unzip the file into your navmesh cache root, the directory `KENSHI_NAV_CACHE_SHARED` names (for example `~/.cache/kenshi/navcache_shared`),
so that it then holds `w<recipe>_<datahash>/`. `navmesh-manifest.txt` lists the recipe, data hash, file count and the zip's sha256:

    sha256sum navmesh-w*.zip

## Bake it yourself

From an OpenKenshi checkout of the commit whose recipe you want, with Kenshi installed:

    cmake -S cpp -B cpp/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DKENSHI_DATA=/path/to/Kenshi/data
    cmake --build cpp/build --target ksim_navcache_bake
    mkdir -p ~/.cache/kenshi/navcache_shared
    nice -n 10 cpp/build/ksim_navcache_bake --jobs 6 ~/.cache/kenshi/navcache_shared

- `KENSHI_DATA` is the `data` directory of the Kenshi install (Steam on Linux: `~/.steam/steam/steamapps/common/Kenshi/data`). The bake only
  reads it.
- The tool writes `w<recipe>_<datahash>/` under the directory you give it, ready for the server: point `KENSHI_NAV_CACHE_SHARED` at that
  same directory.
- `--jobs N` runs N bake processes. A heavy region holds several GB in one process, so size N to your memory: 6 fits in 32 GB.
- An interrupted bake can be rerun with the same command: zones already written are kept.
- **Measured** (recipe 122, from an empty cache, game data load included): **21 minutes** with `--jobs 6` on a 16-core AMD EPYC 4564P,
  32 GB RAM; 3.2 GB written. The slowest single region took about 2 minutes. Fewer jobs or slower cores scale it up accordingly.
- With the same recipe and data hash your tree has the same 4096 file names as the released one (each name carries the zone's own
  content key) and the server treats either as the same mesh. The bake is deterministic on one machine; byte-equality across compilers
  and CPUs has not been checked.
