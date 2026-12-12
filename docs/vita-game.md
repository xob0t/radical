# Running a game on the PS Vita

This page covers how Radical builds, packages, runs, and measures a game on the PS Vita (both Vita3K and real console hardware). A game's IL from its game pack ([game-pack.md](game-pack.md)) — either recovered IL (`scripting: "il2cpp"`) or direct-Mono assemblies (`scripting: "mono"`) — is AOT-compiled to C++17 for 32-bit ARMv7 and linked with Radical's C++ engine ([vita-engine.md](vita-engine.md)) and the Vita game host into a single safe extended-memory VPK.

**AOT backend:** `dn2cpp` ([aot-runtime.md](aot-runtime.md)) is Radical's only PS Vita AOT backend and the armv7 default, producing zero-Unity VPKs with upstream MIT Boehm GC (`bdwgc 8.2.8`; the Vita platform layer is in [vita-gc.md](vita-gc.md)). The earlier Unity 6 `libil2cpp` + `vitasdk` track is retired and gone from the repo: `build.py --arch armv7` refuses `--backend il2cpp` (`vita_target` 9). Everything here is generic; per-game build wrappers, memory budgets, screenshots, and console telemetry logs live in each game port's `docs/` (for example, `t2d-radical/docs/` and `rubinite-radical/docs/`).

## What is where

Builds and Vita3K runs happen on the Vita host: an ssh host with Docker, named with its working folder `<root>` in the local config ([local-config.md](local-config.md)).

| Path | What |
|---|---|
| `tools/recovered/build.py --arch armv7` | The pipeline's Vita target (dn2cpp): `link`, `il2cpp` (transpile), `package`, `vpk` |
| `tools/recovered/vita.py` | The `vpk` stage: syncs verified package, Radical sources, and pinned `dn2cpp` runtime to the build host (the Vita host, [docs/local-config.md](local-config.md)) and builds in `vitasdk/vitasdk` under the title's lock |
| `tools/recovered/retime.py` | Updates mtimes of changed files synced to the Vita host so Ninja rebuilds them accurately |
| `tools/recovered/vita_emu.sh` | Runs a game VPK on Vita3K on the Vita host under the instance and title locks, fetching logs, screenshots, `frames.tsv`, and saves |
| `tools/recovered/vita_result.py` | Validates a run: matching run ID in `radical.log`, `RESULT exit 0`, and expected completed frame count |
| `tools/vita/relpack/` | Linear-time PS Vita ARMv7 relocation packer (`relpack.py`) and dual-loader verifier (`verify.py`) |
| `hosts/vita/game.cmake`, `relpack.cmake` | Builds `radical_vita_game`, packs relocations, and bundles `eboot.bin`, `radical-game.txt`, and `app0:cg/` into the VPK |
| `hosts/vita/game_main.cpp` | The Vita game host: config, runtime init, icall binding, clocks, telemetry, and shared PC/Vita player loop |
| `hosts/vita/il2cpp_static.cpp` | Static C ABI runtime bindings over the `dn2cpp` bridge (optional exports are weak) |
| `runtime/dn2cpp/` | `dn2cpp` C ABI bridge, Vita PAL, Win32-to-`sceIo` shims, and `dn2cpp_vita.cmake` ([aot-runtime.md](aot-runtime.md)) |
| `runtime/dn2cpp/gc/` | The Boehm GC's Vita platform layer: `vita_platform.inc` (VM-thread stop of the world, the heap arena), the core fence and GC profiling ([vita-gc.md](vita-gc.md)) |
| `runtime/scripting/stubs_arm.{S,cpp}`, `abi.{h,cpp}` | ARMv7 hard-float icall thunks and AAPCS-VFP struct-return ABI classification |

## Repeat it

A port's wrapper normally sets `--pack` and `--work`. Invoking Radical's tools directly:

```
python -I tools/recovered/build.py --pack <pack> --work <dir> --arch armv7
bash tools/recovered/vita_emu.sh --vpk <dir>/recovered-build/armv7-dn2cpp/vpk/radical_vita_game.vpk \
    --out <dir>/vita/emu --frames 600 --seconds 150 \
    --env RADICAL_RENDER_SHOT=60,300,599 [--input <script>] [--clear-saves]
```

To summarize per-frame telemetry from any PC, Vita3K, or console run:

```
python -I -B tools/frames.py <run>/frames.tsv [first-last ...]
python -I -B tools/spikes.py <run folder> [<more runs>] [--window FIRST-LAST] [--ms 33] [--frames]
```

`frames.py` reports stutter beside the work time: the frame interval's p50, p99 and max, the 1% low (fps over the slowest 1% of frames, and with the Vita's display columns the same over the pictures' times on screen), frames over 33 and 50 ms, and dropped frames in all and a minute (from `disp_missed` on the Vita; estimated from `frame_ms` elsewhere). `tools/vita-console/run.py` prints the same figures for each `game` run and each A/B state. `spikes.py` classifies each slow frame (work over `--ms`, or the frame behind a missed vblank) by what made it slow: GPU or display wait, first-use I/O, GC, Instantiate and scene activation, FixedUpdate catch-up, UI canvas rebuilds, device memory, audio, a script (named), rendering, destroys. It reads the record's columns and, for profiled runs (`RADICAL_PROFILE=1 RADICAL_PROFILE_ICALLS=0 RADICAL_PROFILE_SLOW_MS=<ms>`), each slow frame's counters from `radical.log`, and ranks the classes by their time over the median frame.

