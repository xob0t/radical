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


# C# 9+ covariant-return override of a closed generic base over a non-generic root.
# Compiled with Roslyn csc.dll from the .NET SDK (stock .NET Framework csc.exe is C# 5)
# so the compiler emits a real .override (MethodImpl) row targeting CovGenBase<int>::Create.
# Declared with CovDogLeaf before CovNonGenRoot so both MethodImpl resolution and
# TopologicalByBase generic-base ordering are exercised together.
COVARIANT_OVERRIDE_CS = r"""
namespace RadicalCovariantTest
{
    public class CovAnimal
    {
        public virtual string Kind() => "animal";
    }

    public class CovDog : CovAnimal
    {
        public override string Kind() => "dog";
    }

    public class CovDogLeaf : CovGenBase<int>
    {
        public override CovDog Create() => new CovDog();
    }

    public class CovGenBase<T> : CovNonGenRoot
    {
        public virtual CovAnimal Create() => new CovAnimal();
    }

    public class CovNonGenRoot
    {
        public virtual int Code() => 42;
    }

    public static class CovModuleInit
    {
        public static int InitCount;

        [System.Runtime.CompilerServices.ModuleInitializer]
        internal static void Init()
        {
            InitCount++;
        }
    }

    public static class CovProbe
    {
        public static int Run()
        {
            CovGenBase<int> b0 = new CovGenBase<int>();
            if (b0.Code() != 42 || b0.Create().Kind() != "animal") return 1;
            CovGenBase<int> b = new CovDogLeaf();
            if (b.Code() != 42) return 2;
            CovAnimal a = b.Create();
            if (!(a is CovDog)) return 3;
            if (a.Kind() != "dog") return 4;
            CovNonGenRoot r = b;
            if (r.Code() != 42) return 5;
            return 0;
        }

        public static int RunMetadataDefProbe()
        {
            if (CovModuleInit.InitCount < 1) return 10;
            if (!typeof(int).HasSameMetadataDefinitionAs(typeof(int))) return 11;
            if (typeof(int).HasSameMetadataDefinitionAs(typeof(string))) return 12;
            if (!typeof(object).HasSameMetadataDefinitionAs(typeof(object))) return 13;
            if (!typeof(CovGenBase<int>).HasSameMetadataDefinitionAs(typeof(CovGenBase<string>))) return 14;
            if (!typeof(CovDogLeaf).HasSameMetadataDefinitionAs(typeof(CovDogLeaf))) return 15;
            if (typeof(CovDogLeaf).HasSameMetadataDefinitionAs(typeof(CovDog))) return 16;
            return 0;
        }
    }
}
"""


def _roslyn_csc(sdks_output, major):
    for ver, base in re.findall(r"^(\d+\.[^\s]+)\s+\[([^\]]+)\]", sdks_output, re.M):
        if int(ver.split(".", 1)[0]) >= major:
            cand = Path(base) / ver / "Roslyn" / "bincore" / "csc.dll"
            if cand.is_file():
                return cand
    return None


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
        roslyn_csc = _roslyn_csc(sdks, major)
        if not fw.name.startswith(f"{major}.") or not roslyn_csc:
            print(f"SKIP: need a .NET {major} runtime and compatible SDK (RADICAL_DOTNET)")
            return SKIP

        work = args.work.resolve()
        work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="run-", dir=work) as tmp:
            # Redirect the referenced dn2cpp projects' obj directories too, away from the shared checkout.
            os.environ["ArtifactsPath"] = str(Path(tmp) / "msbuild")
            fingerprint = source_fingerprint(source, p.dotnet, p.dn2cpp_project)
            cli = cached_cli(work / "dn2cpp-cli", fingerprint, p.dotnet, p.dn2cpp, p.dn2cpp_project)
            check_bridge(p, csc, roslyn_csc, cli, fw, Path(tmp), args.runtime_build)
    except (Fail, vita.Failed) as e:
        print(f"FAIL: {e}")
        return 1
    return 0


