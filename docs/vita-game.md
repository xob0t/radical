# A game's code on the PS Vita

Milestone 4 is T2D on the Vita. [vita-il2cpp.md](vita-il2cpp.md) showed that Unity 6's libil2cpp and Boehm run under vitasdk (gate 1), and [vita-engine.md](vita-engine.md) that Radical's engine draws through sceGxm. This page covers the step that joins them. A game's IL from its game pack ([game-pack.md](game-pack.md)), recovered as on PC ([recovered.md](recovered.md)), is converted to C++ for 32-bit ARM and compiled with vitasdk against our libil2cpp port. It is then linked with Radical's engine and a Vita host into one VPK. Everything here is generic: the pack supplies the game's inputs. T2D's side, its wrapper and its results are in its port (xob0t/t2d-radical, `docs/vita.md`).

## What is where

| Path | What |
|---|---|
| `tools/recovered/build.py --arch armv7` | The pipeline's Vita target: link, il2cpp (convert only), package, vpk |
| `tools/recovered/vita.py` | The vpk stage: copies the sources, Unity's libil2cpp and the package's recorded files to the build host (green) and builds there in `vitasdk/vitasdk`, under the title's lock |
| `tools/recovered/retime.py` | Gives each changed file of a tree sent to green the time of the sync, so Ninja rebuilds it |
| `tools/recovered/vita_emu.sh` | Runs a game VPK on Vita3K on green under the shared instance lock and the title's lock, and fetches the results and the saves |
| `tools/recovered/vita_result.py` | Whether a run passed: this run's log, `RESULT exit 0`, every frame |
| `hosts/vita/game.cmake` | The VPK: the IL2CPP output, libil2cpp, Boehm, the platform layer and the engine |
| `hosts/vita/game_main.cpp` | The game host: config, `il2cpp_init`, icall binding, the PC player loop |
| `hosts/vita/il2cpp_static.cpp` | The IL2CPP API bound at link time, not looked up by name |
| `runtime/scripting/stubs_arm.{S,cpp}` | ARM icall thunks that carry the icall's index |
| `runtime/scripting/abi.{h,cpp}` | Where a stub's struct result goes (AAPCS-VFP, Win64), from the struct's native layout |
| `il2cpp-vita/il2cpp.cmake` | libil2cpp, Boehm and our OS layer as libraries, shared by gate 1's test and the game build |
| `il2cpp-vita/os/Vita/FilePaths.cpp`, `DevicePath.h` | The class libraries' file calls: device paths, and a rename that keeps the old file |

## Repeat it

The port's wrapper sets the pack and the work folder. With Radical's tool directly:

```
python -I tools/recovered/build.py --pack <pack> --work <dir> --arch armv7        # recover .. vpk
bash tools/recovered/vita_emu.sh --vpk <dir>/recovered-build/armv7/vpk/radical_vita_game.vpk --out <dir>/vita/emu \
    --frames 600 --seconds 150 --env RADICAL_RENDER_SHOT=60,300,599 [--input <script>] [--clear-saves]
```

`python -I -B tools/frames.py <run>/frames.tsv [first-last ...]` summarizes a run's per-frame record by frame range: work time p50, p99 and max, the texture pack's residency, page loads and evictions, and the peak of each heap the host records.

The game's data folder must be on green where the pack's `vita.data` says before a run (`ux0:radical-data/<game>/Data`, with the schemas in `ux0:radical-data/typetrees`). The port stages it from the user's own install after its ownership check, and Radical has no staging tool of its own. `vita_emu.sh` refuses a run when the data isn't there.

`vita_emu.sh` exits 0 only for a run that passed (`vita_result.py`): `vita3k shot` exited 0 and named this run's results folder (there is no fallback to the newest folder), the guest's `radical.log` names the run ID the script put in `run.txt`, its last line of the kind is `RESULT exit 0`, and with `--frames` the icall report says that many frames completed. `--input` copies an input script next to `run.txt` and sets `RADICAL_INPUT_SCRIPT`. The saves (`ux0:data/radical`) stay on the instance between runs and come back in `<run>/saves/`; `--clear-saves` starts with none.

Two runs of one title on two instances would share its installed app folder, so the title is locked on green (flock on `/opt/vita3k/radical/locks/app-<title>.lock`) from the install to the end of the run, inside the instance's lock. The lock is held by an ssh session that lives as long as the script, so it goes however the script ends.

## The pipeline's armv7 target

Stages and provenance are the PC pipeline's (recovered.md, "Pipeline"). The repair stage's output is shared, so a PC build's repaired IL serves the Vita target too. The stages that differ:

| Stage | armv7 |
|---|---|
| `link` | UnityLinker with `--platform=Android --architecture=ARMv7 --dotnetprofile=unityaot-linux`, against the `unityaot-linux` class libraries and the IL2CPP Windows player's engine modules (`Variations/il2cpp/Managed`) |
| `il2cpp` | `il2cpp.exe --convert-to-cpp` only, with gate 1's settings: Android ARMv7, `unityaot-linux`, Release, null checks and array bounds checks on. Every C++ file and the metadata are recorded outputs. |
| `package` | `recovered-build/armv7/`: exactly the files the il2cpp record lists, each checked after the copy (a file planted in il2cpp's output isn't packaged): `cpp/`, `il2cpp_data/{Metadata,Resources}`; then `radical-game.txt` (from the pack's `vita` section: `title_id`, `title`, `data`, `platform`, and `texture_pack` if the pack names one), `build-info.json`, `radical-manifest.txt` (a digest of the C++ and the metadata's SHA-256) |
| `vpk` | `tools/recovered/vita.py` on green: CMake with `RADICAL_VITA_GAME=<package>`, Ninja, in `vitasdk/vitasdk`. Output `recovered-build/armv7/vpk/`: the VPK, the link map, `size.txt`, the build log. The ELF stays on green (`/opt/vita3k/radical/game/<title>/build/radical_vita_game`) for gdb. The record names the build's heap and optimization flags and, by the digests that keyed their copies on green, Radical's sources and Unity's libil2cpp. |

How the vpk stage keeps builds apart and their inputs exact:
- **Exactly the recorded files.** It sends the package files its provenance record lists, each checked by SHA-256, and refuses a package that holds any other file (but the record and `vpk/`). On green each tree replaces the last one whole, so the CMake glob over `cpp/` sees only those.
- **One build of a title at a time.** Two builds of a title share its source, package and build folders on green. A build holds the title's lock there (flock on `/opt/vita3k/radical/locks/game-<title>.lock`, by an ssh session that lives as long as the build) from the first copy to the last download. Each build's container has a name of its own and a label with the title; a container left running by an earlier holder (its ssh cut) is removed under the lock.
- **Unity's files by content.** The shared copy of libil2cpp on green is named by the SHA-256 of the files' names and contents, the value the record holds (a listing of names and sizes missed a same-size edit). A copy is unpacked into a folder of its own and renamed into place in one step, so a build never sees half of one, and two builds that publish at once both end with a whole copy.
- **No stale settings or objects.** Every build starts from a fresh CMake cache and passes every setting, defaults included (`RADICAL_VITA_HEAP_MB=192`, `RADICAL_OPT=-O2`, `RADICAL_GC_INCREMENTAL` and `RADICAL_GC_TIME_SLICE_MS`), so a heap, `-Os` or GC mode from the last build doesn't stay. The GC mode is the pack's `vita.gc_time_slice_ms` (default 3: incremental), or `build.py --vita-gc-time-slice-ms` for one build; a `-D` of either GC setting is refused, so the record always says which GC was built ("The GC", below). Ninja still rebuilds only what changed: a changed command line counts. tar restores file times, so a changed file older than its object wouldn't be rebuilt; `retime.py` gives each changed file the time of the sync. `tools/vita-engine/build.sh` does the same for its shared `build-<type>` folders now.

