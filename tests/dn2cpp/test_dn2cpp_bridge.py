"""End-to-end verification of Radical's dn2cpp AOT backend + il2cpp_api.h C ABI bridge.

Compiles tests/dn2cpp/UnityBridgeTest.cs -> transpiles with tools/dn2cpp-radical ->
builds a real Windows GameAssembly.dll with MinGW GCC + upstream MIT bdwgc ->
loads it through Radical's real runtime/scripting/il2cpp_api.cpp in host_test.exe.
"""
import argparse
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "recovered"))
sys.path.insert(0, str(ROOT / "tests" / "dn2cpp"))
import build  # noqa: E402
import vita  # noqa: E402
from native_invokers_test import (  # noqa: E402
    CSC_TIMEOUT, SKIP, TRANSPILE_TIMEOUT, Fail, cached_cli, clean_env, framework_csc, run, source_fingerprint,
)


def main():
    ap = argparse.ArgumentParser()
    ap.set_defaults(arch="x64", config="Release", backend="dn2cpp")
    ap.add_argument("--dn2cpp", type=Path, help="Path to the pinned, patched dn2cpp checkout")
    ap.add_argument("--dotnet", type=Path, help="Path to .NET 11 dotnet.exe")
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "dn2cpp-bridge-test")
    ap.add_argument("--runtime-build", type=Path, help="Optional reusable dn2cpp runtime build directory")
    args = ap.parse_args()

    csc = framework_csc()
    if os.name != "nt" or not csc:
        print("SKIP: requires Windows with .NET Framework csc.exe")
        return SKIP
    for tool in ("git", "powershell.exe", "cmake", "ninja", "gcc", "g++"):
        if not shutil.which(tool):
            print(f"SKIP: no {tool}")
            return SKIP
    p = build.Paths(args)
    if not p.dn2cpp:
        print("SKIP: no dn2cpp checkout (work/dn2cpp, RADICAL_DN2CPP_ROOT)")
        return SKIP
    try:
        source = vita.dn2cpp_source(p.dn2cpp)
        major = build._dn2cpp_target_major(p.dn2cpp_project)
        try:
            fw = build.dotnet_framework_dir(p.dotnet, target_major=major)
        except build.Refused as e:
            print(f"SKIP: {e}")
            return SKIP
        # dotnet_framework_dir falls back to the latest installed runtime when the requested one is absent.
        sdks = run([p.dotnet, "--list-sdks"], "dotnet --list-sdks", 30).stdout
        if not fw.name.startswith(f"{major}.") or not any(int(v) >= major for v in re.findall(r"^(\d+)\.", sdks, re.M)):
            print(f"SKIP: need a .NET {major} runtime and compatible SDK (RADICAL_DOTNET)")
            return SKIP

        work = args.work.resolve()
        work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="run-", dir=work) as tmp:
            # Redirect the referenced dn2cpp projects' obj directories too, away from the shared checkout.
            os.environ["ArtifactsPath"] = str(Path(tmp) / "msbuild")
            fingerprint = source_fingerprint(source, p.dotnet, p.dn2cpp_project)
            cli = cached_cli(work / "dn2cpp-cli", fingerprint, p.dotnet, p.dn2cpp, p.dn2cpp_project)
            check_bridge(p, csc, cli, fw, Path(tmp), args.runtime_build)
    except (Fail, vita.Failed) as e:
        print(f"FAIL: {e}")
        return 1
    return 0


