# Clean-Room IL-to-C++17 AOT Runtime & Compiler (`dn2cpp` + Radical Bridge)

`dn2cpp` is Radical's only PS Vita AOT backend (it replaced the retired Unity `il2cpp` + `libil2cpp` Vita track; `build.py --arch armv7` refuses `--backend il2cpp`) and also builds Windows x64 `GameAssembly.dll` packages on PC. It is an open-source MIT replacement for Unity's proprietary `il2cpp.exe`, `libil2cpp`, and `UnityLinker.exe`, built on [`takuma-komatsu/dn2cpp`](https://github.com/takuma-komatsu/dn2cpp) (MIT) and upstream MIT Boehm GC (`bdwgc 8.2.8`) with a dedicated Radical backend (`tools/dn2cpp-radical/`), C ABI bridge (`runtime/dn2cpp/`), and PS Vita PAL + CMake module (`runtime/dn2cpp/dn2cpp_pal_vita.cpp`, `dn2cpp_vita.cmake`).

## Architecture

### 1. Radical Engine Hooks
- **`runtime/scripting/il2cpp_api.h` & `runtime/scripting/managed.cpp`:**
  - Adds optional export `il2cpp_array_data_ptr(Il2CppArray*)` so `managed::array_data()` works seamlessly with both Unity's shipped `GameAssembly.dll` (fixed array header) and `dn2cpp`'s specialized array layouts (`Dn2CppArrayI4`, `Dn2CppArrayRef`, `Dn2CppArrayN`, `Dn2CppMDArray`).
  - Adds `managed::object_header_size()` (reading `System.Object`'s instance size instead of hardcoding `2 * sizeof(void*)`), used by `runtime/bindings/texture.cpp`, `runtime/scripting/icalls.cpp`, and `runtime/scripting/trace.cpp` so value-type field offset adjustments match both IL2CPP (`2 * sizeof(void*)`) and `dn2cpp` (`sizeof(void*)`).

### 2. Radical Backend for `dn2cpp` (`tools/dn2cpp-radical/`)
A standalone `.csproj` (`RadicalDn2Cpp.csproj`) targeting `Dn2Cpp.Transpiler` via its `InternalsVisibleTo("dn2cpp")` seam:

- **`RadicalCallIntrinsics.cs` (`ICallIntrinsics`):** Intercepts every `MethodImplAttributes.InternalCall` declared in non-CoreLib assemblies (`UnityEngine.*`, `Assembly-CSharp`, `Radical.*`, etc.) and emits a cached indirect call through `dn2cpp_radical_resolve_icall("FullType::Method(ParamTypes)")`, matching Radical's `managed::method_full_name()`.
- **`RadicalBackend.cs` (`IEmitBackend`):**
  - Sets `RuntimeHeader` to `"dn2cpp_radical.h"`.
  - Seeds externally allocated Unity engine classes (`UnityEngine.Object`, `GameObject`, `Component`, `Transform`, `Behaviour`, `MonoBehaviour`, `Camera`, etc.) and Unity lifecycle hooks (`Awake`, `Start`, `Update`, `FixedUpdate`, `LateUpdate`, `OnPreRender`, `OnRenderImage`, etc.).
  - Preserves field custom attributes (`[SerializeField]`, `[SerializeReference]`) and emits stub `Dn2CppTypeInfo` descriptors for static/uninstantiated `UnityEngine.*` classes (`QualitySettings`, `Time`, `SerializeField`, etc.).
  - Emits static metadata tables (`RadicalAssemblyDesc`, `RadicalClassDesc`, `RadicalFieldDesc` with exact `__builtin_offsetof`, `RadicalMethodDesc` with typed `il2cpp_runtime_invoke` invokers) and `dn2cpp_radical_bootstrap_generated()`.
  - Always keeps a class-table entry for every class a game class's serialized fields reach (transitively, with base classes) and for every `UnityEngine` class the runtime looks up by name (`assets::engine_class_name`, `managed::init`, the probes), so `managed_fields` never meets a serialized field type it can't size. If it does, the read stops at that field with one logged error per type (a primitive, `string` or `List<T>` included); only BCL types Unity never serializes (`DateTime`, `Dictionary`, delegates) are left out of the field plan.
  - `--trim-reflection` (`build.py --dn2cpp-trim-reflection`) also trims Radical's tables: `UnityEngine.*Module` classes keep only emitted icalls, engine init and the classes above, and method tables keep only what the runtime invokes by name. Without it every method stays listed, which `--probe`, `RADICAL_RENDER_PROBE` and `RADICAL_ICALL_TRACE` need. Optional on PC and smaller games; recommended for Vita builds of large games to reduce binary and relocation size.
- **`dn2cpp-radical.patch`:** Minimal patch against `takuma-komatsu/dn2cpp` commit `3b0e312` adding:
  - MinGW GCC Windows (`_aligned_malloc`) & PS Vita newlib (`memalign`) allocator guards, plus `#ifdef __vita__` `GC_add_roots(__data_start, _end)` root registration so C# static fields in `.bss` stay live across Boehm GC collections under `GC_DONT_REGISTER_MAIN_STATIC_DATA=1` in `dn2cpp_gc.cpp`.
  - PS Vita path handling in `dn2cpp_system_io.cpp`: device prefixes (`ux0:`, `app0:`, `ur0:`, `uma0:`) root a path the way a drive does on Windows, and the `System.IO.Path` intrinsics (`GetFileName`, `GetDirectoryName`, `GetExtension`, `GetFileNameWithoutExtension`, `Combine`, `IsPathRooted`) take Windows path syntax (`\` and `/` both separate, `\` joins), because the Vita runs the Windows CoreLib, whose `Directory.GetFiles` and `Path.Join` give `dir\file`. Linux, macOS and wasm keep the POSIX `/`-only syntax of the Unix CoreLib. `GetFileName("C:foo")` is `foo` on Windows too, as in .NET.
  - 32-bit ARM (`!__SIZEOF_INT128__`) fallbacks in `dn2cpp_system_decimal.cpp` and `dn2cpp_system_math.cpp`.
  - Mono-inlined BCL helpers recovered from IL2CPP games (`Array.IndexOfImpl<T>`, `Thread.CurrentCulture`, `Random.GenerateSeed`, `SpanHelpers.SequenceEqual`, `Number.FormatInt32`, `Exception.Init`, `CompareInfo.IndexOfOrdinal`, `OrdinalCaseSensitiveComparer`, `Decimal` fields, `String._firstChar`, `System.RuntimeFieldHandle`).
  - `CppEmitter.HasEmittedStruct` / `HasEmittedLayout` internal queries for `RadicalBackend`.
  - Unity 6 Mono game coverage: `TextInfo.ToTitleCase` (.NET's word walk over invariant casing, with a supplementary-plane `UnicodeCategory` table generated from .NET), `CultureInfo.DefaultThreadCurrent{,UI}Culture`, sub-word `Equals(T)` (`Char`/`Byte`/`SByte`/`Int16`/`UInt16`), `Exception.TargetSite`/`HelpLink`; devirtualized `constrained.` calls on value types honouring bounded (cut) methods; and the `sizeof` opcode forcing layout of structs named nowhere else (`UnsafeUtility.SizeOf<AlignOfHelper<T>>`).

### 3. Radical ↔ `dn2cpp` C ABI Bridge & PS Vita Layer (`runtime/dn2cpp/`)
- **`dn2cpp_radical.h` & `dn2cpp_radical.cpp`:** Implements all functions in `RADICAL_IL2CPP_FUNCTIONS` (`runtime/scripting/il2cpp_api.h`) over `dn2cpp`'s runtime, reflection tables, and upstream MIT Boehm GC (`bdwgc 8.2.8`). Builds as either a Windows `GameAssembly.dll` (loaded directly by `radical.exe` via `il2cpp::load`) or a static library linked into PS Vita `eboot.bin`.
  - `build_tables` registers CoreLib's built-in types (the primitives, `String`, `Object`, `Type`) under their names before it wires any field or method type. Array and pointer type descriptors carry no type info, only a name and an element descriptor; their element class comes from the element descriptor, never from a by-name placeholder.
- **`dn2cpp_pal_vita.cpp`:** Implements all 26 `dn2cpp_pal_*` functions declared in `dn2cpp/runtime/core/platform/dn2cpp_pal.h` (plus `PlatformNotSupportedException` mmap stubs) over `vitasdk` (`sceIo*`, `sceClibPrintf`, newlib).
- **`dn2cpp_win32_vita_shim.cpp`:** Bridges Windows .NET 11 CoreLib P/Invokes (`CreateFileW`, `ReadFile`, `WriteFile`, `FlushFileBuffers`, `CloseHandle`, `DeleteFileW`, `GetFileInformationByHandleEx`, `SetFileInformationByHandle`, `NtQueryInformationFile`, `GetFullPathNameW`, `QueryPerformanceCounter`, `LocalAlloc`, directory/enumeration APIs `CreateDirectoryW`/`RemoveDirectoryW`/`GetFileAttributesExW`/`MoveFileExW`/`ReplaceFileW`/`FindFirstFileExW`/`FindNextFileW`/`FindClose`/`NtCreateFile`/`NtQueryDirectoryFile`, `RtlGetVersion`, `CoCreateGuid`, `BCryptGenRandom` via `sceKernelGetRandomNumber`, and `BCrypt*` crypto stubs) to `vitasdk` `sceIo*` and `sceKernelGetProcessTimeWide()`, so a single C++ transpile emitted on a Windows host compiles and persists saves (`ux0:data/radical/...`) directly on PS Vita. Every call leaves the Win32 code in both `GetLastError()` and `errno`, since `dn2cpp_pinvoke_capture_last_error` reads `errno` off Windows. Directory handles (`CreateFileW` with `FILE_FLAG_BACKUP_SEMANTICS`, `NtCreateFile`) feed CoreLib's `FileSystemEnumerator`. The platform-independent parts (`win32_shim_logic.h`) are unit-tested on PC by `tests/core/win32_shim_logic_test.cpp`.
- **`dn2cpp_vita_gc.c` & `dn2cpp_vita.cmake`:** Builds upstream MIT `bdwgc 8.2.8` paired with `runtime/dn2cpp/gc/vita_platform.inc` (`SCE_KERNEL_THREAD_ATTR_VM` stop-the-world + `sceKernelAllocMemBlock` arena; [vita-gc.md](vita-gc.md)), `dn2cpp_vita_runtime`, and `radical_dn2cpp_generated(<target> <dir>)` (compiling generated C++ with `-g0` so large games don't overflow `vita-elf-create`'s 32-bit ELF `e_shoff`, while keeping `-g` on the engine/runtime and `.symtab` for all generated methods) — completely free of Unity's `libil2cpp`.
- **`runtime/player/bench.{h,cpp}` (`RADICAL_BENCH_ENTRY`):** Generic microbenchmark entrypoint hook (`RADICAL_BENCH_ENTRY=Namespace.Class::Method`) supported on both PC (`hosts/pc/main.cpp`) and PS Vita (`hosts/vita/game_main.cpp`, `tools/vita-console/run.py`, `tools/recovered/vita_emu.sh`) that initializes the managed runtime and icalls, skips scene/asset loading, invokes the named static 0-arg managed method, writes `icall-report.txt`, logs memory/GC telemetry, and exits.
- **`hosts/vita/game.cmake` (`RADICAL_AOT_BACKEND=dn2cpp`) & `tools/dn2cpp-radical/build_vita_game.sh`:** Builds full extended-memory (`ATTRIBUTE2=12`) safe PS Vita game `.vpk` packages directly from `dn2cpp`-generated C++ with zero `libil2cpp` and zero `global-metadata.dat`, using `tools/vita/relpack` to pack ARMv7 relocation tables ([vita-game.md](vita-game.md), "Packed relocations"). Optional IL2CPP bridge exports (`required == false`) are declared `__attribute__((weak))` in `hosts/vita/il2cpp_static.cpp`.

## Setup (`dn2cpp` external checkout)

`dn2cpp` stays external under gitignored `work/dn2cpp/`:

```bash
git clone https://github.com/takuma-komatsu/dn2cpp work/dn2cpp
git -C work/dn2cpp checkout 3b0e312
git -C work/dn2cpp apply ../../tools/dn2cpp-radical/dn2cpp-radical.patch
```

`build.py` finds the checkout through `--dn2cpp`, `RADICAL_DN2CPP_ROOT`, or the nearest `work/dn2cpp` that is pinned (below), and hands it to the `vpk` stage. `RADICAL_DN2CPP_ROOT` is read by `build.py` only: `vita.py` takes the checkout as `--dn2cpp` (required on its command line) or as `build()`'s argument. Port build scripts pass `--dn2cpp` or set `RADICAL_DN2CPP_ROOT` for `build.py`.

**The pin.** A build uses only `3b0e312` with exactly this patch applied: `vita.dn2cpp_source` compares the checkout's git tree (tracked files and untracked ones git doesn't ignore, read through an index of its own) with `3b0e312` + the patch, and refuses any other checkout, naming the files that differ and the commands that fix it. The transpile (`il2cpp` stage, PC and Vita), the transpiler's provenance, and the Vita `vpk` stage all check it. An unpatched `3b0e312` checkout does not compile for ARMv7 (`__int128` in `dn2cpp_system_decimal.cpp` / `dn2cpp_system_math.cpp` and `std::aligned_alloc` in `dn2cpp_gc.cpp`). Set `RADICAL_DN2CPP_UNPINNED=1` while iterating on the patch itself; such builds are recorded as unpinned.

**The fingerprint.** The `vpk` stage records `toolchain.dn2cpp` as `vita.dn2cpp_fingerprint`, a SHA-256 over the base commit, the patch's SHA-256, the checkout's git tree, whether it was pinned, and the content digest of the runtime files sent to the build host. It also records those values in `vita_build.dn2cpp_source`. The build host's read-only copy is named by content digest (`/opt/vita3k/radical/dn2cpp-v2-<content[:16]>`), checked on publish, and looked up by digest so every build record names a reproducible source tree.

## Verification

Radical ships two game-agnostic synthetic tests for the `dn2cpp` bridge, plus pipeline tests:

1. **PC Bridge Test (`tests/dn2cpp/test_dn2cpp_bridge.py`):**
   Compiles `tests/dn2cpp/UnityBridgeTest.cs` (`UnityEngine.Object` with `m_CachedPtr`, `MonoBehaviour`, `[SerializeField]`, `MethodImplOptions.InternalCall`, `List`, `Dictionary`, LINQ, closures, `try/catch/finally`, managed exception throw), transpiles with `tools/dn2cpp-radical`, builds `GameAssembly.dll` with MinGW GCC 15.2 + upstream `bdwgc 8.2.8`, and runs it through Radical's real `il2cpp::load`:
   ```
   python -I tests/dn2cpp/test_dn2cpp_bridge.py
   ```
   Expected output ends with `DN2CPP_RADICAL_HOST_TEST_OK ...` and `ALL DN2CPP BRIDGE CHECKS PASSED!`.

2. **PS Vita ARMv7 Bridge VPK (`tools/dn2cpp-radical/build_vita_test.sh`):**
   Cross-compiles `dn2cpp_vita_runtime` + `dn2cpp_vita_gc` + `UnityBridgeTest` with `vitasdk/vitasdk` (`arm-vita-eabi-g++`) into a safe PS Vita `.vpk`, runnable headless in Vita3K with Radical's one Vita3K runner, `bash tools/recovered/vita_emu.sh --probes --results radical-il2cpp-test --vpk <work>/out/radical_il2cpp_test.vpk --out <work>/emu` (`tools/vita-engine/emu.sh` is a thin wrapper over the same runner for the engine probe VPK). Expected output ends with `VITA_DN2CPP_OK ...` and `PASS`.

3. **Full game builds (`--backend dn2cpp`):**
   Run `tools/recovered/build.py --pack <pack> --work <dir> --backend dn2cpp` (for PC x64, or add `--arch armv7` for a zero-Unity PS Vita VPK), verify `RESULT exit 0`, `icall-report.txt` and `frames.tsv` (via `tools/frames.py`). The relocation packer's stats, `radical_vita_game.relpack.json`, stay in the build folder on `green`; the `vpk` stage downloads only the VPK, link map, `size.txt` and the build logs. Per-game build digests, frame-time telemetry, and hardware run logs live in each game port repository's `docs/` (for example, `t2d-radical/docs/` and `rubinite-radical/docs/`).
