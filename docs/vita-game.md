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

The game's data folder must be on green where the pack's `vita.data` says before a run (`ux0:radical-data/<game>/Data`, with the schemas in `ux0:radical-data/typetrees`). The port stages it from the user's own install after its ownership check, and Radical has no staging tool of its own. `vita_emu.sh` refuses a run when the data isn't there.

`vita_emu.sh` exits 0 only for a run that passed (`vita_result.py`): `vita3k shot` exited 0 and named this run's results folder (there is no fallback to the newest folder), the guest's `radical.log` names the run ID the script put in `run.txt`, its last line of the kind is `RESULT exit 0`, and with `--frames` the icall report says that many frames completed. `--input` copies an input script next to `run.txt` and sets `RADICAL_INPUT_SCRIPT`. The saves (`ux0:data/radical`) stay on the instance between runs and come back in `<run>/saves/`; `--clear-saves` starts with none.

Two runs of one title on two instances would share its installed app folder, so the title is locked on green (flock on `/opt/vita3k/radical/locks/app-<title>.lock`) from the install to the end of the run, inside the instance's lock. The lock is held by an ssh session that lives as long as the script, so it goes however the script ends.

## The pipeline's armv7 target

Stages and provenance are the PC pipeline's (recovered.md, "Pipeline"). The repair stage's output is shared, so a PC build's repaired IL serves the Vita target too. The stages that differ:

| Stage | armv7 |
|---|---|
| `link` | UnityLinker with `--platform=Android --architecture=ARMv7 --dotnetprofile=unityaot-linux`, against the `unityaot-linux` class libraries and the IL2CPP Windows player's engine modules (`Variations/il2cpp/Managed`) |
| `il2cpp` | `il2cpp.exe --convert-to-cpp` only, with gate 1's settings: Android ARMv7, `unityaot-linux`, Release, null checks and array bounds checks on. Every C++ file and the metadata are recorded outputs. |
| `package` | `recovered-build/armv7/`: exactly the files the il2cpp record lists, each checked after the copy (a file planted in il2cpp's output isn't packaged): `cpp/`, `il2cpp_data/{Metadata,Resources}`; then `radical-game.txt` (from the pack's `vita` section), `build-info.json`, `radical-manifest.txt` (a digest of the C++ and the metadata's SHA-256) |
| `vpk` | `tools/recovered/vita.py` on green: CMake with `RADICAL_VITA_GAME=<package>`, Ninja, in `vitasdk/vitasdk`. Output `recovered-build/armv7/vpk/`: the VPK, the link map, `size.txt`, the build log. The ELF stays on green (`/opt/vita3k/radical/game/<title>/build/radical_vita_game`) for gdb. The record names the build's heap and optimization flags and, by the digests that keyed their copies on green, Radical's sources and Unity's libil2cpp. |

How the vpk stage keeps builds apart and their inputs exact:
- **Exactly the recorded files.** It sends the package files its provenance record lists, each checked by SHA-256, and refuses a package that holds any other file (but the record and `vpk/`). On green each tree replaces the last one whole, so the CMake glob over `cpp/` sees only those.
- **One build of a title at a time.** Two builds of a title share its source, package and build folders on green. A build holds the title's lock there (flock on `/opt/vita3k/radical/locks/game-<title>.lock`, by an ssh session that lives as long as the build) from the first copy to the last download. Each build's container has a name of its own and a label with the title; a container left running by an earlier holder (its ssh cut) is removed under the lock.
- **Unity's files by content.** The shared copy of libil2cpp on green is named by the SHA-256 of the files' names and contents, the value the record holds (a listing of names and sizes missed a same-size edit). A copy is unpacked into a folder of its own and renamed into place in one step, so a build never sees half of one, and two builds that publish at once both end with a whole copy.
- **No stale settings or objects.** Every build starts from a fresh CMake cache and passes every setting, defaults included (`RADICAL_VITA_HEAP_MB=192`, `RADICAL_OPT=-O2`), so a heap or `-Os` from the last build doesn't stay. Ninja still rebuilds only what changed: a changed command line counts. tar restores file times, so a changed file older than its object wouldn't be rebuilt; `retime.py` gives each changed file the time of the sync. `tools/vita-engine/build.sh` does the same for its shared `build-<type>` folders now.

Choices:
- **Class libraries: `unityaot-linux`, as gate 1 used.** libil2cpp's Vita layer implements the class libraries' POSIX PAL (`System.Native` over newlib); the `unityaot-win32` profile would call Win32 instead. Replacement assemblies are still compiled against `unityaot-win32` in the repair stage, which every arch shares. They bind by assembly name, and UnityLinker resolves them against `unityaot-linux` at link time.
- **Engine modules: the Windows IL2CPP player's.** The extraction the packs name has no Android player, so no Android engine modules. The engine modules are IL, and the icalls Radical implements and checks against metadata are theirs. They are platform-neutral except where they ask `Application.platform`, which Radical answers. UnityLinker and il2cpp.exe accepted them for Android ARMv7. No Unity Android/ARM class libraries were needed.
- **No compile gate on GCC.** The compile gate maps MSVC's errors to methods (`cpp_errors.py`). An error in vitasdk GCC stops the vpk stage and is shown with the build log. The PC build's gate list still applies, because the repaired IL is shared.
- **The pack's `vita` section** (game-pack.md): `title_id`, `title`, `data`, the folder on the Vita where the port stages the game's `_Data`, and `platform`, what `Application.platform` answers there. An armv7 package needs it.
- **`Application.platform` is the pack's choice.** The game's code was written for the players it shipped on and branches on this (T2D's menus and input on PC are `WindowsPlayer`'s). Unity 6 has no Vita player, so there is no right answer for Radical to give; the pack names one, and the host logs it.
- `tools/api.json`'s `vita_target` (2) versions all of this for ports. 2: the `vita` section needs `platform`, and `vita_emu.sh` fails a run that didn't pass.