Choices:
- **Class libraries: `unityaot-linux`, as gate 1 used.** libil2cpp's Vita layer implements the class libraries' POSIX PAL (`System.Native` over newlib); the `unityaot-win32` profile would call Win32 instead. Replacement assemblies are still compiled against `unityaot-win32` in the repair stage, which every arch shares. They bind by assembly name, and UnityLinker resolves them against `unityaot-linux` at link time.
- **Engine modules: the Windows IL2CPP player's.** The extraction the packs name has no Android player, so no Android engine modules. The engine modules are IL, and the icalls Radical implements and checks against metadata are theirs. They are platform-neutral except where they ask `Application.platform`, which Radical answers. UnityLinker and il2cpp.exe accepted them for Android ARMv7. No Unity Android/ARM class libraries were needed.
- **No compile gate on GCC.** The compile gate maps MSVC's errors to methods (`cpp_errors.py`). An error in vitasdk GCC stops the vpk stage and is shown with the build log. The PC build's gate list still applies, because the repaired IL is shared.
- **The pack's `vita` section** (game-pack.md): `title_id`, `title`, `data`, the folder on the Vita where the port stages the game's `_Data`, and `platform`, what `Application.platform` answers there. An armv7 package needs it.
- **`Application.platform` is the pack's choice.** The game's code was written for the players it shipped on and branches on this (T2D's menus and input on PC are `WindowsPlayer`'s). Unity 6 has no Vita player, so there is no right answer for Radical to give; the pack names one, and the host logs it.
- `tools/api.json`'s `vita_target` (5) versions all of this for ports. 2: the `vita` section needs `platform`, and `vita_emu.sh` fails a run that didn't pass. 3: the `vita` section may name a `texture_pack`, which goes into `radical-game.txt` and the host opens. 4: `data` and `texture_pack` must be inside `ux0:radical-data/`, the folder a safe eboot can open for them ([vita-il2cpp.md](vita-il2cpp.md), "What a safe eboot can open"); `pack.py` and `vita_emu.sh` refuse anything else. 5: the `vita` section may name `gc_time_slice_ms`, the GC the vpk stage builds ("The GC", below). `pack.py` reads that section on every arch, so the key also needs `pipeline` 3.

## The game VPK

`hosts/vita/game.cmake` builds `radical_vita_game`:
- `radical_runtime` (the engine), with the ARM icall thunks;
- the generated C++ (`radical_il2cpp_generated`), libil2cpp, our OS layer and Boehm from `il2cpp-vita/il2cpp.cmake`, built exactly as for gate 1 (the same defines and flags). Radical's `_GNU_SOURCE` is undefined for Unity's code (`-U_GNU_SOURCE`), because it makes newlib declare the GNU `strerror_r`, which the class libraries' PAL doesn't expect;
- the game host and the static IL2CPP API.

Other choices:
- **One thread-creation wrap.** The GC's `__wrap_sceKernelCreateThread` (gc/vita_platform.inc) sets `SCE_KERNEL_THREAD_ATTR_VM` on every thread made through it, so the collector can stop it. A console gives that attribute only to a safe eboot, so the game's eboot is safe (`vita_create_self` without `UNSAFE`). A safe eboot still loads `ur0:data/libshacccg.suprx` and reads `ux0:radical-data` and `ux0:data` ([vita-il2cpp.md](vita-il2cpp.md), "On a console"). In the game build it also raises every stack to 256 KiB (`RADICAL_MIN_THREAD_STACK_KB`). The game build has no other wrap.
- **The engine's own threads aren't VM threads.** The audio output, the mixer's streamer and the texture pack's loader never run managed code, and the collector never stops them. They are `platform::NativeThread`s (`runtime/core/native_thread.h`): made with `__real_sceKernelCreateThread`, past the wrap, with ordinary attributes, 256 KiB of stack and their creator's priority, and with pthread cancellation off so pthread-embedded's mutexes and condition variables work on them. The collector's stop (suspend, context read, the per-core fence) only covers the threads registered with it, and these never are. Managed threads, and libil2cpp's and Boehm's, still go through the wrap.
- **The newlib heap** is 192 MiB by default (`--vita-heap-mb`). It holds libil2cpp's allocations and the engine's (decoded images, meshes, audio clips). The GC heap and GXM's heaps are kernel memory blocks of their own.
- **Extended memory.** The SFO asks for the extended user memory mode (`ATTRIBUTE2=12`, the 109 MiB expansion; `RADICAL_VITA_EXTENDED_MEMORY`).
- **Files in the VPK:** `eboot.bin`, `radical-game.txt`, and `il2cpp_data/` (`il2cpp_set_data_dir("app0:/il2cpp_data")`). The game's own data is not in the VPK. It is read from `ux0:` where the port staged it.

### The host (`hosts/vita/game_main.cpp`)

The counterpart of `hosts/pc/main.cpp`:
1. It reads `app0:radical-game.txt` and then `ux0:data/radical-game/<title>/run.txt`. The second is for test runs: `frames N`, `clear_saves 1` (empty this game's own save folder, `ux0:data/radical/<product>` as step 5 resolves it, before the game starts, and log `saves cleared: <folder>`; no other game's saves are touched), the texture pack's keys (below), and `env NAME=VALUE` lines set before the engine starts (`RADICAL_RENDER_SHOT`, `RADICAL_FIXED_DT` and the other engine variables), since there is no shell.
2. It logs to `ux0:data/radical-game/<title>/radical.log` and writes `icall-report.txt`, `frames.tsv` (below) and the screenshots there.
3. Managed code runs on a 4 MiB pthread, as in gate 1, with `GC_stackbottom` at its top.
4. It opens the asset database on the staged data, binds the IL2CPP API, runs `il2cpp_init` on `app0:/il2cpp_data`, then `managed::init` and `icalls::bind_all`.
5. It sets `Application.platform` from `radical-game.txt`'s `platform` (the pack's choice) and the paths, as device paths: `persistentDataPath` is `ux0:data/radical/<product>` (plan.md), with PlayerPrefs and `temporaryCachePath` (`temp`) under it; `dataPath` is the staged data folder and `streamingAssetsPath` its `StreamingAssets`. It logs each and whether it is there.
   - Then it opens the game port's texture pack, if one is named, before the first scene loads ("The texture pack", below).