def check_bridge(p, csc, cli, fw, work, runtime_build):
    gen_dir = work / "gen"
    env = clean_env()
    env["DOTNET_PROCESSOR_COUNT"] = "2"

    # 1. Compile UnityBridgeTest.cs with stock Windows csc.exe (mscorlib 4.0)
    test_dll = work / "UnityBridgeTest.dll"
    run([csc, "/nologo", "/target:library", f"/out:{test_dll}", ROOT / "tests" / "dn2cpp" / "UnityBridgeTest.cs"],
        "csc UnityBridgeTest.cs", CSC_TIMEOUT)

    # 1b. Verify the trailing-catch regression methods actually compile to IL whose catch handler(s)
    #     end at ilBytes.Length (1 clause for TrailingCatchLoop & NestedTrailingCatchInTry, 2 for
    #     NestedTrailingCatchInCatch). Otherwise the regression test would stop exercising the bug.
    il_check_ps = (
        "$ErrorActionPreference = 'Stop'; "
        f"Add-Type -LiteralPath '{test_dll.name}'; "
        "$t = [RadicalBridgeTest.GameBehaviour]; "
        "$bf = [System.Reflection.BindingFlags]::NonPublic -bor [System.Reflection.BindingFlags]::Static; "
        "$expect = @{ TrailingCatchLoop = 1; NestedTrailingCatchInCatch = 2; NestedTrailingCatchInTry = 1 }; "
        "foreach ($name in $expect.Keys) { "
        "  $m = $t.GetMethod($name, $bf); if (-not $m) { throw \"missing $name\" }; "
        "  $b = $m.GetMethodBody(); $len = $b.GetILAsByteArray().Length; "
        "  $atEnd = @($b.ExceptionHandlingClauses | Where-Object { ($_.HandlerOffset + $_.HandlerLength) -eq $len }).Count; "
        "  if ($atEnd -ne $expect[$name]) { throw \"$name has $atEnd trailing catch clause(s), expected $($expect[$name]) (ilLen=$len)\" }; "
        "}"
    )
    run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", il_check_ps],
        "verify trailing-catch IL", 60, cwd=work)

    # 2. Transpile against the same CoreLib as tools/recovered/build.py.
    run([p.dotnet, "--fx-version", fw.name, cli, test_dll, "--auto-ref", "--no-ildiet", "-o", gen_dir],
        "transpile UnityBridgeTest.dll", TRANSPILE_TIMEOUT, env=env)

    # 2b. The generated code dirties a reference store's destination BEFORE the store (dn2cpp_gc_write_barrier): a
    # world stop between the two then finds the value still in its temp. A field store into `tN` followed by
    # `dn2cpp_gc_write_barrier((void*)(tN))` is the old order.
    store_re = re.compile(r"\(\s*(t\d+)\s*\)\)->f_\w+ = [^;]+;\s*$")
    barrier_re = re.compile(r"^\s*dn2cpp_gc_write_barrier(?:_if_heap)?\(\(void\*\)\((t\d+)\)\);")
    after = before = 0
    for src in sorted(gen_dir.glob("generated*.cpp")):
        lines = src.read_text(encoding="utf-8", errors="replace").splitlines()
        for i in range(1, len(lines)):
            b = barrier_re.match(lines[i])
            if b:
                s_prev = store_re.search(lines[i - 1])
                if s_prev and s_prev.group(1) == b.group(1):
                    after += 1
                if i + 1 < len(lines):
                    s_next = store_re.search(lines[i + 1])
                    if s_next and s_next.group(1) == b.group(1):
                        before += 1
    if after or not before:
        sys.exit(f"FAIL: {after} field store(s) barriered after the store, {before} before (want 0 and some)")
    print(f"barrier order: {before} field stores dirtied before the store, none after")

    # 2c. Shared per-icall cache slots: no per-callsite static _rad_fn or hardcoded
    #     memory_order_acquire on icall sites; every distinct icallName shares one
    #     _rad_icall_<16hex> BSS definition across all its callsites and uses
    #     load(RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER) + dn2cpp_radical_resolve_icall_slot.
    all_gen_files = [*(gen_dir.glob("generated*.cpp")), *([gen_dir / "generated.h"] if (gen_dir / "generated.h").is_file() else [])]
    all_gen_text = "\n".join(f.read_text(encoding="utf-8", errors="replace") for f in sorted(all_gen_files))
    if "_rad_fn" in all_gen_text:
        sys.exit("FAIL: legacy per-callsite _rad_fn icall cache still emitted")
    if "dn2cpp_radical_resolve_icall(" in all_gen_text:
        sys.exit("FAIL: legacy inline dn2cpp_radical_resolve_icall(...) call still emitted")
    slot_call_re = re.compile(
        r'extern RADICAL_DN2CPP_ICALL_SLOT_VIS std::atomic<void\*> (_rad_icall_[0-9a-f]{16}); '
        r'void\* _rad_p = \1\.load\(RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER\); '
        r'if \(RADICAL_DN2CPP_UNLIKELY\(!_rad_p\)\) _rad_p = dn2cpp_radical_resolve_icall_slot\(&\1, "([^"]+)"\);'
    )
    slot_def_re = re.compile(r'RADICAL_DN2CPP_ICALL_SLOT_VIS std::atomic<void\*> (_rad_icall_[0-9a-f]{16})\{nullptr\};')
    calls_by_icall = {}
    slots_by_icall = {}
    for m in slot_call_re.finditer(all_gen_text):
        slot_sym, icall_name = m.group(1), m.group(2)
        calls_by_icall[icall_name] = calls_by_icall.get(icall_name, 0) + 1
        prev = slots_by_icall.get(icall_name)
        if prev is not None and prev != slot_sym:
            sys.exit(f"FAIL: icall {icall_name} emitted distinct slots {prev} and {slot_sym}")
        slots_by_icall[icall_name] = slot_sym
    slot_defs = {}
    for m in slot_def_re.finditer(all_gen_text):
        slot_sym = m.group(1)
        slot_defs[slot_sym] = slot_defs.get(slot_sym, 0) + 1
    for multi_icall in (
        "UnityEngine.Debug::NativeAdd(System.Int32,System.Int32)",
        "UnityEngine.Debug::NativeLazy(System.Int32)",
        "UnityEngine.Debug::NativeReport(System.String)",
    ):
        if calls_by_icall.get(multi_icall, 0) < 2:
            sys.exit(f"FAIL: expected >= 2 callsites for {multi_icall}, got {calls_by_icall.get(multi_icall, 0)}")
    if "UnityEngine.Debug::NativeMissing(System.Int32)" not in calls_by_icall:
        sys.exit("FAIL: expected UnityEngine.Debug::NativeMissing(System.Int32) callsite")
    for icall_name, slot_sym in slots_by_icall.items():
        if slot_defs.get(slot_sym, 0) != 1:
            sys.exit(f"FAIL: expected exactly 1 BSS definition for {slot_sym} ({icall_name}), got {slot_defs.get(slot_sym, 0)}")
    if set(slot_defs.keys()) != set(slots_by_icall.values()):
        sys.exit("FAIL: mismatch between emitted _rad_icall_* definitions and referenced callsites")
    # Also verify tools/audit_icalls.py extracts every emitted icall from the real generated C++ tree.
    sys.path.insert(0, str(ROOT / "tools"))
    import audit_icalls  # noqa: E402
    audited, _ = audit_icalls.extract_cpp_icalls(gen_dir)
    if set(audited.keys()) != set(calls_by_icall.keys()):
        sys.exit(f"FAIL: audit_icalls mismatch: got {sorted(audited.keys())}, want {sorted(calls_by_icall.keys())}")
    for icall_name, count in calls_by_icall.items():
        if audited[icall_name]["occurrences"] != count:
            sys.exit(f"FAIL: audit_icalls count for {icall_name}: got {audited[icall_name]['occurrences']}, want {count}")
    print(f"shared icall slots: {len(slots_by_icall)} unique slots deduplicated across {sum(calls_by_icall.values())} callsites")

    # 2d. Direct bool0 (direct_kind=2u) and obj0 (direct_kind=3u) on DirectCoroutineProbe without _rad_inv_ thunks,
    #     and non-direct (direct_kind=0u) on value-type StructEnumeratorProbe.
    def _method_row(ti_sym, m_name):
        cm = re.search(r"RadicalClassDesc _rad_cls_([0-9a-f]+(?:_\d+)?) = \{\s*&" + re.escape(ti_sym) + r",", all_gen_text)
        if not cm:
            return None
        tm = re.search(r"static const RadicalMethodDesc _rad_methods_" + re.escape(cm.group(1)) + r"\[\] = \{(.*?)\n\};",
                       all_gen_text, re.S)
        if not tm:
            return None
        pat = re.compile(r'^\s*\{ "' + re.escape(m_name) + r'",')
        for ln in tm.group(1).splitlines():
            if pat.match(ln):
                return ln.strip()
        return None

    for ti_sym, m_name, want_kind, want_direct in (
        ("ti_RadicalBridgeTest_DirectCoroutineProbe", "MoveNext", "2u },", True),
        ("ti_RadicalBridgeTest_DirectCoroutineProbe", "get_Current", "3u },", True),
        ("ti_RadicalBridgeTest_StructEnumeratorProbe", "MoveNext", "0u },", False),
        ("ti_RadicalBridgeTest_StructEnumeratorProbe", "get_Current", "0u },", False),
    ):
        row = _method_row(ti_sym, m_name)
        if not row:
            sys.exit(f"FAIL: missing method row for {ti_sym}.{m_name}")
        if not row.endswith(want_kind):
            sys.exit(f"FAIL: {ti_sym}.{m_name} expected trailing '{want_kind}', got: {row}")
        has_thunk = "_rad_inv_" in row
        if want_direct and has_thunk:
            sys.exit(f"FAIL: {ti_sym}.{m_name} unexpectedly emitted _rad_inv_ thunk: {row}")
        if not want_direct and not has_thunk:
            sys.exit(f"FAIL: {ti_sym}.{m_name} expected _rad_inv_ thunk for value type: {row}")
    print("direct bool0/obj0 codegen check OK (class enumerator direct, struct enumerator thunk)")

    # 2e. Bit-exact UnityEngine.Mathf intrinsics lower inline in single precision (no Mathf_*_m call).
    mathf_probe_m = re.search(
        r"DN2CPP_NOINLINE float GameBehaviour_MathfBridgeProbe_m\d+\([^\n]*\)\n\{(.*?)\n\}",
        all_gen_text, re.S,
    )
    if not mathf_probe_m:
        sys.exit("FAIL: missing GameBehaviour_MathfBridgeProbe body in generated C++")
    mathf_probe_body = mathf_probe_m.group(1)
    if re.search(r"\bMathf_[A-Za-z0-9]+_m\d+\(", mathf_probe_body):
        sys.exit(f"FAIL: GameBehaviour_MathfBridgeProbe still calls Mathf_* wrapper:\n{mathf_probe_body}")
    for want_snippet in (
        "std::sqrt(static_cast<float>(",
        "dn2cpp_convert_to_integer_native<int32_t>(std::floor(static_cast<float>(",
    ):
        if want_snippet not in mathf_probe_body:
            sys.exit(f"FAIL: GameBehaviour_MathfBridgeProbe missing {want_snippet!r}:\n{mathf_probe_body}")
    if "(double)" in mathf_probe_body or "static_cast<double>" in mathf_probe_body:
        sys.exit(f"FAIL: GameBehaviour_MathfBridgeProbe unexpectedly widened to double:\n{mathf_probe_body}")
    print("Mathf intrinsics: GameBehaviour_MathfBridgeProbe lowered inline in single precision")

    # 2f. CreateSpan<double> reads RVA data in place. Check the alignment guarantee
    # on every declaration and definition, even when the host tolerates unaligned reads.
    blobs = re.findall(r"^.*\bconst uint8_t blob_\d+\[\] *(?:;|=)", all_gen_text, re.M)
    if {line[-1] for line in blobs} != {";", "="}:
        sys.exit("FAIL: missing RVA blob declarations or definitions")
    for line in blobs:
        if "alignas(8)" not in line:
            sys.exit(f"FAIL: RVA blob lacks 8-byte alignment: {line}")

    # 2g. Compiled-assemblies table visibility across split TUs: generated.h declares
    # dn2cpp_compiled_assembly_count + extern dn2cpp_compiled_assemblies[], generated.cpp
    # defines the table with distinct names, and body chunks (generated_b*.cpp) consume it.
    hdr_text = (gen_dir / "generated.h").read_text(encoding="utf-8", errors="replace")
    primary_text = (gen_dir / "generated.cpp").read_text(encoding="utf-8", errors="replace")
    cnt_m = re.search(r"^inline constexpr int32_t dn2cpp_compiled_assembly_count = (\d+);", hdr_text, re.M)
    if not cnt_m or int(cnt_m.group(1)) < 2:
        sys.exit("FAIL: generated.h missing dn2cpp_compiled_assembly_count >= 2")
    if not re.search(r"^extern const char\* const dn2cpp_compiled_assemblies\[\];", hdr_text, re.M):
        sys.exit("FAIL: generated.h missing extern dn2cpp_compiled_assemblies[] declaration")
    def_m = re.search(r"^const char\* const dn2cpp_compiled_assemblies\[\] = \{ ([^}]+) \};", primary_text, re.M)
    if not def_m:
        sys.exit("FAIL: generated.cpp missing dn2cpp_compiled_assemblies[] definition")
    emitted_asms = re.findall(r'"([^"]+)"', def_m.group(1))
    if len(emitted_asms) != int(cnt_m.group(1)) or len(set(emitted_asms)) != len(emitted_asms):
        sys.exit(f"FAIL: dn2cpp_compiled_assemblies count/uniqueness mismatch: {emitted_asms}")
    for want_asm in ("UnityBridgeTest", "System.Private.CoreLib"):
        if want_asm not in emitted_asms:
            sys.exit(f"FAIL: dn2cpp_compiled_assemblies missing {want_asm!r}: {emitted_asms}")
    body_chunks = sorted(gen_dir.glob("generated_b*.cpp"))
    if not body_chunks:
        sys.exit("FAIL: expected split body chunks (generated_b*.cpp)")
    decl_pos = hdr_text.find("extern const char* const dn2cpp_compiled_assemblies[];")
    hdr_loop_pos = hdr_text.find("dn2cpp_compiled_assemblies[i]")
    if hdr_loop_pos >= 0 and hdr_loop_pos < decl_pos:
        sys.exit("FAIL: inline body in generated.h uses dn2cpp_compiled_assemblies before its declaration")
    chunk_texts = [c.read_text(encoding="utf-8", errors="replace") for c in body_chunks]
    if hdr_loop_pos < 0 and not any("dn2cpp_compiled_assemblies[i]" in t for t in chunk_texts):
        sys.exit("FAIL: expected dn2cpp_compiled_assemblies[i] loop in generated.h (inline) or generated_b*.cpp")
    if not any("GameBehaviour_LoadedAssembliesProbe" in t for t in chunk_texts):
        sys.exit("FAIL: expected GameBehaviour_LoadedAssembliesProbe in a split body chunk (generated_b*.cpp)")
    print(f"compiled assemblies table OK ({len(emitted_asms)} entries across {len(body_chunks)} body chunk(s))")

    # 3. Build dn2cpp_runtime + upstream bdwgc static libraries
    rt_build = runtime_build.resolve() if runtime_build else (work / "rt-build")
    # bdwgc from Radical's translation unit around it (the patch's DN2CPP_GC_SOURCE), as tools/recovered/build.py
    # builds it: the bridge links its missed-barrier check. Given on every run, so an older cache picks it up.
    gc_source = (ROOT / "runtime" / "dn2cpp" / "dn2cpp_gc_pc.c").as_posix()
    run(["cmake", "-G", "Ninja", "-S", p.dn2cpp / "runtime", "-B", rt_build,
         "-DDN2CPP_GC_BACKEND=upstream", f"-DDN2CPP_GC_SOURCE={gc_source}", "-DDN2CPP_USE_CURL=OFF",
         "-DDN2CPP_USE_ZLIB=OFF", "-DDN2CPP_USE_BROTLI=OFF", "-DDN2CPP_USE_ZSTD=OFF", "-DDN2CPP_USE_HIGHWAY=OFF",
         "-DDN2CPP_PCH=OFF", "-DDN2CPP_MAX_STACK_FRAME="], "configure dn2cpp runtime", 600, env=env)
    run(["cmake", "--build", rt_build, "--parallel", "2", "--target", "dn2cpp_runtime", "dn2cpp_gc"],
        "build dn2cpp runtime", 3600, env=env)

    # 4. Compile generated C++17 + runtime/dn2cpp/dn2cpp_radical.cpp + dn2cpp_nrbf.cpp into GameAssembly.dll
    gen_srcs = sorted(gen_dir.glob("generated*.cpp"))
    objs = []
    inc_flags = [
        f"-I{ROOT / 'runtime' / 'dn2cpp'}",
        f"-I{p.dn2cpp / 'runtime' / 'core'}",
        f"-I{p.dn2cpp / 'third_party' / 'bdwgc-upstream' / 'include'}",
        f"-I{gen_dir}",
    ]
    # Match dn2cpp_build_pc on Windows. The P/Invoke wrappers need all four --wrap options below.
    common_flags = [
        "-std=gnu++17", *build.DN2CPP_PC_OPT_DEFAULT.split(), "-fexceptions", "-Wno-invalid-offsetof",
        "-fno-strict-overflow", "-fwrapv", "-ffp-contract=off", "-fno-strict-aliasing",
        "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS",
        "-DRADICAL_DN2CPP_BUILD_DLL", "-DRADICAL_DN2CPP_WRAP_PINVOKE", "-pipe", "-Wa,-mbig-obj",
    ]
    for src in [
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp",
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp",
        *gen_srcs,
    ]:
        obj = work / (src.stem + ".o")
        run(["g++", *common_flags, *inc_flags, "-c", src, "-o", obj], f"g++ {src.name}", 900)
        objs.append(obj)

    game_dll = work / "GameAssembly.dll"
    run([
        "g++", "-shared", "-static-libgcc", "-static-libstdc++",
        "-Wl,--wrap=_Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFxS2_P12Dn2CppStringS0_iiE",
        "-Wl,--wrap=_Z22dn2cpp_pinvoke_resolvePKcS0_S0_ii",
        "-Wl,--wrap=_Z31dn2cpp_native_library_load_namePKciii",
        "-Wl,--wrap=_Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii",
        "-o", game_dll,
        *objs,
        rt_build / "libdn2cpp_runtime.a",
        rt_build / "libdn2cpp_gc.a",
        "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
        "-lbcrypt", "-lws2_32", "-liphlpapi", "-lsecur32", "-lsynchronization",
        "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll",
    ], "link GameAssembly.dll", 600)

    # 5. Build and run host_test.exe against Radical's real runtime/scripting/il2cpp_api.cpp
    host_exe = work / "host_test.exe"
    run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-static",
        f"-I{ROOT / 'runtime'}",
        ROOT / "tests" / "dn2cpp" / "host_test.cpp",
        ROOT / "runtime" / "scripting" / "il2cpp_api.cpp",
        ROOT / "runtime" / "core" / "log.cpp",
        ROOT / "runtime" / "core" / "native_thread.cpp",
        "-o", host_exe,
    ], "g++ host_test.cpp", 600)
    bf_file = work / "bf_roundtrip.dat"
    print(run([host_exe, game_dll, bf_file], "host_test", 120).stdout)

    # 5b. The GC step again, under the missed-barrier check with 1 ms slices: no reference
    # store into the heap may skip its barrier (field stores, the runtime's sorts and reverses, Interlocked,
    # il2cpp_field_set_value), and the check's self-test must be found.
    # No smaller GC_FREE_SPACE_DIVISOR: a tight heap makes every collection a full one, which retraces everything and
    # so has no clean marked page to compare.
    gc_env = dict(os.environ, RADICAL_GC_VERIFY_BARRIERS="1", DN2CPP_GC_TIME_LIMIT_MS="1")
    r = run([host_exe, game_dll], "host_test under RADICAL_GC_VERIFY_BARRIERS", 120, env=gc_env,
            encoding="utf-8", errors="replace")
    out = r.stdout + r.stderr
    collections = len(re.findall(r"gc verify: collection \d+", out))
    if "DN2CPP_RADICAL_HOST_TEST_OK" not in out:
        sys.exit(f"FAIL: host_test under RADICAL_GC_VERIFY_BARRIERS exited {r.returncode}\n{out[-4000:]}")
    if "MISSED BARRIER" in out:
        sys.exit("FAIL: missed barriers:\n" + "\n".join(l for l in out.splitlines() if "MISSED BARRIER" in l))
    if "self-test: the check found" not in out or collections < 5:
        sys.exit(f"FAIL: the barrier check ran {collections} collection(s) and its self-test was "
                 f"{'found' if 'self-test: the check found' in out else 'not found'}")
    print(f"BARRIER CHECK PASSED: {collections} collections, no missed barrier, self-test found")

    # 6. Verify the binary file produced by BinaryFormatter parses cleanly with Radical's MS-NRBF reader!
    if not bf_file.is_file():
        sys.exit(f"FAIL: BinaryFormatter test did not write {bf_file}")
    sys.path.insert(0, str(ROOT / "tools" / "coverage"))
    import nrbf  # noqa: E402
    parsed = nrbf.load(bf_file)
    assert parsed["__class__"] == "RadicalBridgeTest.FullSavePayload", parsed.get("__class__")
    assert parsed["fBoolT"] is True and parsed["fBoolF"] is False
    assert parsed["fInt"] == -123456789 and parsed["fLong"] == -9000000000123456789
    assert parsed["fDouble"] == 12345.6789 and parsed["fCharAscii"] == "Z"
    assert parsed["fDecimal"] == "-123456.789"
    assert parsed["sAscii"] == "Terminator-Save" and parsed["sUtf8"] == "Привет 世界 🚀"
    assert parsed["sEmpty"] == "" and parsed["sNull"] is None
    assert "transientInt" not in parsed and "transientStr" not in parsed
    assert parsed["eInt"]["value__"] == 7 and parsed["eByte"]["value__"] == 42
    assert parsed["pt"]["x"] == 10 and parsed["pt"]["tag"] == "pt-tag"
    assert parsed["nested"]["__class__"] == "RadicalBridgeTest.FullSavePayload+NestedEntry"
    assert parsed["nested"]["key"] == "level-1" and parsed["nested"]["count"] == 99
    assert parsed["sharedA"] is parsed["sharedB"], "shared reference identity lost in NRBF"
    assert parsed["arrInt"] == [10, -20, 30, 40]
    assert parsed["arrBool"] == [True, False, True]
    assert parsed["arrStr"] == ["a", None, None, None, "b", "a"]
    assert parsed["jaggedInt"] == [[1, 2], None, [3, 4, 5]]
    assert parsed["rectInt"] == [1, 2, 3, 4, 5, 6]
    assert parsed["rectBool"] == [True, False, False, True]
    assert parsed["listInt"]["_size"] == 3 and parsed["listInt"]["_items"][:3] == [5, 10, 15]
    assert parsed["listStr"]["_size"] == 3 and parsed["listStr"]["_items"][:3] == ["alpha", None, "omega"]
    print(f"NRBF VERIFICATION PASSED ({bf_file.stat().st_size} bytes parsed by nrbf.py)!")

    # 7. Bidirectional interop with stock Windows .NET Framework 4.x BinaryFormatter:
    #    .NET 4.x deserializes our bf_roundtrip.dat -> writes net4_roundtrip.dat -> dn2cpp deserializes it back!
    net4_file = work / "net4_roundtrip.dat"
    ps_script = (
        "$ErrorActionPreference = 'Stop'; "
        "Add-Type -LiteralPath './UnityBridgeTest.dll'; "
        "$bf = New-Object System.Runtime.Serialization.Formatters.Binary.BinaryFormatter; "
        "$bf.AssemblyFormat = [System.Runtime.Serialization.Formatters.FormatterAssemblyStyle]::Full; "
        f"$fs = [System.IO.File]::OpenRead('{bf_file.name}'); "
        "try { $obj = $bf.Deserialize($fs) } finally { $fs.Close() }; "
        "$baseShadow = ([RadicalBridgeTest.BaseSaveRecord]$obj.derived).GetType().BaseType.GetField('shadowed').GetValue($obj.derived); "
        "if ($obj.derived.shadowed -ne 'derived-shadow' -or $baseShadow -ne 'base-shadow') { "
        "  throw \"NET4 shadowed mismatch: derived=$($obj.derived.shadowed) base=$baseShadow\" "
        "}; "
        "if ($obj.colliding.leafVal -ne 909 -or $obj.colliding.GetRootSecret() -ne 'root-secret' -or "
        "$obj.colliding.GetASecret() -ne 'secret-A' -or $obj.colliding.GetAHiddenX() -ne 101 -or "
        "$obj.colliding.GetAProt() -ne 11 -or $obj.colliding.GetAInt() -ne 22 -or "
        "$obj.colliding.GetBSecret() -ne 'secret-B' -or $obj.colliding.GetBHiddenX() -ne 202 -or "
        "$obj.colliding.GetBProt() -ne 33) { "
        "  throw \"NET4 colliding ancestor mismatch\" "
        "}; "
        "if ($null -ne $obj.nullInt -or $obj.popInt -ne 4242 -or $null -ne $obj.nullEnum -or "
        "[int]$obj.popEnum -ne 7 -or $null -ne $obj.nullStruct -or $obj.popStruct.x -ne 55 -or "
        "$obj.popStruct.tag -ne 'nullable-pt') { "
        "  throw \"NET4 nullable mismatch: popInt=$($obj.popInt) popEnum=$($obj.popEnum) popStruct=$($obj.popStruct.x)\" "
        "}; "
        f"$fs2 = [System.IO.File]::Create('{net4_file.name}'); "
        "try { $bf.Serialize($fs2, $obj) } finally { $fs2.Close() };"
    )
    run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", ps_script], ".NET 4 round trip", 120, cwd=work)
    print(run([host_exe, game_dll, bf_file, net4_file], "host_test .NET 4 round trip", 120).stdout)
    print(f"NET4 BIDIRECTIONAL INTEROP PASSED ({net4_file.stat().st_size} bytes from .NET 4.x deserialized by dn2cpp)!")

    # 8. AssemblyLoadContext.GetLoadedAssemblies() + AssemblyLoadContext.Default.Assemblies + single-file emission.
    check_assembly_load_context(p, cli, fw, work, rt_build)
    print("ALL DN2CPP BRIDGE CHECKS PASSED!")


