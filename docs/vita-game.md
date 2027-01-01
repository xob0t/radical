# Running a game on the PS Vita

Builds, packages, runs, and profiles a game pack ([game-pack.md](game-pack.md)) for PS Vita (Vita3K and real consoles) using `dn2cpp` — Radical's only ARMv7 AOT backend (`build.py --arch armv7` refuses `--backend il2cpp`, `vita_target: 10`).

See the [Vita port guide](port-vita.md) for template setup, shared data staging and device testing.

## Before building

For a command-line VPK build, configure [your Linux Docker host](local-config.md#set-up-a-vita-build-host). The default `--arch armv7` pipeline runs the remote `vpk` stage after generating the local package. To stop at the package without a build host, request the local stages explicitly. Use the same port options when continuing the build.

```sh
python -I tools/recovered/build.py --pack <pack> --work <dir> --arch armv7 recover repair link il2cpp package
python -I tools/recovered/build.py --pack <pack> --work <dir> --arch armv7 vpk
```

Use the install configured by the pack or supply `--game` with both commands. Optional Vita3K shader precompilation also needs the [emulator settings](local-config.md). The second command holds a build lock on the Linux host. Leave the engine sources unchanged until it finishes. To deploy an existing VPK, follow the [console instructions](vita-console.md).

## Key files

| Path | Role |
|---|---|
| `tools/recovered/build.py --arch armv7`, `vita.py`, `retime.py` | ARMv7 pipeline (`link` -> `il2cpp` transpile -> `package` -> remote `vpk` build in `vitasdk/vitasdk` under `game-<title>.lock`) |
| `tools/recovered/vita_emu.sh`, `vita_result.py` | Single Vita3K runner (instance + title flocks) and run verdict checker (`RADICAL_RUN_ID`, `RESULT exit 0`, frame count) |
| `tools/vita/relpack/{relpack,verify}.py` | Linear-time ARMv7 relocation packer (`RADICAL_VITA_PACK_RELOCS=ON`) + dual-loader verifier |
| `hosts/vita/{game.cmake,relpack.cmake,game_main.cpp,il2cpp_static.cpp,heap.cpp}` | Safe extended-memory VPK build, host config/clocks/telemetry/watchdog, static `dn2cpp` bridge, TLSF+dedicated C heap |
| `runtime/dn2cpp/`, `runtime/dn2cpp/gc/`, `runtime/scripting/stubs_arm.{S,cpp}` | `dn2cpp` bridge/PAL/Win32-to-`sceIo` shim, Vita GC layer ([vita-gc.md](vita-gc.md)), ARMv7 icall thunks |

## Build, run, and telemetry commands

```sh
python -I tools/recovered/build.py --pack <pack> --work <dir> --arch armv7 [--dn2cpp-trim-reflection]
bash tools/recovered/vita_emu.sh --vpk <dir>/recovered-build/armv7-dn2cpp/vpk/radical_vita_game.vpk \
    --out <dir>/vita/emu --frames 600 --seconds 150 --env RADICAL_RENDER_SHOT=60,300,599 \
    [--input <script>] [--clear-saves] [--system-language English|--no-system-language]
python -I -B tools/frames.py <run>/frames.tsv [first-last ...]
python -I -B tools/spikes.py <run folder> [--window FIRST-LAST] [--ms 33] [--frames]
```

Staged game data must exist at `vita.data` (`ux0:radical-data/<game>/Data`; schemas in `<game>/typetrees` or `ux0:radical-data/typetrees`, or `;`-separated `schemas`). `RADICAL_DATA`/`RADICAL_SCHEMAS` and `vita_emu.sh --stage-request <file> --stage-lock <name>` support atomic immutable versioned staging via `.hold` flocks.

## App version

Native `vpk` builds and browser builders use the **port's release tag** for `sce_sys/param.sfo` field `APP_VER`. The PC game's build ID stays separate. The [Katana ZERO convention](https://github.com/xob0t/katana-zero-vita/blob/main/loader/CMakeLists.txt) maps `v1.7.2` to `01.72` and `v1.7` to `01.70`. Each component must be a single digit. A checkout without a usable tag defaults to `01.00`.

The native build reads Git history from the pack directory and records `vita_build.app_ver` in the VPK provenance. Commits since a tag and local changes retain that tag's app version. Fetch port history and tags before building a release. When invoking CMake directly, pass `-DRADICAL_VITA_APP_VER=01.72` with the appropriate value.

## Safe VPK, heap, and host (`hosts/vita/game_main.cpp`)

- **Safe extended-memory eboot:** Built without `UNSAFE` so the kernel grants `SCE_KERNEL_THREAD_ATTR_VM`; `ATTRIBUTE2=12` (+109 MiB user RAM). `--wrap=sceKernelCreateThread` adds `ATTR_VM` + 256 KiB min stack; engine workers use `platform::NativeThread` (`__real_sceKernelCreateThread`).
- **Dynamic heap (`hosts/vita/heap.cpp`):** Shared TLSF pools (4 MiB kernel blocks, separate <16 KiB pools) + dedicated page-rounded blocks for >=2 MiB allocs; empty blocks return immediately. Keeps 48 MiB kernel user RAM free (`soft_reserve`, override `RADICAL_VITA_USER_RESERVE_MIB`) for GC/GXM/stacks, with a 12 MiB `hard_reserve` emergency floor (override `RADICAL_VITA_EMERGENCY_RESERVE_MIB`) for mandatory allocations. `--vita-heap-mb` (CMake cache/compile definition `RADICAL_VITA_HEAP_MB`) defaults to `0` (automatic, reserve-driven speculative headroom using free kernel RAM above `soft_reserve` plus reusable TLSF pool space); a positive value (`16..400` MiB) sets an optional explicit soft C-heap ceiling for testing/overrides.
- **Config precedence:** Reads `app0:radical-game.txt` (pack `vita.env` lines) then optional `ux0:data/radical-game/<title>/run.txt` (`setenv(..., 1)`, so `run.txt` wins). `save_root` and `clear_saves` are honored only from `run.txt` (interactive LiveArea launches always save to `ux0:data/radical/<product>`).
- **Clocks:** Sets max standard clocks (CPU 444 / GPU 222 / bus 166 MHz) at boot and resume (`RADICAL_VITA_CLOCKS=system` restores 333/111; `RADICAL_VITA_GPU_MHZ=<41..222>` overrides GPU).
- **Logging & crash/OOM diagnostics:** Async `core/log.cpp` writer thread (64 KiB batches, kernel-sema `CondVar`; `RADICAL_LOG_SYNC=1` only for crash debugging). `std::__throw_system_error` wrap, `std::terminate`, and first `operator new` OOM log lock-free EHABI backtraces.
- **Sync primitives:** Engine code uses `platform::Mutex` / `RecursiveMutex` (zero kernel objects; enforced by ctest `vita_sync_primitives`) because vitasdk `std::mutex` leaks a kernel semaphore per destroyed mutex. `kernel_objects_vita.cpp` tracks live kernel objects (`RADICAL_VITA_SEMA_LIMIT`, `RADICAL_VITA_MUTEX_BENCH=1`).
- **Stall watchdog:** If no frame starts for `RADICAL_STALL_SECONDS` (default 15, `0` off), acquires GC alloc lock non-blockingly (`radical_gc_try_hold`), suspends the game thread via VM APIs, and writes register/stack offsets to `stall.txt` (every 5 s, up to 8 samples).
- **Telemetry & profiling:** `frames.tsv` logs frame/display/memory/GC/audio/texture-pack columns; frames >= 80 ms (excluding frame 0, up to 60 reports) log per-thread CPU (`slow frame N: CPU by thread`). `RADICAL_PROFILE=1` writes `profile.tsv` (`RADICAL_PROFILE_SLOW_MS`, `RADICAL_PROFILE_WINDOW`, `RADICAL_PROFILE_WINDOW_MAX_MS`, `RADICAL_PROFILE_SCRIPTS`, `RADICAL_PROFILE_TOP`, `RADICAL_PROFILE_ICALLS=0` avoids ~3 µs/icall overhead).
- **TEST-ONLY controls:** `RADICAL_TEST_CALLS`, `RADICAL_TEST_CALLS_ALLOW`, `RADICAL_VITA_CDRAM_BALLAST_MIB` (16 simulates console 74 MiB CDRAM on Vita3K's 90 MiB), and `RADICAL_VITA_GXM_CDRAM_CAP_MIB` (90) work **only** in VPKs built with `--vita-test-controls` (`RADICAL_VITA_TEST_CONTROLS=ON`).
- **Boot data check (`data_pack_check.{h,cpp}`):** Validates `.radical-stage*` markers and optional `data_stage_sha256` / `texture_subst_sha256` / `texture_pack_sha256` pins (showing `SceMsgDialog` on LiveArea mismatch; `RADICAL_ALLOW_DATA_MISMATCH=1` warns instead).

### Vita tuning overrides (`vita.env` or `run.txt`)

| Variable | Default / Range | Meaning |
|---|---|---|
| `RADICAL_VITA_SHADOW_MAX_SIZE` | `1024` (`128..4096`) | Default Vita shadow atlas side cap (`shadowCustomResolution` overrides) |
| `RADICAL_VITA_CUBEMAP_MAX_SIZE` | `256` uncomp / `512` BC (`32..4096`) | Preferred max cubemap face side from supplied mips |
| `RADICAL_VITA_GXM_PREWARM_CDRAM_MIB` | `48` (`0..96`, `0` off) | Prewarmed 16 MiB GXM CDRAM blocks at boot (keeps >= 32 MiB kernel CDRAM free) |
| `RADICAL_VITA_GXM_PREWARM_LPDDR_MIB` | `0` (`0..64`, opt-in) | Prewarmed 4 MiB GXM LPDDR blocks at boot (keeps >= 64 MiB user RAM free) |
| `RADICAL_VITA_PREVENT_AUTO_SUSPEND` | `1` (`0`/`false`/`off` disables) | Periodically calls `sceKernelPowerTick(DISABLE_AUTO_SUSPEND)` every 10 s while active so long loads, cutscenes, and unattended runs do not trigger OS auto-suspend (preserves OLED dimming and `--screen off`) |

Cross-platform overrides (`RADICAL_VSYNC`, `RADICAL_RENDER_SCALE`, `RADICAL_SKIN_POSE_EPS`, `RADICAL_AUDIO_RATE`, `RADICAL_AUDIO_REAL_VOICES`) are in [run-harness.md](run-harness.md).

## GC, relocations, audio, and frozen subsystems

- **Incremental GC (`runtime/scripting/gc.{h,cpp}`, [vita-gc.md](vita-gc.md)):** `dn2cpp` pre-write barriers drive Boehm `MANUAL_VDB` incremental marking (`vita.gc_time_slice_ms`, default 3 ms; `0` = stop-the-world; `RADICAL_GC_INCREMENTAL`, `RADICAL_GC_FRAME_SLICE`/`RADICAL_GC_SLICE_MS`, `RADICAL_GC_ADAPTIVE`, `RADICAL_GC_PAUSE_SCENE_LOAD`, `RADICAL_GC_MAX_PRIOR_ATTEMPTS=5`, `RADICAL_GC_RATE=4`, `RADICAL_GC_STOP_LIMIT_MS=2`, `RADICAL_GC_TRANSITION=0` disables default-on transition GC). Native wrappers live in 256-slot uncollectable chunks (up to 32,768 chunks via `il2cpp_gc_alloc_fixed`). Diagnostics: `RADICAL_GC_PROFILE=1|2`, `RADICAL_GC_VERIFY_BARRIERS=1` (PC), `RADICAL_GC_VERIFY_ROOTS=1` (Vita), `RADICAL_GC_BARRIER_BENCH=<n>`.
- **ARM thunks (`stubs_arm.S`):** 16,384 stub + counting thunks. Implemented icalls bind directly on Vita by default (`RADICAL_ICALL_COUNT=1` enables counting).
- **Packed relocations (`tools/vita/relpack/`):** Drops invariant same-segment PC-relative relocs, encodes ABS32 in formats 6–9, pairs MOVW/MOVT in format 3, verified under both real hardware and Vita3K loader models (`verify.py`).
- **Audio on Vita (`runtime/audio/`):** Zero main-thread I/O on `Play*`; background streamer/loader/priming (`RADICAL_AUDIO_PRIME=0`, `RADICAL_AUDIO_TRACE=1`, `RADICAL_AUDIO_STARTS=1`) sleep on `WakeSignal` (kernel sema, never `condition_variable::wait_for`); 1024-frame `sceAudioOut` grains match the mixer DSP block; bus reverbs default off on Vita (`RADICAL_AUDIO_REVERB=full|off`).
- **[Web VPK builder](web-builder.md) (`tools/web-builder/`, APIs `web_site: 1` and `web_builder: 6`):** `export_base.py`, `zip_stream.js`, `worker_helpers.js`, `trp.py`, `livearea.py`, and optional AES-256-GCM `base_crypto.{py,js}` (key derived from user game files via HMAC+HKDF).
- **Frozen subsystems (`AGENTS.md`, bug-fix only):**
  - **The texture pack (`LoadImage`):** `texture_pack`, `texture_pack_sha256`, `texture_budget` (`auto` default), `texture_reserve` (`16`), `texture_preload` (`32`), `texture_slow` (`64`) ([texture-pack.md](texture-pack.md)).
  - **Trophies (`runtime/core/trophy_vita.cpp`):** `SceNpTrophy` via `TROPHY.TRP` (needs `NoTrpDrm` on hardware; never call `sceNpInit`; `RADICAL_TROPHIES=0`, `RADICAL_TROPHY_SETUP_TIMEOUT` default 15 s).
