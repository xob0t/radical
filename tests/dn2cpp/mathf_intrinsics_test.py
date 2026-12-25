"""End-to-end codegen + runtime verification for single-precision UnityEngine.Mathf intrinsics
in tools/dn2cpp-radical/RadicalCallIntrinsics.cs.

Compiles tests/dn2cpp/MathfIntrinsicsFixture.cs -> transpiles with tools/dn2cpp-radical under
both default (ieee32) and --float-semantics mono -> inspects emitted C++ bodies to confirm:
  1. All 20 intrinsified UnityEngine.Mathf methods lower inline (zero Mathf_*_m call sites),
  2. Sqrt/Floor/Ceil/Round/*ToInt use single-precision <cmath> with zero double promotion,
  3. Transcendentals (Sin/Cos), params-array Min, and [InternalCall] PerlinNoise are untouched,
  4. Delegate bindings synthesize valid callable bodies via CompileIntrinsicCallWrapper(),
  5. Runtime results match Unity's exact semantics across special values, ties-to-even, 4,096+
     PRNG bit patterns, evaluation order, nested calls, and ieee32 vs mono float semantics.

Exit 77 (ctest SKIP_RETURN_CODE) without csc, a dn2cpp checkout, .NET 11, cmake or g++.

    python -I tests/dn2cpp/mathf_intrinsics_test.py [--work DIR]
"""
import argparse
import re
import shutil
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


def parse(text):
    return dict(line.split("=", 1) for line in text.splitlines() if "=" in line)


def extract_functions(gen_dir):
    """Return dict mapping Probe_<Name> prefix -> full C++ function body text."""
    funcs = {}
    files = [*sorted(gen_dir.glob("generated*.cpp"))]
    if (gen_dir / "generated.h").is_file():
        files.append(gen_dir / "generated.h")
    for src in files:
        lines = src.read_text(encoding="utf-8", errors="replace").splitlines()
        i = 0
        n = len(lines)
        while i < n:
            line = lines[i]
            if "Probe_Call" in line and "(" in line and not line.startswith(("//", "#")) and not line.rstrip().endswith(";"):
                j = i
                if not line.rstrip().endswith("{"):
                    if i + 1 < n and lines[i + 1] == "{":
                        j = i + 1
                    else:
                        i += 1
                        continue
                end = j + 1
                while end < n and lines[end] != "}":
                    end += 1
                m = re.search(r"\b(Probe_Call[A-Za-z0-9]+)_m\d+\b", line)
                if m:
                    funcs[m.group(1)] = "\n".join(lines[i:end + 1])
                i = end + 1
                continue
            i += 1
    return funcs


