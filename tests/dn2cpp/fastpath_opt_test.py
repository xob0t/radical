"""Dedicated codegen + runtime verification test for Batch A-1 dn2cpp fast-path optimizations:
  1. Inline fast-path dn2cpp_resolve_interface / dn2cpp_try_resolve_interface
  2. Inline fast-path dn2cpp_byref_load_ref (!dn2cpp_has_raw_md_arrays) + CultureInfo[,] fallback
  3. Unsigned single-branch dn2cpp_bounds_check + no duplicate check in EmitLdelemPrim
  4. Compile-time sizeof(T) dn2cpp_elem_addr_t<T>
  5. Exact-type inline fast paths in dn2cpp_array_check_store_ref, dn2cpp_isinst, dn2cpp_castclass, dn2cpp_unbox
  6. Atomic allocation for pointer-free boxes (dn2cpp_box(..., dn2cpp_no_gc_refs)) and
     pointer-free classes (dn2cpp_alloc_atomic_zero), with zero-init & GC retention verification
  7. Entry-block dominating .cctor guard deduplication (preserving lazy-loop and try-block guards)
  8. Float/double -> integer saturation & NaN/boundary semantics

Exit 77 (ctest SKIP_RETURN_CODE) without csc, a dn2cpp checkout, .NET 11, cmake or g++.

    python -I tests/dn2cpp/fastpath_opt_test.py [--work DIR]
"""
import argparse
import os
import shutil
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "recovered"))
sys.path.insert(0, str(ROOT / "tests" / "dn2cpp"))
import build  # noqa: E402
import vita  # noqa: E402
from box_elision_test import extract_functions  # noqa: E402
from native_invokers_test import Fail, cached_cli, clean_env, framework_csc, run, source_fingerprint  # noqa: E402

SKIP = 77

EXPECTED = {
    "interfaces": "10,20,31,40,20,20,105,there,3,10,1,0,1",
    "byref": "fast-ok|out-ok|elem1|1|1|1|post-md-ok|elem0|1",
    "bounds_elem": "10,30,-200,-200,-200,-200,-200,-100,-200,-100|5|252|3|401|50010|155|9999999995|19|16|3288|1|55|first:second:16:5",
    "casts_store": "1,1,1,1,1,1,1,20,1,20,1,77,9,42,42,1,1",
    "atomic_gc": "1,66,15,1,1,123",
    "cctor": "0,0,46,1,33,1,1,1",
    "conv": "42,-42,0,2147483647,-2147483648,0,0,0,4294967295,2147483647,-2147483648,4294967295,32767,1000000000000",
}


def parse(text):
    return dict(line.split("=", 1) for line in text.splitlines() if "=" in line)


def find_func(funcs, name_substr):
    hits = [(sig, body) for sig, body in funcs if name_substr in sig]
    if len(hits) != 1:
        raise Fail(f"expected 1 generated function matching {name_substr!r}, found {len(hits)}")
    return hits[0]


