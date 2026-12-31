# Clean-Room IL-to-C++17 AOT Runtime (`dn2cpp` + Radical Bridge)

`dn2cpp` is Radical's only PS Vita AOT backend (`build.py --arch armv7` refuses `--backend il2cpp`) and also builds Windows x64 `GameAssembly.dll`, [Linux x64 `GameAssembly.so`](linux.md) (`--arch linux-x64`), and experimental [Nintendo Switch ARM64](switch.md) (`--arch switch-arm64`). Built on MIT [`takuma-komatsu/dn2cpp`](https://github.com/takuma-komatsu/dn2cpp) and upstream MIT `bdwgc 8.2.8` with zero Unity `libil2cpp` or `global-metadata.dat`.

## Architecture

1. **Engine hooks (`runtime/scripting/`):** `il2cpp_array_data_ptr()` supports `dn2cpp`'s specialized array layouts alongside IL2CPP; `managed::object_header_size()` reads `System.Object`'s instance size (`sizeof(void*)` in `dn2cpp`, `2 * sizeof(void*)` in IL2CPP).
2. **Radical backend (`tools/dn2cpp-radical/`):**
   - `RadicalCallIntrinsics.cs`: lowers non-CoreLib `InternalCall` methods to cached `dn2cpp_radical_resolve_icall("FullType::Method(ParamTypes)")`.
   - `RadicalBackend.cs`: sets `dn2cpp_radical.h`, seeds Unity engine types/lifecycle hooks and `[SerializeField]`/`[SerializeReference]` metadata, emits `Radical{Assembly,Class,Field,Method}Desc` tables, roots parameterless constructors of reachable `[Serializable]` types (with closed-generic canon fallback), roots `EngineCalledMethods.cs` + game `[RequiredByNativeCode]` + `--preserve-list`, preserves UnityEvent persistent calls (`--persistent-calls` via `tools/recovered/persistent_calls.py`) and serialized scene engine classes (`--engine-classes` via `tools/recovered/engine_classes.py`), cuts `XmlDownloadManager.GetNonFileStreamAsync`, and strips unused Unity 6000 `UnityEngine.UIElements` interop unless `--keep-ui-toolkit` / `keep_ui_toolkit: true`.
   - `--trim-reflection` (`build.py --dn2cpp-trim-reflection`): enables `ReflectionTrimLevel.Conservative`, trims unused `UnityEngine.*Module` tables, pools metadata pointers, and omits `itfmethods_` (saving ~4 MiB on large Vita builds; leave off for `--probe` / `RADICAL_ICALL_TRACE`).
   - Invokers support by-ref parameters and boxed/unboxed value-type receivers; missing invokers raise `ExecutionEngineException` (skippable via `radical_method_invokable`). Stack traces resolve lazily from `.pdata` on Windows (empty on Vita).
3. **C ABI bridge & Vita layer (`runtime/dn2cpp/`):**
   - `dn2cpp_radical.{h,cpp}`: implements `RADICAL_IL2CPP_FUNCTIONS` with hashed `il2cpp_class_from_name`; dynamic on PC/Linux, statically linked into Vita `eboot.bin` (`hosts/vita/il2cpp_static.cpp`).
   - `dn2cpp_pal_vita.cpp` & `dn2cpp_win32_vita_shim.cpp` (`win32_shim_logic.h`): implements `dn2cpp_pal_*` and Windows `.NET 11` CoreLib file/dir/time/RNG/crypto P/Invokes over `vitasdk` `sceIo*` (atomic replace + `.radical-replace*` recovery).
   - `dn2cpp_vita_gc.c` & `dn2cpp_vita.cmake`: builds `bdwgc 8.2.8` + `runtime/dn2cpp/gc/vita_platform.inc` ([vita-gc.md](vita-gc.md)) and compiles generated C++ with `-g0` (avoiding 32-bit ELF `e_shoff` overflow while keeping engine `-g` and `.symtab`).
   - `runtime/player/bench.{h,cpp}` (`RADICAL_BENCH_ENTRY=Namespace.Class::Method`): runs a static 0-arg managed microbenchmark without scene loading.