def check_codegen(gen_dir, mode):
    funcs = extract_functions(gen_dir)
    failures = []

    expected_inline = {
        "Probe_CallSqrt": "std::sqrt(static_cast<float>(",
        "Probe_CallFloor": "std::floor(static_cast<float>(",
        "Probe_CallCeil": "std::ceil(static_cast<float>(",
        "Probe_CallRound": "std::nearbyint(static_cast<float>(",
        "Probe_CallFloorToInt": "dn2cpp_convert_to_integer_native<int32_t>(std::floor(static_cast<float>(",
        "Probe_CallCeilToInt": "dn2cpp_convert_to_integer_native<int32_t>(std::ceil(static_cast<float>(",
        "Probe_CallRoundToInt": "dn2cpp_convert_to_integer_native<int32_t>(std::nearbyint(static_cast<float>(",
        "Probe_CallAbsF": "std::fabs(static_cast<float>(",
        "Probe_CallAbsI": "dn2cpp_math_abs_int(static_cast<int32_t>(",
        "Probe_CallMinF": " < ",
        "Probe_CallMinI": " < ",
        "Probe_CallMaxF": " > ",
        "Probe_CallMaxI": " > ",
        "Probe_CallClampF": " < ",
        "Probe_CallClampI": " < ",
        "Probe_CallClamp01": "0.0f",
        "Probe_CallSign": ">= 0.0f",
        "Probe_CallLerp": "1.0f",
        "Probe_CallLerpUnclamped": "static_cast<float>(",
        "Probe_CallInverseLerp": "!= ",
    }

    for fn_name, must_contain in expected_inline.items():
        body = funcs.get(fn_name)
        if body is None:
            failures.append(f"[{mode}] missing generated function {fn_name}")
            continue
        if re.search(r"\bMathf_[A-Za-z0-9]+_m\d+\(", body):
            failures.append(f"[{mode}] {fn_name} still calls Mathf_* wrapper instead of inline intrinsic:\n{body}")
        if must_contain not in body:
            failures.append(f"[{mode}] {fn_name} missing expected lowering {must_contain!r}:\n{body}")
        # Single-precision functions must never promote through double in ieee32 mode (and unary/min/max/clamp/sign never in mono either).
        if fn_name not in ("Probe_CallLerp", "Probe_CallLerpUnclamped", "Probe_CallInverseLerp") or mode == "ieee32":
            if "(double)" in body or "static_cast<double>" in body:
                failures.append(f"[{mode}] {fn_name} unexpectedly widened to double:\n{body}")
        elif mode == "mono":
            if "static_cast<double>" not in body:
                failures.append(f"[{mode}] {fn_name} missing double intermediate under --float-semantics mono:\n{body}")

    # Non-intrinsified methods must remain untouched:
    sincos = funcs.get("Probe_CallSinCos")
    if sincos is None or "Mathf_Sin_m" not in sincos or "Mathf_Cos_m" not in sincos:
        failures.append(f"[{mode}] Probe_CallSinCos unexpectedly altered:\n{sincos}")
    params_min = funcs.get("Probe_CallMinParams")
    if params_min is None or "Mathf_Min_m" not in params_min:
        failures.append(f"[{mode}] Probe_CallMinParams unexpectedly altered:\n{params_min}")
    perlin = funcs.get("Probe_CallPerlin")
    if perlin is None or "UnityEngine.Mathf::PerlinNoise(System.Single,System.Single)" not in perlin:
        failures.append(f"[{mode}] Probe_CallPerlin lost icall slot lowering:\n{perlin}")

    # Nested calls must compile cleanly with zero Mathf_* calls.
    nested = funcs.get("Probe_CallNested")
    if nested is None or re.search(r"\bMathf_[A-Za-z0-9]+_m\d+\(", nested):
        failures.append(f"[{mode}] Probe_CallNested still calls Mathf_* wrapper:\n{nested}")

    if not failures:
        print(f"codegen check ({mode}): all 20 Mathf intrinsics lowered inline; Sin/Cos/params-Min/PerlinNoise untouched")
    return failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "tests" / "mathf-intrinsics")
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
    failures = []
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

        fixture = run_dir / "MathfFixture.dll"
        run([csc, "-nologo", "-optimize+", "-target:library", f"-out:{fixture}",
             ROOT / "tests" / "dn2cpp" / "MathfIntrinsicsFixture.cs"], "csc MathfIntrinsicsFixture.cs", 120)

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
        run(["g++", "-std=c++17", "-O1", "-static", f"-I{ROOT / 'runtime'}", ROOT / "tests" / "dn2cpp" / "float_probe_host.cpp",
             ROOT / "runtime" / "scripting" / "il2cpp_api.cpp", ROOT / "runtime" / "core" / "log.cpp",
             ROOT / "runtime" / "core" / "native_thread.cpp", "-o", host], "g++ float_probe_host.cpp", 600)

        results = {}
        for mode, extra_flags in (("ieee32", []), ("mono", ["--float-semantics", "mono"])):
            gen = run_dir / f"gen-{mode}"
            run([p.dotnet, cli, fixture, "--auto-ref", "--no-ildiet", "-o", gen, *extra_flags],
                f"transpile ({mode})", 900, env=env)
            failures.extend(check_codegen(gen, mode))

            objs = []
            for src in sorted(gen.glob("generated*.cpp")):
                obj = gen / f"{src.stem}.o"
                run(["g++", *flags, *inc, f"-I{gen}", "-c", src, "-o", obj], f"g++ {mode}/{src.name}", 900)
                objs.append(obj)
            dll = gen / "GameAssembly.dll"
            run(["g++", "-shared", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
                 "-o", dll, *bridge, *objs, rt / "libdn2cpp_runtime.a", rt / "libdn2cpp_gc.a", "-lbcrypt", "-lws2_32",
                 "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll"], f"link {mode}", 600)
            got = parse(run([host, dll, "MathfFixture", "Probe"], f"Probe.Run ({mode})", 120).stdout)
            results[mode] = got

            expected = {
                "unary_diffs": "0",
                "edge_fail": "0",
                "side_log": "abcdefghijklmnopqrstuvwxy",
                "delegates_ok": "20",
                "params_min": "C0000000",  # -2.0f
                "mono_lerp_match": "1",
                "mono_lerpu_match": "1",
                "mono_inv_match": "1",
            }
            for k, want in expected.items():
                if got.get(k) != want:
                    failures.append(f"[{mode}] {k}: got {got.get(k)!r}, want {want!r}")
            print(f"runtime ({mode}): unary_diffs={got.get('unary_diffs')} edge_fail={got.get('edge_fail')} "
                  f"delegates_ok={got.get('delegates_ok')}/20 lerp_bits={got.get('lerp_bits')}")

        # Both modes must agree on SinCos (double-precision transcendental), and diverge on the Lerp discriminator.
        if results["ieee32"].get("sincos") != results["mono"].get("sincos"):
            failures.append(f"sincos differed between ieee32 and mono: {results['ieee32'].get('sincos')} vs {results['mono'].get('sincos')}")
        if results["ieee32"].get("lerp_bits") == results["mono"].get("lerp_bits"):
            failures.append(f"lerp_bits failed to distinguish ieee32 from mono: both {results['ieee32'].get('lerp_bits')!r}")

        for f in failures:
            print(f"FAIL: {f}")
    except Fail as e:
        print(f"FAIL: {e}")
        return 1
    print(f"{'FAILED' if failures else 'ok'} ({len(failures)} failures, {time.monotonic() - started:.1f} s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
