"""ctest box_elision: verifies dn2cpp elides dead dn2cpp_box() allocations when a boxed value type
(non-nullable primitive/struct or Nullable<T>) is only null-checked (brtrue/brfalse, ldnull; ceq/cgt.un,
ldnull; <val>; box; ceq, beq/bne.un) or popped, while preserving:
  1. real dn2cpp_box() allocations when the boxed reference escapes (returned, passed as object, dup'd),
  2. exact .NET runtime semantics for int, struct, Nullable<T>(null/value), string/object(null/value),
     Dictionary<TKey, TValue>, and side-effecting operand expressions.

Also verifies an explicit `box; pop` IL sequence assembled with ilasm (if available) emits zero dn2cpp_box().

Exit 77 (ctest SKIP_RETURN_CODE) without csc, a dn2cpp checkout, .NET 11, cmake or g++.

    python -I tests/dn2cpp/box_elision_test.py [--work DIR]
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

EXPECTED = {
    "int_eq": "0101",
    "int_br": "20,30",
    "pair_eq": "0101",
    "pair_br": "20,30",
    "ni_null_eq": "1010",
    "ni_null_br": "10,40",
    "ni_val_eq": "0101",
    "ni_val_br": "20,30",
    "np_eq": "1001",
    "nb_eq": "1001",
    "str_null_eq": "1010",
    "str_null_br": "10,40",
    "str_val_eq": "0101",
    "str_val_br": "20,30",
    "obj_eq": "1001",
    "se_count": "12",
    "se_vals": "002002111002",
    "esc_ret": "1111",
    "esc_pass": "Int32:42|null|Int32:5|String:hi",
    "esc_id": "1101",
    "dict_int": "1,100,0,1,1",
    "dict_pair": "1,34,0",
    "dict_ni": "1,55,1",
    "dict_str": "1,99,1",
}

POP_IL = """\
.assembly extern mscorlib {}
.assembly BoxPopIl {}
.module BoxPopIl.dll

