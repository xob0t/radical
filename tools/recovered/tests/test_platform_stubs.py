"""Tests for PlatformStubs (tools/recovered/repairs/PlatformStubs.cs), the helper a pack's platform pass uses to take a
dropped library out of a game assembly. Synthetic assemblies only; no game is read.

    python -I -m unittest discover -s tools/recovered/tests -v

A driver is built with synthetic passes that call the helper (build.build_driver, from the engine and Cecil the built
driver's toolchain.json names; skipped if there is none). Game calls Store (a store SDK) and P/Invokes store_api64:

- `Drop` stubs G.Steam whole and G.Saves::OnDeck, replaces every call into Store with the default of what it returns
  (bool, long, a generic method's int), prunes the unused field, method and attribute that name Store, then removes the
  assembly and module references. The driver writes it with --forbid Store --forbid-native store_api, and the written
  Game.dll runs without Store.dll present, with the defaults in place;
- `DropOnly` (Drop with nothing stubbed) is refused and lists what still names Store; nothing is written;
- `BadStub` names a method and a type that aren't there, and both are errors naming what is.

Everything is written under work/tests/recovered/platform-stubs.
"""

import shutil
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import build, csc, fresh, toolchain  # noqa: E402

STORE = """
namespace Store {
  public class Handle {}
  [System.AttributeUsage(System.AttributeTargets.All)] public class TagAttribute : System.Attribute {}
  public static class Api {
    public static bool Unlock(string id) { throw new System.Exception("no store"); }
    public static long Stat(string id) { throw new System.Exception("no store"); }
    public static T Get<T>() { throw new System.Exception("no store"); }
    public static int Init() { throw new System.Exception("no store"); }
  }
}
"""

GAME = """
namespace G {
  public static class Achievements {
    public static int unlocked;
    static Store.Handle handle;
    public static bool unlock(string id) { unlocked++; return Store.Api.Unlock(id); }
    public static long stat(string id) { return Store.Api.Stat(id) + 1; }
    public static int count() { return Store.Api.Get<int>() + unlocked; }
    static Store.Handle make() { return null; }
    [Store.Tag] public static int tagged() { return 7; }
  }
  public static class Steam {
    public static int Init() { return Store.Api.Init(); }
    public static string Name() { return "steam"; }
    [System.Runtime.InteropServices.DllImport("store_api64")] static extern bool Store_Init();
    public static bool Native() { return Store_Init(); }
  }
  public static class Saves {
    public static bool OnDeck(out int x) { x = 5; return Store.Api.Unlock("deck"); }
  }
}
"""

PASSES = """
using System.Collections.Generic;
using System.Linq;
using Mono.Cecil;

static class Drop
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        var changed = new HashSet<MethodDefinition>();
        TypeDefinition steam = module.GetType("G.Steam");
        foreach (MethodDefinition m in steam.Methods.Where(x => x.HasPInvokeInfo).ToArray()) steam.Methods.Remove(m);
        int n = PlatformStubs.StubType(module, "G.Steam", "T", changed, log, errors);
        n += PlatformStubs.StubMethod(module, "System.Boolean G.Saves::OnDeck(System.Int32&)", "T", changed, log, errors);
        n += PlatformStubs.StubCallsInto(module, "Store", "T", changed, log, errors);
        PlatformStubs.CheckStacks(changed, "T", errors);
        if (errors.Count > 0) return n;
        n += PlatformStubs.Prune(module, "Store", "T", log, errors);
        if (errors.Count > 0) return n;
        n += PlatformStubs.Drop(module, new[] { "Store" }, new[] { "store_api" }, "T", log, errors);
        return n;
    }
}

static class DropOnly
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        return PlatformStubs.Drop(module, new[] { "Store" }, new[] { "store_api" }, "T", log, errors);
    }
}

static class BadStub
{
    public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
    {
        int n = PlatformStubs.StubMethod(module, "System.Boolean G.Saves::OnDeck(System.Int64&)", "T", null, log, errors);
        n += PlatformStubs.StubType(module, "G.Nowhere", "T", null, log, errors);
        return n;
    }
}
"""