6. It runs `player::engine_managed_init` (moved from the PC host, so both hosts share it) and `player::run`, the PC player loop: the first scene from the data, Awake, Start, FixedUpdate and Update, rendering, audio.
7. It logs memory (the C heap, the GC heap, GXM's CDRAM and LPDDR, kernel free memory) at each step and at the end, next to the engine's own per-frame stats. Every frame's heaps also go into `frames.tsv`: `c_heap_used_mib`, `c_heap_taken_mib`, `gc_heap_mib`, `cdram_used_mib`, `lpddr_used_mib`, `kernel_user_free_mib`, `kernel_cdram_free_mib`, and the GC since the row before ("The GC", below, says what each mode's events show):
   - `gc_collections`: marks finished (`GC_EVENT_MARK_END`), one a collection in either mode;
   - `gc_ms`: the collector's own time, while any of these is open: a collection run whole (`GC_EVENT_START` to `GC_EVENT_END`), a stop of the world, a reclaim (`GC_EVENT_RECLAIM_START` to `_END`). For a GC that stops the world this is the collections' time; for the incremental GC it is the stops and reclaims, without the marking steps between them, which send no event;
   - `gc_pause_ms`, `gc_stops` and `gc_stop_max_ms`: the world stopped (`GC_EVENT_PRE_STOP_WORLD` to `GC_EVENT_POST_START_WORLD`), in all, how many times, and the longest stop. A stop whose thread-context read failed resumes every thread, waits 1 ms and tries again ([vita-il2cpp.md](vita-il2cpp.md)); the failed attempts and the waits, the world running, are left out here and counted apart in the end's `gc` line (`radical_gc_retry_stats`);
   - `gc_slice_ms`: the player's frame slice for the incremental GC (`runtime/scripting/gc.h`);
   - `gc_alloc_kib`: what was allocated in the GC heap (`GC_get_total_bytes`, read with the other totals under the collector's lock: it sums two counters a collection moves bytes between). A sample below the last one counts nothing (`gc::counter_advance`, `runtime/scripting/gc_rules.h`).

   They come from Boehm's collection events, through a callback chained to libil2cpp's own. The callback runs under the collector's lock, and the host reads its totals under that lock too (`GC_call_with_alloc_lock`), so a row is one moment's and the end-of-run copy can't race a collection. The first row counts from frame 0's start (`player::stats::set_host_frame_begin`), not from `il2cpp_init`. The log says which GC the eboot has at the start, and its end has a `gc` line: the collections and the collector's time, the collections run whole (each one's p50, p90 and max), the stops (the same), the stop attempts retried and their time, the frame slices (with a collection in progress, and with the GC disabled) and the MiB allocated. `tools/frames.py` sums the columns and gives the worst frame and the longest stop.
8. **Clocks.** An app starts at the system's defaults, CPU 333 MHz and GPU 111 MHz on a console (vitacompanion's `perf` showed them during a T2D run). Before anything else the host sets CPU 444, GPU 222 and GPU crossbar 166 MHz, the most an app may set and what the Vita's ports use. It logs each setter's result and what each clock reads back, and warns when one isn't as asked. The bus clock is only read: it reads 222 MHz with or without a setter, so no test shows that setting it does anything. A suspend and resume can put the system's clocks back. After `il2cpp_init` a resume watch thread holds a ScePower callback (`SCE_POWER_CB_SYSTEM_RESUME`, or the notification after it) and polls AppMgr's system events (`SCE_APPMGR_SYSTEMEVENT_ON_RESUME`, a resume from the LiveArea). Either applies the clocks again, logged as `clocks (resumed: ...)`, and every notification is logged. On .139 the callback got 0x00001080 as soon as it was registered: power online and the 0x80 bit vitasdk calls `SCE_POWER_CB_AFTER_SYSTEM_RESUME` (unconfirmed there). So the clocks are applied a second time at start, which changes nothing, and that bit alone isn't a resume. A real suspend and resume hasn't been tested: none of the tools can cause one. `RADICAL_VITA_CLOCKS=system` leaves the system's clocks at the start and on resume, and only logs what they read (t2d-radical `docs/vita.md` has the runs both ways). Vita3K ignores clocks.
9. **Profile** (`RADICAL_PROFILE=1`, an `env` line in `run.txt`; every host). `core/profile.h` times named counters on the game thread: each one's calls, total time and self time (less the counters inside it). The host times its steps (asset database, `il2cpp_init`, managed init and icall binding, texture pack, engine init), the player its scene load, Awake and OnEnable, Start, FixedUpdate, Update and LateUpdate, rendering and audio, and the asset loader each load by class (`load Mesh`, ...). The icall binder binds every implemented icall through `icalls::Timed<&fn>::call`, a function of the same signature that times it under the icall's name. A message counter's self time is then the game's own code and the collector, less every icall it made. The log has the counters by self time at frames 0 and 100 and at the end, with the wall time no counter covered, and the run's folder gets `profile.tsv`. Off (the default), icalls are bound to their implementations and nothing is timed. Each timed call reads the clock twice (`sceKernelGetProcessTimeWide` on the Vita), so a profiled run is slower where icalls are many.
   On .139 a timed call costs about 2.9 µs more, so the profiled frame 0 of a game that makes 1.7 million icalls in it (T2D) is about 5 s longer: compare counters of frequent icalls with that in mind, and take start-up times from an unprofiled run.