def check_bridge(p, csc, roslyn_csc, cli, fw, work, runtime_build):
    gen_dir = work / "gen"
    env = clean_env()
    env["DOTNET_PROCESSOR_COUNT"] = "2"

    # 1. Compile UnityBridgeTest.cs with stock Windows csc.exe (mscorlib 4.0)
    test_dll = work / "UnityBridgeTest.dll"
    run([csc, "/nologo", "/target:library", f"/out:{test_dll}", ROOT / "tests" / "dn2cpp" / "UnityBridgeTest.cs"],
        "csc UnityBridgeTest.cs", CSC_TIMEOUT)

    # 1a. Compile CovariantOverride.cs with Roslyn csc.dll (C# 9+ covariant return override)
    cov_cs = work / "CovariantOverride.cs"
    cov_dll = work / "CovariantOverride.dll"
    cov_cs.write_text(COVARIANT_OVERRIDE_CS, encoding="utf-8")
    run([
        p.dotnet, roslyn_csc, "-nologo", "-target:library", "-nostdlib",
        f"-r:{fw / 'System.Private.CoreLib.dll'}",
        f"-r:{fw / 'System.Runtime.dll'}",
        f"-out:{cov_dll}", cov_cs,
    ], "roslyn csc CovariantOverride.cs", CSC_TIMEOUT, env=env)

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
    run([
        p.dotnet, "--fx-version", fw.name, cli, test_dll,
        "-r", cov_dll, "--root-assembly", "CovariantOverride",
        "--auto-ref", "--no-ildiet", "-o", gen_dir,
    ], "transpile UnityBridgeTest.dll", TRANSPILE_TIMEOUT, env=env)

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

    # 2g. Re-entrant CompleteMembers vtable regression: preserved derived generic classes
    #     must have finalizer == nullptr and the exact same vtable slot count as their
    #     non-preserved sibling DerivedA (never shifted down to slot 0).
    vt_entries = {}
    for m in re.finditer(r"static const void\* (vt_\w+)\[\] = \{([^}]*)\};", all_gen_text):
        vt_entries[m.group(1)] = [e.strip() for e in m.group(2).split(",") if e.strip()]

    def _type_info_vtable_and_finalizer(ti_pattern):
        hits = re.findall(
            r"(?:const )?Dn2CppTypeInfo (" + ti_pattern + r") = \{([^\n]+)\};",
            all_gen_text,
        )
        out = {}
        for sym, body in hits:
            # Split top-level comma-separated fields of Dn2CppTypeInfo hot record,
            # respecting "..." string literals (and \" escapes).
            fields = []
            depth = 0
            in_str = False
            escape = False
            start = 0
            for idx, ch in enumerate(body):
                if in_str:
                    if escape:
                        escape = False
                    elif ch == "\\":
                        escape = True
                    elif ch == '"':
                        in_str = False
                    continue
                if ch == '"':
                    in_str = True
                elif ch in "({":
                    depth += 1
                elif ch in ")}":
                    depth -= 1
                elif ch == "," and depth == 0:
                    fields.append(body[start:idx].strip())
                    start = idx + 1
            fields.append(body[start:].strip())
            # hot[2] = Vtable, hot[9] = enumOrFinalizer
            out[sym] = (fields[2], fields[9])
        return out

    for prefix, suffix in (
        ("ReentrantDerived", "Int32"),
        ("ReentrantDerived", "String"),
        ("IfaceDerived", "Int32"),
        ("IfaceDerived", "String"),
    ):
        a_infos = _type_info_vtable_and_finalizer(rf"ti_RadicalBridgeTest_{prefix}A_{suffix}\w*")
        b_infos = _type_info_vtable_and_finalizer(rf"ti_RadicalBridgeTest_{prefix}B_{suffix}\w*")
        if len(a_infos) != 1 or len(b_infos) != 1:
            sys.exit(f"FAIL: expected 1 TypeInfo each for {prefix}A/B_{suffix}, got A={list(a_infos)} B={list(b_infos)}")
        (a_sym, (a_vt, a_fin)), = a_infos.items()
        (b_sym, (b_vt, b_fin)), = b_infos.items()
        if b_fin != "nullptr":
            sys.exit(f"FAIL: {b_sym} has non-null finalizer {b_fin!r} (corrupted vtable slot 0)")
        if a_vt not in vt_entries or b_vt not in vt_entries:
            sys.exit(f"FAIL: missing vtable array definition for {a_sym} ({a_vt}) or {b_sym} ({b_vt})")
        if len(vt_entries[a_vt]) != len(vt_entries[b_vt]):
            sys.exit(f"FAIL: vtable slot count mismatch: {a_sym} ({a_vt}) has {len(vt_entries[a_vt])} slots, "
                     f"{b_sym} ({b_vt}) has {len(vt_entries[b_vt])} slots")

    # Covariant-return override regression (CovDogLeaf : CovGenBase<int> : CovNonGenRoot):
    # CovDogLeaf.Create must override CovGenBase<int>.Create's exact vtable slot via its
    # Roslyn-emitted .override (MethodImpl) row without adding an extra slot or shifting Code().
    cov_root = _type_info_vtable_and_finalizer(r"ti_RadicalCovariantTest_CovNonGenRoot")
    cov_base = _type_info_vtable_and_finalizer(r"ti_RadicalCovariantTest_CovGenBase_Int32\w*")
    cov_leaf = _type_info_vtable_and_finalizer(r"ti_RadicalCovariantTest_CovDogLeaf")
    if len(cov_root) != 1 or len(cov_base) != 1 or len(cov_leaf) != 1:
        sys.exit(f"FAIL: expected 1 TypeInfo each for CovNonGenRoot/CovGenBase_Int32/CovDogLeaf, "
                 f"got root={list(cov_root)} base={list(cov_base)} leaf={list(cov_leaf)}")
    (root_sym, (root_vt, root_fin)), = cov_root.items()
    (base_sym, (base_vt, base_fin)), = cov_base.items()
    (leaf_sym, (leaf_vt, leaf_fin)), = cov_leaf.items()
    for sym, vt, fin in ((root_sym, root_vt, root_fin), (base_sym, base_vt, base_fin), (leaf_sym, leaf_vt, leaf_fin)):
        if fin != "nullptr":
            sys.exit(f"FAIL: {sym} has non-null finalizer {fin!r}")
        if vt not in vt_entries:
            sys.exit(f"FAIL: missing vtable array definition for {sym} ({vt})")
    if len(vt_entries[leaf_vt]) != len(vt_entries[base_vt]):
        sys.exit(f"FAIL: covariant override slot count mismatch: {base_sym} ({base_vt}) has "
                 f"{len(vt_entries[base_vt])} slots, {leaf_sym} ({leaf_vt}) has {len(vt_entries[leaf_vt])} slots")
    code_slots = [i for i, e in enumerate(vt_entries[root_vt]) if "CovNonGenRoot_Code_m" in e]
    base_create_slots = [i for i, e in enumerate(vt_entries[base_vt]) if "CovGenBase_1_Create_m" in e]
    leaf_create_slots = [i for i, e in enumerate(vt_entries[leaf_vt]) if "CovDogLeaf_Create_m" in e]
    if len(code_slots) != 1 or len(base_create_slots) != 1 or leaf_create_slots != base_create_slots:
        sys.exit(f"FAIL: covariant vtable slot binding mismatch: Code={code_slots} "
                 f"base.Create={base_create_slots} leaf.Create={leaf_create_slots}")
    code_slot = code_slots[0]
    if "CovNonGenRoot_Code_m" not in vt_entries[base_vt][code_slot] or "CovNonGenRoot_Code_m" not in vt_entries[leaf_vt][code_slot]:
        sys.exit(f"FAIL: CovNonGenRoot.Code shifted from slot {code_slot} in {base_vt} or {leaf_vt}")
    if "<Module>" not in all_gen_text:
        sys.exit("FAIL: expected <Module> type from [ModuleInitializer] in generated C++ so GetTypes() exclusion is exercised")
    print("reentrant + covariant-override vtable codegen check OK")

    # 2h. Isolated pseudo-custom-attribute regression checks (no-bloat, scan-order
    #     independence, bound generic filter without typeof, and secondary user DLL).
    check_pseudo_attributes(p, csc, cli, fw, work, env)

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

    # 5c. Isolated --trim-reflection (ReflectionTrimLevel.Conservative) regression test for
    #     Type.IsAssignableFrom and sibling type-hierarchy queries on reflection-trimmed open
    #     generic definitions (e.g. Enumerable+CastICollectionIterator<TResult> and custom
    #     trimmed generic hierarchies), reusing rt_build.
    check_trimmed_open_generic_assignability(p, roslyn_csc, cli, fw, work, rt_build, env)

    # 5d. Direct C++ runtime unit probe against libdn2cpp_runtime.a + libdn2cpp_gc.a covering
    #     compact sorted registry/forwarder indexes (including empty tables & UnityEngine facade),
    #     lazy constraint declarations (single/multi registration, last-write-wins), and the
    #     open-addressed Dn2CppStringInternPool.
    check_compact_runtime_probe(p, work, rt_build)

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


