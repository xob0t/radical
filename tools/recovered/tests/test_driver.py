"""Tests for the repair driver's game-pack hooks (tools/recovered/repairs/RecoveredRepairs.cs): a pack's pass, and the
check that the written IL names no forbidden assembly (AssemblyRefs.cs). Synthetic assemblies only; no game is read.

    python -I -m unittest discover -s tools/recovered/tests -v

A driver is built with two synthetic passes, the way build.py builds one with a pack's (build.build_driver, from the
engine and Cecil the built driver's toolchain.json names; skipped if there is none). `Cut` stubs every method whose
body names the Store assembly, drops the P/Invoke into store_api and the assembly reference; `Keep` changes nothing;
`Fail` reports an error. On a Game that calls Store and P/Invokes store_api:

- `pass Cut ... --forbid Store --forbid-native store_api` writes the assembly, and it names Store nowhere;
- `pass Keep` with the same checks fails, and nothing is left written;
- without --forbid-native, a P/Invoke into store_api left in place is allowed; with it, refused;
- `pass Fail` fails; an unknown pass fails;
- `refs` counts the references before and after, and `closure` lists an assembly and what it references.

The written-IL check is one path for every output (Validate):
- a native prohibition holds on its own, with no forbidden assembly (`--forbid-native` alone);
- custom attributes are read on every provider: a typeof(Store type) argument in an attribute on a parameter, a return
  value, a generic parameter, a property, an event or an interface implementation is found, though nothing else in
  the file names Store;
- `check <dll>` runs it on a file written elsewhere, and build.py's repair stage runs it on a pack's replacement: a
  replacement that calls a forbidden assembly or P/Invokes a forbidden module stops the build, and its file is gone.

Everything is written under work/tests/recovered/driver.
"""

import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import build, csc, fresh, toolchain  # noqa: E402

STORE = """
namespace Store { public static class Api { public static bool Unlock(string id) { throw new System.Exception("no store"); } } }
"""

GAME = """
namespace G {
  public static class Achievements {
    public static int unlocked;
    public static void unlock(string id) { unlocked++; Store.Api.Unlock(id); }
    public static int count() { return unlocked; }
#if NATIVE
    [System.Runtime.InteropServices.DllImport("store_api64")] static extern bool Store_Init();
#endif
  }
}
"""

PASSES = """
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

static class Cut
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int n = 0;
        foreach (TypeDefinition type in AssemblyRefs.AllTypes(module.Types))
        {
            foreach (MethodDefinition m in type.Methods.Where(x => x.HasPInvokeInfo).ToArray()) { type.Methods.Remove(m); log.Add("CUT pinvoke " + m.Name); n++; }
            foreach (MethodDefinition m in type.Methods.Where(x => x.HasBody))
            {
                bool names = m.Body.Instructions.Any(i => i.Operand is MemberReference && AssemblyRefs.Names((MemberReference)i.Operand, "Store"));
                if (!names) continue;
                m.Body.Instructions.Clear();
                m.Body.Instructions.Add(Instruction.Create(OpCodes.Ret));
                log.Add("CUT " + m.Name);
                n++;
            }
        }
        AssemblyNameReference r = module.AssemblyReferences.FirstOrDefault(a => a.Name == "Store");
        if (r != null) module.AssemblyReferences.Remove(r);
        return n;
    }
}

static class KeepAll
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors) { return 0; }
}

static class Keep
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors) { return 0; }
}

static class Fail
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors) { errors.Add("synthetic failure"); return 0; }
}
"""


# Store is named only by typeof() in attribute blobs, on providers other than types, fields and methods.
ATTRS = """
using System;
namespace G {
  [AttributeUsage(AttributeTargets.All)] public class TAttribute : Attribute { public TAttribute(Type t) {} }
  public interface I {}
  public class OnParameter { public static int f([T(typeof(Store.Api))] int x) { return x; } }
  public class OnReturn { [return: T(typeof(Store.Api))] public static int f() { return 1; } }
  public class OnGeneric<[T(typeof(Store.Api))] X> {}
  public class OnMethodGeneric { public static void f<[T(typeof(Store.Api))] X>() {} }
  public class OnProperty { [T(typeof(Store.Api))] public int P { get { return 1; } } }
  public class OnEvent { [T(typeof(Store.Api))] public event Action E { add {} remove {} } }
}
"""