4. **`tools/dn2cpp-radical/dn2cpp-radical.patch`:** Minimal patch over pinned upstream `DN2CPP_BASE` (`8e7cffa` in `tools/recovered/vita.py`) adding Vita `memalign`/`dn2cpp_roots` static root section, `dn2cpp_set_diag_sink` array-mismatch diagnostics, Vita `ux0:`/`app0:` Windows-syntax `Path` intrinsics, 32-bit ARM `!__SIZEOF_INT128__` fallbacks, recovered Mono-inlined BCL helpers, mscorlib-facade & `UnityEngine` module forwarding, indexed `Type.GetType` and stack-trace lookup, fast `MANUAL_VDB` dirty-page bitmap scan, `--float-semantics mono`, and non-escaping box elision.

## Float semantics (`--float-semantics mono`)

Unity's Windows Mono player runs with `-O=-float32` (evaluating float32 stack intermediates as double, rounding on stores/args/returns/boxes/`conv.r4`), whereas IL2CPP and `dn2cpp`'s default `ieee32` round every op to float32. Pass `build.py --dn2cpp-float-semantics mono` for PC parity runs against Mono games (refused for `--arch armv7` unless `RADICAL_VITA_MONO_FLOATS_MEASURE=1`; tested by ctest `float_semantics`).

## Setup and updating the `dn2cpp` pin

Keep `dn2cpp` external in gitignored `work/dn2cpp/`:

```bash
git clone https://github.com/takuma-komatsu/dn2cpp work/dn2cpp
git -C work/dn2cpp checkout 8e7cffa
git -C work/dn2cpp apply ../../tools/dn2cpp-radical/dn2cpp-radical.patch
```

`build.py` locates it via `--dn2cpp`, `RADICAL_DN2CPP_ROOT`, or nearest pinned `work/dn2cpp` (`vita.py` takes `--dn2cpp` explicitly). Every transpile and Vita VPK checks exact `DN2CPP_BASE` + patch tree match (`RADICAL_DN2CPP_UNPINNED=1` while iterating on the patch) and fingerprints `toolchain.dn2cpp` (`<root>/radical/dn2cpp-v2-<digest[:16]>` on the Vita host).

**To bump the pin (one PR, zero behaviour change):**
1. Create a separate `work/dn2cpp` worktree in your Radical worktree (never modify the main checkout's `work/dn2cpp`), commit the current patch on the old base, and `git rebase <target>`.
2. Drop hunks covered upstream, regenerate `tools/dn2cpp-radical/dn2cpp-radical.patch`, update `DN2CPP_BASE` in `tools/recovered/vita.py`, and re-apply cleanly (`pinned: True`).
3. Rebuild `tools/dn2cpp-radical/RadicalDn2Cpp.csproj -c Release -p:Dn2CppRoot=<checkout>` and the [conformance assemblies](conformance.md) with the new pin. Run `python -I tools/test.py` and `ctest --test-dir build-test -L contract --output-on-failure`. Check that `dn2cpp_bridge`, `native_invokers` and `float_semantics` ran.

## Verification and PC build caching

- **PC bridge:** `ctest --test-dir build -R "^dn2cpp_bridge$" --output-on-failure` (or `python -I tests/dn2cpp/test_dn2cpp_bridge.py`).
- **Vita ARMv7 bridge:** `bash tools/dn2cpp-radical/build_vita_test.sh` + `bash tools/recovered/vita_emu.sh --probes --results radical-il2cpp-test --vpk <vpk> --out <out>`.
- **PC compilation:** Parallel at idle priority (`RADICAL_BUILD_JOBS`, `RADICAL_BUILD_PRIORITY=below_normal|normal`, `--dn2cpp-opt` / `RADICAL_DN2CPP_OPT`), precompiled `generated.h` (`RADICAL_DN2CPP_PCH=0` disables), and content-addressed shared object cache (`tools/recovered/objcache.py`: `RADICAL_OBJ_CACHE` / `obj_cache`, default `%LOCALAPPDATA%\radical\cache`, `RADICAL_OBJ_CACHE_GB` default 20 GiB).
