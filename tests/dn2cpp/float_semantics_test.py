"""ctest float_semantics: dn2cpp's --float-semantics mono gives Unity Mono's float32 results; the default gives IEEE
float32 ones, as before.

Unity's player runs Mono's JIT with -O=-float32: float32 values on the evaluation stack are doubles, and they round to
float32 only when stored (local, argument, field, array element, pointer), passed, returned or converted by conv.r4.
tests/dn2cpp/FloatSemanticsFixture.cs holds expressions whose results differ between the two. MONO below is what the
real Rubinite (Unity 6000.0, Mono) printed for them through a Doorstop plugin, IEEE32 what .NET Framework's CLR prints.

The fixture is compiled with the .NET Framework's csc and transpiled with tools/dn2cpp-radical three times: no flag,
--float-semantics ieee32 and --float-semantics mono. The first two must be byte-identical (the flag's default changes
no code). The ieee32 and mono builds are linked into GameAssembly.dll (MinGW GCC, upstream bdwgc, as
tests/dn2cpp/test_dn2cpp_bridge.py does), loaded by float_probe_host.cpp through Radical's il2cpp_api loader, and
Probe.Run()'s "name=value" lines are compared. info_* lines are printed, not checked.

Exit 77 (ctest SKIP_RETURN_CODE) without csc, a dn2cpp checkout, .NET 11, cmake or g++.

    python -I tests/dn2cpp/float_semantics_test.py [--work DIR]
"""
import argparse
import filecmp
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "recovered"))
sys.path.insert(0, str(ROOT / "tests" / "dn2cpp"))
import build  # noqa: E402
import vita  # noqa: E402
from native_invokers_test import Fail, cached_cli, clean_env, framework_csc, run, source_fingerprint  # noqa: E402

SKIP = 77

# The real Rubinite (Mono, -O=-float32).
MONO = {
    "cmp_expr": "1", "cmp_local": "0", "cmp_field": "0", "cmp_element": "0", "cmp_arg": "0", "cmp_arg_inlined": "0",
    "cmp_return": "0", "cmp_conv_r4": "0", "cmp_join": "1", "cmp_reloaded": "1",
    "chain_store": "3F800001", "chain_cmp": "1", "compound_field": "3F800001", "compound_byref": "3F800001",
    "conv_i4": "0", "conv_r8": "3FDA9FBE7E000000", "arg_max": "0", "arg_abs": "0",
}
# .NET Framework's CLR (RyuJIT, float32 throughout).
IEEE32 = dict(MONO, cmp_expr="0", cmp_join="0", cmp_reloaded="0", chain_store="3F800000", chain_cmp="0",
              compound_field="3F800000", compound_byref="3F800000", conv_i4="1", conv_r8="3FDA9FBE80000000")