def _read_gen_text(gen_dir):
    files = [*(gen_dir.glob("generated*.cpp")), *([gen_dir / "generated.h"] if (gen_dir / "generated.h").is_file() else [])]
    return "\n".join(f.read_text(encoding="utf-8", errors="replace") for f in sorted(files))


def _read_uleb128(data, pos):
    val = 0
    shift = 0
    while True:
        b = data[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return val, pos
        shift += 7


def _packed_attr_rows(gen_text):
    pools = {}
    for m in re.finditer(r"const void\* const md_ptr_(\d+)\[\] = \{([^}]*)\};", gen_text):
        pool_id = int(m.group(1))
        entries = []
        for e in m.group(2).split(","):
            e = e.strip()
            if not e:
                continue
            if e.startswith("(const void*)(") and e.endswith(")"):
                e = e[len("(const void*)("):-1].strip()
            entries.append(e)
        pools[pool_id] = entries

    rows = []
    for m in re.finditer(r"const uint8_t md_record_attrtab_\w+\[\] = \{([^}]*)\};", gen_text):
        data = [int(x.strip()) for x in m.group(1).split(",") if x.strip()]
        pos = 0
        while pos < len(data):
            start = pos
            block_id, pos = _read_uleb128(data, pos)
            total_len, pos = _read_uleb128(data, pos)
            presence, pos = _read_uleb128(data, pos)
            pool = pools.get(block_id, [])
            fields = {}
            for field_idx in range(6):
                if presence & (1 << field_idx):
                    val, pos = _read_uleb128(data, pos)
                    fields[field_idx] = val
            attr_type = pool[fields[0] - 1] if 0 in fields and 1 <= fields[0] <= len(pool) else ""
            creator = pool[fields[1] - 1] if 1 in fields and 1 <= fields[1] <= len(pool) else "nullptr"
            rows.append((attr_type, creator))
            pos = start + total_len
    return rows


def _assert_pseudo_attr_constructed(gen_text, label, attr_type_sym, attr_ctor_pat):
    if not re.search(attr_ctor_pat, gen_text):
        sys.exit(f"FAIL ({label}): expected constructor matching {attr_ctor_pat!r} in generated C++")
    # Every emitted Dn2CppAttrInfo row (native or packed) for this pseudo-attribute must
    # carry a real &attrcreate_ factory, not nullptr.
    row_re = re.compile(r"\{ &" + re.escape(attr_type_sym) + r", ([^,]+),")
    creators = [f.strip() for f in row_re.findall(gen_text)]
    want_type = "&" + attr_type_sym
    for attr_type, creator in _packed_attr_rows(gen_text):
        if attr_type == want_type:
            creators.append(creator)
    if not creators:
        sys.exit(f"FAIL ({label}): no Dn2CppAttrInfo row emitted for {attr_type_sym}")
    for factory in creators:
        if not factory.startswith("&attrcreate_"):
            sys.exit(f"FAIL ({label}): {attr_type_sym} row has non-factory creator {factory!r} (expected &attrcreate_*)")


def check_pseudo_attributes(p, csc, cli, fw, work, env):
    pa_dir = work / "pseudo-attr-checks"
    pa_dir.mkdir(parents=True, exist_ok=True)

    # (a) No-bloat check: all 5 ECMA-335 pseudo-custom-attribute flags present, plus
    #     GetCustomAttributes(false) / GetCustomAttributesData(), with ZERO typeof(...)
    #     or <T> reference to any of the 5 attribute types -> 0 references emitted.
    nobloat_cs = pa_dir / "NoBloat.cs"
    nobloat_exe = pa_dir / "NoBloat.exe"
    nobloat_gen = pa_dir / "gen-nobloat"
    nobloat_cs.write_text(r"""
using System;
using System.Reflection;
using System.Runtime.InteropServices;

[Serializable]
public enum NB_Enum { Zero = 0, One = 1 }

[Serializable]
public class NB_Holder
{
    [NonSerialized]
    public int Hidden;
    public static void Take([In] int a, [Out] int b, [Optional] int c) { }
}

public static class Program
{
    public static int Main()
    {
        var a = typeof(NB_Holder).GetCustomAttributes(false);
        var b = typeof(NB_Enum).GetCustomAttributes(false);
        var c = typeof(NB_Holder).GetField("Hidden").GetCustomAttributes(false);
        var d = typeof(NB_Holder).GetField("Hidden").GetCustomAttributesData();
        var ps = typeof(NB_Holder).GetMethod("Take").GetParameters();
        var e = ps[0].GetCustomAttributes(false);
        var f = ps[1].GetCustomAttributes(false);
        var g = ps[2].GetCustomAttributes(false);
        return a.Length + b.Length + c.Length + d.Count + e.Length + f.Length + g.Length;
    }
}
""", encoding="utf-8")
    run([csc, "/nologo", "/target:exe", f"/out:{nobloat_exe}", nobloat_cs], "csc NoBloat.cs", CSC_TIMEOUT)
    run([p.dotnet, "--fx-version", fw.name, cli, nobloat_exe, "--auto-ref", "--no-ildiet", "-o", nobloat_gen],
        "transpile NoBloat.exe", TRANSPILE_TIMEOUT, env=env)
    nobloat_text = _read_gen_text(nobloat_gen)
    for forbidden in ("NonSerializedAttribute", "SerializableAttribute", "InAttribute", "OutAttribute", "OptionalAttribute"):
        if forbidden in nobloat_text:
            sys.exit(f"FAIL (pseudo no-bloat): unreferenced {forbidden} leaked into generated C++")

    # (b) Scan-order independence: known-owner GetCustomAttributes(false) in a method
    #     reached and scanned BEFORE any typeof(NonSerializedAttribute) / typeof(SerializableAttribute).
    order_cs = pa_dir / "OrderCheck.cs"
    order_exe = pa_dir / "OrderCheck.exe"
    order_gen = pa_dir / "gen-order"
    order_cs.write_text(r"""
using System;
using System.Reflection;
using System.Runtime.CompilerServices;

[Serializable]
public class OrderHolder
{
    [NonSerialized]
    public int Secret;
}

public static class Program
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int Step1_ReadBeforeTypeof()
    {
        object[] fAttrs = typeof(OrderHolder).GetField("Secret").GetCustomAttributes(false);
        object[] tAttrs = typeof(OrderHolder).GetCustomAttributes(typeof(Attribute), false);
        return fAttrs.Length + tAttrs.Length;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int Step2_TouchTypeofLater()
    {
        Type t1 = typeof(NonSerializedAttribute);
        Type t2 = typeof(SerializableAttribute);
        return t1.Name.Length + t2.Name.Length;
    }

    public static int Main()
    {
        return Step1_ReadBeforeTypeof() + Step2_TouchTypeofLater();
    }
}
""", encoding="utf-8")
    run([csc, "/nologo", "/target:exe", f"/out:{order_exe}", order_cs], "csc OrderCheck.cs", CSC_TIMEOUT)
    run([p.dotnet, "--fx-version", fw.name, cli, order_exe, "--auto-ref", "--no-ildiet", "-o", order_gen],
        "transpile OrderCheck.exe", TRANSPILE_TIMEOUT, env=env)
    order_text = _read_gen_text(order_gen)
    _assert_pseudo_attr_constructed(order_text, "scan-order NonSerialized",
                                   "ti_System_NonSerializedAttribute", r"NonSerializedAttribute__ctor_m\d+")
    _assert_pseudo_attr_constructed(order_text, "scan-order Serializable",
                                   "ti_System_SerializableAttribute", r"SerializableAttribute__ctor_m\d+")

    # (c) Bound generic filter GetCustomAttribute<NonSerializedAttribute>() /
    #     GetCustomAttribute<SerializableAttribute>() and a bound delegate over
    #     GetCustomAttributes<InAttribute> WITHOUT any typeof(...) reference.
    bound_cs = pa_dir / "BoundFilterCheck.cs"
    bound_exe = pa_dir / "BoundFilterCheck.exe"
    bound_gen = pa_dir / "gen-bound"
    bound_cs.write_text(r"""
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

[Serializable]
public class BoundHolder
{
    [NonSerialized]
    public int Secret;

    public static void Take([In] int x) { }
}

public static class Program
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static bool ReadUnknown(FieldInfo f)
    {
        return f.GetCustomAttribute<NonSerializedAttribute>() != null;
    }

    public static int Main()
    {
        FieldInfo f = typeof(BoundHolder).GetField("Secret");
        var a = f.GetCustomAttribute<NonSerializedAttribute>();
        var b = typeof(BoundHolder).GetCustomAttribute<SerializableAttribute>();
        Func<ParameterInfo, IEnumerable<InAttribute>> boundDel = CustomAttributeExtensions.GetCustomAttributes<InAttribute>;
        int c = 0;
        foreach (var _ in boundDel(typeof(BoundHolder).GetMethod("Take").GetParameters()[0])) c++;
        return (a != null ? 1 : 0) + (b != null ? 2 : 0) + (ReadUnknown(f) ? 4 : 0) + c;
    }
}
""", encoding="utf-8")
    run([csc, "/nologo", "/target:exe", f"/out:{bound_exe}", bound_cs], "csc BoundFilterCheck.cs", CSC_TIMEOUT)
    run([p.dotnet, "--fx-version", fw.name, cli, bound_exe, "--auto-ref", "--no-ildiet", "-o", bound_gen],
        "transpile BoundFilterCheck.exe", TRANSPILE_TIMEOUT, env=env)
    bound_text = _read_gen_text(bound_gen)
    _assert_pseudo_attr_constructed(bound_text, "bound-filter NonSerialized",
                                   "ti_System_NonSerializedAttribute", r"NonSerializedAttribute__ctor_m\d+")
    _assert_pseudo_attr_constructed(bound_text, "bound-filter Serializable",
                                   "ti_System_SerializableAttribute", r"SerializableAttribute__ctor_m\d+")
    _assert_pseudo_attr_constructed(bound_text, "bound-delegate In",
                                   "ti_System_Runtime_InteropServices_InAttribute", r"InAttribute__ctor_m\d+")

    # (d) Secondary user DLL POCO + enum with NO reachable methods, read through an
    #     unknown-owner GetCustomAttributes(false) helper.
    sec_lib_cs = pa_dir / "SecondaryPseudoLib.cs"
    sec_lib_dll = pa_dir / "SecondaryPseudoLib.dll"
    sec_app_cs = pa_dir / "SecondaryPseudoApp.cs"
    sec_app_exe = pa_dir / "SecondaryPseudoApp.exe"
    sec_gen = pa_dir / "gen-secondary"
    sec_lib_cs.write_text(r"""
using System;

[Serializable]
public enum SecEnum { Zero = 0, One = 1 }

[Serializable]
public class SecPoco
{
    [NonSerialized]
    public int Hidden;
}
""", encoding="utf-8")
    sec_app_cs.write_text(r"""
using System;
using System.Reflection;
using System.Runtime.CompilerServices;

public static class Program
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int UnknownRead(MemberInfo m)
    {
        return m.GetCustomAttributes(false).Length;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int TouchTypes()
    {
        return typeof(NonSerializedAttribute).Name.Length + typeof(SerializableAttribute).Name.Length;
    }

    public static int Main()
    {
        MemberInfo[] targets = new MemberInfo[] { typeof(SecPoco), typeof(SecEnum), typeof(SecPoco).GetField("Hidden") };
        int sum = 0;
        for (int i = 0; i < targets.Length; i++) sum += UnknownRead(targets[i]);
        return sum + TouchTypes();
    }
}
""", encoding="utf-8")
    run([csc, "/nologo", "/target:library", f"/out:{sec_lib_dll}", sec_lib_cs], "csc SecondaryPseudoLib.cs", CSC_TIMEOUT)
    run([csc, "/nologo", "/target:exe", f"/r:{sec_lib_dll}", f"/out:{sec_app_exe}", sec_app_cs],
        "csc SecondaryPseudoApp.cs", CSC_TIMEOUT)
    run([p.dotnet, "--fx-version", fw.name, cli, sec_app_exe, "-r", sec_lib_dll, "--auto-ref", "--no-ildiet", "-o", sec_gen],
        "transpile SecondaryPseudoApp.exe", TRANSPILE_TIMEOUT, env=env)
    sec_text = _read_gen_text(sec_gen)
    _assert_pseudo_attr_constructed(sec_text, "secondary-dll NonSerialized",
                                   "ti_System_NonSerializedAttribute", r"NonSerializedAttribute__ctor_m\d+")
    _assert_pseudo_attr_constructed(sec_text, "secondary-dll Serializable",
                                   "ti_System_SerializableAttribute", r"SerializableAttribute__ctor_m\d+")

    # (e) Late-instantiated user generic specialization (declared only as a local
    #     variable so Instantiate() runs during CompileReachableBodies / ComputeEmitted,
    #     not initial reachability discovery) with unknown-owner reflection.
    late_cs = pa_dir / "LateGenericCheck.cs"
    late_exe = pa_dir / "LateGenericCheck.exe"
    late_gen = pa_dir / "gen-late-generic"
    late_cs.write_text(r"""
using System;
using System.Reflection;
using System.Runtime.CompilerServices;

[Serializable]
public class LateBox<T>
{
    [NonSerialized]
    public T Secret;
}

public static class Program
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int UnknownRead(MemberInfo m)
    {
        return m.GetCustomAttributes(false).Length;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int TouchLocal()
    {
        LateBox<int> local = null;
        return local != null ? 1 : 0;
    }

    public static int Main()
    {
        Type t1 = typeof(NonSerializedAttribute);
        Type t2 = typeof(SerializableAttribute);
        return TouchLocal() + UnknownRead(t1) + t1.Name.Length + t2.Name.Length;
    }
}
""", encoding="utf-8")
    run([csc, "/nologo", "/target:exe", f"/out:{late_exe}", late_cs], "csc LateGenericCheck.cs", CSC_TIMEOUT)
    run([p.dotnet, "--fx-version", fw.name, cli, late_exe, "--auto-ref", "--no-ildiet", "-o", late_gen],
        "transpile LateGenericCheck.exe", TRANSPILE_TIMEOUT, env=env)
    late_text = _read_gen_text(late_gen)
    if "ti_LateBox_Int32" not in late_text:
        sys.exit("FAIL (late-generic): expected ti_LateBox_Int32 to be emitted in generated C++")
    _assert_pseudo_attr_constructed(late_text, "late-generic NonSerialized",
                                   "ti_System_NonSerializedAttribute", r"NonSerializedAttribute__ctor_m\d+")
    _assert_pseudo_attr_constructed(late_text, "late-generic Serializable",
                                   "ti_System_SerializableAttribute", r"SerializableAttribute__ctor_m\d+")

    print("isolated pseudo-custom-attribute checks OK (no-bloat, scan-order, bound-filter, secondary-dll, late-generic)")


def check_trimmed_open_generic_assignability(p, roslyn_csc, cli, fw, work, rt_build, env):
    """End-to-end --trim-reflection (Conservative) regression test for Type.IsAssignableFrom
    and sibling type-hierarchy queries on reflection-trimmed open generic definitions."""
    tg_dir = work / "trimmed-open-generic"
    tg_dir.mkdir(parents=True, exist_ok=True)
    lib_cs = tg_dir / "TrimmedOpenGenericLib.cs"
    lib_dll = tg_dir / "TrimmedOpenGenericLib.dll"
    app_cs = tg_dir / "TrimmedOpenGenericApp.cs"
    app_dll = tg_dir / "TrimmedOpenGenericApp.dll"
    gen_dir = tg_dir / "gen"

    lib_cs.write_text(r"""
using System;
using System.Collections;
using System.Collections.Generic;
using System.Linq;

namespace TrimmedOpenGenericLib
{
    public class MyBase { }
    public class UnrelatedBase { }
    public interface IMyInterface { }
    public interface IUnrelatedInterface { }
    public interface IMyGenericItf<T> { }
    public interface ICovariantItf<out T> { }
    public interface IConstraint { }

    public class TrimmedBase<T> : MyBase, IMyInterface, IMyGenericItf<T>, ICovariantItf<T>
    {
        public T Value;
    }

    public class TrimmedDerived<T> : TrimmedBase<T>
    {
    }

    public class TrimmedDirect<T> : IMyInterface, IMyGenericItf<T>, ICovariantItf<T>
    {
    }

    public class TrimmedConstrained<T> : TrimmedBase<T> where T : MyBase, IConstraint
    {
    }

    public class TrimmedClassParam<T> : TrimmedBase<T> where T : class
    {
    }

    public class TrimmedStructParam<T> : TrimmedBase<T> where T : struct
    {
    }

    public interface ITrimmedSub<T> : IMyGenericItf<T>, IMyInterface { }

    public class TrimmedSubImpl<T> : ITrimmedSub<T>
    {
    }

    public class ConstrainedArg : MyBase, IConstraint { }

    public static class Factory
    {
        public static object MakeDerived() => new TrimmedDerived<int>();
        public static object MakeDirect() => new TrimmedDirect<string>();
        public static object MakeConstrained() => new TrimmedConstrained<ConstrainedArg>();
        public static object MakeClassParam() => new TrimmedClassParam<string>();
        public static object MakeStructParam() => new TrimmedStructParam<int>();
        public static object MakeSubImpl() => new TrimmedSubImpl<int>();
        public static object MakeLinqCastIterator()
        {
            ICollection<object> list = new List<object> { 1, 2, 3 };
            return Enumerable.Cast<int>(list);
        }
    }
}
""", encoding="utf-8")

    app_cs.write_text(r"""
using System;
using System.Collections;
using System.Collections.Generic;
using System.Reflection;
using TrimmedOpenGenericLib;

namespace TrimmedOpenGenericApp
{
    public static class Probe
    {
        private static string CheckThrowsPnse(string label, Action action)
        {
            try
            {
                action();
                return "FAIL(" + label + ": did not throw PNSE)";
            }
            catch (PlatformNotSupportedException)
            {
                return null;
            }
            catch (Exception ex)
            {
                return "FAIL(" + label + ": wrong exception " + ex.GetType().FullName + ": " + ex.Message + ")";
            }
        }

        private static string Require(bool cond, string label)
        {
            return cond ? null : "FAIL(" + label + ")";
        }

        public static string Run()
        {
            object derivedObj = Factory.MakeDerived();
            object directObj = Factory.MakeDirect();
            object constrainedObj = Factory.MakeConstrained();
            object classParamObj = Factory.MakeClassParam();
            object structParamObj = Factory.MakeStructParam();
            object subImplObj = Factory.MakeSubImpl();
            object linqCastObj = Factory.MakeLinqCastIterator();

            Type derivedDef = derivedObj.GetType().GetGenericTypeDefinition();
            Type directDef = directObj.GetType().GetGenericTypeDefinition();
            Type constrainedDef = constrainedObj.GetType().GetGenericTypeDefinition();
            Type classParamDef = classParamObj.GetType().GetGenericTypeDefinition();
            Type structParamDef = structParamObj.GetType().GetGenericTypeDefinition();
            Type subImplDef = subImplObj.GetType().GetGenericTypeDefinition();
            Type linqCastDef = linqCastObj.GetType().GetGenericTypeDefinition();

            // 1. Full AppDomain.GetAssemblies() -> Assembly.GetTypes() sweep (the
            //    Newtonsoft.Json.UnityConverters.UnityConverterInitializer.FindConverters pattern).
            bool sawDerived = false, sawDirect = false, sawConstrained = false, sawLinqCast = false;
            object probeObj = new object();
            foreach (Assembly asm in AppDomain.CurrentDomain.GetAssemblies())
            {
                Type[] types = asm.GetTypes();
                for (int i = 0; i < types.Length; i++)
                {
                    Type t = types[i];
                    if (t == derivedDef) sawDerived = true;
                    if (t == directDef) sawDirect = true;
                    if (t == constrainedDef) sawConstrained = true;
                    if (t == linqCastDef) sawLinqCast = true;
                    try
                    {
                        _ = typeof(UnrelatedBase).IsAssignableFrom(t);
                        _ = typeof(MyBase).IsAssignableFrom(t);
                        _ = typeof(IMyInterface).IsAssignableFrom(t);
                        _ = typeof(IUnrelatedInterface).IsAssignableFrom(t);
                        _ = t.IsAssignableTo(typeof(UnrelatedBase));
                        _ = t.IsAssignableTo(typeof(MyBase));
                        _ = t.IsAssignableTo(typeof(IMyInterface));
                        _ = t.IsSubclassOf(typeof(UnrelatedBase));
                        _ = t.IsSubclassOf(typeof(MyBase));
                        _ = t.IsInstanceOfType(probeObj);
                        _ = t.BaseType;
                        _ = t.GetInterfaces();
                    }
                    catch (Exception ex)
                    {
                        return "FAIL(sweep on " + t.FullName + ": " + ex.GetType().FullName + ": " + ex.Message + ")";
                    }
                }
            }
            string err;
            if ((err = Require(sawDerived, "sweep saw TrimmedDerived`1")) != null) return err;
            if ((err = Require(sawDirect, "sweep saw TrimmedDirect`1")) != null) return err;
            if ((err = Require(sawConstrained, "sweep saw TrimmedConstrained`1")) != null) return err;
            if ((err = Require(sawLinqCast, "sweep saw Linq Cast iterator def")) != null) return err;

            // 2. Exact .NET answers for TrimmedDerived<T> : TrimmedBase<T> : MyBase, IMyInterface, IMyGenericItf<T>, ICovariantItf<T>.
            if ((err = Require(typeof(MyBase).IsAssignableFrom(derivedDef), "MyBase <- TrimmedDerived`1")) != null) return err;
            if ((err = Require(!typeof(UnrelatedBase).IsAssignableFrom(derivedDef), "!UnrelatedBase <- TrimmedDerived`1")) != null) return err;
            if ((err = Require(typeof(IMyInterface).IsAssignableFrom(derivedDef), "IMyInterface <- TrimmedDerived`1")) != null) return err;
            if ((err = Require(!typeof(IUnrelatedInterface).IsAssignableFrom(derivedDef), "!IUnrelatedInterface <- TrimmedDerived`1")) != null) return err;
            if ((err = Require(derivedDef.IsAssignableTo(typeof(MyBase)), "TrimmedDerived`1 -> MyBase")) != null) return err;
            if ((err = Require(!derivedDef.IsAssignableTo(typeof(UnrelatedBase)), "!TrimmedDerived`1 -> UnrelatedBase")) != null) return err;
            if ((err = Require(derivedDef.IsAssignableTo(typeof(IMyInterface)), "TrimmedDerived`1 -> IMyInterface")) != null) return err;
            if ((err = Require(derivedDef.IsSubclassOf(typeof(MyBase)), "TrimmedDerived`1 IsSubclassOf MyBase")) != null) return err;
            if ((err = Require(!derivedDef.IsSubclassOf(typeof(UnrelatedBase)), "!TrimmedDerived`1 IsSubclassOf UnrelatedBase")) != null) return err;
            if ((err = Require(derivedDef.IsSubclassOf(typeof(object)), "TrimmedDerived`1 IsSubclassOf object")) != null) return err;
            if ((err = Require(!derivedDef.IsInstanceOfType(derivedObj), "!TrimmedDerived`1.IsInstanceOfType(derivedObj)")) != null) return err;
            if ((err = Require(!typeof(ICovariantItf<int>).IsAssignableFrom(derivedDef), "!ICovariantItf<int> <- TrimmedDerived`1")) != null) return err;

            Type derivedBase = derivedDef.BaseType;
            if ((err = Require(derivedBase != null && derivedBase.IsGenericType, "TrimmedDerived`1.BaseType is generic")) != null) return err;
            if ((err = Require(derivedBase.IsAssignableFrom(derivedDef), "BaseType <- TrimmedDerived`1")) != null) return err;
            if ((err = Require(derivedDef.IsSubclassOf(derivedBase), "TrimmedDerived`1 IsSubclassOf BaseType")) != null) return err;
            if ((err = Require(derivedBase.BaseType == typeof(MyBase), "BaseType.BaseType == MyBase")) != null) return err;
            if ((err = Require(derivedDef.GetInterface("IMyInterface") == typeof(IMyInterface), "TrimmedDerived`1.GetInterface")) != null) return err;
            if ((err = Require(derivedDef.FindInterfaces((itf, _) => itf == typeof(IMyInterface), null).Length == 1, "TrimmedDerived`1.FindInterfaces")) != null) return err;

            // 3. TrimmedDirect<T> directly implementing interfaces (base = object, no generic base class).
            if ((err = Require(!typeof(MyBase).IsAssignableFrom(directDef), "!MyBase <- TrimmedDirect`1")) != null) return err;
            if ((err = Require(typeof(IMyInterface).IsAssignableFrom(directDef), "IMyInterface <- TrimmedDirect`1")) != null) return err;
            if ((err = Require(!typeof(IUnrelatedInterface).IsAssignableFrom(directDef), "!IUnrelatedInterface <- TrimmedDirect`1")) != null) return err;
            if ((err = Require(directDef.BaseType == typeof(object), "TrimmedDirect`1.BaseType == object")) != null) return err;
            Type[] directItfs = directDef.GetInterfaces();
            Type directGenItf = null;
            for (int i = 0; i < directItfs.Length; i++)
                if (directItfs[i].IsGenericType && directItfs[i].GetGenericTypeDefinition() == typeof(IMyGenericItf<>))
                    directGenItf = directItfs[i];
            if ((err = Require(directGenItf != null, "TrimmedDirect`1.GetInterfaces contains IMyGenericItf<T>")) != null) return err;
            if ((err = Require(directGenItf.IsAssignableFrom(directDef), "IMyGenericItf<T> <- TrimmedDirect`1")) != null) return err;

            // 4. Trimmed generic interface hierarchy (ITrimmedSub<T> : IMyGenericItf<T>, IMyInterface).
            Type[] subImplItfs = subImplDef.GetInterfaces();
            Type subItfDef = null;
            for (int i = 0; i < subImplItfs.Length; i++)
                if (subImplItfs[i].IsGenericType && subImplItfs[i].Name == "ITrimmedSub`1")
                    subItfDef = subImplItfs[i].GetGenericTypeDefinition();
            if ((err = Require(subItfDef != null, "found ITrimmedSub`1")) != null) return err;
            if ((err = Require(typeof(IMyInterface).IsAssignableFrom(subItfDef), "IMyInterface <- ITrimmedSub`1")) != null) return err;
            if ((err = Require(typeof(IMyInterface).IsAssignableFrom(subImplDef), "IMyInterface <- TrimmedSubImpl`1")) != null) return err;
            if ((err = Require(subItfDef.BaseType == null, "ITrimmedSub`1.BaseType == null")) != null) return err;

            // 5. Real CoreLib/System.Linq Cast iterator open generic definition.
            if ((err = Require(!typeof(UnrelatedBase).IsAssignableFrom(linqCastDef), "!UnrelatedBase <- linqCastDef")) != null) return err;
            if ((err = Require(typeof(IEnumerable).IsAssignableFrom(linqCastDef), "IEnumerable <- linqCastDef")) != null) return err;
            if ((err = Require(!linqCastDef.IsSubclassOf(typeof(UnrelatedBase)), "!linqCastDef IsSubclassOf UnrelatedBase")) != null) return err;
            if ((err = Require(linqCastDef.BaseType != null, "linqCastDef.BaseType != null")) != null) return err;

            // 6. Arrays of trimmed generic parameters: non-constraint queries succeed, constraint-dependent ones fail closed.
            Type paramT = constrainedDef.GetGenericArguments()[0];
            Type classParamT = classParamDef.GetGenericArguments()[0];
            Type structParamT = structParamDef.GetGenericArguments()[0];
            if ((err = Require(typeof(IEnumerable).IsAssignableFrom(paramT.MakeArrayType()), "IEnumerable <- T[]")) != null) return err;
            if ((err = Require(typeof(Array).IsAssignableFrom(paramT.MakeArrayType()), "Array <- T[]")) != null) return err;
            if ((err = Require(!typeof(UnrelatedBase).IsAssignableFrom(paramT.MakeArrayType()), "!UnrelatedBase <- T[]")) != null) return err;
            if ((err = Require(!typeof(int[]).IsAssignableFrom(paramT.MakeArrayType()), "!int[] <- T[]")) != null) return err;
            if ((err = Require(typeof(object[]).IsAssignableFrom(classParamT.MakeArrayType()), "object[] <- classT[]")) != null) return err;
            if ((err = Require(!typeof(object[]).IsAssignableFrom(structParamT.MakeArrayType()), "!object[] <- structT[]")) != null) return err;
            if ((err = Require(!typeof(MyBase[]).IsAssignableFrom(structParamT.MakeArrayType()), "!MyBase[] <- structT[]")) != null) return err;

            // 7. Identity / object queries on trimmed generic parameter succeed.
            if ((err = Require(typeof(object).IsAssignableFrom(paramT), "object <- T")) != null) return err;
            if ((err = Require(paramT.IsAssignableFrom(paramT), "T <- T")) != null) return err;
            if ((err = Require(paramT.IsSubclassOf(typeof(object)), "T IsSubclassOf object")) != null) return err;
            if ((err = Require(!paramT.IsSubclassOf(paramT), "!T IsSubclassOf T")) != null) return err;
            if ((err = Require(!paramT.IsAssignableFrom(typeof(MyBase)), "!T <- MyBase")) != null) return err;

            // 8. Fail-closed checks on trimmed generic parameter constraints (repeated to ensure no state=3 poisoning).
            if ((err = CheckThrowsPnse("GetGenericParameterConstraints #1", () => paramT.GetGenericParameterConstraints())) != null) return err;
            if ((err = CheckThrowsPnse("GetGenericParameterConstraints #2", () => paramT.GetGenericParameterConstraints())) != null) return err;
            if ((err = CheckThrowsPnse("paramT.BaseType", () => { _ = paramT.BaseType; })) != null) return err;
            if ((err = CheckThrowsPnse("paramT.GetInterfaces", () => { _ = paramT.GetInterfaces(); })) != null) return err;
            if ((err = CheckThrowsPnse("IConstraint <- paramT #1", () => { _ = typeof(IConstraint).IsAssignableFrom(paramT); })) != null) return err;
            if ((err = CheckThrowsPnse("IConstraint <- paramT #2", () => { _ = typeof(IConstraint).IsAssignableFrom(paramT); })) != null) return err;
            if ((err = CheckThrowsPnse("MyBase <- paramT", () => { _ = typeof(MyBase).IsAssignableFrom(paramT); })) != null) return err;
            if ((err = CheckThrowsPnse("paramT.IsSubclassOf(MyBase)", () => { _ = paramT.IsSubclassOf(typeof(MyBase)); })) != null) return err;
            if ((err = CheckThrowsPnse("ICovariantItf<MyBase> <- TrimmedConstrained`1", () => { _ = typeof(ICovariantItf<MyBase>).IsAssignableFrom(constrainedDef); })) != null) return err;
            if ((err = CheckThrowsPnse("MyBase[] <- classT[]", () => { _ = typeof(MyBase[]).IsAssignableFrom(classParamT.MakeArrayType()); })) != null) return err;
            if ((err = CheckThrowsPnse("object[] <- paramT[]", () => { _ = typeof(object[]).IsAssignableFrom(paramT.MakeArrayType()); })) != null) return err;

            // 9. Post-refusal sanity: constrainedDef hierarchy queries still work with no poisoned state.
            if ((err = Require(typeof(MyBase).IsAssignableFrom(constrainedDef), "post-refusal MyBase <- TrimmedConstrained`1")) != null) return err;
            if ((err = Require(!typeof(UnrelatedBase).IsAssignableFrom(constrainedDef), "post-refusal !UnrelatedBase <- TrimmedConstrained`1")) != null) return err;
            if ((err = Require(typeof(IMyInterface).IsAssignableFrom(constrainedDef), "post-refusal IMyInterface <- TrimmedConstrained`1")) != null) return err;

            return "TRIMMED_OPEN_GENERIC_OK";
        }
    }
}
""", encoding="utf-8")

    fw_refs = [
        f"-r:{fw / 'System.Private.CoreLib.dll'}",
        f"-r:{fw / 'System.Runtime.dll'}",
        f"-r:{fw / 'System.Linq.dll'}",
        f"-r:{fw / 'System.Collections.dll'}",
    ]
    run([p.dotnet, roslyn_csc, "-nologo", "-target:library", "-nostdlib", *fw_refs, f"-out:{lib_dll}", lib_cs],
        "roslyn csc TrimmedOpenGenericLib.cs", CSC_TIMEOUT, env=env)
    run([p.dotnet, roslyn_csc, "-nologo", "-target:library", "-nostdlib", *fw_refs, f"-r:{lib_dll}", f"-out:{app_dll}", app_cs],
        "roslyn csc TrimmedOpenGenericApp.cs", CSC_TIMEOUT, env=env)

    # Transpile with --trim-reflection (ReflectionTrimLevel.Conservative).
    # TrimmedOpenGenericLib is a referenced assembly (not AppModule), so its generic
    # definitions are trimmed (DN2CPP_TF_METADATA_STRIPPED, parameterMetadataAvailable=false).
    run([
        p.dotnet, "--fx-version", fw.name, cli, app_dll,
        "-r", lib_dll, "--auto-ref", "--no-ildiet", "--trim-reflection", "-o", gen_dir,
    ], "transpile TrimmedOpenGenericApp (--trim-reflection)", TRANSPILE_TIMEOUT, env=env)

    gen_text = _read_gen_text(gen_dir)
    for sym in (
        "gendef_TrimmedOpenGenericLib_TrimmedDerived_1",
        "gendef_TrimmedOpenGenericLib_TrimmedDirect_1",
        "gendef_TrimmedOpenGenericLib_TrimmedConstrained_1",
    ):
        m = re.search(rf"const Dn2CppTypeInfo {re.escape(sym)}\s*=\s*\{{([^;]+)\}};", gen_text)
        if not m:
            sys.exit(f"FAIL (trimmed-open-generic): missing {sym} in generated C++")
        if "DN2CPP_TF_METADATA_STRIPPED" not in m.group(1):
            sys.exit(f"FAIL (trimmed-open-generic): expected {sym} to have DN2CPP_TF_METADATA_STRIPPED so the test exercises trimming")
    if not re.search(r"gendef_\S*CastICollectionIterator\S*\s*=\s*\{[^;]*DN2CPP_TF_METADATA_STRIPPED", gen_text):
        sys.exit("FAIL (trimmed-open-generic): expected a trimmed System.Linq.Enumerable+CastICollectionIterator`1 gendef in generated C++")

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
        "-DRADICAL_DN2CPP_BUILD_DLL", "-pipe", "-Wa,-mbig-obj",
    ]
    objs = []
    for src in [
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp",
        ROOT / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp",
        *sorted(gen_dir.glob("generated*.cpp")),
    ]:
        obj = tg_dir / (src.stem + ".o")
        run(["g++", *common_flags, *inc_flags, "-c", src, "-o", obj], f"g++ (trimmed) {src.name}", 900)
        objs.append(obj)

    probe_dll = tg_dir / "TrimmedOpenGeneric.dll"
    run([
        "g++", "-shared", "-static-libgcc", "-static-libstdc++",
        "-o", probe_dll,
        *objs,
        rt_build / "libdn2cpp_runtime.a",
        rt_build / "libdn2cpp_gc.a",
        "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
        "-lbcrypt", "-lws2_32", "-liphlpapi", "-lsecur32", "-lsynchronization",
        "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll",
    ], "link TrimmedOpenGeneric.dll", 600)

    probe_host = tg_dir / "probe_host.exe"
    run([
        "g++", "-std=c++17", "-O1", "-static", f"-I{ROOT / 'runtime'}",
        ROOT / "tests" / "dn2cpp" / "float_probe_host.cpp",
        ROOT / "runtime" / "scripting" / "il2cpp_api.cpp",
        ROOT / "runtime" / "core" / "log.cpp",
        ROOT / "runtime" / "core" / "native_thread.cpp",
        "-o", probe_host,
    ], "g++ float_probe_host.cpp (trimmed)", 600)

    res = run([probe_host, probe_dll, "TrimmedOpenGenericApp", "Probe"],
              "TrimmedOpenGenericApp.Probe.Run()", 120)
    out = res.stdout.strip()
    if out != "TRIMMED_OPEN_GENERIC_OK":
        sys.exit(f"FAIL (trimmed-open-generic): got {out!r}, stderr={res.stderr!r}")
    print("trimmed open generic assignability + sibling hierarchy checks OK")


