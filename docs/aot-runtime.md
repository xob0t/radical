# Clean-Room IL-to-C++17 AOT Runtime & Compiler (`dn2cpp` + Radical Bridge)

Radical's open-source MIT replacement for Unity's proprietary `il2cpp.exe`, `libil2cpp`, and `UnityLinker.exe`, built on [`takuma-komatsu/dn2cpp`](https://github.com/takuma-komatsu/dn2cpp) (MIT) and upstream MIT Boehm GC (`bdwgc 8.2.8`) with a dedicated Radical backend (`tools/dn2cpp-radical/`), C ABI bridge (`runtime/dn2cpp/`), and PS Vita PAL + CMake module (`runtime/dn2cpp/dn2cpp_pal_vita.cpp`, `dn2cpp_vita.cmake`).

## Architecture

### 1. Radical Engine Hooks
- **`runtime/scripting/il2cpp_api.h` & `runtime/scripting/managed.cpp`:**
  - Adds optional export `il2cpp_array_data_ptr(Il2CppArray*)` so `managed::array_data()` works seamlessly with both Unity's shipped `GameAssembly.dll` (fixed array header) and `dn2cpp`'s specialized array layouts (`Dn2CppArrayI4`, `Dn2CppArrayRef`, `Dn2CppArrayN`, `Dn2CppMDArray`).
  - Adds `managed::object_header_size()` (reading `System.Object`'s instance size instead of hardcoding `2 * sizeof(void*)`), used by `runtime/bindings/texture.cpp`, `runtime/scripting/icalls.cpp`, and `runtime/scripting/trace.cpp` so value-type field offset adjustments match both IL2CPP (`2 * sizeof(void*)`) and `dn2cpp` (`sizeof(void*)`).

### 2. Radical Backend for `dn2cpp` (`tools/dn2cpp-radical/`)
A standalone `.csproj` (`RadicalDn2Cpp.csproj`) targeting `Dn2Cpp.Transpiler` via its `InternalsVisibleTo("dn2cpp")` seam:

- **`RadicalCallIntrinsics.cs` (`ICallIntrinsics`):** Intercepts every `MethodImplAttributes.InternalCall` declared in non-CoreLib assemblies (`UnityEngine.*`, `Assembly-CSharp` / `Radical.*`, etc.) and emits a cached indirect call through `dn2cpp_radical_resolve_icall("FullType::Method(ParamTypes)")`, matching Radical's `managed::method_full_name()`.
- **`RadicalBackend.cs` (`IEmitBackend`):**
  - Sets `RuntimeHeader` to `"dn2cpp_radical.h"`.
  - Seeds externally allocated Unity engine classes (`UnityEngine.Object`, `GameObject`, `Component`, `Transform`, `Behaviour`, `MonoBehaviour`, `Camera`, etc.) and Unity lifecycle hooks (`Awake`, `Start`, `Update`, `FixedUpdate`, `LateUpdate`, `OnPreRender`, `OnRenderImage`, etc.).
  - Preserves field custom attributes (`[SerializeField]`, `[SerializeReference]`) and emits stub `Dn2CppTypeInfo` descriptors for static/uninstantiated `UnityEngine.*` classes (`QualitySettings`, `Time`, `SerializeField`, etc.).
  - Emits static metadata tables (`RadicalAssemblyDesc`, `RadicalClassDesc`, `RadicalFieldDesc` with exact `__builtin_offsetof`, `RadicalMethodDesc` with typed `il2cpp_runtime_invoke` invokers) and `dn2cpp_radical_bootstrap_generated()`.
  - Always keeps a class-table entry for every class a game class's serialized fields reach (transitively, with base classes) and for every `UnityEngine` class the runtime looks up by name (`assets::engine_class_name`, `managed::init`, the probes), so `managed_fields` never meets a serialized field type it can't size. If it does, the read stops at that field with one logged error per type (a primitive, `string` or `List<T>` included); only BCL types Unity never serializes (`DateTime`, `Dictionary`, delegates) are left out of the field plan.
  - `--trim-reflection` (`build.py --dn2cpp-trim-reflection`) also trims Radical's tables: `UnityEngine.*Module` classes keep only emitted icalls, engine init and the classes above, and method tables keep only what the runtime invokes by name. Without it every method stays listed, which `--probe`, `RADICAL_RENDER_PROBE` and `RADICAL_ICALL_TRACE` need. PC and T2D builds don't pass it; Vita builds of large games (Rubinite's `recovered/bench_vpk.py`) do.
- **`dn2cpp-radical.patch`:** Minimal patch (`17 files, +1892/-28 lines`) against `takuma-komatsu/dn2cpp` commit `3b0e312` adding:
  - MinGW GCC Windows (`_aligned_malloc`) & PS Vita newlib (`memalign`) allocator guards, plus `#ifdef __vita__` `GC_add_roots(__data_start, _end)` root registration so C# static fields in `.bss` stay live across Boehm GC collections under `GC_DONT_REGISTER_MAIN_STATIC_DATA=1` in `dn2cpp_gc.cpp`.
  - PS Vita path handling in `dn2cpp_system_io.cpp`: device prefixes (`ux0:`, `app0:`, `ur0:`, `uma0:`) root a path the way a drive does on Windows, and the `System.IO.Path` intrinsics (`GetFileName`, `GetDirectoryName`, `GetExtension`, `GetFileNameWithoutExtension`, `Combine`, `IsPathRooted`) take Windows path syntax (`\` and `/` both separate, `\` joins), because the Vita runs the Windows CoreLib, whose `Directory.GetFiles` and `Path.Join` give `dir\file`. Linux, macOS and wasm keep the POSIX `/`-only syntax of the Unix CoreLib. `GetFileName("C:foo")` is now `foo` on Windows too, as in .NET.
  - 32-bit ARM (`!__SIZEOF_INT128__`) fallbacks in `dn2cpp_system_decimal.cpp` and `dn2cpp_system_math.cpp`.
  - Mono-inlined BCL helpers recovered from IL2CPP games (`Array.IndexOfImpl<T>`, `Thread.CurrentCulture`, `Random.GenerateSeed`, `SpanHelpers.SequenceEqual`, `Number.FormatInt32`, `Exception.Init`, `CompareInfo.IndexOfOrdinal`, `OrdinalCaseSensitiveComparer`, `Decimal` fields, `String._firstChar`, `System.RuntimeFieldHandle`).
  - `CppEmitter.HasEmittedStruct` / `HasEmittedLayout` internal queries for `RadicalBackend`.
  - Unity 6 Mono game coverage: `TextInfo.ToTitleCase` (.NET's word walk over invariant casing, with a supplementary-plane `UnicodeCategory` table generated from .NET), `CultureInfo.DefaultThreadCurrent{,UI}Culture` (nullable defaults that only fill an unassigned current culture), sub-word `Equals(T)` (`Char`/`Byte`/`SByte`/`Int16`/`UInt16`), `Exception.TargetSite`/`HelpLink`; a devirtualized `constrained.` call on a value type honours bounded (cut) methods; and the `sizeof` opcode forces the layout of a struct named nowhere else (`UnsafeUtility.SizeOf<AlignOfHelper<T>>`).

### 3. Radical ↔ `dn2cpp` C ABI Bridge & PS Vita Layer (`runtime/dn2cpp/`)
- **`dn2cpp_radical.h` & `dn2cpp_radical.cpp`:** Implements all functions in `RADICAL_IL2CPP_FUNCTIONS` (`runtime/scripting/il2cpp_api.h`) over `dn2cpp`'s runtime, reflection tables, and upstream MIT Boehm GC (`bdwgc 8.2.8`). Builds as either a Windows `GameAssembly.dll` (loaded directly by `radical.exe` via `il2cpp::load`) or a static library linked into PS Vita `eboot.bin`.
  - `build_tables` registers CoreLib's built-in types (the primitives, `String`, `Object`, `Type`) under their names before it wires any field or method type. Array and pointer type descriptors carry no type info, only a name and an element descriptor; their element class comes from the element descriptor, never from a by-name placeholder. Otherwise a `byte[]` field met before any plain `System.Byte` would get a placeholder element class (no image, not a primitive), and `managed_fields` couldn't size it.
- **`dn2cpp_pal_vita.cpp`:** Implements all 26 `dn2cpp_pal_*` functions declared in `dn2cpp/runtime/core/platform/dn2cpp_pal.h` (plus `PlatformNotSupportedException` mmap stubs) over `vitasdk` (`sceIo*`, `sceClibPrintf`, newlib).
- **`dn2cpp_win32_vita_shim.cpp`:** Bridges Windows .NET 11 CoreLib P/Invokes (`CreateFileW`, `ReadFile`, `WriteFile`, `FlushFileBuffers`, `CloseHandle`, `DeleteFileW`, `GetFileInformationByHandleEx`, `SetFileInformationByHandle`, `NtQueryInformationFile`, `GetFullPathNameW`, `QueryPerformanceCounter`, `LocalAlloc`, directory/enumeration APIs `CreateDirectoryW`/`RemoveDirectoryW`/`GetFileAttributesExW`/`MoveFileExW`/`ReplaceFileW`/`FindFirstFileExW`/`FindNextFileW`/`FindClose`/`NtCreateFile`/`NtQueryDirectoryFile`, `RtlGetVersion`, `CoCreateGuid`, `BCryptGenRandom` via `sceKernelGetRandomNumber`, and `BCrypt*` crypto stubs) to `vitasdk` `sceIo*` and `sceKernelGetProcessTimeWide()`, so a single C++ transpile emitted on a Windows host compiles and persists saves (`ux0:data/radical/...`) directly on PS Vita. Every call leaves the Win32 code in both `GetLastError()` and `errno`, since dn2cpp's `dn2cpp_pinvoke_capture_last_error` reads `errno` off Windows. Directory handles (`CreateFileW` with `FILE_FLAG_BACKUP_SEMANTICS`, `NtCreateFile`) feed CoreLib's `FileSystemEnumerator`. The platform-independent parts (`win32_shim_logic.h`: error and NTSTATUS mapping, wildcards, `SceDateTime` to `FILETIME`, `FILE_FULL_DIR_INFORMATION` packing, and the `MoveFileExW`/`ReplaceFileW` sequences, which never remove the destination before the source is known to move) are tested on the PC by `tests/core/win32_shim_logic_test.cpp`.
- **`dn2cpp_vita_gc.c` & `dn2cpp_vita.cmake`:** Builds upstream MIT `bdwgc 8.2.8` paired with `il2cpp-vita/gc/vita_platform.inc` (`SCE_KERNEL_THREAD_ATTR_VM` stop-the-world + `sceKernelAllocMemBlock` arena), `dn2cpp_vita_runtime`, and `radical_dn2cpp_generated(<target> <dir>)` (compiling generated C++ with `-g0` so large games don't overflow `vita-elf-create`'s 32-bit ELF `e_shoff`, while keeping `-g` on the engine/runtime and `.symtab` for all generated methods) — completely free of Unity's `libil2cpp`.
- **`runtime/player/bench.{h,cpp}` (`RADICAL_BENCH_ENTRY`):** Generic microbenchmark entrypoint hook (`RADICAL_BENCH_ENTRY=Namespace.Class::Method`) supported on both PC (`hosts/pc/main.cpp`) and PS Vita (`hosts/vita/game_main.cpp`, `tools/vita-console/run.py`, `tools/recovered/vita_emu.sh`) that initializes the managed runtime and icalls, skips scene/asset loading, invokes the named static 0-arg managed method, writes `icall-report.txt`, logs memory/GC telemetry, and exits.
- **`hosts/vita/game.cmake` (`RADICAL_AOT_BACKEND=dn2cpp`) & `tools/dn2cpp-radical/build_vita_game.sh`:** Builds full extended-memory (`ATTRIBUTE2=12`) safe PS Vita game `.vpk` packages directly from `dn2cpp`-generated C++ with zero `libil2cpp` and zero `global-metadata.dat`. Optional IL2CPP bridge exports (`required == false`) are declared `__attribute__((weak))` in `hosts/vita/il2cpp_static.cpp` so both `il2cpp` and `dn2cpp` backends link cleanly.

## Setup (`dn2cpp` external checkout)

`dn2cpp` stays external under gitignored `work/dn2cpp/`:

```bash
git clone https://github.com/takuma-komatsu/dn2cpp work/dn2cpp
git -C work/dn2cpp checkout 3b0e312
git -C work/dn2cpp apply ../../tools/dn2cpp-radical/dn2cpp-radical.patch
```

`build.py` finds the checkout through `--dn2cpp`, `RADICAL_DN2CPP_ROOT`, or the nearest `work/dn2cpp` that is pinned (below). `vita.py --dn2cpp` and ports' scripts such as Rubinite's `recovered/bench_vpk.py` take it explicitly or through `RADICAL_DN2CPP_ROOT`.

**The pin.** A build uses only `3b0e312` with exactly this patch applied: `vita.dn2cpp_source` compares the checkout's git tree (tracked files and untracked ones git doesn't ignore, read through an index of its own) with `3b0e312` + the patch, and refuses any other checkout, naming the files that differ and the commands that fix it. The transpile (`il2cpp` stage, PC and Vita), the transpiler's provenance and the Vita `vpk` stage all check it. A clean `3b0e312` with no patch (what a fresh T3 worktree's `work/dn2cpp` is) doesn't compile for ARMv7: `__int128` in `dn2cpp_system_decimal.cpp` and `dn2cpp_system_math.cpp`, and `std::aligned_alloc` in `dn2cpp_gc.cpp`. Set `RADICAL_DN2CPP_UNPINNED=1` to build a checkout as it is, for example while working on the patch. The build is then recorded as unpinned.

**The fingerprint.** The `vpk` stage records `toolchain.dn2cpp` as `vita.dn2cpp_fingerprint`, a SHA-256 over the base commit, the patch's SHA-256, the checkout's git tree, whether it was pinned, and the content digest of the runtime files sent to the build host. It also records those values in `vita_build.dn2cpp_source`. The build host's read-only copy is still named by the content digest (`/opt/vita3k/radical/dn2cpp-v2-<content[:16]>`). It is checked against that digest when it is published, and each build looks it up by its own checkout's digest. So a build can't use a tree on the build host other than the one it records, and every record names a source that can be rebuilt from `main`.

## Verified Results

### 1. PC Bridge Test (`tests/dn2cpp/test_dn2cpp_bridge.py`)
Compiles `tests/dn2cpp/UnityBridgeTest.cs` (`UnityEngine.Object` with `m_CachedPtr`, `MonoBehaviour`, `[SerializeField]`, `MethodImplOptions.InternalCall`, `List`, `Dictionary`, LINQ, closures, `try/catch/finally`, managed exception throw), transpiles with `tools/dn2cpp-radical`, compiles into `GameAssembly.dll` with MinGW GCC 15.2 + upstream `bdwgc 8.2.8`, and loads it through Radical's real `il2cpp::load`:

```
DN2CPP_RADICAL_HOST_TEST_OK ret=1183 report=Awake:42 exc=System.InvalidOperationException: boom-from-managed
ALL DN2CPP BRIDGE CHECKS PASSED!
```

### 2. Real Game Boot on PC (Terminator 2D: NO FATE — 3,050 frames into Level 1)
Transpiled all 41 recovered assemblies of Terminator 2D: NO FATE (`Assembly-CSharp.dll`, `InControl.dll`, 36 `UnityEngine.*` modules, BCL):
- **Transpile:** 129 assemblies, 20,639 types, 6,887 reachable methods → `generated.cpp` + 95 split TUs, **0 gaps, 0 dangling symbols, 0 user reflection misses**.
- **Build:** 100/100 C++17 TUs compiled and linked into a 38 MiB `GameAssembly.dll` (MinGW GCC 15.2 + upstream MIT `bdwgc 8.2.8`).
- **Run (`build/radical.exe --game-assembly ... --frames 3050`, `RADICAL_FIXED_DT=1`, `t2d-level1-pause.txt`):**
  - Booted cleanly through Reef Entertainment & Bitmap Bureau splash screens → Title Screen → Story Mode → Level 1 (Desert Town) gameplay (walk, shoot, jump) → Pause Menu.
  - 77 implemented icalls bound (`Radical.QuadBatch`, `Radical.TexturePack`, `Radical.Runtime`, Unity rendering/audio/input/resources), **0 stub icalls hit**, 1,018 live objects (930 `AudioClip`s, 32 `AudioSource`s, 13 `Texture2D`s, 4 `Shader`s, 4 `RenderTexture`s).
  - Frame work time: **p50 0.17 ms, p90 0.26 ms, p99 0.54 ms** (3,289 fps uncapped), GC heap 39.4 MiB (11.2 MiB used), 60 audio voices with 0 underruns.

### 3. PS Vita ARMv7 Cross-Compile & Vita3K Run (`tools/dn2cpp-radical/build_vita_test.sh`)
Cross-compiled `dn2cpp_vita_runtime` + `dn2cpp_vita_gc` (upstream MIT `bdwgc 8.2.8` + `il2cpp-vita/gc/vita_platform.inc`) + `UnityBridgeTest` with `vitasdk/vitasdk` (`arm-vita-eabi-g++`) into a safe PS Vita `.vpk` (`757 KB` VPK, `772 KB` `eboot.bin`, `.text` = `398 KB`), and ran it headless in Vita3K via `tools/vita-il2cpp/emu.sh`:

```
HOST radical dn2cpp Vita test host, built Dec  2 2026 14:36:14
VITA_DN2CPP: il2cpp_init start
VITA_DN2CPP: il2cpp_init ok
VITA_DN2CPP: m_CachedPtr=4 hp=8 sizeof(void*)=4
VITA_DN2CPP_OK ret=1195 report=Awake:42 icalls=2 heap=65536 used=12288 exc=System.InvalidOperationException: boom-from-managed
PASS
```

### 4. Full Zero-Unity PS Vita Game VPK (Terminator 2D: NO FATE — 3,850 frames)
Built with `tools/dn2cpp-radical/build_vita_game.sh` (`RADICAL_AOT_BACKEND=dn2cpp`, `vitasdk/vitasdk`, `-O2`, 0 errors) into an `11.15 MiB` safe extended-memory `.vpk` (`eboot.bin` = `11.87 MiB`, `.text` = `7.48 MiB`, `.rodata` = `16.16 MiB`, `.bss` = `4.40 MiB`) containing **zero Unity `libil2cpp` and zero `global-metadata.dat`**.

- **Vita3K (`green`, `t2d-vita-level1.txt`, 3,850 frames):**
  - `RESULT exit 0` in `67.1 s`; rendered Title Screen (`shot-850`), Level 1 Desert Town gameplay (`shot-3200`), and Pause Menu (`shot-3750`) cleanly at `960x544`.
  - GC heap `14.3 MiB` (`10.1 MiB` used, 4 collections, 0 retries), C heap `52.9 MiB` (`135.5 MiB` user RAM free), `167,780` GXM draws (`35.1 MiB` CDRAM peak), `184` texture-pack pages (`0` evictions), `2,916,864` `sceAudioOut` frames (`0` underruns), save files persisted (`Terminator_SaveStats.dat`, `Terminator_SaveSettings.dat`).
- **Physical PS Vita Console (`192.168.1.139`, `t2d-vita-level1.txt`, 3,850 frames):**
  - `RESULT exit 0` in `70.7 s` (`app=60.0` FPS on every hardware telemetry sample; `work p50 16.50 / p90 16.55 / p99 17.00 ms` across frames 10–3849).
  - GC heap `14.3 MiB` (`13.5 MiB` used, `14.7 MiB` total allocated, 4 collections total / 1 during frames 10–3849, 0 retries), C heap `56.5 MiB` peak used (`88.0 MiB` kernel user RAM free), GXM `34.8 MiB` peak CDRAM (`26.0 MiB` free) and `10.0 MiB` peak LPDDR across `165,299` draws (`15,408` scenes), `182` texture-pack page loads (`31.1 MiB` peak of `64.0 MiB` budget, `0` evictions), `2,818` audio mixer blocks (`125` voices, `0` underruns), saves persisted (`Terminator_SaveStats.dat`, `Terminator_SaveSettings.dat`).

### 5. Reproduced from `main` (2026-12-04)
A dn2cpp checkout made from `3b0e312` plus this patch (`vita.dn2cpp_source`: tree `f818e459`, patch SHA-256 `6c26dd64…`; the runtime files' content digest is `d1610c3e…`, `toolchain.dn2cpp` `b3546315…`), with #91 and #92 (relocation packer) in:
- **T2D dn2cpp `TNFR00001`** (t2d-radical main, `scripts/vita/build.py --backend dn2cpp`): built on `green`, relpack 16.57 → 2.88 MiB. Vita3K (2,400 frames, `RADICAL_FIXED_DT=1`): `RESULT exit 0`, title menu drawn.
- **Rubinite bench `RUBI00002`** (rubinite-radical main, `recovered/bench_vpk.py`): built, relpack 3.25 → 0.27 MiB. Vita3K: `RESULT exit 0`, `RUB_BENCH_DONE checks=PASS`.
- The ARMv7 compile failures came from an **unpatched** `3b0e312` (a fresh worktree's `work/dn2cpp`, also published to `green` as `dn2cpp-v2-ad589bce…`): `__int128` in `dn2cpp_system_decimal.cpp` and `dn2cpp_system_math.cpp`, and `std::aligned_alloc` in `dn2cpp_gc.cpp`. The committed patch compiles cleanly. The pin (Setup, above) now refuses such a checkout.