def check_codegen(gen_dir):
    funcs = extract_functions(gen_dir)
    failures = []

    # 1. dn2cpp_elem_addr<sizeof(T)> emitted for typed primitive & struct arrays, with ZERO duplicate dn2cpp_bounds_check
    elem_cases = [
        ("Probe_SumFloatArray", "dn2cpp_elem_addr<sizeof(float)>("),
        ("Probe_SumDoubleArray", "dn2cpp_elem_addr<sizeof(double)>("),
        ("Probe_SumByteArray", "dn2cpp_elem_addr<sizeof(uint8_t)>("),
        ("Probe_SumShortArray", "dn2cpp_elem_addr<sizeof(int16_t)>("),
        ("Probe_SumLongArray", "dn2cpp_elem_addr<sizeof(int64_t)>("),
        ("Probe_SumVec3Array", "dn2cpp_elem_addr<sizeof("),
    ]
    for fn_name, want_call in elem_cases:
        sig, body = find_func(funcs, fn_name)
        if want_call not in body:
            failures.append(f"{fn_name}: missing {want_call!r} in:\n{body}")
        if "dn2cpp_elem_addr(" in body:
            failures.append(f"{fn_name}: unexpected runtime-stride dn2cpp_elem_addr() in:\n{body}")
        if "dn2cpp_bounds_check(" in body:
            failures.append(f"{fn_name}: unexpected duplicate dn2cpp_bounds_check() in:\n{body}")

    # 2. Pointer-free boxing emits 2-arg dn2cpp_box(ti, &v) (routing to atomic dn2cpp_box_fixed/dn2cpp_box_large_no_refs);
    #    ref-containing struct boxing MUST emit 3-arg dn2cpp_box(ti, &v, sizeof(...))
    for fn_name in ("Probe_BoxInt", "Probe_BoxVec3", "Probe_BoxNullableVec3"):
        _, body = find_func(funcs, fn_name)
        if "dn2cpp_box(" not in body:
            failures.append(f"{fn_name}: missing dn2cpp_box() in:\n{body}")
        if "sizeof(" in body and "dn2cpp_box(" in body:
            failures.append(f"{fn_name}: expected 2-arg ref-free dn2cpp_box(ti, &v), got sizeof() in:\n{body}")
    for fn_name in ("Probe_BoxNamedVec", "Probe_BoxNestedRef"):
        _, body = find_func(funcs, fn_name)
        if "dn2cpp_box(" not in body or "sizeof(" not in body:
            failures.append(f"{fn_name}: MUST use 3-arg scanned dn2cpp_box(ti, &v, sizeof(...)) for ref-containing struct!\n{body}")

    # 3. Pointer-free class newobj emits dn2cpp_alloc_atomic_zero; ref/finalizable classes MUST use dn2cpp_alloc
    for fn_name in ("Probe_MakeScalarNode", "Probe_MakeDerivedScalar"):
        _, body = find_func(funcs, fn_name)
        if "dn2cpp_alloc_atomic_zero(" not in body:
            failures.append(f"{fn_name}: missing dn2cpp_alloc_atomic_zero()")
    for fn_name in ("Probe_MakeRefHolder", "Probe_MakeDerivedFromRef", "Probe_MakeNestedRefHolder", "Probe_MakeFinalizableScalar"):
        _, body = find_func(funcs, fn_name)
        if "dn2cpp_alloc(" not in body:
            failures.append(f"{fn_name}: missing dn2cpp_alloc()")
        if "dn2cpp_alloc_atomic_zero(" in body:
            failures.append(f"{fn_name}: MUST NOT use dn2cpp_alloc_atomic_zero() for ref/finalizable class!")

    # 4. Entry-block .cctor guard dominance:
    #    - CctorEntryDominatedLoop: exactly 1 __ensure() call (deduplicated inside loop)
    #    - CctorLazyLoopOnly: 1 __ensure() call inside the loop (NOT hoisted before loop header!)
    #    - CctorTryDoesNotDominate: 2 __ensure() calls (try block never dominates post-catch)
    _, dom_body = find_func(funcs, "Probe_CctorEntryDominatedLoop")
    dom_count = dom_body.count("__ensure();")
    if dom_count != 1:
        failures.append(f"Probe_CctorEntryDominatedLoop: expected 1 __ensure(), got {dom_count}")

    _, lazy_body = find_func(funcs, "Probe_CctorLazyLoopOnly")
    lazy_count = lazy_body.count("__ensure();")
    if lazy_count != 1:
        failures.append(f"Probe_CctorLazyLoopOnly: expected 1 __ensure(), got {lazy_count}")
    first_label = lazy_body.find("IL_")
    first_ensure = lazy_body.find("__ensure();")
    if first_label < 0 or first_ensure < first_label:
        failures.append("Probe_CctorLazyLoopOnly: __ensure() must NOT be hoisted before loop label")

    _, try_body = find_func(funcs, "Probe_CctorTryDoesNotDominate")
    try_count = try_body.count("__ensure();")
    if try_count < 2:
        failures.append(f"Probe_CctorTryDoesNotDominate: expected >= 2 __ensure() calls across try blocks, got {try_count}")

    print("codegen check: elem_addr_t, no duplicate bounds_check, atomic box/newobj, cctor dominance OK")
    return failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "tests" / "fastpath-opt")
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

        fixture = run_dir / "FastPathOptFixture.dll"
        run([csc, "-nologo", "-optimize+", "-target:library", f"-out:{fixture}",
             ROOT / "tests" / "dn2cpp" / "FastPathOptFixture.cs"], "csc FastPathOptFixture.cs", 120)

        gen = run_dir / "gen"
        run([p.dotnet, cli, fixture, "--auto-ref", "--no-ildiet", "-o", gen],
            "transpile FastPathOptFixture", 900, env=env)

        failures = check_codegen(gen)

        rt = work / "rt-build"
        gc_source = (ROOT / "runtime" / "dn2cpp" / "dn2cpp_gc_pc.c").as_posix()
        if not (rt / "CMakeCache.txt").exists():
            run(["cmake", "-G", "Ninja", "-S", dn2cpp / "runtime", "-B", rt, "-DDN2CPP_GC_BACKEND=upstream",
                 f"-DDN2CPP_GC_SOURCE={gc_source}", "-DDN2CPP_USE_CURL=OFF", "-DDN2CPP_USE_ZLIB=OFF",
                 "-DDN2CPP_USE_BROTLI=OFF", "-DDN2CPP_USE_ZSTD=OFF", "-DDN2CPP_USE_HIGHWAY=OFF", "-DDN2CPP_PCH=OFF",
                 "-DDN2CPP_MAX_STACK_FRAME="], "cmake configure (dn2cpp runtime)", 600, env=env)
        run(["cmake", "--build", rt, "--parallel", "6", "--target", "dn2cpp_runtime", "dn2cpp_gc"],
            "dn2cpp runtime build", 3600, env=env)

        inc = [f"-I{ROOT / 'runtime' / 'dn2cpp'}", f"-I{dn2cpp / 'runtime' / 'core'}",
               f"-I{dn2cpp / 'third_party' / 'bdwgc-upstream' / 'include'}"]
        flags = ["-std=gnu++17", "-O2", "-fexceptions", "-Wno-invalid-offsetof", "-fno-strict-overflow", "-fwrapv",
                 "-ffp-contract=off", "-fno-strict-aliasing", "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS",
                 "-DRADICAL_DN2CPP_BUILD_DLL"]
        bridge = []
        for src in (ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp", ROOT / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp"):
            obj = run_dir / f"{src.stem}.o"
            run(["g++", *flags, *inc, "-c", src, "-o", obj], f"g++ {src.name}", 900)
            bridge.append(obj)
        host = run_dir / "probe_host.exe"
        run(["g++", "-std=c++17", "-O1", "-static", f"-I{ROOT / 'runtime'}",
             ROOT / "tests" / "dn2cpp" / "float_probe_host.cpp",
             ROOT / "runtime" / "scripting" / "il2cpp_api.cpp", ROOT / "runtime" / "core" / "log.cpp",
             ROOT / "runtime" / "core" / "native_thread.cpp", "-o", host], "g++ float_probe_host.cpp", 600)

        objs = []
        for src in sorted(gen.glob("generated*.cpp")):
            obj = gen / f"{src.stem}.o"
            run(["g++", *flags, *inc, f"-I{gen}", "-c", src, "-o", obj], f"g++ {src.name}", 900)
            objs.append(obj)
        dll = gen / "GameAssembly.dll"
        run(["g++", "-shared", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
             "-o", dll, *bridge, *objs, rt / "libdn2cpp_runtime.a", rt / "libdn2cpp_gc.a", "-lbcrypt", "-lws2_32",
             "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll"], "link FastPathOptFixture", 600)

        # Run once normally and once with RADICAL_GC_VERIFY_BARRIERS=1 to ensure zero missed barriers.
        for label, extra_env in (("default", {}), ("gc-verify-barriers", {"RADICAL_GC_VERIFY_BARRIERS": "1"})):
            run_env = {**os.environ, **extra_env}
            res = run([host, dll, "FastPathOptFixture", "Probe"], f"Probe.Run ({label})", 120, env=run_env)
            combined = (res.stdout or "") + "\n" + (res.stderr or "")
            if "MISSED BARRIER" in combined:
                failures.append(f"{label}: MISSED BARRIER detected in GC barrier verifier!\n{combined}")
            got = parse(res.stdout)
            for name, value in EXPECTED.items():
                if got.get(name) != value:
                    failures.append(f"{label} runtime {name}: got {got.get(name)!r}, want {value!r}")

        for f in failures:
            print(f"FAIL: {f}")
    except Fail as e:
        print(f"FAIL: {e}")
        return 1
    print(f"{'FAILED' if failures else 'ok'} ({len(failures)} failures, {time.monotonic() - started:.1f} s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