## The game VPK

`hosts/vita/game.cmake` builds `radical_vita_game`:
- `radical_runtime` (the engine), with the ARM icall thunks;
- the generated C++ (`radical_il2cpp_generated`), libil2cpp, our OS layer and Boehm from `il2cpp-vita/il2cpp.cmake`, built exactly as for gate 1 (the same defines and flags). Radical's `_GNU_SOURCE` is undefined for Unity's code (`-U_GNU_SOURCE`), because it makes newlib declare the GNU `strerror_r`, which the class libraries' PAL doesn't expect;
- the game host and the static IL2CPP API.

Other choices:
- **One thread-creation wrap.** The GC's `__wrap_sceKernelCreateThread` (gc/vita_platform.inc) sets `SCE_KERNEL_THREAD_ATTR_VM` on every thread so the collector can stop it. In the game build it also raises every stack to 256 KiB (`RADICAL_MIN_THREAD_STACK_KB`), which the engine probe host's own wrap did for the engine's audio threads. The game build has no other wrap.
- **The newlib heap** is 192 MiB by default (`--vita-heap-mb`). It holds libil2cpp's allocations and the engine's (decoded images, meshes, audio clips). The GC heap and GXM's heaps are kernel memory blocks of their own.
- **Extended memory.** The SFO asks for the extended user memory mode (`ATTRIBUTE2=12`, the 109 MiB expansion; `RADICAL_VITA_EXTENDED_MEMORY`).
- **Files in the VPK:** `eboot.bin`, `radical-game.txt`, and `il2cpp_data/` (`il2cpp_set_data_dir("app0:/il2cpp_data")`). The game's own data is not in the VPK. It is read from `ux0:` where the port staged it.

### The host (`hosts/vita/game_main.cpp`)

The counterpart of `hosts/pc/main.cpp`:
1. It reads `app0:radical-game.txt` and then `ux0:data/radical-game/<title>/run.txt`. The second is for test runs: `frames N`, and `env NAME=VALUE` lines set before the engine starts (`RADICAL_RENDER_SHOT`, `RADICAL_FIXED_DT` and the other engine variables), since there is no shell.
2. It logs to `ux0:data/radical-game/<title>/radical.log` and writes `icall-report.txt` and the screenshots there.
3. Managed code runs on a 4 MiB pthread, as in gate 1, with `GC_stackbottom` at its top.
4. It opens the asset database on the staged data, binds the IL2CPP API, runs `il2cpp_init` on `app0:/il2cpp_data`, then `managed::init` and `icalls::bind_all`.
5. It sets `Application.platform` from `radical-game.txt`'s `platform` (the pack's choice) and the paths, as device paths: `persistentDataPath` is `ux0:data/radical/<product>` (plan.md), with PlayerPrefs and `temporaryCachePath` (`temp`) under it; `dataPath` is the staged data folder and `streamingAssetsPath` its `StreamingAssets`. It logs each and whether it is there.
   - The texture pack (texture-pack.md) isn't opened here yet. The hook point is marked in `run_game`, before `engine_managed_init`: it gets `texture_pack <file>` / `RADICAL_TEXTURE_PACK` as the PC host has.
6. It runs `player::engine_managed_init` (moved from the PC host, so both hosts share it) and `player::run`, the PC player loop: the first scene from the data, Awake, Start, FixedUpdate and Update, rendering, audio.
7. It logs memory (the C heap, the GC heap, GXM's CDRAM and LPDDR, kernel free memory) at each step and at the end, next to the engine's own per-frame stats.
8. `abort()` and `std::terminate` log a backtrace (libgcc's EHABI unwinder) and write the icall report before the process ends.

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
- **The save round trip** works on Vita3K: T2D's settings and stats written in one run are read in the next (t2d-radical `coverage/vita_save_test.py`, `docs/vita.md`).

Open:
- **File.Copy** (and File.Replace with a backup name, which copies) fails with "Sharing violation" and leaves an empty destination. It is the class libraries' copy (System.Native's CopyFile and the stream it opens), separate from rename. Gate 1 logs it as INFO. Games that copy files need it.
- **The texture pack in the game host.** radical#22 is on main; the host doesn't open a pack yet (the hook point is marked in `run_game`). Until it does, `LoadImage` of a 4096² PNG needs two 64 MiB buffers in the C heap at once, and CDRAM holds one such texture, so a game with atlas-sized images draws untextured.
- **The report's progress probes** (`runtime/player/report.cpp`'s `read_probes`) name T2D's classes. They belong in the game's pack, but the PC host reads no pack at run time, so moving them needs a probe list both hosts can read. Not done here.
- **No compile gate for GCC errors**, and no `-Os` for cold generated code (docs/vita-il2cpp.md measured -34% `.text`).
- **Caller addresses** in the icall report are absolute eboot addresses (Vita3K loads the module at 0x81000000), printed as `GameAssembly+`.
- **Not run on a console.**
