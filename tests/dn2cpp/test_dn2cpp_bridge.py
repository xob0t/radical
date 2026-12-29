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
    store_re = re.compile(
        r"(?:dn2cpp_store_release\(&\(\(\([^)]*\)\s*(t\d+)\)->f_\w+\),\s*[^;]+\)|\(\s*(t\d+)\s*\)\)->f_\w+ = [^;]+);\s*$"
    )
    barrier_re = re.compile(r"^\s*dn2cpp_gc_write_barrier(?:_if_heap)?\(\(void\*\)\((t\d+)\)\);")
    after = before = 0
    for src in sorted(gen_dir.glob("generated*.cpp")):
        lines = src.read_text(encoding="utf-8", errors="replace").splitlines()
        for i in range(1, len(lines)):
            b = barrier_re.match(lines[i])
            if b:
                s_prev = store_re.search(lines[i - 1])
                if s_prev and (s_prev.group(1) or s_prev.group(2)) == b.group(1):
                    after += 1
                if i + 1 < len(lines):
                    s_next = store_re.search(lines[i + 1])
                    if s_next and (s_next.group(1) or s_next.group(2)) == b.group(1):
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
    print("ALL DN2CPP BRIDGE CHECKS PASSED!")


if __name__ == "__main__":
    sys.exit(main())
