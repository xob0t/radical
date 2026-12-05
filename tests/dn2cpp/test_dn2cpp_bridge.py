"""End-to-end verification of Radical's dn2cpp AOT backend + il2cpp_api.h C ABI bridge.

Compiles tests/dn2cpp/UnityBridgeTest.cs -> transpiles with tools/dn2cpp-radical ->
builds a real Windows GameAssembly.dll with MinGW GCC + upstream MIT bdwgc ->
loads it through Radical's real runtime/scripting/il2cpp_api.cpp in host_test.exe.
"""
import argparse
import os
import shutil
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run(cmd, cwd=None, env=None):
    print(">", " ".join(str(c) for c in cmd), flush=True)
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env)
    if r.returncode != 0:
        sys.exit(r.returncode)


def _is_patched_dn2cpp(cand: Path) -> bool:
    emitter = cand / "src" / "Dn2Cpp.Transpiler" / "CppEmitter.cs"
    return emitter.is_file() and "HasEmittedLayout" in emitter.read_text(encoding="utf-8", errors="ignore")


def _find_default_dn2cpp():
    env = os.environ.get("RADICAL_DN2CPP_ROOT")
    if env and (Path(env) / "runtime" / "core" / "dn2cpp.h").is_file():
        return Path(env)
    fallback = None
    for base in (ROOT, *ROOT.parents):
        for cand in (base / "work" / "dn2cpp", base / "projects" / "radical" / "work" / "dn2cpp"):
            if (cand / "runtime" / "core" / "dn2cpp.h").is_file():
                if _is_patched_dn2cpp(cand):
                    return cand
                if fallback is None:
                    fallback = cand
    return fallback


