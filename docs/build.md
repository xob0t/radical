# Build caches and the build-time log

Agents work in fresh worktrees, and the gate builds in worktrees of its own, so most engine builds start from an empty
`build/` folder, of code close to what another checkout on the PC has built already. Two caches, both shared by every
checkout on the PC, let such a build reuse that work. Neither changes the code that is built (below).

## ccache

When CMake finds `ccache` (beside the compiler first: the WinLibs MinGW toolchain ships it in its `bin`), every C and
C++ compile goes through it (`CMAKE_<LANG>_COMPILER_LAUNCHER`). The configure log says so:
`-- ccache: <folder> (10 GiB, base <checkout>)`. Its settings travel on its command line, so no `ccache.conf` is
read or needed:

- `cache_dir`: the cache, `%LOCALAPPDATA%\radical\ccache` (`${XDG_CACHE_HOME:-~/.cache}/radical/ccache` elsewhere);
- `max_size`: 10 GiB (Radical's objects for one commit take about 0.5 GiB);
- `base_dir`: the checkout, so the paths ccache hashes are relative to it, and `hash_dir=false`, so the build folder
  isn't hashed either. A worktree at any path then hits the objects any other checkout compiled from the same sources.
- `stats_log`: `<build>/ccache-stats.log`, which the build-time log reads.

For the objects themselves to be the same in every checkout, CMake compiles with
`-ffile-prefix-map=<checkout>=.`: the paths in debug info and in `__FILE__` (the unit tests' failure messages) are
relative to the checkout, and no binary names the checkout it was built in. A debugger finds the sources from the
build folder's parent (gdb: `directory <checkout>`, or run it from the checkout).

ccache hands the compiler the checkout's paths relative to the build folder, so with ccache the debug info names a
source `..\runtime\render\x.cpp` (relative to the build folder, `./build`), without it `./runtime/render/x.cpp`. That
and the PE header's link time are all that differ: the code and data sections of `radical.exe` are byte for byte the
same with ccache and without it.

A hit is decided by ccache's direct mode: the compiler, the command line (paths relative to the checkout), and the
contents of the source and of every header it read. Anything else misses and compiles as before.

## The fetch cache

The libraries `runtime/*.cmake` fetch at pinned commits (Box2D, libogg and libvorbis, stb, Wuffs, LZ4, xxHash,
bcdec) are cloned by the first configure on the PC and copied, without their `.git`, into
`%LOCALAPPDATA%\radical\fetch\<name>-<hash of repository and tag>`; every later configure, in any checkout, uses that
copy (`FETCHCONTENT_SOURCE_DIR_<NAME>`) instead of cloning. A copy is published by renaming it into place, so a
configure running at the same time sees all of it or none. A first configure clones everything as before. Changing a
library's tag or repository gives it a new folder. `-DFETCHCONTENT_SOURCE_DIR_<NAME>=<dir>` still overrides one.

## The build-time log

Every build of `radical` (and every build of the default targets, as `all`) appends a line to
`%LOCALAPPDATA%\radical\build-times.tsv`, outside every checkout:

| column | |
|---|---|
| `time` | when the build ended (local time) |
| `checkout`, `build_dir` | where it built |
| `target` | `radical` when radical linked, `all` when everything was built |
| `seconds` | from the start of the build (Ninja's log) to this line |
| `compiles` | how many objects the build compiled |
| `ccache_hits`, `ccache_misses`, `hit_rate` | ccache's results for those compiles (empty without ccache) |

A build with nothing to do writes nothing. The line is written by `tools/build_times.cmake` after the target links;
it reads only `<build>/.ninja_log` and `<build>/ccache-stats.log`, and its failure never fails the build. It needs the
Ninja generator.

## Settings

Each one is, in order: a CMake `-D` setting, the environment variable, the local config's `build` object
([local-config.md](local-config.md)), the default. `off` (or `0`, `no`, `false`, `none`) turns a cache or the log off;
`on` keeps its default folder. Paths may use `%VAR%`, `$VAR`, `${VAR}` and a leading `~`.

| Variable | Local config | Default |
|---|---|---|
| `RADICAL_CCACHE` | `build.ccache` | `%LOCALAPPDATA%\radical\ccache` |
| `RADICAL_CCACHE_GB` | `build.ccache_gb` | `10` |
| `RADICAL_CCACHE_BASE_DIR` | `build.ccache_base_dir` | the checkout |
| `RADICAL_FETCH_CACHE` | `build.fetch_cache` | `%LOCALAPPDATA%\radical\fetch` |
| `RADICAL_BUILD_TIMES` | `build.times` | `%LOCALAPPDATA%\radical\build-times.tsv` |

A launcher given on the command line (`-DCMAKE_CXX_COMPILER_LAUNCHER=...`, as the Colab tool passes) wins over
`RADICAL_CCACHE`. Values given with `-D` stay in the build folder's `CMakeCache.txt`; environment variables and the
local config are read at each configure. `ccache -d <cache> -s` prints the cache's statistics, `ccache -d <cache> -C`
empties it.

The Vita builds (`tools/recovered/vita.py`, on the Vita host in the `vitasdk/vitasdk` image) don't use these: the
image has no ccache, and each title keeps its own build folder on the host, so a Vita build already recompiles only
what changed since that title's last build.