10. `abort()` and `std::terminate` log a backtrace (libgcc's EHABI unwinder) and write the icall report before the process ends.

### The texture pack

A game whose atlases don't fit decodes nothing for them when its port gives a texture pack ([texture-pack.md](texture-pack.md)). The host opens it in `run_game`, after the paths and before `engine_managed_init` and the first scene, so the game's first `LoadImage` of a source already makes a stand-in.

| Key (`radical-game.txt`, then `run.txt`) | Variable (wins over the key) | |
|---|---|---|
| `texture_pack <file>` | `RADICAL_TEXTURE_PACK` | the manifest, with its pages beside it; from the pack's `vita.texture_pack`. Empty or `none`: no pack |
| `texture_pack_sha256 <hex>` | `RADICAL_TEXTURE_PACK_SHA256` | the SHA-256 the manifest must have; another version isn't opened |
| `texture_budget <MiB>` | `RADICAL_TEXTURE_BUDGET` | the device memory the pages may hold, 0 to 4095; `auto` (the default) below. `0` is a cache of no capacity, not "no budget" |
| `texture_reserve <MiB>` | `RADICAL_TEXTURE_RESERVE` | what the auto budget leaves for the rest, 0 to 4095 (default 16) |
| `texture_preload <MiB>` | `RADICAL_TEXTURE_PRELOAD` | the C heap the loader thread may hold for pages it reads ahead, 0 to 4095 (default 32; 0: none). Only a manifest with page groups reads ahead ([texture-pack.md](texture-pack.md), "Loading ahead") |

- **Sizes are range-checked before they become bytes** (`render/texture_budget.h`). `size_t` is 32 bits here, so 4096 MiB would be 0: `texture_budget 4096` used to mean no budget, and `texture_reserve 4096` no reserve. Both are now refused, and the run stops and names the limit. A budget of 0 is its own value: no page stays once nothing pending needs it (`texture_pack::kNoBudget` is "none", and only the PC's `--texture-budget` left out gives it).
- **The auto budget** is the CDRAM textures can still get once GXM is up, less the reserve. The host starts the device first (`gfx::device()`), then reads `gfx::gxm::free_memory()`: free bytes in the CDRAM heap's blocks plus the kernel's free CDRAM in whole 16 MiB heap blocks (`cdram_for_textures`). Pages smaller than half a block share those blocks, so CDRAM that doesn't make a whole block can't hold them. The reserve is for what the game makes after the scene loads: its render targets and its textures that aren't sources.
  - With the default reserve, a budget under 4 MiB is raised to 4 MiB, with a warning: the reserve is that much smaller. Pages still go back when the game needs the memory (next point).
  - A `texture_reserve` given in a key or the variable is kept whole: no floor. If it leaves nothing, the budget is 0 and the log says so: each page is loaded for the draws that need it and goes when they are done, and one that finds no CDRAM is drawn from its source, decoded for that frame.
- **The game comes first.** While the pack is open it is gfx's reclaim handler (`gfx::set_reclaim_handler`). A texture or render target that finds no CDRAM first evicts pages no pending draw needs, least recently drawn first. It doesn't break the scene in progress: GXM's pages that scene uses stay. It waits for the GPU where it can, then tries again, and goes to LPDDR only after that. So a budget made before the game's render targets exist can't crowd them out (synthetic case `reclaim`).
- **CDRAM only.** GXM's textures go to LPDDR when CDRAM is full, but LPDDR is the kernel's user memory, which the C heap's arena and the GC heap grow into. With the auto budget, pages are made `fast_memory_only`. A page that finds no CDRAM, even after the pack has evicted what may go, isn't loaded; its draws come from the one-frame fallback (texture-pack.md, "Pages and the budget"). Before, it went to LPDDR. A `texture_budget` in MiB places pages as other textures are placed.
- **One version for the whole run.** A port that publishes pack versions by switching a link (T2D's stager) passes the version's own folder in `RADICAL_TEXTURE_PACK` and its manifest's SHA-256 in `RADICAL_TEXTURE_PACK_SHA256`, and keeps that version until the run exits. The Vita can't pin a folder the way PC does (texture-pack.md, "Pages and the budget"): Vita3K follows the host's links on every open. So the path given must be one that never changes, and the digest makes sure it is the version meant.
- **A named pack must open.** If it is missing, damaged or another version than the digest names, or a setting is bad, the run stops with exit 1 and says why, rather than drawing untextured.
- **One folder per manifest format.** A host reads the manifest formats up to `tools/api.json`'s `texture_pack` of the Radical it was built from, and refuses a newer one, so the run stops. A VPK that is installed keeps the folder its `radical-game.txt` names. So a port that publishes a pack of a newer format to the folder an older VPK names stops that VPK at its next start. Ports name the format in the folder, `ux0:radical-data/<port>/texture-pack-f<N>/manifest.bin`, and publish only a format-N manifest there. A newer format goes to a folder of its own, with a VPK built to name it, and the older VPK's folder stays as it was. T2D's stager does this for green and for a console (t2d-radical `docs/vita.md`, "One folder per manifest format").
- **One container** (format 7, [texture-pack.md](texture-pack.md), "One container"). The pages are one file the host opens with the pack and reads at offsets with `sceIoPread`, so a draw opens no file on `ux0:`. A container that is missing or of another size stops the run at start, as a missing manifest does. While the main thread reads a page, the loader thread starts no read (texture-pack.md, "Loading ahead", "The device").
- The log has the budget and how it was made, and `mem` lines after the pack opens.

**`frames.tsv`** (`player/stats.h`, every host: the player writes it beside the icall report) has one row a frame: `frame`, `work_ms`, `trim_ms`, `draw_mesh`, `device_draws`, the texture pack's `tp_resident_mib` and `tp_in_flight_mib` at the frame's end, its `tp_drawn` pages, `tp_loads`, `tp_evictions`, `tp_waits`, `tp_load_ms`, `tp_wait_ms`, `tp_redirected` and `tp_from_source` draws (`texture_pack::take_frame`), loading ahead's `tp_main_loads`, `tp_preload_hits`, `tp_preload_waits`, `tp_main_load_ms`, `tp_preload_wait_ms`, `tp_preload_queued`, `tp_preloaded`, `tp_preload_wasted`, `tp_preload_cancelled`, `tp_worker_ms` and `tp_prepared_mib` ([texture-pack.md](texture-pack.md), "Loading ahead"), where each thread's load time went (`tp_main_open_ms`, `tp_main_read_ms`, `tp_main_hash_ms`, `tp_main_decode_ms`, the worker's the same, and `tp_worker_gated_ms`), `host_ms`, then the host's columns. With a pack open the log's end has a `texture-pack per frame` line: how many frames loaded pages, and the loads and load time per frame among them.
- **Written while the run goes** (`player/frame_record.h`). The header goes out at the first frame. Rows go out in chunks of 120, each flushed, so a crash loses at most the last chunk. The record holds at most 1,000,000 rows. The log says when that limit cut it off, or when a write failed, with the frames written and the ones lost. Before, it was all kept in memory, written at the end, and stopped silently at 200,000 frames.
- **`work_ms` includes the texture pack's end-of-frame trim**, which can wait for the GPU; `trim_ms` is that part alone. Before, the trim ran after the work time was taken. The host's columns (the Vita's include `sceKernelGetFreeMemorySize`) are taken after it, and their time is `host_ms`, outside `work_ms`.
- `tools/frames.py` reports an empty file (no header, exit 1), a header with no frames (exit 0), and a last row cut short by a crash (left out, and said).

### The GC

A game's VPK builds Boehm in incremental mode, as Unity's incremental GC setting does and as the PC target builds (`il2cpp.exe --incremental-g-c-time-slice=3`), unless its pack says otherwise (`vita.gc_time_slice_ms`, [game-pack.md](game-pack.md); `0` is the GC that stops the world). il2cpp.exe emits the write barriers in every conversion; `RADICAL_GC_INCREMENTAL` defines `IL2CPP_ENABLE_WRITE_BARRIERS` and `IL2CPP_INCREMENTAL_TIME_SLICE` (`il2cpp-vita/il2cpp.cmake`), which make them call Boehm's `GC_dirty` and make libil2cpp call `GC_enable_incremental` and `GC_set_time_limit`. Unity's bdwgc tracks dirty pages through those calls (`MANUAL_VDB`), not mprotect. Radical's own stores of managed references into managed objects go through `il2cpp_gc_wbarrier_set_field` (`managed::store_ref`: arrays the bindings fill, scene deserialization), so they are seen too.

How a collection runs in each mode:
- **Stopping the world**: a collection marks everything with the world stopped (`GC_stopped_mark`), then starts the sweep. On the console that costs about 13 ms per MB of live data ([vita-il2cpp.md](vita-il2cpp.md), "On a console").
- **Incremental**: a collection that is due starts with a stop of about the time slice, marks in steps while the game runs (in allocations, and in the player's frame slice below), and finishes with a stop that marks the roots and the pages the game changed meanwhile, then reclaims. Collections come twice as often: Boehm halves the allocation between them (`min_bytes_allocd`).
- **The frame slice** (`runtime/scripting/gc.{h,cpp}`, every host): after each frame's work the player calls `il2cpp_gc_collect_a_little` until no collection is in progress or the slice (the build's time slice, `RADICAL_GC_FRAME_SLICE=<ms>` to change it, 0 for none) is spent, as Unity's player spends `GarbageCollector.incrementalTimeSliceNanoseconds` between frames. So most marking happens between frames, and a collection that is due starts there. A call that finishes a collection can take longer than the slice (its finishing stop). With no collection due it returns at once: 0.01 ms a frame. It does nothing when the GC isn't incremental. While the game has the GC disabled (`GarbageCollector.GCMode`, `il2cpp_gc_is_disabled`) it stops before the first step: Boehm then does no work but still says a collection is in progress, so it would poll for the whole slice. Such a frame isn't counted as one with a collection in progress.
- **No incremental mode without barriers.** Boehm turns incremental mode on at `GC_init` whenever `GC_ENABLE_INCREMENTAL` is set, to any value, `0` included. Without the write barriers that mode misses what the game writes during a mark and frees objects still in use. `il2cpp.cmake` gives the host the build's barrier state (`RADICAL_IL2CPP_WRITE_BARRIERS`, as `RADICAL_GC_WRITE_BARRIERS`). A build without them refuses that variable in `run.txt`'s or `radical-game.txt`'s `env` before anything starts: the log names it and the run ends with exit 1. After `il2cpp_init` the host checks the mode again (`GC_is_incremental_mode`) and fails the run if it is incremental without barriers. `GC_ENABLE_INCREMENTAL` is Boehm's only variable that turns the mode on; `GC_DISABLE_INCREMENTAL` is safe in either build.

**T2D on the console** (2026-11-30, .139 at 444 MHz, the format 5 texture pack; one Radical tree and one package, the two VPKs differing only in `--vita-gc-time-slice-ms 0` and `3`; two level 1 runs each, the title once each; t2d-radical `docs/vita.md` has the runs):

| | stops the world | incremental, 3 ms |
|---|---|---|
| collections, title / level 1 | 11 / 12 | 20 / 22 |
| world stops in level 1, p50 / p90 / max | 78.9 / 79.2 / 84.8-86.4 ms | 3.3 / 19.3 / 19.7-20.1 ms |
| the world stopped in all, level 1 | 669-672 ms | 323-324 ms |
| collections while playing (frames 100-3999) | 1, at frame 2681: a 99.5 ms frame | 2, at 2294 and 3811-3813: 35.5-37.0 ms frames |
| frame slices in all, level 1 | | 148-170 ms, 27 with a collection in progress |
| start-up (frame 100 ends) | 34.5-35.7 s | 34.3-36.5 s |
| GC heap, C heap peak taken | 28.7, 153.9-158.1 MiB | 28.7, 158.1-160.9 MiB |

- After start-up T2D allocates little: 0.6 KiB a frame on the title, about 1 KiB while playing (`gc_alloc_kib`). The start-up's collections come from the atlases' PNG bytes (frames 49-57 allocate 2.4-10.6 MiB each, in frames that take 0.6-2.4 s anyway). While playing, the GC that stops the world collected about every 2,600 frames (45 s), each a stop of about 85 ms; the incremental GC collects about every 1,500 frames, each costing one frame of about 36 ms.
- Frames that read texture pages vary from run to run as much as between the modes (p99 while playing 20-111 ms in either), so the GC is compared by its own columns, not by p99.
- On Vita3K the same runs stop the world for 23.5 ms (p50, max 28.1) against 3.1 ms (max 7.5).
- The finishing stop was 19-20 ms on the console: 16.7 ms of it was libil2cpp's GC handles for the wrappers. Fixed below ("The finishing stop").

#### The finishing stop (2026-12-01)

**Where its time went.** `RADICAL_GC_PROFILE` (below) timed every stop of a level 1 run on .139, on main's code. In each finishing stop of a partial collection while playing (19.2-19.6 ms):

| | ms |
|---|---|
| suspending the other threads and reading their registers | 0.06 |
| the core fence | 0.07-0.12 |
| the dirty pages: the dirty bits read, the marked objects on 5-6 dirty pages pushed, and their marking | 2.3-2.6 |
| **libil2cpp's registered roots, and their marking** | **16.6-16.8** |
| the stacks and saved registers (2 KiB) | 0.05 |
| the rest of the mark (ephemerons 0.01) | 0.01-0.02 |
| resuming the threads | 0.02 |

The registered roots are the blocks of strong GC handles: libil2cpp registers each block of 992 as a root (`GCHandle.cpp`), and nothing else registers one (the Mono debugger API aside). Boehm pushes every root in every stop. Under `MANUAL_VDB` it does so whether the memory changed or not, the finishing stop of an incremental collection included. Radical held one strong handle per native object's managed wrapper (`managed::bind_wrapper`), and T2D has 155,073 wrappers, nearly all Meshes its `Main.main` makes. Marking from 155k handles whose objects are already marked costs about 0.11 µs a handle. Before the Meshes exist the same phase costs 0.01-0.13 ms. Bdwgc has no static roots in this build (0 KiB: libil2cpp sets `GC_no_dls`, and keeps classes' static fields in uncollectable heap objects).

**The fix** (`runtime/scripting/managed.cpp`, "Wrappers"):
- A native object keeps its wrapper alive through a slot in a table, not through a GC handle.
- The table is libil2cpp's uncollectable memory (`il2cpp_gc_alloc_fixed`, where libil2cpp keeps classes' static fields), in chunks of 504 slots (2016 bytes on the Vita, two to a heap block). Slots are written through the write barrier (`managed::store_ref`).
- Boehm marks uncollectable objects like any other: a partial collection rescans only the blocks written since it last read the dirty bits, and a full one scans all of them, in steps, as it does all uncollectable objects. That is the mechanism libil2cpp's static fields already rely on in incremental mode.
- **Lifetimes.** A wrapper is held from `bind_wrapper` until the native object is destroyed. A new bind of the same native object replaces it in its slot, as the handle was replaced before. The references are strong, as the handle's were.
- **The handle icalls return.** Unity 6 icalls return an object as a GC handle (`Unmarshal.UnmarshalUnityObject` reads its target), so `managed::return_object` still needs one. It is now made at the object's first return, strong as before, kept with the native object, and freed by a new bind of another wrapper, as before. Only objects an icall has returned have one: 984 in T2D's level 1, against 155,073 before.
- **Destroying a native object** (`~Object` calls `managed::release_wrapper`) clears its wrapper's `m_CachedPtr`, as Unity does for a destroyed object, so managed `== null` holds and the wrapper can't reach a later object at the same address. It gives the slot back (the next bind takes it before the table grows) and frees the object's GC handle, so the wrapper can be collected. Before, a destroyed object's strong handle was never freed, and its wrapper stayed alive for the rest of the run.
- **Threads.** Every change to an object's wrapper, slot or handle is made under one lock and checked again there. Threads that return or bind the same object at once get one wrapper, one slot and at most one handle; reads take no lock. Before, two threads returning the same new object could each make a handle (one leaked for good), or each make a wrapper.
- If no slot can be had (8.3 million in use, or the table's memory can't be had), a native object falls back to the strong handle it held before. The handle is freed when the object is destroyed.
- The run's end logs the counts: `gc  wrappers: N held by the keep-alive table (S slots made); M GC handles for them (icall returns), F of them holding a wrapper the full table couldn't; W wrappers and H handles made in all`.
- **Tests.** `radical --probe wrappers` (`runtime/player/probe_wrappers.cpp`, in `--probe all`) runs against the game's own libil2cpp and collector. It covers wrappers held only by their slots through an incremental collection, with slots written in the middle of the mark (new binds and rebinds); 4 threads returning, and binding, the same 200 objects at once; rebinds of returned objects; destroying bound objects; and a full table. Collectability is checked through weak handles. On PC, Boehm reads its clock with `GetTickCount` (about 16 ms), so the probe adds 500,000 boxed ints for the collector to mark until a collection is still in progress after its first steps. Two mutations fail it: slot writes without the write barrier (0 of 200 rebound wrappers and 1 of 200 new ones survive), and no re-check under the lock (223 wrappers and 226 handles for 200 objects, 7 handles leaked).

**After the fix**, the same profile's finishing stops while playing are 2.7-3.0 ms: the registered roots 0.12-0.17 ms, the dirty pages 2.4-2.6 ms, the rest as before. The dirty-page phase is now most of the stop. With 5 dirty pages there is little to mark. The phase also walks every heap block's header (`GC_push_next_marked_dirty`, about 7,300 blocks for 28.7 MiB) to find the dirty ones, and that walk is likely most of it; it wasn't timed apart. It is Boehm's own code, and isn't changed here.

**A/B on .139** (2026-12-01, one session, interleaved: the title once each, level 1 twice each; 444 MHz, the format 6 pack `texture-pack-f6`, `RADICAL_FIXED_DT=1`, the shader cache kept; T2D's package from its main, the VPKs differing only in Radical: main `1cadab0` and this change; every run `RESULT exit 0` after every frame, 0 managed exceptions; t2d-radical `work/vita/console/20261130-2245..2305-console` of the run's worktree):

| | main | this change |
|---|---|---|
| level 1: world stops, p50 / p90 / max | 3.29-3.32 / 19.23-19.25 / 19.48-19.85 ms | 2.81-2.86 / 3.22-3.25 / 4.31-4.36 ms |
| level 1: the world stopped in all (stops) | 341.0-343.3 ms (41-42) | 88.9-89.4 ms (33) |
| level 1: the collector's own time | 378-381 ms | 119 ms |
| title: world stops p50 / max; in all | 3.29 / 19.44 ms; 276.5 ms | 2.85 / 3.99 ms; 87.6 ms |
| collections, title / level 1 | 20 / 23 | 21 / 22 |
| collections while playing (frames 100-3999) | 2, at 2294 and 3811-3813 | 1, at 2496 |
| the frame that finishes such a collection | 34.6-36.9 ms (its stop 19.1-19.9) | 18.3-18.4 ms (its stop 2.3-2.4) |
| the frame that starts it | 18.9-19.7 ms (a 3.0-3.2 ms stop) | 19.6 ms (a 3.0 ms stop) |
| start-up: frame 100 ends (title; level runs) | 22.6 s; 22.9 and 25.2 s | 22.7 s; 22.8 and 25.1 s |
| GC heap; C heap peak taken (level) | 28.7 MiB; 158.4 and 158.0 MiB | 28.7 MiB; 159.9 and 156.9 MiB |
| level 1, frames 10-3999: work p50 / p99 | 16.52 / 26.9-29.2 ms | 16.51 / 28.1-122.3 ms |

- The longest stop of a run falls from about 20 ms to about 4 ms. The frame that finishes a collection takes about as long as any other playing frame, and is no longer the longest the GC makes.
- Start-up didn't change: 155k table writes in `Main.main` cost no more than 155k handle allocations did. The heaps are within the runs' spread. The table is 0.6 MiB of the GC heap, and the handle blocks it replaces were 0.6 MiB of the C heap.
- Both branch level runs had their first collection after start-up 200 frames later than main's (frame 2494 against 2288). Neither 4,000-frame run lasted long enough for a second one. Collections start by bytes allocated against the heap's size, which the table's chunks add to; the gap between two collections wasn't measured.
- On Vita3K (instance 44, the same level 1 run, this change): `RESULT exit 0` after 4,000 frames, the stops p50 0.72 / max 3.13 ms (3.1 / 7.5 before), 32.3 ms in all; the collection while playing finishes in an 18.9 ms frame. Gate 1 passes 121/121 on Vita3K in both GC modes with this platform layer (the profile off).
- Page reads on the card again set p99. In the branch level run with a p99 of 122 ms, none of the frames over 60 ms after frame 100 has a GC stop, and most of them load pages on the main thread (100-1,070 ms; "Frames that read texture pages", above). So the GC is compared by its own columns.

**`RADICAL_GC_PROFILE=1|2`** (Vita, `il2cpp-vita/gc/vita_gc_profile.h`): each stop of the world is timed in the phases above. The end of the run logs one line for each of the run's first 512 stops (`gc  stop N at T s: suspend fence dirty roots stacks rest [ephemerons] resume = total; dirty pages, static roots, stacks, mark stack entries at the end, flags`), says how many later stops it didn't list, then gives every stop's phase sums and the longest stop, listed or not. The `stack-grew` flag says the mark stack grew during the stop, or the stop left it asking to grow. It doesn't count overflows: Boehm also asks for a bigger stack when the dirty pages' rescan nears the stack's end without overflowing, it clears the request when it grows the stack (which can happen within the same stop), and a growth that fails isn't seen. The phases' edges are the platform layer's own calls: the stop and the start of the world, `GC_push_other_roots` (wrapped while profiling), `GC_push_all_stacks`, and libil2cpp's mark-stack-empty proc. Mode 1 takes only the times at those edges, so the marking happens in whatever phase Boehm does it. Mode 2 also empties the mark stack at each edge, so each phase is charged with the marking of what it pushed. In mode 2 a stop can't be abandoned at the time limit while the mark stack is being emptied, so its start-up stops run longer than without it (up to 70-79 ms in T2D's start-up); compare stops of the same kind only. Off, a stop costs one test more.

### ARM icall thunks (`runtime/scripting/stubs_arm.*`)

Homebrew has no writable executable memory by default, so the thunks aren't generated at run time as on Win64. `stubs_arm.S` holds two fixed tables of 8192 thunks each. Thunk *i* is `movw r12, #i; b <entry>`, and r12 is free at a call.
- **The stub entry** calls `radical_stub_called(i, r0, lr)`, which counts the call and logs the first one with its managed stack. It returns r0, with r1 and d0–d3 zeroed. So integer, 64-bit, float and homogeneous-float-aggregate returns all read zero.
- **No fallback past the tables.** `bind_all` checks the icall count against `thunk_capacity()` before it binds anything, and fails when they don't fit (raise `RADICAL_ARM_THUNKS` and `kThunks`). A thunk that can't be made fails the binding too, on Win64 as well.
- **Struct results.** A struct of more than 4 bytes that isn't a homogeneous floating-point aggregate comes back through memory at r0 (AAPCS-VFP). `abi.cpp` decides it from the struct's native layout: every scalar leaf's offset in IL2CPP's metadata, nested structs flattened. An aggregate is one to four leaves, all float or all double, that tile the struct with no padding (GCC's rule); overlapping leaves of an explicit-layout union count once. A struct whose layout can't be read is returned in registers, with a warning: zeroing memory the caller didn't pass would corrupt it. `tests/scripting/abi_test.cpp` checks the rule on PC.
- **Hard-float only.** The thunks and the stub's zeroing of d0–d3 assume AAPCS-VFP (`-mfloat-abi=hard`, vitasdk's). `stubs_arm.cpp` and `icalls.cpp` refuse to compile without `__ARM_PCS_VFP`.
- **The counting entry** saves r0–r3 and d0–d7, counts the call, restores them and tail-jumps to the implementation. So implemented icalls are counted and reported in first-call order, as on PC.
- **Counting from any thread.** Call counts are atomics, made before any thunk is registered, so a 64-bit count neither tears on 32-bit ARM nor loses calls. The thread whose count went from 0 records the first call: the managed stack is walked and the log line written outside the lock, and the record (order, phase, caller, stack) is written under it. The phase is read and set under the same lock, and the report reads copies taken under it (`called_in_order`).
- Both entries carry EHABI unwind directives.
- The icall trace (`trace.cpp`) reads Win64 registers, so it is not there on ARM.

## With a texture pack (on Vita3K)

On 2026-11-30 a game's recovered code ran under this target with its port's texture pack staged next to its data, opened by the host from the pack's `vita.texture_pack` with the auto budget (80 MiB on Vita3K: 96 MiB of CDRAM for textures once GXM is up, less the 16 MiB reserve). Every atlas the game decodes became a stand-in, every draw from one went to a page or was declared independent, and nothing was decoded. Through its title, menus and first level the pages took at most 31 MiB; under an 8 MiB budget the same route evicted 392 times, stayed at 8.0 MiB with no load over the budget, and its screenshots matched. The game's figures, screenshots and input script are in its port (T2D: t2d-radical `docs/vita.md`).

After the review fixes (radical#26), the same runs gave the same figures:
- title: 93 loads, 16.6 MiB;
- level 1: 183 loads, 31.2 MiB, playing at 16.48 / 16.64 ms p50 / p99;
- 8 MiB: 461 loads, 426 evictions, 0 over budget.

Each run held one published version of the pack and gave the host its own folder and manifest SHA-256 ("The texture pack", above). A run during which the port published another version read 65 pages after the publish, all from its own version, with none unusable. The port's `docs/vita.md` has the runs.

Before loading ahead, a page was read, hashed and uploaded at its first draw. The worst frames loaded 5 to 26 pages at once and took 32 to 42 ms for it, most of it SHA-256.

**Loading ahead** (2026-11-30, [texture-pack.md](texture-pack.md), "Loading ahead"). The port's manifest names its page groups (format 4), and the host reads a group's pages on the loader thread from its first draw. The same runs, on and off (`RADICAL_TEXTURE_PRELOAD=0`), on one VPK and one pack:
- title: 93 loads. Off, 93 were read on the main thread, and the worst frame with loads was 58.4 ms (26 pages at once). On, 7 were read on the main thread and 86 were prepared ahead; that frame took 16.5 ms, and the worst frame with loads was 17.5 ms.
- level 1: 183 loads. Off, all on the main thread, 484 ms in all. On, 36 on the main thread and 146 prepared ahead, 197 ms. Work p99 went from 17.03 to 16.75 ms.
- Two frames stay over 30 ms: the first draws of groups no earlier frame drew from, each with a 2 MiB page read on the main thread. Nothing can be read ahead of a group's first draw without a trigger before it (texture-pack.md, "What's left", 1).
- 8 MiB budget: budget pressure cancels loading ahead, so loads are as before (409 on the main thread, 15 prepared).
- After radical#30's review fixes (the loader's heap counted through upload, with a pool; the headroom counting a page once, and groups retrying; cancelled reads claimed back; the engine's threads native, at their creator's priority), on one VPK: title 7 / 86 (worst frame with loads 18.4 ms), level 1 38 / 145 (worst 39.0 ms; 1,189 ms on the worker; 71 reads into pooled buffers), 8 MiB 447 / 16 (15 group retries queued 21 pages). Pages, CDRAM, the GC heap and the C heap's peak (143.8 and 147.4 MiB) are as before. Screenshots match the runs before the fixes, except level shots after the game's own divergence, as before. A first build gave the native threads the process's default priority, one below the game thread's: in the 8 MiB run one prepared page's load then took 54 ms (3 ms before). With the creator's priority it doesn't recur.
- Memory: up to the 32 MiB cap of the C heap (level 1: 147.0 MiB used at peak, against 115.2 off). Pages, CDRAM and the GC heap are unchanged.
- Screenshots are byte-identical on and off, and to the runs before, except where the game's own state diverges.

The game's tables are in its port (T2D: t2d-radical `docs/vita.md`, "Loading ahead").

## Start-up on a console

T2D's start-up on .139 (2026-11-30, t2d-radical `docs/vita.md`, "Start-up") came down from frame 100 at 32 s to 23 s with three engine changes:
- **Sources by XXH3-128** (texture-pack.md, "Identifying sources"): SHA-256 of 47 MB of atlases was 5.0 s, XXH3-128 is 0.27 s.
- **The source's TextAsset by `TextAsset.bytes`' hint** (texture-pack.md, "Stand-ins"): comparing the bytes was 0.76 s.
- **A streaming AudioClip's bank header is read at its first play** (`audio::clip_loaded`, `audio::set_source_clip`). With `preloadAudioData`, every clip read its FSB5 bank's header (a 4 KiB read at its offset in the resource file) as it loaded, though a streaming clip keeps nothing in memory. T2D loads 930 of them in `Main.main`: 5.3 s, 5.7 ms a read. A clip that isn't streamed still loads its data with it.
  - Exactly when: assigning a clip to an AudioSource (`AudioSource.clip` or `.resource`) reads nothing; it stops what the source played, as Unity's does. The first of `Play`, `PlayDelayed`, `PlayScheduled`, `PlayOneShot` or setting `AudioSource.time` with that clip makes its data, once per clip, and the mixer's loader thread reads the header when a voice of it opens ("First plays on a console", below). Before that change the main thread read it at that first use.
  - A header that can't be read (no file, or no FSB5 bank at the clip's offset) is logged once, and the clip plays nothing from then on: the failure is kept, not read again at every `Play`. The game's data doesn't change while it runs, so a second read would fail the same way and cost a card read each time.
  - The `audio` probe (`--probe audio`) checks each of these with the AudioSource icalls on clips of the data's own bank.
  - On PC the title's audio (1,500 frames, to a WAV) is byte-identical before and after, and before and after the read moved from `AudioSource.clip` to the first play. On .139 after that move, frame 0 ended at 15.3 s and frame 100 at 22.5 s (15.2 and 22.7 s before).

What the rest is, and what is left, is in the port's page.

## First plays on a console

On .139 the worst frames left in T2D's level 1 were the ones where a sound played for the first time: 392 (the attract sequence's first sounds and the audio engine's start) and 2939 (the level's music) took 154-199 ms in every run. `RADICAL_AUDIO_TRACE=1` and the `au_` columns of `frames.tsv` (`player/stats.h`, `audio::take_frame`) showed where a first play went, all of it on the main thread, in the `Play` call:
- **The Vorbis setup header's rebuild**: 92-96 ms, once per setup (`audio::vorbis_headers`). It ran `vorbis_analysis_init`, which builds the encoder's transforms, envelope and psychoacoustic tables only to own the header packets' memory.
- **The clip's bank header**: a 4 KiB read, 3-7 ms.
- **The stream's open**: the decoder (about 10 ms for a Vorbis clip, its synthesis state) and the first 4,096 frames, whose 64 KiB read of the card took 3-12 ms and up to 130 ms while other reads ran.
- That first part's read came at **every** `Play` of a streaming clip, not only the first: T2D's sound effects are streaming PCM16, so each shot read the card for 3-11 ms on the main thread.
- **The engine's start** at the first audio call (the sceAudioOut port and the output's thread): 10-15 ms.

Now (`runtime/audio/mixer.h`, "Opening"):
- **A `Play` costs the main thread no file access and no decoding.** A clip's data is made deferred (`ClipAudio::deferred`, with the format its AudioClip declares). The mixer's loader thread reads the clip, the only thread that reads a bank, and the streamer thread opens each voice's stream: the decoder at its start frame and the first part. Until then the voice waits, silent and outside the voice limits, and `isPlaying` is true. It starts at the first DSP block after, or at its scheduled time if that is still ahead: Unity documents `PlayScheduled` as the way to have a stream prepared ahead of its time. A voice whose clip can't be read ends, as if it had ended.
- **One read for a streaming clip's header and the start of its sound.** The loader reads the bank's first 32 KiB at once and keeps the sound's part (`ClipAudio::set_read_ahead`; at most 8 MiB over all clips), so a voice's first 4,096 frames decode from memory, at every `Play`. A clip kept in memory is read in one read of its whole bank.
- **The Vorbis headers are packed from the encoder's setup alone** (`runtime/audio/vorbis_setup.c`): the same bytes, which `radical-audio mixtest` checks for 60 setups, in 1.4 ms on the console.
- **Unity's other loads**: a clip that isn't streamed loads on the main thread at its first use, as Unity's does, unless it loads in the background (`loadInBackground`), which the loader reads at once. Frame-driven runs (a WAV) read and open at the `Play` as before, so their mix is deterministic: T2D's title and level audio on PC are byte-identical to main's.
- The streamer opens new streams before it tops up the others, which hold a quarter of a second or more. The worker threads' trace lines are logged by the main thread at the frame's end, since a log line is a flushed write to the card.

T2D on .139 (2026-12-01, 444 MHz, the format 7 pack, untraced; two level 1 runs and two title runs each, interleaved; t2d-radical `docs/vita.md`, "First plays"):

| | main (`76ff3c6`) | this change |
|---|---|---|
| Level 1, frames 100-3999: work p50 / p99 / max | 16.50 / 18.01 / 188.7; 16.50 / 17.72 / 185.4 | 16.49 / 16.58 / 106.1; 16.49 / 16.73 / 104.5 |
| Level 1, playing (3000-3699): p99 | 20.15; 18.36 | 16.58; 17.22 |
| Frame 392 (level / title) | 189, 185 / 176, 195 | 39, 47 / 48, 44 |
| Frame 2939 (the level's music) | 174, 154 | 100, 96 (0.3 ms of it audio) |
| The main thread in audio calls, a level run | 1,144 and 1,126 ms (clip reads 254, opens 692-702) | 212 and 210 ms (no reads, no opens) |
| Frames with a first play: audio on the main thread, p50 / max | 9.8 / 167 ms; 8.2 / 164 | 0.14 / 15 ms; 0.14 / 19 |
| The longest delay from a `Play` (or its scheduled time) to its first sample | 21.3 ms (one block) | 64.0 ms |
| Underruns | 0 | 0 |

What remains of the audio's main-thread time is the log: the first 32 play events and the icalls' first calls each write a line, and on the console each line is a flushed write to `ux0:` of 5-10 ms. Frame 2939's other 96-100 ms are the game's own work as the level starts (287 KiB allocated) and two such lines.

## What the first game run found

On Vita3K (2026-11-30), a game's recovered code ran under this target from `Main` to its title menu. The game's own results, numbers and images are in its port (T2D: t2d-radical `docs/vita.md`). These were Vita-only problems in Radical, fixed here:
- **The processor count.** newlib's `sysconf` doesn't know `_SC_NPROCESSORS_ONLN` and returns -1, and libil2cpp's POSIX `Environment::GetProcessorCount` returns that instead of 1. `Environment.ProcessorCount` was then -1, so `ConcurrentDictionary`'s default constructor threw, and with it `FormatterServices`' static constructor (BinaryFormatter, which games use for saves and data). `os/Vita/Stubs.cpp` wraps `sysconf` (`--wrap=sysconf`) and answers 3, the cores an application gets. Gate 1's test never asked.
- **`strerror_r`.** Radical's build defines `_GNU_SOURCE` for newlib, which then declares the GNU `strerror_r`, and the class libraries' PAL doesn't compile. Unity's code is built without it.
- **A GC stop race** (gate 1's platform layer, seen once in three gate 1 runs). `__real_GC_register_my_thread` enters a thread in the table and drops the allocation lock, and the wrap records the thread's stack bounds only after taking the lock again. A collection in that gap found a thread with no bounds and retried while it held the lock, so the bounds could never be recorded, and after four attempts it aborted. The stop now reads a registering thread's stack from the kernel itself. After the fix, gate 1 passed 116/116 in all three runs.
- **`%zu` in the icall report.** newlib's printf doesn't know it, so the report's counts were shifted. The report and the field reader no longer use it.
- **Stale objects on the build host.** tar restores file times, so after a branch switch a changed file older than its object wasn't rebuilt. `vita.py` and `tools/vita-engine/build.sh` now give each changed file the time of the sync (`retime.py`).
- **Device paths weren't rooted for the class libraries.** The `unityaot-linux` class libraries treat only `/...` as rooted, so `Path.GetFullPath("ux0:data/x")` is `app0:/ux0:data/x` (the current directory joined on; gate 1 logs it). Vita3K happens to map that path to `ux0:data`, so on the emulator saves still landed in the right place, but a console's `app0:` is the read-only app folder. `il2cpp-vita/os/Vita/FilePaths.cpp` wraps the newlib calls both the MonoIO icalls (through `os/Posix/File.cpp`, `Directory.cpp`) and the System.Native PAL end in: `open`, `stat`, `lstat`, `chmod`, `unlink`, `rename` (both paths), `utime`, `utimes`, `access`, `chdir`, `mkdir`, `rmdir`, `opendir`. Each path starts at its last device (`DevicePath.h`: a component that is a device name and a colon, as `/` roots a POSIX path), so `app0:/app0:/ux0:data/x` is `ux0:data/x`. In T2D's runs Vita3K's log now has no `app0:/ux0:` path at all.
- **rename lost the old file.** vitasdk newlib's `_rename_r` removes an existing destination and then renames, so a rename that failed after the remove lost the file it was replacing (a save). The wrap replaces a file in three steps: the old file to `<dest>.radical-replace`, the new one onto `<dest>`, then the old copy goes; if the second step fails the old file is put back. If the process ends between the first two steps, the next `open`, `stat` or `lstat` of the missing path puts the old copy back. Gate 1 checks the replace, the recovery and a move with two device paths (`device-path-directory`, `rename-replaces`, `rename-recovers-old-copy`, `move-both-device-paths`, `directory-files`: 121/121 on 2026-11-30).
- **symlink** wasn't in newlib; System.Native's `Symlink` is linked in once code that can reach it is (File.Replace's path). `os/Vita/Stubs.cpp` answers ENOSYS.
- **Input scripts on the pad.** The PC's pads stay off while an input script drives input (`xinput_win32.cpp`), but `input_vita.cpp` polled sceCtrl every frame after the script and put the real pad's state, nothing pressed, over the script's buttons and axes. A script's pad presses never reached the game. With a script the Vita's pad and touch panel now stay off too; joystick 1 is still "PS Vita", which the script plays. The script's first use of joystick 1 keeps that name. Before, its implicit connect renamed it "Radical Input Script", which the game's pad profile (InControl's PS Vita) doesn't know. A script that ends with `frame N end` hands input back: the keys, buttons and axes it holds are released, and the pad and touch panel are read from the next frame (`runtime/input/script.cpp`). Without `end` the script holds input to the end of the run.
- **The save round trip** works on Vita3K: T2D's settings and stats written in one run are read in the next (t2d-radical `coverage/vita_save_test.py`, `docs/vita.md`).

Open:
- **File.Copy** (and File.Replace with a backup name, which copies) fails with "Sharing violation" and leaves an empty destination. It is the class libraries' copy (System.Native's CopyFile and the stream it opens), separate from rename. Gate 1 logs it as INFO. Games that copy files need it.
- **Loading pages ahead of a scene's first draw.** A group's pages are read ahead once one of them is drawn; a frame that is the first to draw from its groups still loads them itself (texture-pack.md, "What's left", 1).
- **The loader thread on a console.** It is a native thread (above), at its creator's priority and on any core, on a console that gives an application three cores. On .139 it competed with the main thread for the memory card; it now gives way while the main thread reads, and pages come from one container (texture-pack.md, "One container"; t2d-radical `docs/vita.md` has the figures).
- **The report's progress probes** (`runtime/player/report.cpp`'s `read_probes`) name T2D's classes. They belong in the game's pack, but the PC host reads no pack at run time, so moving them needs a probe list both hosts can read. Not done here.
- **No compile gate for GCC errors**, and no `-Os` for cold generated code (docs/vita-il2cpp.md measured -34% `.text`).
- **Caller addresses** in the icall report are absolute eboot addresses (Vita3K loads the module at 0x81000000), printed as `GameAssembly+`.
- **A console run.** On 2026-11-30 a console refused `SCE_KERNEL_THREAD_ATTR_VM` threads to the UNSAFE eboots Radical built, with 0x8002000E, so a game would have stopped at its first thread. The game's eboot is now safe, and gate 1 passes on the console with the same GC layer ([vita-il2cpp.md](vita-il2cpp.md), "On a console"). A game hasn't run on a console yet: it needs the game's data staged there (2.3 GB for T2D). Full collections cost 12.9 ms per MB of live data on the console, so the game's live heap decides the GC mode.