def _find_default_dotnet():
    env = os.environ.get("RADICAL_DOTNET")
    if env and Path(env).is_file():
        return Path(env)
    exe = "dotnet.exe" if os.name == "nt" else "dotnet"
    for base in (ROOT, *ROOT.parents):
        for cand in (base / "work" / "dotnet11" / exe, base / "projects" / "radical" / "work" / "dotnet11" / exe):
            if cand.is_file():
                return cand
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dn2cpp", type=Path, default=_find_default_dn2cpp(), help="Path to takuma-komatsu/dn2cpp checkout")
    ap.add_argument("--dotnet", type=Path, default=_find_default_dotnet(), help="Path to .NET 11 dotnet.exe")
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "dn2cpp-bridge-test")
    ap.add_argument("--runtime-build", type=Path, default=None,
                    help="Optional prebuilt dn2cpp runtime build dir (containing libdn2cpp_runtime.a and libdn2cpp_gc.a)")
    args = ap.parse_args()
    if not args.dn2cpp:
        ap.error("--dn2cpp is required (or set RADICAL_DN2CPP_ROOT / work/dn2cpp)")
    if not args.dotnet:
        ap.error("--dotnet is required (or set RADICAL_DOTNET / work/dotnet11/dotnet.exe)")

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    gen_dir = work / "gen"
    if gen_dir.exists():
        shutil.rmtree(gen_dir)
    gen_dir.mkdir(parents=True)

    clean_env = {k: v for k, v in os.environ.items()
                 if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}

    # 1. Compile UnityBridgeTest.cs with stock Windows csc.exe (mscorlib 4.0)
    csc = Path(r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe")
    test_dll = work / "UnityBridgeTest.dll"
    run([csc, "/nologo", "/target:library", f"/out:{test_dll}", ROOT / "tests" / "dn2cpp" / "UnityBridgeTest.cs"])

    # 2. Build & run tools/dn2cpp-radical/RadicalDn2Cpp.csproj
    proj = ROOT / "tools" / "dn2cpp-radical" / "RadicalDn2Cpp.csproj"
    run([args.dotnet, "build", proj, "-c", "Release", f"-p:Dn2CppRoot={args.dn2cpp.resolve()}"], env=clean_env)
    cli_dll = proj.parent / "bin" / "Release" / "net11.0" / "dn2cpp.dll"
    run([args.dotnet, cli_dll, test_dll, "--auto-ref", "--no-ildiet", "-o", gen_dir], env=clean_env)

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

    # 3. Build dn2cpp_runtime + upstream bdwgc static libraries
    rt_build = args.runtime_build.resolve() if args.runtime_build else (work / "rt-build")
    # bdwgc from Radical's translation unit around it (the patch's DN2CPP_GC_SOURCE), as tools/recovered/build.py
    # builds it: the bridge links its missed-barrier check. Given on every run, so an older cache picks it up.
    gc_source = (ROOT / "runtime" / "dn2cpp" / "dn2cpp_gc_pc.c").as_posix()
    if (rt_build / "CMakeCache.txt").exists():
        run(["cmake", "-S", args.dn2cpp.resolve() / "runtime", "-B", rt_build, f"-DDN2CPP_GC_SOURCE={gc_source}"],
            env=clean_env)
    else:
        run([
            "cmake", "-G", "Ninja",
            "-S", args.dn2cpp.resolve() / "runtime",
            "-B", rt_build,
            "-DDN2CPP_GC_BACKEND=upstream",
            f"-DDN2CPP_GC_SOURCE={gc_source}",
            "-DDN2CPP_USE_CURL=OFF",
            "-DDN2CPP_USE_ZLIB=OFF",
            "-DDN2CPP_USE_BROTLI=OFF",
            "-DDN2CPP_USE_ZSTD=OFF",
            "-DDN2CPP_USE_HIGHWAY=OFF",
            "-DDN2CPP_PCH=OFF",
            "-DDN2CPP_MAX_STACK_FRAME=",
        ], env=clean_env)
    # Always (incrementally) rebuild: a stale library would test old runtime sources.
    run(["cmake", "--build", rt_build, "--target", "dn2cpp_runtime", "dn2cpp_gc"], env=clean_env)

    # 4. Compile generated C++17 + runtime/dn2cpp/dn2cpp_radical.cpp + dn2cpp_nrbf.cpp into GameAssembly.dll
    gen_srcs = sorted(gen_dir.glob("generated*.cpp"))
    objs = []
    inc_flags = [
        f"-I{ROOT / 'runtime' / 'dn2cpp'}",
        f"-I{args.dn2cpp.resolve() / 'runtime' / 'core'}",
        f"-I{args.dn2cpp.resolve() / 'third_party' / 'bdwgc-upstream' / 'include'}",
        f"-I{gen_dir}",
    ]
    common_flags = [
        "-std=gnu++17", "-O2", "-fexceptions", "-Wno-invalid-offsetof",
        "-fno-strict-overflow", "-fwrapv", "-ffp-contract=off", "-fno-strict-aliasing",
        "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS", "-DRADICAL_DN2CPP_BUILD_DLL",
    ]
    for src in [
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp",
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp",
        *gen_srcs,
    ]:
        obj = work / (src.stem + ".o")
        run(["g++", *common_flags, *inc_flags, "-c", src, "-o", obj])
        objs.append(obj)

    game_dll = work / "GameAssembly.dll"
    run([
        "g++", "-shared", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
        "-o", game_dll,
        *objs,
        rt_build / "libdn2cpp_runtime.a",
        rt_build / "libdn2cpp_gc.a",
        "-lbcrypt", "-lws2_32", "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll",
    ])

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
    ])
    bf_file = work / "bf_roundtrip.dat"
    if bf_file.exists():
        bf_file.unlink()
    run([host_exe, game_dll, bf_file])

    # 5b. The GC step again, under the missed-barrier check with 1 ms slices: no reference
    # store into the heap may skip its barrier (field stores, the runtime's sorts and reverses, Interlocked,
    # il2cpp_field_set_value), and the check's self-test must be found.
    # No smaller GC_FREE_SPACE_DIVISOR: a tight heap makes every collection a full one, which retraces everything and
    # so has no clean marked page to compare.
    gc_env = dict(os.environ, RADICAL_GC_VERIFY_BARRIERS="1", DN2CPP_GC_TIME_LIMIT_MS="1")
    r = subprocess.run([str(host_exe), str(game_dll)], env=gc_env, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    out = r.stdout + r.stderr
    collections = len(re.findall(r"gc verify: collection \d+", out))
    if r.returncode != 0 or "DN2CPP_RADICAL_HOST_TEST_OK" not in out:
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
    if net4_file.exists():
        net4_file.unlink()
    ps_script = (
        f"Add-Type -Path '{test_dll}'; "
        "$bf = New-Object System.Runtime.Serialization.Formatters.Binary.BinaryFormatter; "
        "$bf.AssemblyFormat = [System.Runtime.Serialization.Formatters.FormatterAssemblyStyle]::Full; "
        f"$fs = [System.IO.File]::OpenRead('{bf_file}'); "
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
        f"$fs2 = [System.IO.File]::Create('{net4_file}'); "
        "try { $bf.Serialize($fs2, $obj) } finally { $fs2.Close() };"
    )
    run(["powershell", "-NoProfile", "-Command", ps_script])
    run([host_exe, game_dll, bf_file, net4_file])
    print(f"NET4 BIDIRECTIONAL INTEROP PASSED ({net4_file.stat().st_size} bytes from .NET 4.x deserialized by dn2cpp)!")
    print("ALL DN2CPP BRIDGE CHECKS PASSED!")


if __name__ == "__main__":
    main()