The game's `_Data` folder must be staged where the pack's `vita.data` points (`ux0:radical-data/<game>/Data`, with type-tree schemas in `ux0:radical-data/typetrees`) before launching. Each port stages its own data after verifying build identity; `vita_emu.sh` and `tools/vita-console/run.py` refuse to run if the data is missing.

- **Per-port schemas:** a port may stage the schemas its game needs in a `typetrees` folder beside its data folder (`ux0:radical-data/<game>/typetrees`). When no `schemas` key names a folder and that one exists, the host searches, for each Unity version, the port's exact schema, then the shared exact schema, and only then a fallback version, so a stale port folder can't hide an exact shared schema. A `schemas` value may list folders separated by `;`.
- **Held versions:** a port that publishes versions by switching a link names the version folders a run uses in `RADICAL_DATA` and `RADICAL_SCHEMAS` (`--env` to `vita_emu.sh`); they win over the `data` and `schemas` keys. `vita_emu.sh` and the guest both check them (the guest stops rather than fall back to the link): each must be inside `ux0:radical-data`, its parts letters, digits and `_.-`, with no `.`, `..` or empty part, and a trailing slash is dropped. On the Vita host, after its links, they must lead inside the staging root; `RADICAL_DATA`'s must hold `globalgamemanagers` and be its own real path (reached through no link), and `RADICAL_SCHEMAS`'s must exist.
- **Stage requests:** a port that stages several folders publishes them together through one file in `ux0:radical-data` with a `data <folder>` line and optionally a `schemas <folder>` line, each an immutable version folder. The stager writes it atomically under its staging lock (`<root>/radical/locks/stage-<name>.lock`) once every folder is verified in place; the request is the commit point. `vita_emu.sh --stage-request <file> --stage-lock stage-<name>` reads it once under that lock and takes a shared flock on each folder's `<folder>.hold`; a hold counts only if the flock is taken on the `.hold` still in place and the folder is still there, and any lock failure stops the run. Its remote session keeps the holds until the container ends, and the container takes and checks the same holds before Vita3K starts. The guest gets the folders as `RADICAL_DATA`/`RADICAL_SCHEMAS` in `run.txt`. A stager removes a version only after an exclusive, non-blocking flock on its `.hold`.