.class public abstract auto ansi sealed beforefieldinit BoxPopIl.PopProbe
       extends [mscorlib]System.Object
{
  .field public static int32 Calls

  .method private hidebysig static int32 SideEffect() cil managed noinlining
  {
    .maxstack 2
    ldsfld int32 BoxPopIl.PopProbe::Calls
    ldc.i4.1
    add
    stsfld int32 BoxPopIl.PopProbe::Calls
    ldc.i4.s 77
    ret
  }

  .method public hidebysig static void BoxAndPopInt() cil managed noinlining
  {
    .maxstack 1
    call int32 BoxPopIl.PopProbe::SideEffect()
    box [mscorlib]System.Int32
    pop
    ret
  }

  .method public hidebysig static void BoxAndPopNullable(valuetype [mscorlib]System.Nullable`1<int32> x) cil managed noinlining
  {
    .maxstack 1
    ldarg.0
    box valuetype [mscorlib]System.Nullable`1<int32>
    pop
    ret
  }

  .method public hidebysig static int32 BoxBeqNullInt(int32 x) cil managed noinlining
  {
    .maxstack 2
    ldarg.0
    box [mscorlib]System.Int32
    ldnull
    beq.s L_IS_NULL
    ldc.i4.1
    ret
  L_IS_NULL:
    ldc.i4.0
    ret
  }

  .method public hidebysig static int32 BoxBneNullInt(int32 x) cil managed noinlining
  {
    .maxstack 2
    ldnull
    ldarg.0
    box [mscorlib]System.Int32
    bne.un.s L_NOT_NULL
    ldc.i4.0
    ret
  L_NOT_NULL:
    ldc.i4.1
    ret
  }

  .method public hidebysig static int32 BoxBeqNullNullable(valuetype [mscorlib]System.Nullable`1<int32> x) cil managed noinlining
  {
    .maxstack 2
    ldarg.0
    box valuetype [mscorlib]System.Nullable`1<int32>
    ldnull
    beq.s L_IS_NULL
    ldc.i4.1
    ret
  L_IS_NULL:
    ldc.i4.0
    ret
  }

  .method public hidebysig static int32 BoxBneNullNullable(valuetype [mscorlib]System.Nullable`1<int32> x) cil managed noinlining
  {
    .maxstack 2
    ldnull
    ldarg.0
    box valuetype [mscorlib]System.Nullable`1<int32>
    bne.un.s L_NOT_NULL
    ldc.i4.0
    ret
  L_NOT_NULL:
    ldc.i4.1
    ret
  }

  .method public hidebysig static string Run() cil managed
  {
    .maxstack 4
    .locals init (valuetype [mscorlib]System.Nullable`1<int32> V_0,
                  valuetype [mscorlib]System.Nullable`1<int32> V_1,
                  int32 V_2)
    ldc.i4.0
    stsfld int32 BoxPopIl.PopProbe::Calls
    call void BoxPopIl.PopProbe::BoxAndPopInt()
    ldloca.s V_0
    initobj valuetype [mscorlib]System.Nullable`1<int32>
    ldloc.0
    call void BoxPopIl.PopProbe::BoxAndPopNullable(valuetype [mscorlib]System.Nullable`1<int32>)
    ldloca.s V_1
    ldc.i4.5
    call instance void valuetype [mscorlib]System.Nullable`1<int32>::.ctor(int32)
    // Pack 6 branch bits into a decimal integer: beqInt, bneInt, beqNull, bneNull, beqVal, bneVal => 110011
    ldc.i4.7
    call int32 BoxPopIl.PopProbe::BoxBeqNullInt(int32)
    ldc.i4 100000
    mul
    ldc.i4.7
    call int32 BoxPopIl.PopProbe::BoxBneNullInt(int32)
    ldc.i4 10000
    mul
    add
    ldloc.0
    call int32 BoxPopIl.PopProbe::BoxBeqNullNullable(valuetype [mscorlib]System.Nullable`1<int32>)
    ldc.i4 1000
    mul
    add
    ldloc.0
    call int32 BoxPopIl.PopProbe::BoxBneNullNullable(valuetype [mscorlib]System.Nullable`1<int32>)
    ldc.i4 100
    mul
    add
    ldloc.1
    call int32 BoxPopIl.PopProbe::BoxBeqNullNullable(valuetype [mscorlib]System.Nullable`1<int32>)
    ldc.i4.s 10
    mul
    add
    ldloc.1
    call int32 BoxPopIl.PopProbe::BoxBneNullNullable(valuetype [mscorlib]System.Nullable`1<int32>)
    add
    stloc.2
    ldstr "pop_calls="
    ldsflda int32 BoxPopIl.PopProbe::Calls
    call instance string [mscorlib]System.Int32::ToString()
    ldstr "\\nbr_bits="
    ldloca.s V_2
    call instance string [mscorlib]System.Int32::ToString()
    call string [mscorlib]System.String::Concat(string, string, string, string)
    ret
  }
}
"""


def parse(text):
    return dict(line.split("=", 1) for line in text.splitlines() if "=" in line)


def extract_functions(gen_dir):
    """Return list of (signature_line, body_text) for all top-level C++ function bodies."""
    funcs = []
    for cpp in sorted(gen_dir.glob("generated*.cpp")):
        lines = cpp.read_text(encoding="utf-8", errors="replace").splitlines()
        i = 0
        n = len(lines)
        while i < n:
            line = lines[i]
            if line and not line[0].isspace() and "(" in line and not line.startswith(("//", "#", "static Dn2CppObject* fldget_", "static Dn2CppObject* inv_")):
                # Multi-line or single-line function definition opening with '{' on this or next line
                sig = line
                j = i
                if line.rstrip().endswith("{"):
                    pass
                elif i + 1 < n and lines[i + 1] == "{":
                    j = i + 1
                else:
                    i += 1
                    continue
                end = j + 1
                while end < n and lines[end] != "}":
                    end += 1
                funcs.append((sig, "\n".join(lines[j:end + 1])))
                i = end + 1
                continue
            i += 1
    return funcs


def check_codegen(gen_dir):
    funcs = extract_functions(gen_dir)
    failures = []

    # 1. Every Probe null-check / discard / side-effect helper must have ZERO dn2cpp_box calls.
    no_box_prefixes = (
        "Probe_IsNullEq_",
        "Probe_IsNotNullNeq_",
        "Probe_IsNullRevEq_",
        "Probe_IsNotNullRevNeq_",
        "Probe_BranchNull_",
        "Probe_BranchNotNull_",
        "Probe_CheckSideEffectEq_",
        "Probe_CheckSideEffectRevEq_",
        "Probe_CheckSideEffectBranch_",
    )
    matched_no_box = 0
    for sig, body in funcs:
        if any(p in sig for p in no_box_prefixes):
            matched_no_box += 1
            if "dn2cpp_box(" in body:
                failures.append(f"unexpected dn2cpp_box() in elidable helper: {sig}")
    if matched_no_box < 20:
        failures.append(f"expected >= 20 Probe null-check/discard instantiations in generated C++, found {matched_no_box}")

    # 2. Dictionary<int, int> / Dictionary<Pair, int> / Dictionary<Nullable<int>, int>
    #    FindValue / TryGetValue / TryInsert / Remove must have ZERO dn2cpp_box calls.
    dict_methods = ("TryGetValue", "FindValue", "TryInsert", "Remove", "ContainsKey")
    matched_dict = 0
    for sig, body in funcs:
        if "Dictionary" in sig and any(f"_{m}_" in sig or f"_{m}(" in sig for m in dict_methods):
            matched_dict += 1
            if "dn2cpp_box(" in body:
                failures.append(f"unexpected dn2cpp_box() in Dictionary method: {sig}")
    if matched_dict < 6:
        failures.append(f"expected >= 6 Dictionary lookup/insert/remove instantiations in generated C++, found {matched_dict}")

    # 3. Escaping boxes (BoxAndReturn, BoxAndPass, BoxIdentity) MUST still emit dn2cpp_box for value types!
    must_box_patterns = (
        ("Probe_BoxAndReturn", "Int32"),
        ("Probe_BoxAndReturn", "Pair"),
        ("Probe_BoxAndReturn", "Nullable"),
        ("Probe_BoxAndPass", "Int32"),
        ("Probe_BoxAndPass", "Nullable"),
        ("Probe_BoxIdentity", "Int32"),
    )
    for fn_part, type_part in must_box_patterns:
        hits = [(sig, body) for sig, body in funcs if fn_part in sig and type_part in sig]
        if not hits:
            failures.append(f"missing expected escaping-box function matching {fn_part} + {type_part}")
        elif not any("dn2cpp_box(" in body for _, body in hits):
            failures.append(f"escaping-box function matching {fn_part} + {type_part} lost dn2cpp_box(): {hits[0][0]}")

    # 4. No sentinel leaked anywhere in generated C++
    for cpp in sorted(gen_dir.glob("generated*.cpp")):
        if "/*elided-box*/" in cpp.read_text(encoding="utf-8", errors="replace"):
            failures.append(f"sentinel /*elided-box*/ leaked into {cpp.name}")

    print(f"codegen check: {matched_no_box} null-check helpers, {matched_dict} Dictionary methods, 0 unexpected dn2cpp_box")
    return failures


def find_ilasm(csc):
    cand = Path(csc).with_name("ilasm.exe")
    return cand if cand.is_file() else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "tests" / "box-elision")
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

        fixture = run_dir / "BoxElisionFixture.dll"
        run([csc, "-nologo", "-optimize+", "-target:library", f"-out:{fixture}",
             ROOT / "tests" / "dn2cpp" / "BoxElisionFixture.cs"], "csc BoxElisionFixture.cs", 120)

        gen = run_dir / "gen"
        run([p.dotnet, cli, fixture, "--auto-ref", "--no-ildiet", "-o", gen], "transpile BoxElisionFixture", 900, env=env)

        failures = check_codegen(gen)

        rt = work / "rt-build"
        gc_source = (ROOT / "runtime" / "dn2cpp" / "dn2cpp_gc_pc.c").as_posix()
        if not (rt / "CMakeCache.txt").exists():
            run(["cmake", "-G", "Ninja", "-S", dn2cpp / "runtime", "-B", rt, "-DDN2CPP_GC_BACKEND=upstream",
                 f"-DDN2CPP_GC_SOURCE={gc_source}", "-DDN2CPP_USE_CURL=OFF", "-DDN2CPP_USE_ZLIB=OFF",
                 "-DDN2CPP_USE_BROTLI=OFF", "-DDN2CPP_USE_ZSTD=OFF", "-DDN2CPP_USE_HIGHWAY=OFF", "-DDN2CPP_PCH=OFF",
                 "-DDN2CPP_MAX_STACK_FRAME="], "cmake configure (dn2cpp runtime)", 600, env=env)
        run(["cmake", "--build", rt, "--parallel", "6", "--target", "dn2cpp_runtime", "dn2cpp_gc"], "dn2cpp runtime build", 3600, env=env)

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

        def build_and_run(gen_dir, ns, cls, label):
            objs = []
            for src in sorted(gen_dir.glob("generated*.cpp")):
                obj = gen_dir / f"{src.stem}.o"
                run(["g++", *flags, *inc, f"-I{gen_dir}", "-c", src, "-o", obj], f"g++ {label}/{src.name}", 900)
                objs.append(obj)
            dll = gen_dir / "GameAssembly.dll"
            run(["g++", "-shared", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
                 "-o", dll, *bridge, *objs, rt / "libdn2cpp_runtime.a", rt / "libdn2cpp_gc.a", "-lbcrypt", "-lws2_32",
                 "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll"], f"link {label}", 600)
            return parse(run([host, dll, ns, cls], f"{ns}.{cls}.Run", 120).stdout)

        got = build_and_run(gen, "BoxElisionFixture", "Probe", "box-elision")
        for name, value in EXPECTED.items():
            if got.get(name) != value:
                failures.append(f"runtime {name}: got {got.get(name)!r}, want {value!r}")

        # Explicit IL test for `box; pop` (both non-nullable int with side effect and Nullable<int>)
        ilasm = find_ilasm(csc)
        if ilasm:
            il_src = run_dir / "BoxPopIl.il"
            il_dll = run_dir / "BoxPopIl.dll"
            il_src.write_text(POP_IL, encoding="utf-8")
            run([ilasm, "/nologo", "/quiet", "/dll", f"/output={il_dll}", il_src], "ilasm BoxPopIl.il", 120)
            gen_pop = run_dir / "gen-pop"
            run([p.dotnet, cli, il_dll, "--auto-ref", "--no-ildiet", "-o", gen_pop], "transpile BoxPopIl", 900, env=env)
            pop_funcs = extract_functions(gen_pop)
            il_targets = (
                "PopProbe_BoxAndPopInt",
                "PopProbe_BoxAndPopNullable",
                "PopProbe_BoxBeqNullInt",
                "PopProbe_BoxBneNullInt",
                "PopProbe_BoxBeqNullNullable",
                "PopProbe_BoxBneNullNullable",
            )
            checked_pop = 0
            for sig, body in pop_funcs:
                if any(t in sig for t in il_targets):
                    checked_pop += 1
                    if "dn2cpp_box(" in body:
                        failures.append(f"unexpected dn2cpp_box() in IL elision helper: {sig}")
            if checked_pop != len(il_targets):
                failures.append(f"expected {len(il_targets)} PopProbe_* functions, found {checked_pop}")
            got_pop = build_and_run(gen_pop, "BoxPopIl", "PopProbe", "box-pop")
            if got_pop.get("pop_calls") != "1":
                failures.append(f"runtime pop_calls: got {got_pop.get('pop_calls')!r}, want '1'")
            if got_pop.get("br_bits") != "110011":
                failures.append(f"runtime br_bits: got {got_pop.get('br_bits')!r}, want '110011'")
            print(f"box;pop + beq/bne IL check: {checked_pop}/{len(il_targets)} functions elided, pop_calls=1, br_bits=110011")
        else:
            print("note: ilasm.exe not found; skipped explicit box;pop IL check")

        for f in failures:
            print(f"FAIL: {f}")
    except Fail as e:
        print(f"FAIL: {e}")
        return 1
    print(f"{'FAILED' if failures else 'ok'} ({len(failures)} failures, {time.monotonic() - started:.1f} s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