ALC_PROBE_CS = r"""
using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using System.Runtime.Loader;

namespace AlcProbe
{
    public class BaseSettings
    {
        public static string BaseValue => "alc-base-val";
    }

    public class RuntimeSettings : BaseSettings
    {
        public static string OwnValue => "alc-own-val";
    }

    public static class Probe
    {
        public static int Run()
        {
            Assembly[] appDomain = AppDomain.CurrentDomain.GetAssemblies();
            Assembly[] appDomain2 = AppDomain.CurrentDomain.GetAssemblies();
            if (appDomain == null || appDomain.Length == 0) return 1;
            if (appDomain.GetType() != typeof(Assembly[])) return 2;
            if (appDomain2 == null || appDomain2.Length != appDomain.Length) return 3;
            if (ReferenceEquals(appDomain, appDomain2)) return 4;

            for (int i = 0; i < appDomain.Length; i++)
            {
                if (appDomain[i] == null || !ReferenceEquals(appDomain[i], appDomain2[i]))
                    return 5;
            }

            if (!VerifyDiscovery(appDomain)) return 6;
            if (!VerifyDiscovery(AssemblyLoadContext.Default.Assemblies)) return 7;

            // Default.Assemblies must yield the exact same interned Assembly instances.
            Assembly[] fromDefault = AssemblyLoadContext.Default.Assemblies.ToArray();
            if (fromDefault.Length != appDomain.Length) return 8;
            for (int i = 0; i < appDomain.Length; i++)
            {
                if (!ReferenceEquals(fromDefault[i], appDomain[i]))
                    return 9;
            }

            // Reflective call to internal AssemblyLoadContext.GetLoadedAssemblies() exercises CutReplay.
            MethodInfo internalQuery = typeof(AssemblyLoadContext).GetMethod(
                "GetLoadedAssemblies", BindingFlags.Static | BindingFlags.NonPublic, null, Type.EmptyTypes, null);
            if (internalQuery == null) return 10;
            Assembly[] reflected = internalQuery.Invoke(null, null) as Assembly[];
            if (reflected == null || reflected.Length != appDomain.Length || ReferenceEquals(reflected, appDomain))
                return 11;
            for (int i = 0; i < reflected.Length; i++)
            {
                if (!ReferenceEquals(reflected[i], appDomain[i]))
                    return 12;
            }

            return 0;
        }

        private static bool VerifyDiscovery(IEnumerable<Assembly> assemblies)
        {
            var seen = new HashSet<string>(StringComparer.Ordinal);
            Assembly probeAsm = null;
            Assembly coreAsm = null;
            Type settingsType = null;
            int count = 0;

            foreach (Assembly asm in assemblies)
            {
                if (asm == null) return false;
                count++;
                string name = asm.GetName().Name;
                if (string.IsNullOrEmpty(name) || !seen.Add(name))
                    return false;
                if (name == "AlcProbe") probeAsm = asm;
                if (name == "System.Private.CoreLib") coreAsm = asm;
                Type t = asm.GetType("AlcProbe.RuntimeSettings", false);
                if (t != null) settingsType = t;
            }

            if (count < 2) return false;
            if (!ReferenceEquals(probeAsm, typeof(Probe).Assembly)) return false;
            if (!ReferenceEquals(coreAsm, typeof(object).Assembly)) return false;
            if (settingsType != typeof(RuntimeSettings)) return false;

            const BindingFlags flags = BindingFlags.Public | BindingFlags.Static | BindingFlags.FlattenHierarchy;
            PropertyInfo ownProp = settingsType.GetProperty("OwnValue", flags);
            PropertyInfo baseProp = settingsType.GetProperty("BaseValue", flags);
            if (ownProp == null || !Equals(ownProp.GetValue(null), "alc-own-val")) return false;
            if (baseProp == null || !Equals(baseProp.GetValue(null), "alc-base-val")) return false;
            return true;
        }
    }
}
"""