`vita_emu.sh` exits 0 only when `vita_result.py` passes (matching run ID, `RESULT exit 0`, and requested frame count). `--input` copies an input script beside `run.txt` and sets `RADICAL_INPUT_SCRIPT`. By default it pins `RADICAL_SYSTEM_LANGUAGE=English` in `run.txt` so test runs and screenshots do not vary by emulator/host language (`--system-language <name|none>` or `--no-system-language` overrides or disables it; manual LiveArea launches have no `run.txt` and keep the console's own language). Saves under `ux0:data/radical/<product>` persist between runs and are copied back into `<run>/saves/`; `--clear-saves` clears only this game's save folder before launch.

`tools/recovered/vita_emu.sh` is Radical's one Vita3K runner: game VPKs, the engine probe VPK (`--probes`; `tools/vita-engine/emu.sh` is a thin wrapper) and the dn2cpp bridge test VPK (`--probes --results radical-il2cpp-test`). It holds both the remote instance lock (`<root>/radical/locks/vita3k-inst-<n>.lock`) and the remote title lock (`<root>/radical/locks/app-<title>.lock`) in a single SSH session through install, execution, and cleanup.

## The pipeline's armv7 target

Stages and provenance follow the PC pipeline ([recovered.md](recovered.md), "Pipeline"). `recovered/il` is shared across architectures so repaired/replaced IL from a PC build can feed `--arch armv7 link il2cpp package vpk` directly.

| Stage | armv7 (dn2cpp) |
|---|---|
| `link` | Resolves the pack's root assemblies and validates non-BCL closure (`RecoveredRepairs closure`); BCL assemblies resolve through `dn2cpp --auto-ref` |
| `il2cpp` | Transpiles the linked assemblies to C++17 via `tools/dn2cpp-radical` against the pinned `dn2cpp` checkout ([aot-runtime.md](aot-runtime.md)); optional `--dn2cpp-trim-reflection` trims reflection tables for large games |
| `package` | Writes `recovered-build/armv7-dn2cpp/`: recorded generated C++ files, `radical-game.txt` (from `vita` in `game-pack.json`), `cg/` (if `vita.cg_programs` is set), `build-info.json`, and `radical-manifest.txt` |
| `vpk` | `tools/recovered/vita.py` builds on the Vita host in `vitasdk/vitasdk` with `RADICAL_AOT_BACKEND=dn2cpp`, packing relocations (`tools/vita/relpack`), and downloads the VPK, link map, `size.txt`, `build.log` and `cmake.log` (`radical_vita_game.relpack.json` stays in the build folder on the Vita host) |

Build isolation and provenance guarantees in the `vpk` stage:
- **Exact recorded inputs:** Validates package provenance before syncing, uploads only recorded files (checked by SHA-256), unpacks into a unique temp directory verified on the Vita host before atomic swap, and re-verifies package, Radical source, and `dn2cpp` digests before writing VPK provenance.
- **Per-title build lock:** Holds an `flock` on `<root>/radical/locks/game-<title>.lock` with a unique owner token across orphan cleanup, sync, compile, and download.
- **Fresh CMake configuration:** Clears the CMake cache on every build and passes explicit flags (`RADICAL_AOT_BACKEND=dn2cpp`, `DN2CPP_ROOT`, `RADICAL_VITA_HEAP_MB`, `RADICAL_DN2CPP_OPT`, `RADICAL_VITA_TEST_CONTROLS`, `RADICAL_GC_INCREMENTAL`, `RADICAL_GC_TIME_SLICE_MS`), while `retime.py` preserves incremental Ninja rebuilds when tar restores older mtimes.
- **`Application.platform`:** Chosen per port in `vita.platform` (`WindowsPlayer`, `LinuxPlayer`, `OSXPlayer`, or `Android`), since Unity 6 has no `PSP2` platform; `Radical.Runtime.Target()` returns `"vita"` so shared IL can distinguish hosts cleanly.

## The game VPK

`hosts/vita/game.cmake` links `radical_runtime` (with ARM icall thunks), the `dn2cpp` generated C++ + `dn2cpp_vita_runtime` + `dn2cpp_vita_gc`, and `game_main.cpp` + `il2cpp_static.cpp`:

- **Safe extended-memory eboot:** Built without `UNSAFE` so the kernel grants `SCE_KERNEL_THREAD_ATTR_VM` (required by Boehm GC thread suspension) while still allowing `ur0:data/libshacccg.suprx`, `ux0:radical-data/`, and `ux0:data/`. `param.sfo` requests extended user memory (`ATTRIBUTE2=12`, +109 MiB; `RADICAL_VITA_EXTENDED_MEMORY`).
- **Thread wrapping:** One `--wrap=sceKernelCreateThread` hook sets `SCE_KERNEL_THREAD_ATTR_VM` and enforces a 256 KiB minimum stack on managed/GC threads. Engine worker threads (audio output, mixer loader/streamer, texture-pack loader, async log writer, console writer) use `platform::NativeThread` (`__real_sceKernelCreateThread`) so GC stops never pause them.
- **Heaps:** The newlib C heap defaults to 192 MiB (`--vita-heap-mb` adjusts it for large games); the GC heap and GXM CDRAM/LPDDR heaps use separate kernel memory blocks.
- **Packed relocations:** Enabled by default (`RADICAL_VITA_PACK_RELOCS=ON`; see "Packed relocations" below).
- **Files in the VPK:** `eboot.bin`, `radical-game.txt` and optional `cg/` (`app0:cg/`). Game `_Data` stays on `ux0:radical-data/` (or `app0:/data` in self-contained builds).

### The host (`hosts/vita/game_main.cpp`)

The Vita counterpart of `hosts/common/host_common.cpp` and `hosts/pc/main.cpp`:

1. **Configuration:** Reads `app0:radical-game.txt` (including any pack-default `env NAME=VALUE` lines from `vita.env`), then optional `ux0:data/radical-game/<title>/run.txt` for test runs (`frames N`, `save_root <dir>` / `RADICAL_SAVE_ROOT` inside `ux0:data/radical-test` or `<out>/sandbox`, `clear_saves 1`, texture-pack overrides, and `env NAME=VALUE` lines since there is no shell). `env` lines are applied in order with `setenv(..., 1)`, so `run.txt` (and later lines) always override pack defaults. `save_root` and `clear_saves` are honored only from `run.txt`, never from `app0:radical-game.txt`, so interactive LiveArea launches always use `ux0:data/radical/<product>`.
2. **Async file logging (`core/log.h`, `core/log.cpp`):** Writes logs to `ux0:data/radical-game/<title>/radical.log` on a dedicated writer thread (`Priority::Normal`) in batches up to 64 KiB (avoiding 5–10 ms per-line synchronous `ux0:` stalls on the game thread). On PS Vita, `log.cpp` uses a kernel-semaphore `CondVar` with relative microsecond timeouts (`sceKernelWaitSema`) to avoid pthread-embedded timed-CV spin when the ring fills (#332). Error and `RESULT` lines flush through; crash handlers (`abort`, `std::terminate`, GC abort) take a lock-free/bounded-wait emergency path and log an EHABI backtrace. `RADICAL_LOG_SYNC=1` is not needed for normal runs; set it only when chasing an unhandled fault (in that mode `*_NOWAIT` lines write immediately through the emergency path instead of being dropped).
3. **Managed thread & init:** Runs managed code on a 4 MiB pthread with `GC_stackbottom` at its top; opens `AssetDatabase`, initializes the managed runtime and icalls, configures device paths (`persistentDataPath` = `ux0:data/radical/<product>`, `dataPath`, `streamingAssetsPath`), loads `app0:cg/cg-programs.txt` if present, opens any configured texture pack, and runs the shared `player::engine_managed_init` + `player::run` loop.
4. **Clocks:** Applies maximum standard app clocks at startup (CPU 444 MHz, GPU 222 MHz, GPU crossbar 166 MHz, up from system default 333/111 MHz), logs read-back values, and re-applies on `ScePower` / `SceAppMgr` resume notifications. `RADICAL_VITA_CLOCKS=system` leaves default clocks for A/B comparison, and `RADICAL_VITA_GPU_MHZ=<41..222>` overrides the GPU clock while keeping the CPU clock; Vita3K ignores clock calls.
5. **Per-frame telemetry (`frames.tsv`):** Written in flushed 120-row chunks (`player/frame_record.h`, up to 1,000,000 rows) beside `icall-report.txt`. Columns cover:
   - Frame timing: `work_ms` (including `trim_ms`, excluding `RADICAL_RENDER_SHOT` read-back/PNG work wrapped in `profile::Excluded`), `frame_ms` (wall time from the previous frame's end: its pacing wait, then this frame's work), `host_ms`, `draw_mesh`, `device_draws`.
   - Burst work (`core/frame_counts.h`): `fixed_steps` (more than one: a FixedUpdate catch-up), `instantiated` (`Object.Instantiate` calls), `objects_loaded` (objects read from the data: first uses).
   - Display (what the player saw): `disp_flips`, `disp_vblanks`, `disp_missed`, `disp_max_ms`. The display queue's callback notes the vblank each buffer latched at (`sceDisplayGetVcount`), so a picture that stayed on screen past its present's vsync counts one dropped frame per extra vblank (`disp_missed`), and `disp_max_ms` is the longest a picture stayed. Flips trail the main thread by up to the queue's two frames. The run's end logs `display: ... dropped frames a minute`.
   - Memory & GXM: `c_heap_used_mib`, `c_heap_taken_mib`, `gc_heap_mib`, `cdram_used_mib`, `lpddr_used_mib`, `kernel_user_free_mib`, `kernel_cdram_free_mib`, `gpu_wait_ms`, `gxm_blocks_made`, `gxm_blocks_released`, `gxm_block_ms`, `gxm_clear_ms`.
   - GC: `gc_collections`, `gc_ms`, `gc_pause_ms`, `gc_stops`, `gc_stop_max_ms`, `gc_slice_ms`, `gc_alloc_kib` (sampled atomically under `GC_call_with_alloc_lock`).
   - Audio & texture pack: `au_*` columns (when tracing audio) and `tp_*` residency, load, eviction, and preload columns.
6. **Profiling (`RADICAL_PROFILE=1`, `RADICAL_GPU_PROFILE=1`):** `RADICAL_PROFILE=1` times named scopes (`core/profile.h`) and wraps every implemented icall via `icalls::Timed`, writing `profile.tsv` and logging breakdowns for frames slower than `RADICAL_PROFILE_SLOW_MS` (default 50 ms); per-icall timing adds ~3 µs per call on Vita hardware, so take baseline startup/frame-time measurements with profiling off. `RADICAL_PROFILE_WINDOW=<first>-<last>` also writes `profile-window.tsv` and logs its top 40 counters in ms per frame: every counter's calls and times over those frames alone, frames over `RADICAL_PROFILE_WINDOW_MAX_MS` (default 100) left out as load stalls, after a `#` line with the kept frame count and their summed work time, so a steady stretch (a fight past its loads) reads without start-up or the slow-frame breakdowns' bias toward slow frames. `RADICAL_PROFILE_ICALLS=0` binds icalls without the per-call timer (a few µs a call on the console, several ms a frame in a busy scene), so the scripts' self times include their icalls and the frame reads close to its unprofiled cost. `RADICAL_GPU_PROFILE=1` enables GXM CPU-submit stage timers and per-frame draw/state counters, writing `gpu-profile.tsv` beside `frames.tsv` (#277).
7. **The stall watchdog:** When no frame has begun for `RADICAL_STALL_SECONDS` (default 15; 0 turns it off), the resume-watch thread suspends the game thread as the GC does (`sceKernelSuspendThreadForVM`, then libkernel's context read into static buffers), copies the top of its stack, resumes it, and appends a line to `ux0:data/radical-game/<title>/stall.txt`: pc, lr, sp, r0-r12, and the stack words that point into the eboot's text, as offsets from it (radical.log's `eboot text segment` line; the build's `.map` names the functions). It repeats every 5 s, at most 8 times a stall, so the samples show where a loop goes round; `stall.txt` stops at 256 KiB. A console has no debugger; this is how a frame that never ends gets a place in the code.
   - **With the GC:** the snapshot is taken only while the watchdog holds the GC's allocation lock, taken only if free (`radical_gc_try_hold`, `runtime/dn2cpp/gc/vita_platform.inc`). A collection stops the world under that lock, so the watchdog never suspends or resumes a thread the collector stopped, and no collection starts meanwhile. If the lock stays held for 5 s (a collection or an allocation that doesn't end), the line says so instead. A failed resume is written to the line too.
   - **With a stuck thread holding locks:** nothing on the path allocates or waits on the log. The text is formatted into static buffers (integers only), `stall.txt` is written with `sceIo` calls, and the log gets a copy through `RLOG_NOWAIT`, which drops the line rather than wait.
8. **TEST-ONLY controls, in test builds only:** `run.txt`'s `RADICAL_TEST_CALLS` and `RADICAL_TEST_CALLS_ALLOW` (the call harness, `docs/run-harness.md`), `RADICAL_VITA_CDRAM_BALLAST_MIB` and `RADICAL_VITA_GXM_CDRAM_CAP_MIB` work only in a VPK built with `tools/recovered/build.py --vita-test-controls` (CMake `RADICAL_VITA_TEST_CONTROLS`, OFF by default and given explicitly on every build; the VPK record's `test_controls`). Any other VPK, every one a player gets, drops them and logs `env ... ignored`, so a `run.txt` a test left behind can't redirect saves or take GPU memory. In a test build, a run with `RADICAL_TEST_CALLS` saves into `<out>/sandbox/<product>`. **Console memory on Vita3K:** Vita3K gives an app 90 MiB of kernel CDRAM where a console gives 74, and hands out more than it reports free. `RADICAL_VITA_CDRAM_BALLAST_MIB=16` takes 16 MiB of kernel CDRAM before GXM starts, so the texture pack's auto budget is a console's (64 MiB for T2D, not 80). `RADICAL_VITA_GXM_CDRAM_CAP_MIB=<n>` lets the GXM heap's CDRAM blocks hold at most n MiB of kernel memory; a block past it fails as a refused `sceKernelAllocMemBlock` does (90 for a console's 16 + 74). With both, a run on Vita3K meets the console's limits: which pages need their own block, when an emptied shared block must go back first, and when none can.
9. **Out-of-memory diagnostics:** `std::terminate` names an uncaught C++ exception's (mangled) type. The first `operator new` that finds no memory logs a backtrace from the failing call and the C heap (newlib's lock-free `__malloc_current_mallinfo`/`__malloc_max_total_mem`, plus the last periodic `mallinfo()` sample; never `mallinfo()` itself, whose lock a GC-stopped thread may hold) before `std::bad_alloc` is thrown, through `RERROR_NOWAIT` with integer formatting only.

### Boot-time staged data check

At boot, `hosts/vita/game_main.cpp` verifies the staged data folder and texture packs (`runtime/core/data_pack_check.{h,cpp}`):
- Checks consistency between on-device staging markers (`.radical-stage`, `.radical-stager`, `.radical-stage.json`) when present.
- Checks optional 64-hex build pins in `app0:radical-game.txt` (from `game-pack.json` `vita.*` or `build.py --vita-*-sha256`, overridable by env): `data_stage_sha256` (`RADICAL_DATA_STAGE_SHA256`), `texture_subst_sha256` (`RADICAL_TEXTURE_SUBST_SHA256`), and `texture_pack_sha256` (`RADICAL_TEXTURE_PACK_SHA256`).
- On failure (unreadable data, pack open error, or digest mismatch), logs `staged data doesn't match this build, re-stage` with technical detail and exits 1; on interactive player launches from LiveArea (no `run.txt`, `frames == 0`, no input/call script), displays the message in a native `SceMsgDialog` first.
- Set `RADICAL_ALLOW_DATA_MISMATCH=1` to log a warning and bypass pin/metadata mismatches during development.

### The texture pack

*(Note: T2D's `LoadImage` texture-pack engine is frozen to bug fixes only; see `AGENTS.md` and [texture-pack.md](texture-pack.md).)*

When `radical-game.txt` (or `run.txt` / env) names a texture pack, the host opens it before the first scene loads:

| Key (`radical-game.txt` / `run.txt`) | Variable (wins over key) | Meaning |
|---|---|---|
| `texture_pack <file>` | `RADICAL_TEXTURE_PACK` | Manifest path inside `ux0:radical-data/` (empty or `none`: disabled) |
| `texture_pack_sha256 <hex>` | `RADICAL_TEXTURE_PACK_SHA256` | Required manifest SHA-256 |
| `texture_budget <MiB>` | `RADICAL_TEXTURE_BUDGET` | Device memory budget in MiB (`0..4095`), or `auto` (default); `0` evicts immediately after use |
| `texture_reserve <MiB>` | `RADICAL_TEXTURE_RESERVE` | CDRAM left for game render targets/textures under `auto` (`0..4095`, default 16) |
| `texture_preload <MiB>` | `RADICAL_TEXTURE_PRELOAD` | C-heap cap for background group preloading (`0..4095`, default 32; `0` disables) |
| `texture_slow <MiB>` | `RADICAL_TEXTURE_SLOW` | Under `auto`: LPDDR the pages that find no CDRAM may take, where they stay while drawn (`0..4095`, default 64; `0`: none) |

Key invariants:
- **Auto budget & CDRAM priority:** Queries `gfx::gxm::free_memory()` in whole 16 MiB CDRAM blocks minus the reserve (with a 4 MiB floor when using the default reserve), allocates pages `fast_memory_only`, so a page goes to LPDDR only when CDRAM has none for it, up to `texture_slow` and while 48 MiB of the kernel's user memory stays free for the C/GC heaps, and installs `gfx::set_reclaim_handler` so game render targets evict idle pages before spilling to LPDDR.
- **Fail-closed & versioned:** A named pack that is missing, corrupt, unsupported, or fails its SHA-256 check exits 1 rather than silently drawing untextured. Ports stage each manifest format in its own folder (`ux0:radical-data/<port>/texture-pack-f<N>/manifest.bin`). Format 7+ packs keep pages in a single container read via `sceIoPread`, and the loader thread yields while foreground reads are active (`core/foreground_io.h`).

### The GC

`dn2cpp`'s generated code and runtime call `dn2cpp_gc_write_barrier` (Boehm's `GC_end_stubborn_change`) before every reference store into the GC heap (before, not after: a stop between the two then finds the value still where it came from, or the page already dirty), so Boehm runs in its incremental mode with a manual VDB (`MANUAL_VDB` in `runtime/dn2cpp/dn2cpp_vita.cmake`) and a fast dirty-page bitmap scan (#286): the barriers are its dirty bits. A collection marks in steps, when threads allocate and between frames, and each stop of the world rescans the roots, the stacks and the marked objects on pages a barrier dirtied since the last stop, not the whole heap. The pack's `vita.gc_time_slice_ms` sets the frame slice time limit (`build.py --vita-gc-time-slice-ms` overrides it; 3 when neither says): `vita.py` passes `RADICAL_GC_INCREMENTAL` and `RADICAL_GC_TIME_SLICE_MS` to `hosts/vita/game.cmake`, and the bridge sets the runtime's default from them before its init (`dn2cpp_radical.cpp`, `configure_gc`). On PS Vita, incremental mode defaults to `max_prior_attempts=5`, `rate=4`, and a 2 ms world-stop cap (overridable via `RADICAL_GC_MAX_PRIOR_ATTEMPTS`, `RADICAL_GC_RATE`, and `RADICAL_GC_STOP_LIMIT_MS`; #286). 0 builds the GC that stops the world for each collection's whole mark. `RADICAL_GC_INCREMENTAL=0/1` in the run's settings overrides the build (`dn2cpp`'s `DN2CPP_GC_INCREMENTAL` does too), and `radical.log` names the mode (`dn2cpp: GC incremental ...`). On a console, in T2D's level 1 (6,000 frames, 2026-12-05, pre-#286), the longest stop was 3.7 ms (p50 2.5), against 24.6 ms for the same build stopping the world and 51.5 ms for the build before both changes. The stop itself, the heap and the cross-core fence are in [vita-gc.md](vita-gc.md).

- **Frame slice & transition sweeps:** `runtime/scripting/gc.{h,cpp}` calls `il2cpp_gc_collect_a_little` between frames, for up to the build's time slice (`RADICAL_GC_FRAME_SLICE` ms overrides it), when the runtime reports an incremental GC. The budget is checked between calls, so one call can overrun it: it may run a whole stop of the world. A call that finishes a collection hands what it found finalizable to the finalizer thread at once (`dn2cpp_gc_publish_pending_finalizers`), rather than at the next allocation. At scene transitions and `Resources.UnloadUnusedAssets`, `gc::collect_at_transition` proactively finishes an incremental sweep when heap growth crosses its threshold (`RADICAL_GC_TRANSITION=0` disables; #286).
- **Missed barriers (`RADICAL_GC_VERIFY_BARRIERS=1`, PC dn2cpp builds):** at every mark's start, with the world stopped, compares the pointer-holding heap with its copy from the last one and logs, as `gc verify:` lines, each reference to a collectable object stored into a marked object on a page no barrier dirtied (by type and offset, with an example; `runtime/dn2cpp/gc/barrier_verify.inc`). A self-test plants one such store, and the log says when the check found it.
- **Unscanned roots (`RADICAL_GC_VERIFY_ROOTS=1`, the Vita):** the static roots are the `dn2cpp_roots` section only; this logs any global outside it that holds a reference to an object a mark left unmarked ([vita-gc.md](vita-gc.md), "GC roots").
- **Barrier cost (`RADICAL_GC_BARRIER_BENCH=<stores>`):** at the first frame, times that many stores through `il2cpp_gc_wbarrier_set_field` and as many plain ones (`gc: barrier bench:`).
- **Wrapper keep-alive table (`runtime/scripting/managed.cpp`):** Native engine objects keep their managed wrappers alive in an uncollectable table (`il2cpp_gc_alloc_fixed` in 504-slot chunks, written through `managed::store_ref`) instead of allocating one strong GC handle per wrapper. Strong GC handles are created lazily only when an icall returns an object (`managed::return_object`), and freed along with the table slot on `~Object` (`managed::release_wrapper`). This avoids scanning hundreds of thousands of registered root handles during every incremental finishing stop. Verified on PC by `radical --probe wrappers`.
- **Stop profiling (`RADICAL_GC_PROFILE=1|2`):** Times each GC world stop by phase (suspend, core fence, dirty pages, registered roots, stacks, rest, resume) and logs per-stop summaries at shutdown. Mode 2 drains the mark stack at each phase edge to attribute mark cost per phase. On PC dn2cpp builds, `RADICAL_GC_PROFILE=1` logs one line a collection: its stops, the longest, and the static roots' size (there, every loaded image's writable sections, about 38 MiB, which bounds a PC stop at 20–40 ms either way).

### ARM icall thunks (`runtime/scripting/stubs_arm.*`)

Because Vita homebrew has no writable executable memory by default, `stubs_arm.S` provides two fixed tables of 16,384 ARMv7 thunks (`RADICAL_ARM_THUNKS`) (`movw r12, #i; b <entry>`):
- **Stub entry:** Counts calls atomically, logs the first call with a managed stack, and zeroes `r0`, `r1`, and `d0–d3`.
- **Counting entry:** Saves `r0–r3` and `d0–d7`, atomically increments the call count, records first-call order, restores registers, and tail-jumps to the implementation. On PS Vita, implemented icalls bypass this thunk and bind directly to their C++ implementations by default to avoid register-spill and atomic-increment overhead; set `RADICAL_ICALL_COUNT=1` (or `RADICAL_ICALL_TRACE`) to count implemented icalls in `icall-report.txt` (stubbed icalls always use the stub thunk and remain counted).
- **Struct returns (`abi.cpp`):** Classifies >4-byte non-HFA structs via AAPCS-VFP native field layout (`-mfloat-abi=hard` enforced at compile time; tested on PC by `tests/scripting/abi_test.cpp`). Both entries include EHABI unwind directives.

### Packed relocations (`tools/vita/relpack`)

`vita-elf-create` emits 12-byte format-0 relocations. Large `dn2cpp` binaries can emit millions of relocations (tens of MiB), causing real Vita hardware to refuse to launch the eboot even when Vita3K accepts it. `hosts/vita/relpack.cmake` runs `tools/vita/relpack/relpack.py` (linear time in Python 3) between `vita-elf-create` and `vita-make-fself -c -s` (disable with `RADICAL_VITA_PACK_RELOCS=OFF`). Packing stats are written to `radical_vita_game.relpack.json` in the build folder on the Vita host (the `vpk` stage doesn't download it).

- **What it packs:** Drops invariant same-segment PC-relative relocations (`THM_CALL`, `CALL`, `JUMP24`, `THM_JUMP24`, `PREL31`, `REL32`/`TARGET2`); encodes absolute pointers (`ABS32`, `TARGET1`) in formats 6–9 (reading addends from segment memory); pairs `MOVW`/`MOVT` within 1–31 bytes into format 3; and encodes the rest in formats 2/1/0.
- **Dual loader compatibility:** Only emits encodings interpreted identically by both real Vita hardware (psp2rela's model) and Vita3K (e.g., capping format-3 addends at 22 bits for Vita3K, never using format-0's second code, and only using formats 6–9 for words uniquely contained in one segment).
- **Verification oracle:** `tools/vita/relpack/verify.py <original.velf> <packed.velf>` verifies that applying both tables at link addresses and randomized 4 KiB-aligned bases produces byte-identical segments under both loader models (`python -I -m unittest discover -s tools/vita/relpack/tests`).

## Audio streaming, priming, and frame-hitch mitigation

Real PS Vita storage (`ux0:`) has multi-millisecond read latency, and `sceKernelAllocMemBlock` takes tens of milliseconds per block. Radical keeps steady-state gameplay off those hot paths:

- **Deferred audio loading & streaming (`runtime/audio/mixer.h`):**
  - Streaming `AudioClip`s do not read their FSB5 bank headers during scene load or `AudioSource.clip` assignment. `Play` / `PlayOneShot` / `PlayScheduled` performs zero file I/O or decoding on the main thread: the mixer's loader thread reads the bank's first 32 KiB in one shot (keeping up to 256 KiB of each played clip within a shared read-ahead budget of 40 MiB) and the streamer thread opens and tops up active voices (prioritizing running voices below half-ring, then new streams' first top-ups, then running voices above half-ring).
  - Vorbis setup headers are packed directly from encoder setup parameters (`runtime/audio/vorbis_setup.c`) rather than initializing full analysis state.
  - Streaming clips flagged `preloadAudioData` are primed in the background at low priority (shortest clips first, within 16 MiB of the read-ahead budget: a prime keeps a stream's first part, 16 KiB for 16-bit stereo PCM, so about 1,000 such clips; with 8 MiB, T2D's priming stopped at 513 of its 840 clips and the rest waited for the card at their first play, up to 235 ms on a console), yielding whenever a real play, low-water stream, or foreground texture read is active (`RADICAL_AUDIO_PRIME=0` disables; frame-driven WAV runs stay synchronous and deterministic).
  - Measure audio latency and main-thread cost with `RADICAL_AUDIO_TRACE=1`, `RADICAL_AUDIO_STARTS=1`, and the `au_*` columns in `frames.tsv`.
  - The streamer, the in-memory worker and the loader sleep between passes on `platform::WakeSignal` (`core/native_thread.h`), a kernel semaphore on the Vita, and not on a `std::condition_variable` with a timeout. On a console, the in-memory worker's 4 ms `wait_for` (libstdc++ over pthread-embedded) took its 4 ms each time but kept the thread running throughout. The worker runs 8 priority levels above the game thread, so from T2D's first `AudioSource.Stop` on (the first play that started that worker) the game ran at 0.2 to 6 s a frame. Vita3K's scheduler hides this.
  - **The device's feed (`runtime/audio/output_vita.cpp`).** `sceAudioOut`'s main port holds one grain besides the one playing, so the output thread's slack is one grain. The grain is the mixer's DSP block (AudioManager's, 1024 frames: 21.3 ms), so each grain is one `mix_block`. It was 256 frames (5.3 ms): in T2D's level 1 on a console, mixing a block took 1 to 4 ms, and from about 1.5 ms on nearly every frame had a gap, about 1.8 s of silence over 119 s (heard as stutter in busy scenes). With block-sized grains: 1.8 ms over the same route. The output thread runs at `NativeThread::Priority::Realtime`, above the streamer and the in-memory decoder (`High`), so a decode never holds it off its core.
  - **Gaps are counted** (`audio/output.h`, `OutputFigures`): a grain handed over after the queue, as `sceAudioOutGetRestSample` gave it when the last grain was taken, would have played out. `frames.tsv` has `au_out_gaps`, `au_out_gap_ms` (the silence) and `au_mix_max_ms` (the output thread's longest mixer call) and `au_mix_ms` (all its mixer calls in the frame; with the grains in the frame, the cost of a block); the shutdown logs `audio output: ...` with the run's totals, the mean mixer call included.
  - **Bus reverbs are off by default** (`RADICAL_AUDIO_REVERB=full|off`, `audio/reverb.h`): only their dry level applies, so the mix is as loud as with them, without their tails. Measured 2026-12-11 on a console in Rubinite's church (`RubFightBench` walking with a slash every 0.6 s, `RADICAL_FIXED_DT=50`, frames 300-1200, two runs each): the mixer took **4.7 ms** per 1024-frame block (21.3 ms) with them off and **7.6** with them on (the always-on `SFX_ExceptUI` reverb and the church's 4.3 s hall); a half-rate tank, tried and dropped, took 6.4. The longest call was 7.3 / 10.5 ms, the frames' p99 19.5 / 21.6 ms, with no gaps in any mode.
  - **GC stops don't stop the sound.** The audio threads are `NativeThread`s, never registered with the GC (above, "Thread wrapping"), so a collection's stop of the world (about 50 ms in T2D before the incremental mode, under 4 ms with it) leaves them running. On a console, the frames of T2D's collections in level 1 had no more silence than the frames around them, and none with block-sized grains (2026-12-04).
- **Where the CPU went on a slow frame:** a frame of 80 ms or more logs `slow frame N: CPU by thread ...` (at most 60 lines). It lists the threads that ran the most since the last such line: CPU time, priority, last core, affinity mask and wait state. Every thread is noted when it is made (NativeThread, the GC's `sceKernelCreateThread` wrap, and the host's main thread). The end of the run logs the same over the whole run (`run: CPU by thread ...`).
- **Async logging & static fenced batch rings:**
  - File log writes run on `core/log.h`'s background writer thread rather than blocking the game thread on flushed `ux0:` writes.
  - Renderer batch rings use static fenced ring buffers (`render/ring_space.h`) allocated on the first rendered frame rather than reallocating dynamic kernel memory blocks mid-gameplay.

## Trophies on a console

*(Frozen to bug fixes only; see `AGENTS.md`.)*

`runtime/core/trophy_vita.cpp` registers `sce_sys/trophy/<comm id>/TROPHY.TRP` (built by `tools/web-builder/trp.py`) via `SceNpTrophy`'s setup dialog. A real console requires the `NoTrpDrm` taiHEN plugin under `*main`; Vita3K needs nothing.
- `TROPCONF.SFM`, `TROP.SFM`, and `TROP_XX.SFM` must begin with `<!--Sce-Np-Trophy-Signature: ...-->` followed by `<trophyconf version="1.1" platform="psp2" ...>` (starting with `<?xml ...?>` triggers `NP-8435-0` on real hardware).
- Do not call `sceNpInit`: `SceNpTrophy` does not require it, and initializing the NP manager stalls a core on real hardware.
- `RADICAL_TROPHY_SETUP_TIMEOUT` (default 15 s; `0` waits indefinitely) aborts a stuck setup dialog and continues without trophies.

## Browser VPK builder base (`tools/web-builder`, API `web_builder: 6`)

*(Frozen to bug fixes only; see `AGENTS.md`.)*

Generic building blocks under `tools/web-builder/` let game ports package self-contained PS Vita VPKs locally in Chromium:
- `export_base.py`: verifies the `vpk` stage provenance chain, extracts `eboot.bin`, `param.sfo`, `cg/` and the pre-compiled GXP shader cache (`shader-cache.bin`, named in the base's `radical-game.txt`), copies requested type-tree schemas, generates a self-contained `app0:/` `radical-game.txt`, and writes `base-manifest.json`.
- `zip_stream.js` & `worker_helpers.js`: streaming 32-bit `ZIP_STORED` writer and Pyodide Web Worker helpers.
- `trp.py` & `livearea.py`: `TROPHY.TRP` v2 packager and `style="a1"` LiveArea XML/indexed-PNG helpers.
- `base_crypto.py` & `base_crypto.js`: an optional encrypted base. A port that serves files made from the game (the eboot, which has the game's code compiled in; lists of the game's assets) encrypts them at staging (`encrypt_base()`), and the page decrypts them with WebCrypto. The key comes from the player's own game files: an HMAC-SHA-256 of each file the manifest's `encryption.key_files` names (the whole file, so not the plain SHA-256 a game pack publishes as its pin), fed to HKDF-SHA-256 with a fixed salt and info string. Each file is AES-256-GCM in 1 MiB chunks under its own HKDF subkey (a random 16-byte salt per file), each chunk authenticated with the header, its index, a last-chunk flag and the file's path. A published 16-byte key check (HKDF with another info string) tells "wrong game files" (`BaseCryptoError` kind `wrong-key`) from a damaged or altered file (`damaged`). Such a `base-manifest.json` is format 2: encrypted entries keep the plaintext's `path`, `size` and `sha256` (what goes into the VPK) and gain `encrypted` (the served `<path>.enc`), so a page that can't decrypt refuses the base. It keeps the files from visitors without the game; it doesn't keep them from anyone who has that build, who can derive the key. The formats are in `base_crypto.py`'s docstring.

Self-contained `app0:/` data paths work through the same read-only `sceIoOpen` / `sceIoPread` / `sceIoDopen` paths as `ux0:radical-data/`, while saves and caches stay under writable `ux0:data/`.

## Platform notes and known limitations

- **Input scripts:** When `RADICAL_INPUT_SCRIPT` is active, physical `sceCtrl` and `sceTouch` polling is suppressed until a script ends with `frame N end`, keeping joystick 1 named `"PS Vita"` so controller profiles match.
- **Vita paths & saves:** `runtime/dn2cpp/dn2cpp_win32_vita_shim.cpp` bridges Windows CoreLib file/directory P/Invokes directly to `sceIo*`, preserves atomic replace semantics, and recovers any `.radical-replace*` leftovers in `persistentDataPath` at startup (#318).
- **Hardware testing discipline (`AGENTS.md`):** Run bulk shader compilation and functional sweeps on PC or Vita3K; reserve a real console for real game frame-time, memory, and audio checks.
- **Caller addresses:** In Vita icall reports, native caller addresses are printed as raw module addresses (`GameAssembly+`).