def parse(text):
    return dict(line.split("=", 1) for line in text.splitlines() if "=" in line)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "tests" / "float-semantics")
    args = ap.parse_args()
    started = time.monotonic()

    csc = framework_csc()
    if not csc:
        print("SKIP: no .NET Framework csc.exe under %WINDIR%")
        return SKIP
    for tool in ("cmake", "g++", "ninja"):
        if not shutil.which(tool):
            print(f"SKIP: no {tool}")
            return SKIP
    a = type("A", (), {"arch": "x64", "config": "Release", "backend": "dn2cpp", "dn2cpp": None, "dotnet": None})()
    p = build.Paths(a, None)
    if not p.dotnet:
        print("SKIP: no .NET 11 dotnet (RADICAL_DOTNET)")
        return SKIP
    if not p.dn2cpp:
        print("SKIP: no dn2cpp checkout (work/dn2cpp, RADICAL_DN2CPP_ROOT)")
        return SKIP

    work = args.work.resolve()
    env = clean_env()
    try:
        try:
            source = vita.dn2cpp_source(p.dn2cpp)
        except vita.Failed as e:
            raise Fail(f"{e}")
        cli = cached_cli(work / "dn2cpp-cli", source_fingerprint(source, p.dotnet, p.dn2cpp_project), p.dotnet,
                         p.dn2cpp, p.dn2cpp_project)
        dn2cpp = Path(p.dn2cpp).resolve()
        run_dir = work / "run"
        if run_dir.exists():
            shutil.rmtree(run_dir)
        run_dir.mkdir(parents=True)

        fixture = run_dir / "FloatFixture.dll"
        run([csc, "-nologo", "-optimize+", "-target:library", f"-out:{fixture}",
             ROOT / "tests" / "dn2cpp" / "FloatSemanticsFixture.cs"], "csc FloatSemanticsFixture.cs", 120)

        gens = {}
        for mode, flags in (("default", []), ("ieee32", ["--float-semantics", "ieee32"]),
                            ("mono", ["--float-semantics", "mono"])):
            gen = run_dir / f"gen-{mode}"
            run([p.dotnet, cli, fixture, "--auto-ref", "--no-ildiet", "-o", gen, *flags], f"transpile ({mode})", 900,
                env=env)
            gens[mode] = gen
        cmp = filecmp.dircmp(gens["default"], gens["ieee32"])
        if cmp.left_only or cmp.right_only or cmp.diff_files or cmp.funny_files:
            raise Fail(f"--float-semantics ieee32 changed the generated code: {cmp.diff_files or cmp.left_only}")
        print("default and --float-semantics ieee32: byte-identical")

        # dn2cpp's runtime and upstream bdwgc, built from Radical's GC translation unit as the bridge test does.
        rt = work / "rt-build"
        gc_source = (ROOT / "runtime" / "dn2cpp" / "dn2cpp_gc_pc.c").as_posix()
        if not (rt / "CMakeCache.txt").exists():
            run(["cmake", "-G", "Ninja", "-S", dn2cpp / "runtime", "-B", rt, "-DDN2CPP_GC_BACKEND=upstream",
                 f"-DDN2CPP_GC_SOURCE={gc_source}", "-DDN2CPP_USE_CURL=OFF", "-DDN2CPP_USE_ZLIB=OFF",
                 "-DDN2CPP_USE_BROTLI=OFF", "-DDN2CPP_USE_ZSTD=OFF", "-DDN2CPP_USE_HIGHWAY=OFF", "-DDN2CPP_PCH=OFF",
                 "-DDN2CPP_MAX_STACK_FRAME="], "cmake configure (dn2cpp runtime)", 600, env=env)
        run(["cmake", "--build", rt, "--parallel", "8", "--target", "dn2cpp_runtime", "dn2cpp_gc"], "dn2cpp runtime build", 3600, env=env)

        inc = [f"-I{ROOT / 'runtime' / 'dn2cpp'}", f"-I{dn2cpp / 'runtime' / 'core'}",
               f"-I{dn2cpp / 'third_party' / 'bdwgc-upstream' / 'include'}"]
        # Build.py's flags for generated code: -ffp-contract=off keeps a*b+c from fusing.
        flags = ["-std=gnu++17", "-O2", "-fexceptions", "-Wno-invalid-offsetof", "-fno-strict-overflow", "-fwrapv",
                 "-ffp-contract=off", "-fno-strict-aliasing", "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS",
                 "-DRADICAL_DN2CPP_BUILD_DLL"]
        bridge = []
        for src in (ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp", ROOT / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp"):
            obj = run_dir / f"{src.stem}.o"
            run(["g++", *flags, *inc, "-c", src, "-o", obj], f"g++ {src.name}", 900)
            bridge.append(obj)
        host = run_dir / "float_probe_host.exe"
        run(["g++", "-std=c++17", "-O1", "-static", f"-I{ROOT / 'runtime'}", ROOT / "tests" / "dn2cpp" / "float_probe_host.cpp",
             ROOT / "runtime" / "scripting" / "il2cpp_api.cpp", ROOT / "runtime" / "core" / "log.cpp",
             ROOT / "runtime" / "core" / "native_thread.cpp", "-o", host], "g++ float_probe_host.cpp", 600)

        failures = 0
        for mode, want in (("ieee32", IEEE32), ("mono", MONO)):
            gen = gens[mode]
            objs = []
            for src in sorted(gen.glob("generated*.cpp")):
                obj = gen / f"{src.stem}.o"
                run(["g++", *flags, *inc, f"-I{gen}", "-c", src, "-o", obj], f"g++ {mode}/{src.name}", 900)
                objs.append(obj)
            dll = gen / "GameAssembly.dll"
            run(["g++", "-shared", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
                 "-o", dll, *bridge, *objs, rt / "libdn2cpp_runtime.a", rt / "libdn2cpp_gc.a", "-lbcrypt", "-lws2_32",
                 "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll"], f"link {mode}", 600)
            got = parse(run([host, dll, "FloatFixture", "Probe"], f"Probe.Run ({mode})", 120).stdout)
            for name, value in want.items():
                if got.get(name) != value:
                    print(f"FAIL {mode} {name}: {got.get(name)} (want {value})")
                    failures += 1
            print(f"{mode}: " + ", ".join(f"{k}={v}" for k, v in got.items() if k.startswith("info_")))
    except Fail as e:
        print(f"FAIL: {e}")
        return 1
    print(f"{'FAILED' if failures else 'ok'} ({failures} failures, {time.monotonic() - started:.1f} s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