ALC_HOST_CPP = r"""
#include <windows.h>
#include <cstdio>
#include <cstring>
#include "scripting/il2cpp_api.h"

static void* resolve_export(const char* name, void* ctx) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(ctx), name));
}

static Il2CppClass* find_class_any(const char* ns, const char* name) {
    size_t count = 0;
    const Il2CppAssembly** asms = il2cpp::il2cpp_domain_get_assemblies(il2cpp::il2cpp_domain_get(), &count);
    for (size_t i = 0; i < count; ++i) {
        const Il2CppImage* img = il2cpp::il2cpp_assembly_get_image(asms[i]);
        if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(img, ns, name)) return k;
    }
    return nullptr;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll || !il2cpp::load(resolve_export, dll) || il2cpp::il2cpp_init("AlcProbe") != 1) return 3;
    Il2CppClass* cls = find_class_any("AlcProbe", "Probe");
    if (!cls) return 4;
    const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(cls, "Run", 0);
    if (!m) return 5;
    Il2CppException* exc = nullptr;
    Il2CppObject* box = il2cpp::il2cpp_runtime_invoke(m, nullptr, nullptr, &exc);
    if (exc != nullptr) {
        char buf[512] = {0};
        il2cpp::il2cpp_format_exception(exc, buf, sizeof(buf));
        std::fprintf(stderr, "AlcProbe.Probe.Run threw: %s\n", buf);
        return 6;
    }
    if (!box) return 7;
    int32_t rc = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(box));
    if (rc != 0) {
        std::fprintf(stderr, "AlcProbe.Probe.Run failed with code %d\n", rc);
        return 8;
    }
    std::printf("ALC_PROBE_OK\n");
    return 0;
}
"""


