# Build caches and the build-time log

Fresh worktrees and gate builds share two machine-wide caches (`ccache` and `fetch`) and append to a shared build-time log. Neither cache changes the compiled output.

## ccache

When CMake finds `ccache` (checking beside the compiler first, as WinLibs MinGW ships it), every C/C++ compile runs through `CMAKE_<LANG>_COMPILER_LAUNCHER` (`-- ccache: <folder> (10 GiB, base <checkout>)`) with inline settings (no `ccache.conf` needed):
- `cache_dir`: `%LOCALAPPDATA%\radical\ccache` (or `${XDG_CACHE_HOME:-~/.cache}/radical/ccache`)
- `max_size`: `10 GiB`
- `base_dir`: checkout root + `hash_dir=false`, paired with `-ffile-prefix-map=<checkout>=.` so objects hit across worktrees and binaries embed relative source paths
- `stats_log`: `<build>/ccache-stats.log`

Inspect or clear with `ccache -d <cache> -s` / `ccache -d <cache> -C`.

## Repeating a dn2cpp PC build

The PC builder can reuse the last C++ translation in its own work directory. It still builds the transpiler, checks the linked assemblies and game data, and verifies the generated files by content. Changed inputs, extra or missing output files and a missing `il2cpp/cpp.sha256` all trigger regeneration. Object checks, linking and package verification still run. Source packages, unpinned development builds and runs with `DN2CPP_*` diagnostic settings always regenerate.

## Fetch cache

Pinned `FetchContent` dependencies (`Box2D`, `Recast/Detour`, `tlsf`, `libogg`, `libvorbis`, `stb`, `Wuffs`, `LZ4`, `xxHash`, `bcdec`) clone once on the PC and atomically publish without `.git` into `%LOCALAPPDATA%\radical\fetch\<name>-<hash>`, reused via `FETCHCONTENT_SOURCE_DIR_<NAME>` across all checkouts. Explicit `-DFETCHCONTENT_SOURCE_DIR_<NAME>=<dir>` still overrides. (Optional `PhysX` uses its own sparse checkout in `runtime/physics3d/CMakeLists.txt`; override offline via `-DFETCHCONTENT_SOURCE_DIR_PHYSX_SDK=<dir>`.)

## Build-time log

With Ninja, `tools/build_times.cmake` appends a row to `%LOCALAPPDATA%\radical\build-times.tsv` whenever `radical` or `all` builds work (never failing the build on error): `time`, `checkout`, `build_dir`, `target`, `seconds`, `compiles`, `ccache_hits`, `ccache_misses`, `hit_rate`.

The `radical_build_start` step records the positions of `.ninja_log` and `ccache-stats.log` before compilation, even on a no-op build. A no-op adds no TSV row. The `radical` row covers work completed by the time the engine links. The `all` row covers the same invocation through the last default library or executable. Seconds run from Ninja startup through each report. When Ninja regenerates the CMake files and restarts, timing begins at the restart. When comparing builds, use one row per invocation because the two rows overlap.

## Settings

Precedence: CMake `-D` > environment variable > local config `build` object ([local-config.md](local-config.md)) > default. `off`/`0`/`no`/`false`/`none` disables; `on` keeps the default; paths expand `%VAR%`, `$VAR`, `${VAR}`, and `~`.

| Variable | Local config | Default |
|---|---|---|
| `RADICAL_CCACHE` | `build.ccache` | `%LOCALAPPDATA%\radical\ccache` |
| `RADICAL_CCACHE_GB` | `build.ccache_gb` | `10` |
| `RADICAL_CCACHE_BASE_DIR` | `build.ccache_base_dir` | checkout root |
| `RADICAL_FETCH_CACHE` | `build.fetch_cache` | `%LOCALAPPDATA%\radical\fetch` |
| `RADICAL_BUILD_TIMES` | `build.times` | `%LOCALAPPDATA%\radical\build-times.tsv` |

An explicit `-DCMAKE_CXX_COMPILER_LAUNCHER=...` wins over `RADICAL_CCACHE`. Vita container builds (`tools/recovered/vita.py`, `vitasdk/vitasdk`) do not use these caches; each title keeps an incremental build directory on the Vita host.
