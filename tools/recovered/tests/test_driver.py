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

static class Keep
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors) { return 0; }
}

static class Fail
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors) { errors.Add("synthetic failure"); return 0; }
}
"""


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


if __name__ == "__main__":
    unittest.main()