# A pack's replacement for Lib: one clean, one that calls Store, one that P/Invokes store_api and names no assembly.
REPLACEMENTS = {
    "clean": "namespace L { public static class Lib { public static int f() { return 1; } } }",
    "calls": "namespace L { public static class Lib { public static bool f() { return Store.Api.Unlock(\"x\"); } } }",
    "native": "namespace L { public static class Lib { [System.Runtime.InteropServices.DllImport(\"store_api64\")] "
              "public static extern bool f(); } }",
}


class Driver(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        t = toolchain()
        if not t:
            raise unittest.SkipTest("no built driver with a toolchain.json (build.py tools)")
        cls.dir = fresh("driver")
        (cls.dir / "Passes.cs").write_text(PASSES, encoding="utf-8")
        cls.exe = build.build_driver(t["engine"], t["cecil"], cls.dir / "bin", [cls.dir / "Passes.cs"],
                                     cls.dir / "driver-build.log")
        (cls.dir / "Store.cs").write_text(STORE, encoding="utf-8")
        (cls.dir / "Game.cs").write_text(GAME, encoding="utf-8")
        for variant, define in (("plain", None), ("native", "NATIVE")):
            d = cls.dir / variant
            d.mkdir()
            csc(d / "Store.dll", cls.dir / "Store.cs")
            csc(d / "Game.dll", cls.dir / "Game.cs", f"-r:{d / 'Store.dll'}", *([f"-define:{define}"] if define else []))

    def drive(self, *args):
        r = subprocess.run([str(self.exe), *map(str, args)], capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout

    def run_pass(self, name, variant, *extra):
        out = self.dir / variant / f"out-{name}"
        out.mkdir(exist_ok=True)
        dll = out / "Game.dll"
        if dll.exists():
            dll.unlink()
        rc, text = self.drive("pass", name, self.dir / variant / "Game.dll", dll, *extra)
        return rc, text, dll

    def test_cut_removes_every_reference(self):
        rc, text = self.drive("refs", self.dir / "plain" / "Game.dll", "Store")
        self.assertIn("Store: 1 members at 1 sites in 1 methods", text)
        rc, text, dll = self.run_pass("Cut", "plain", "--forbid", "Store")
        self.assertEqual(rc, 0, text)
        self.assertIn("written: Store: 0 members at 0 sites in 0 methods; 0 other references", text)
        rc, text = self.drive("refs", dll, "Store")
        self.assertIn("Store: 0 members at 0 sites in 0 methods; 0 other references", text)

    def test_keep_is_refused(self):
        rc, text, dll = self.run_pass("Keep", "plain", "--forbid", "Store")
        self.assertEqual(rc, 1, text)
        self.assertIn("ERROR still names Store", text)
        self.assertFalse(dll.exists())

    def test_forbid_case_insensitive(self):
        """AssemblyRefs matches forbidden assembly names ignoring case (types, members, assembly refs)."""
        for name in ("store", "STORE", "sToRe"):
            with self.subTest(name=name):
                rc, text = self.drive("refs", self.dir / "plain" / "Game.dll", name)
                self.assertEqual(rc, 0, text)
                self.assertIn(f"{name}: 1 members at 1 sites in 1 methods", text)
                rc, text, dll = self.run_pass("Keep", "plain", "--forbid", name)
                self.assertEqual(rc, 1, text)
                self.assertIn(f"ERROR still names {name}", text)
                self.assertFalse(dll.exists())

    def test_native_prefix(self):
        rc, text = self.drive("refs", self.dir / "native" / "Game.dll", "Nothing", "--native", "store_api")
        self.assertIn("1 other references", text)
        rc, text, dll = self.run_pass("Keep", "native", "--forbid", "Nothing")
        self.assertEqual(rc, 0, text)  # no native prefix given: the P/Invoke is allowed
        rc, text, dll = self.run_pass("Keep", "native", "--forbid", "Nothing", "--forbid-native", "store_api")
        self.assertEqual(rc, 1, text)
        self.assertIn("pinvoke", text)
        rc, text, dll = self.run_pass("Cut", "native", "--forbid", "Store", "--forbid-native", "store_api")
        self.assertEqual(rc, 0, text)

    def test_native_only(self):
        # --forbid-native with no --forbid: the P/Invoke is still refused, and nothing is left written.
        rc, text, dll = self.run_pass("Keep", "native", "--forbid-native", "store_api")
        self.assertEqual(rc, 1, text)
        self.assertIn("ERROR still calls a forbidden native module: pinvoke", text)
        self.assertFalse(dll.exists())
        rc, text, dll = self.run_pass("Keep", "native", "--forbid-native", "other_api")
        self.assertEqual(rc, 0, text)
        rc, text = self.drive("check", self.dir / "native" / "Game.dll")
        self.assertEqual(rc, 2, text)  # a check with nothing to check is a usage error

    def test_attributes_on_every_provider(self):
        d = self.dir / "attrs"
        d.mkdir(exist_ok=True)
        (d / "Attrs.cs").write_text(ATTRS, encoding="utf-8")
        csc(d / "Game.dll", d / "Attrs.cs", f"-r:{self.dir / 'plain' / 'Store.dll'}")
        tsv = d / "refs.tsv"
        rc, text = self.drive("refs", d / "Game.dll", "Store", tsv)
        self.assertEqual(rc, 0, text)
        lines = tsv.read_text(encoding="utf-8").splitlines()
        attrs = [l for l in lines if l.startswith("attribute\t")]
        for where in ("G.OnParameter::f(Int32) parameter x", "G.OnReturn::f() return", "G.OnGeneric`1 <X>",
                      "G.OnMethodGeneric::f() <X>", "G.OnProperty::P", "G.OnEvent::E"):
            with self.subTest(where=where):
                self.assertTrue(any(l.startswith(f"attribute\t{where} [") for l in attrs), "\n".join(lines))
        # The attributes are all the file has of Store: the written-IL check must refuse it.
        out = d / "out"
        out.mkdir(exist_ok=True)
        rc, text = self.drive("pass", "KeepAll", d / "Game.dll", out / "Game.dll", "--forbid", "Store")
        self.assertEqual(rc, 1, text)
        self.assertIn("ERROR still names Store: attribute", text)
        self.assertFalse((out / "Game.dll").exists())

    def test_check_command(self):
        d = self.dir / "check"
        d.mkdir(exist_ok=True)
        for v in ("plain", "native"):
            f = d / f"{v}.dll"
            f.write_bytes((self.dir / v / "Game.dll").read_bytes())
        rc, text = self.drive("check", d / "plain.dll", "--forbid", "Store")
        self.assertEqual(rc, 1, text)
        self.assertFalse((d / "plain.dll").exists())
        rc, text = self.drive("check", d / "native.dll", "--forbid-native", "store_api")
        self.assertEqual(rc, 1, text)
        self.assertFalse((d / "native.dll").exists())
        (d / "ok.dll").write_bytes((self.dir / "native" / "Game.dll").read_bytes())
        rc, text = self.drive("check", d / "ok.dll", "--forbid", "Other", "--forbid-native", "other_api")
        self.assertEqual(rc, 0, text)
        self.assertTrue((d / "ok.dll").exists())

    def test_failing_pass(self):
        rc, text, dll = self.run_pass("Fail", "plain")
        self.assertEqual(rc, 1, text)
        self.assertIn("ERROR synthetic failure", text)
        self.assertFalse(dll.exists())

    def test_unknown_pass(self):
        rc, text, dll = self.run_pass("Nope", "plain")
        self.assertEqual(rc, 1, text)
        self.assertIn("no pass Nope", text)

    def test_closure(self):
        # What build.py --rewind-output copies: the named assembly and what it references, not the rest.
        d = fresh("driver-closure")
        for n in ("Game", "Store"):
            (d / f"{n}.dll").write_bytes((self.dir / "plain" / f"{n}.dll").read_bytes())
        (d / "Unrelated.dll").write_bytes((self.dir / "plain" / "Store.dll").read_bytes())
        rc, text = self.drive("closure", d, "Game")
        self.assertEqual(rc, 0, text)
        self.assertEqual(text.splitlines(), ["Game", "Store", "missing mscorlib"])

    def test_unknown_option(self):
        rc, text = self.drive("refs", self.dir / "plain" / "Game.dll", "Store", "--nonsense", "x")
        self.assertEqual(rc, 2, text)


class ReplacementChecked(unittest.TestCase):
    """build.py's repair stage on a synthetic pack whose Lib has a replacement that forbids Store and store_api: the
    replacement goes through the same written-IL check as a repaired assembly. The stage runs for real (the driver
    with no rules, csc for the replacement) on a synthetic Rewind output with its provenance record, against a
    stand-in for Unity's class libraries holding the .NET Framework's mscorlib and the synthetic Store."""

    @classmethod
    def setUpClass(cls):
        cls.t = toolchain()
        if not cls.t:
            raise unittest.SkipTest("no built driver with a toolchain.json (build.py tools)")
        cls.dir = fresh("replacement-check")
        (cls.dir / "Store.cs").write_text(STORE, encoding="utf-8")
        bcl = cls.dir / "unity" / "MonoBleedingEdge/lib/mono/unityaot-win32"
        bcl.mkdir(parents=True)
        csc(bcl / "Store.dll", cls.dir / "Store.cs")
        mscorlib = Path(r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\mscorlib.dll")
        (bcl / "mscorlib.dll").write_bytes(mscorlib.read_bytes())
        (cls.dir / "Game.cs").write_text("namespace G { public static class Main { public static int f() { return 2; } } }",
                                         encoding="utf-8")

    def repair(self, variant):
        import json
        from unittest import mock
        import pack as packs
        root = fresh(f"replacement-check-{variant}")
        (root / "pack" / "lib").mkdir(parents=True)
        (root / "pack" / "lib" / "Lib.cs").write_text(REPLACEMENTS[variant], encoding="utf-8")
        (root / "pack" / "game-pack.json").write_text(json.dumps({
            "format": 1, "name": "replacement-check",
            "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                     "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
            "assemblies": [{"name": "Game"},
                           {"name": "Lib", "forbid": ["Store"], "forbid_native": ["store_api"],
                            "replacement": {"sources": ["lib/*.cs"], "references": ["mscorlib.dll", "Store.dll"]}}]}),
            encoding="utf-8")
        pack = packs.load(root / "pack")
        a = type("A", (), {"arch": "x64", "config": "Release", "recovered": [], "game": None, "engine": self.t["engine"],
                           "cecil": self.t["cecil"], "unity": str(self.dir / "unity")})()
        with mock.patch.object(build, "WORK", root / "work"):
            p = build.Paths(a, pack)
            asm = p.rewind_out / "assemblies"
            asm.mkdir(parents=True)
            csc(asm / "Game.dll", self.dir / "Game.cs")
            (asm / "Lib.dll").write_bytes((asm / "Game.dll").read_bytes())  # Rewind's Lib: replaced anyway
            build.write_record(p, a, "recover", None, ["assemblies/Game.dll", "assemblies/Lib.dll"], toolchain_keys=(),
                               extra={"game": {"build": "v1", "binary": "a" * 64, "metadata": "b" * 64}})
            try:
                build.stage_repair(p, a)
                return None, p
            except SystemExit as e:
                return str(e), p

    def test_clean_replacement_passes(self):
        err, p = self.repair("clean")
        self.assertIsNone(err)
        self.assertTrue((p.il / "Lib.dll").is_file())
        self.assertIn("written: Store: 0 members", (p.root / "check-Lib.log").read_text(encoding="utf-8"))
        self.assertTrue((p.il / "provenance.json").is_file())

    def test_replacement_calling_store_stops(self):
        err, p = self.repair("calls")
        self.assertIsNotNone(err)
        self.assertIn("names what the pack forbids", err)
        self.assertFalse((p.il / "Lib.dll").exists())
        self.assertFalse((p.il / "provenance.json").exists())
        self.assertIn("ERROR still names Store", (p.root / "check-Lib.log").read_text(encoding="utf-8"))

    def test_replacement_pinvoke_stops(self):
        err, p = self.repair("native")
        self.assertIsNotNone(err)
        self.assertFalse((p.il / "Lib.dll").exists())
        self.assertIn("forbidden native module", (p.root / "check-Lib.log").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