PROBE = """
class Probe {
  static void Main() {
    System.Console.WriteLine("unlock " + G.Achievements.unlock("a"));
    System.Console.WriteLine("stat " + G.Achievements.stat("a"));
    System.Console.WriteLine("count " + G.Achievements.count());
    System.Console.WriteLine("tagged " + G.Achievements.tagged());
    System.Console.WriteLine("init " + G.Steam.Init());
    System.Console.WriteLine("name " + (G.Steam.Name() == null ? "null" : G.Steam.Name()));
    System.Console.WriteLine("native " + G.Steam.Native());
    int x;
    bool deck = G.Saves.OnDeck(out x);
    System.Console.WriteLine("deck " + deck + " " + x);
  }
}
"""


class PlatformStubs(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        t = toolchain()
        if not t:
            raise unittest.SkipTest("no built driver with a toolchain.json (build.py tools)")
        cls.dir = fresh("platform-stubs")
        (cls.dir / "Passes.cs").write_text(PASSES, encoding="utf-8")
        cls.exe = build.build_driver(t["engine"], t["cecil"], cls.dir / "bin", [cls.dir / "Passes.cs"],
                                     cls.dir / "driver-build.log")
        for name, src in (("Store", STORE), ("Game", GAME), ("Probe", PROBE)):
            (cls.dir / f"{name}.cs").write_text(src, encoding="utf-8")
        csc(cls.dir / "Store.dll", cls.dir / "Store.cs")
        csc(cls.dir / "Game.dll", cls.dir / "Game.cs", f"-r:{cls.dir / 'Store.dll'}")
        csc(cls.dir / "Probe.exe", cls.dir / "Probe.cs", f"-r:{cls.dir / 'Game.dll'}")

    def run_pass(self, name):
        out = self.dir / f"out-{name}"
        if out.exists():
            shutil.rmtree(out)
        out.mkdir()
        dll = out / "Game.dll"
        r = subprocess.run([str(self.exe), "pass", name, str(self.dir / "Game.dll"), str(dll),
                            "--forbid", "Store", "--forbid-native", "store_api"],
                           capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout, dll

    def test_drop(self):
        rc, text, dll = self.run_pass("Drop")
        self.assertEqual(rc, 0, text)
        for line in ("T stub G.Steam::Init", "T stub G.Steam::Name", "T stub G.Saves::OnDeck",
                     "T prune field G.Achievements::handle", "T prune method G.Achievements::make",
                     "T prune attribute [Store.TagAttribute]", "T assembly reference Store",
                     "T module reference store_api64 removed"):
            self.assertIn(line, text)
        self.assertEqual(text.count("= default"), 3, text)  # Unlock, Stat, Get<int>; Steam and OnDeck are stubbed
        self.assertIn("written: Store: 0 members at 0 sites in 0 methods; 0 other references", text)
        # The written Game.dll runs with no Store.dll beside it.
        shutil.copy2(self.dir / "Probe.exe", dll.parent)
        r = subprocess.run([str(dll.parent / "Probe.exe")], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.split("\n")[:8], ["unlock False", "stat 1", "count 1", "tagged 7", "init 0",
                                                     "name null", "native False", "deck False 0"])

    def test_drop_refused_while_anything_names_it(self):
        rc, text, dll = self.run_pass("DropOnly")
        self.assertEqual(rc, 1, text)
        self.assertIn("ERROR T: still names Store: Store.Api::Unlock(System.String) in G.Achievements::unlock", text)
        self.assertIn("ERROR T: still names Store: field\tG.Achievements::handle", text)
        self.assertIn("ERROR T: still calls a dropped native module: pinvoke\tG.Steam::Store_Init() -> store_api64", text)
        self.assertFalse(dll.exists())

    def test_bad_names(self):
        rc, text, dll = self.run_pass("BadStub")
        self.assertEqual(rc, 1, text)
        self.assertIn("ERROR T stub System.Boolean G.Saves::OnDeck(System.Int64&): NO MATCH; G.Saves has "
                      "System.Boolean G.Saves::OnDeck(System.Int32&)", text)
        self.assertIn("ERROR T stub G.Nowhere: NO MATCH (no type)", text)
        self.assertFalse(dll.exists())


if __name__ == "__main__":
    unittest.main()
