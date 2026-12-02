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
- **`dn2cpp-radical.patch`:** Minimal patch (`10 files, +238/-10 lines`) against `takuma-komatsu/dn2cpp` commit `3b0e312` adding:
  - MinGW GCC Windows (`_aligned_malloc`) & PS Vita newlib (`memalign`) allocator guards in `dn2cpp_gc.cpp`.
  - 32-bit ARM (`!__SIZEOF_INT128__`) fallbacks in `dn2cpp_system_decimal.cpp` and `dn2cpp_system_math.cpp`.
  - Mono-inlined BCL helpers recovered from IL2CPP games (`Array.IndexOfImpl<T>`, `Thread.CurrentCulture`, `Random.GenerateSeed`, `SpanHelpers.SequenceEqual`, `Number.FormatInt32`, `Exception.Init`, `CompareInfo.IndexOfOrdinal`, `OrdinalCaseSensitiveComparer`, `Decimal` fields, `String._firstChar`, `System.RuntimeFieldHandle`).
  - `CppEmitter.HasEmittedStruct` / `HasEmittedLayout` internal queries for `RadicalBackend`.

### 3. Radical ↔ `dn2cpp` C ABI Bridge & PS Vita Layer (`runtime/dn2cpp/`)
- **`dn2cpp_radical.h` & `dn2cpp_radical.cpp`:** Implements all functions in `RADICAL_IL2CPP_FUNCTIONS` (`runtime/scripting/il2cpp_api.h`) over `dn2cpp`'s runtime, reflection tables, and upstream MIT Boehm GC (`bdwgc 8.2.8`). Builds as either a Windows `GameAssembly.dll` (loaded directly by `radical.exe` via `il2cpp::load`) or a static library linked into PS Vita `eboot.bin`.
- **`dn2cpp_pal_vita.cpp`:** Implements all 26 `dn2cpp_pal_*` functions declared in `dn2cpp/runtime/core/platform/dn2cpp_pal.h` (plus `PlatformNotSupportedException` mmap stubs) over `vitasdk` (`sceIo*`, `sceClibPrintf`, newlib).
- **`dn2cpp_vita_gc.c` & `dn2cpp_vita.cmake`:** Builds upstream MIT `bdwgc 8.2.8` paired with `il2cpp-vita/gc/vita_platform.inc` (`SCE_KERNEL_THREAD_ATTR_VM` stop-the-world + `sceKernelAllocMemBlock` arena), `dn2cpp_vita_runtime`, and `radical_dn2cpp_generated(<target> <dir>)` — completely free of Unity's `libil2cpp`.

## Setup (`dn2cpp` external checkout)

`dn2cpp` stays external under gitignored `work/dn2cpp/`:

```bash
git clone https://github.com/takuma-komatsu/dn2cpp work/dn2cpp
git -C work/dn2cpp checkout 3b0e312
git -C work/dn2cpp apply ../../tools/dn2cpp-radical/dn2cpp-radical.patch
```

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