def check_compact_runtime_probe(p, work, rt_build):
    """Direct C++ unit probe against the patched libdn2cpp_runtime.a + libdn2cpp_gc.a."""
    probe_dir = work / "compact-runtime-probe"
    probe_dir.mkdir(parents=True, exist_ok=True)
    probe_src = ROOT / "tests" / "dn2cpp" / "compact_runtime_probe.cpp"
    common_flags = [
        "-std=gnu++17", "-O1", "-fexceptions", "-Wno-invalid-offsetof",
        "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS",
        f"-I{p.dn2cpp / 'runtime' / 'core'}",
        f"-I{p.dn2cpp / 'third_party' / 'bdwgc-upstream' / 'include'}",
    ]
    link_libs = [
        rt_build / "libdn2cpp_runtime.a",
        rt_build / "libdn2cpp_gc.a",
        "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
        "-lbcrypt", "-lws2_32", "-liphlpapi", "-lsecur32", "-lsynchronization",
        "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll",
    ]
    for label, extra_defs, want_marker in (
        ("populated", [], "COMPACT_RUNTIME_PROBE_OK"),
        ("empty", ["-DTEST_EMPTY_TABLES=1"], "COMPACT_RUNTIME_PROBE_EMPTY_OK"),
    ):
        exe = probe_dir / f"compact_runtime_probe_{label}.exe"
        run(["g++", *common_flags, *extra_defs, probe_src, "-static-libgcc", "-static-libstdc++",
             "-o", exe, *link_libs],
            f"g++ compact_runtime_probe ({label})", 600)
        res = run([exe], f"compact_runtime_probe ({label})", 120)
        if want_marker not in res.stdout:
            sys.exit(f"FAIL (compact_runtime_probe {label}): missing {want_marker}\n{res.stdout}\n{res.stderr}")
    print("compact dn2cpp runtime probe (populated + empty tables, constraints, string intern) OK")


if __name__ == "__main__":
    sys.exit(main())