def _find_roslyn_csc(dotnet):
    sdk_root = Path(dotnet).resolve().parent / "sdk"
    if not sdk_root.is_dir():
        return None
    hits = sorted(sdk_root.glob("*/Roslyn/bincore/csc.dll"))
    return hits[-1] if hits else None


def check_assembly_load_context(p, cli, fw, work, rt_build):
    roslyn_csc = _find_roslyn_csc(p.dotnet)
    if not roslyn_csc:
        sys.exit(f"FAIL: Roslyn csc.dll not found under {Path(p.dotnet).resolve().parent / 'sdk'}")

    alc_work = work / "alc-probe"
    gen_dir = alc_work / "gen"
    alc_work.mkdir(parents=True, exist_ok=True)

    probe_cs = alc_work / "AlcProbe.cs"
    probe_cs.write_text(ALC_PROBE_CS, encoding="utf-8")
    probe_dll = alc_work / "AlcProbe.dll"
    refs = [
        fw / "System.Private.CoreLib.dll",
        fw / "System.Runtime.dll",
        fw / "System.Runtime.Loader.dll",
        fw / "System.Linq.dll",
        fw / "System.Collections.dll",
    ]
    run([p.dotnet, "exec", roslyn_csc, "-nologo", "-target:library", "-nostdlib",
         *[f"-r:{r}" for r in refs], f"-out:{probe_dll}", probe_cs],
        "roslyn csc AlcProbe.cs", CSC_TIMEOUT)

    # Transpile in single-file mode (DN2CPP_SPLIT_BYTES=0) to verify both single-file and split emission.
    env = clean_env()
    env["DOTNET_PROCESSOR_COUNT"] = "2"
    env["DN2CPP_SPLIT_BYTES"] = "0"
    run([p.dotnet, "--fx-version", fw.name, cli, probe_dll, "--auto-ref", "--no-ildiet", "-o", gen_dir],
        "transpile AlcProbe.dll (single-file)", TRANSPILE_TIMEOUT, env=env)

    if list(gen_dir.glob("generated_b*.cpp")):
        sys.exit("FAIL: DN2CPP_SPLIT_BYTES=0 unexpectedly emitted split body chunks")
    hdr_text = (gen_dir / "generated.h").read_text(encoding="utf-8", errors="replace")
    primary_text = (gen_dir / "generated.cpp").read_text(encoding="utf-8", errors="replace")
    if "const char* const dn2cpp_compiled_assemblies[]" not in primary_text:
        sys.exit("FAIL: single-file generated.cpp missing dn2cpp_compiled_assemblies[] definition")
    if "dn2cpp_compiled_assemblies[i]" not in primary_text and "dn2cpp_compiled_assemblies[i]" not in hdr_text:
        sys.exit("FAIL: single-file output missing dn2cpp_compiled_assemblies[i] loop")

    gen_srcs = sorted(gen_dir.glob("generated*.cpp"))
    inc_flags = [
        f"-I{ROOT / 'runtime' / 'dn2cpp'}",
        f"-I{p.dn2cpp / 'runtime' / 'core'}",
        f"-I{p.dn2cpp / 'third_party' / 'bdwgc-upstream' / 'include'}",
        f"-I{gen_dir}",
    ]
    common_flags = [
        "-std=gnu++17", *build.DN2CPP_PC_OPT_DEFAULT.split(), "-fexceptions", "-Wno-invalid-offsetof",
        "-fno-strict-overflow", "-fwrapv", "-ffp-contract=off", "-fno-strict-aliasing",
        "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS",
        "-DRADICAL_DN2CPP_BUILD_DLL", "-DRADICAL_DN2CPP_WRAP_PINVOKE", "-pipe", "-Wa,-mbig-obj",
    ]
    objs = []
    for src in [
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp",
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp",
        *gen_srcs,
    ]:
        obj = alc_work / (src.stem + ".o")
        run(["g++", *common_flags, *inc_flags, "-c", src, "-o", obj], f"g++ alc {src.name}", 900)
        objs.append(obj)

    alc_game_dll = alc_work / "GameAssembly.dll"
    run([
        "g++", "-shared", "-static-libgcc", "-static-libstdc++",
        "-Wl,--wrap=_Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFxS2_P12Dn2CppStringS0_iiE",
        "-Wl,--wrap=_Z22dn2cpp_pinvoke_resolvePKcS0_S0_ii",
        "-Wl,--wrap=_Z31dn2cpp_native_library_load_namePKciii",
        "-Wl,--wrap=_Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii",
        "-o", alc_game_dll,
        *objs,
        rt_build / "libdn2cpp_runtime.a",
        rt_build / "libdn2cpp_gc.a",
        "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
        "-lbcrypt", "-lws2_32", "-liphlpapi", "-lsecur32", "-lsynchronization",
        "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll",
    ], "link AlcProbe GameAssembly.dll", 600)

    alc_host_cpp = alc_work / "alc_host.cpp"
    alc_host_cpp.write_text(ALC_HOST_CPP, encoding="utf-8")
    alc_host_exe = alc_work / "alc_host.exe"
    run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-static",
        f"-I{ROOT / 'runtime'}",
        alc_host_cpp,
        ROOT / "runtime" / "scripting" / "il2cpp_api.cpp",
        ROOT / "runtime" / "core" / "log.cpp",
        ROOT / "runtime" / "core" / "native_thread.cpp",
        "-o", alc_host_exe,
    ], "g++ alc_host.cpp", 600)
    out = run([alc_host_exe, alc_game_dll], "alc_host", 120).stdout
    if "ALC_PROBE_OK" not in out:
        sys.exit(f"FAIL: alc_host did not print ALC_PROBE_OK:\n{out}")
    print("AssemblyLoadContext + single-file emission probe PASSED!")


if __name__ == "__main__":
    sys.exit(main())
