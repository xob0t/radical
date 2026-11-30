"""Tests for tools/recovered's safety checks, on synthetic inputs only (no game is run).

    python -I -m unittest discover -s tools/recovered/tests -v

- Steam: the signature check in compare.py (PowerShell) and in radical.exe (WinVerifyTrust, --check-steam-api)
  on an unsigned file, a validly signed file whose signer isn't Valve, a tampered copy of Valve's DLL and
  Valve's DLL; radical.exe refusing a synthetic game folder whose steam_api64.dll isn't Valve's, with and
  without --plugins; --plugins that doesn't exist or lacks the game's plugins.
- The compile gate: C++ symbols resolved to exactly one overload, an ambiguous generic symbol refused, an
  unlisted method refused, and Gate.cs gating one overload of two and refusing an ambiguous or unknown name.
- compare.py: failed, missing or empty runs and unsupported values are inconclusive (exit 3), never identical.

- build.py: each stage's output carries the replacements it was built with, and a later stage refuses another.

Valve's DLL is looked for in RADICAL_TEST_VALVE_DLL, else work/plugins/steam_api64.dll; the non-Valve signed
file in RADICAL_TEST_OTHER_SIGNED_DLL, else the Python interpreter running the tests (python.org's is signed by the
Python Software Foundation). Tests that need a file that isn't there, or the repair driver when it isn't built
(build.py tools), are skipped. Everything is written under work/tests/.
"""

import json
import os
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
REPO = TOOLS.parents[1]
WORK = REPO / "work"
OUT = WORK / "tests" / "recovered"
EXE = REPO / "build" / "radical.exe"
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(TOOLS.parent / "coverage"))
import compare  # noqa: E402
import cpp_errors  # noqa: E402
from helpers import CSC, driver, fresh, valve_dll  # noqa: E402


def other_signed_dll():
    env = os.environ.get("RADICAL_TEST_OTHER_SIGNED_DLL")
    if env:
        return Path(env) if Path(env).is_file() else None
    p = Path(sys.executable)
    return p if compare.parse_signature(*_signature(p))[1].startswith("valid signature, but") else None


def _signature(path):
    env = dict(os.environ, RADICAL_CHECK_FILE=str(path))
    r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", compare.SIG_SCRIPT],
                       capture_output=True, text=True, env=env)
    return r.returncode, r.stdout


def tampered(src, dst):
    data = bytearray(src.read_bytes())
    data[len(data) // 2] ^= 0xFF  # inside the signed image, so the hash no longer matches
    dst.write_bytes(bytes(data))
    return dst


class SignatureParsing(unittest.TestCase):
    def test_needs_exit_zero(self):
        self.assertFalse(compare.parse_signature(1, "STATUS=Valid\nO=Valve Corp.")[0])

    def test_needs_valid_status(self):
        self.assertFalse(compare.parse_signature(0, "STATUS=HashMismatch\nO=Valve Corp.")[0])
        self.assertFalse(compare.parse_signature(0, "STATUS=NotSigned")[0])

    def test_organization_is_exact(self):
        self.assertTrue(compare.parse_signature(0, "STATUS=Valid\nCN=Valve Corp.\nO=Valve Corp.\nC=US")[0])
        self.assertFalse(compare.parse_signature(0, "STATUS=Valid\nCN=Valve Corp.\nO=Not Valve Corp.")[0])
        self.assertFalse(compare.parse_signature(0, "STATUS=Valid\nO=Valve Corp. Ltd")[0])
        self.assertFalse(compare.parse_signature(0, "STATUS=Valid\nOU=O=Valve Corp.")[0])
        self.assertFalse(compare.parse_signature(0, "STATUS=Valid\nCN=O=Valve Corp.")[0])
        self.assertFalse(compare.parse_signature(0, "STATUS=Valid\nO=Valve Corp.\nO=Someone else")[0])


class SignatureFiles(unittest.TestCase):
    """The same files through compare.py's PowerShell check and radical.exe's WinVerifyTrust check."""

    def both(self, path):
        ps = compare.valve_signed(path)[0]
        rc = subprocess.run([str(EXE), "--check-steam-api", str(path)], capture_output=True, text=True).returncode
        return ps, rc == 0

    @classmethod
    def setUpClass(cls):
        if not EXE.is_file():
            raise unittest.SkipTest("no build/radical.exe")
        cls.dir = fresh("signatures")

    def test_unsigned(self):
        f = self.dir / "unsigned.dll"
        shutil.copy2(EXE, f)
        self.assertEqual(self.both(f), (False, False))

    def test_other_signer(self):
        src = other_signed_dll()
        if not src:
            self.skipTest("no validly signed non-Valve DLL")
        self.assertEqual(compare.parse_signature(0, "STATUS=Valid\nO=Unity Technologies SF")[0], False)
        self.assertEqual(self.both(src), (False, False))

    def test_tampered_valve(self):
        src = valve_dll()
        if not src:
            self.skipTest("no Valve steam_api64.dll")
        self.assertEqual(self.both(tampered(src, self.dir / "tampered.dll")), (False, False))

    def test_valve(self):
        src = valve_dll()
        if not src:
            self.skipTest("no Valve steam_api64.dll")
        self.assertEqual(self.both(src), (True, True))


class HostRefusal(unittest.TestCase):
    """radical.exe on a synthetic game folder: it must stop before loading anything (there is no GameAssembly)."""

    @classmethod
    def setUpClass(cls):
        if not EXE.is_file():
            raise unittest.SkipTest("no build/radical.exe")

    def game(self, name, steam):
        root = fresh(name)
        plugins = root / "game" / "Fake_Data" / "Plugins" / "x86_64"
        plugins.mkdir(parents=True)
        shutil.copy2(steam, plugins / "steam_api64.dll")
        (plugins / "Other.dll").write_bytes(b"MZ")
        return root

    def run_host(self, root, *extra):
        env = {k: v for k, v in os.environ.items() if not k.startswith("RADICAL_")}
        env.update(RADICAL_WINDOW="hidden", RADICAL_AUDIO="null")
        r = subprocess.run([str(EXE), "--game", str(root / "game"), "--frames", "1", "--work", str(root / "w"), *extra],
                           capture_output=True, text=True, env=env, timeout=120)
        return r.returncode, r.stdout + r.stderr

    def test_unsigned_installed(self):
        root = self.game("host-unsigned", EXE)
        rc, out = self.run_host(root)
        self.assertEqual(rc, 1, out)
        self.assertIn("refusing to run", out)

    def test_tampered_installed_with_valve_override(self):
        src = valve_dll()
        if not src:
            self.skipTest("no Valve steam_api64.dll")
        root = self.game("host-override", tampered(src, OUT / "tampered-for-host.dll"))
        override = root / "plugins"
        override.mkdir()
        shutil.copy2(src, override / "steam_api64.dll")
        (override / "Other.dll").write_bytes(b"MZ")
        rc, out = self.run_host(root, "--plugins", str(override))
        self.assertEqual(rc, 1, out)
        self.assertIn("refusing to run", out)

    def test_plugins_missing_folder(self):
        root = self.game("host-typo", EXE)
        rc, out = self.run_host(root, "--plugins", str(root / "no-such-folder"))
        self.assertEqual(rc, 2, out)

    def test_plugins_lacking_game_plugins(self):
        root = self.game("host-lacking", EXE)
        (root / "plugins").mkdir()
        rc, out = self.run_host(root, "--plugins", str(root / "plugins"))
        self.assertEqual(rc, 2, out)
        self.assertIn("lacks the game's plugins", out)

    def test_game_assembly_without_manifest(self):
        root = self.game("host-manifest", EXE)
        data = root / "build" / "Data" / "il2cpp_data" / "Metadata"
        data.mkdir(parents=True)
        (data / "global-metadata.dat").write_bytes(b"x")
        (root / "build" / "GameAssembly.dll").write_bytes(b"MZ")
        rc, out = self.run_host(root, "--game-assembly", str(root / "build" / "GameAssembly.dll"),
                                "--il2cpp-data", str(root / "build" / "Data" / "il2cpp_data"))
        self.assertEqual(rc, 2, out)
        self.assertIn("radical-manifest.txt", out)

    def test_game_assembly_manifest_hashes(self):
        import hashlib
        root = self.game("host-manifest-hash", EXE)
        build = root / "build"
        meta = build / "Data" / "il2cpp_data" / "Metadata"
        meta.mkdir(parents=True)
        (meta / "global-metadata.dat").write_bytes(b"metadata")
        (build / "GameAssembly.dll").write_bytes(b"MZ dll")
        h = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
        args = ("--game-assembly", str(build / "GameAssembly.dll"), "--il2cpp-data", str(build / "Data" / "il2cpp_data"))
        (build / "radical-manifest.txt").write_text(f"GameAssembly.dll {h(build / 'GameAssembly.dll')}\nglobal-metadata.dat {'0' * 64}\n")
        rc, out = self.run_host(root, *args)
        self.assertEqual(rc, 2, out)
        self.assertIn("global-metadata.dat is not the one built", out)
        (build / "radical-manifest.txt").write_text(f"GameAssembly.dll {h(build / 'GameAssembly.dll')}\n"
                                                  f"global-metadata.dat {h(meta / 'global-metadata.dat')}\n")
        rc, out = self.run_host(root, *args)
        self.assertEqual(rc, 1, out)  # past the manifest, stopped by the unsigned steam_api64.dll
        self.assertIn("refusing to run", out)

    def test_compare_refuses_installed_even_with_override(self):
        src = valve_dll()
        if not src:
            self.skipTest("no Valve steam_api64.dll")
        root = self.game("compare-override", tampered(src, OUT / "tampered-for-compare.dll"))
        override = root / "plugins"
        override.mkdir()
        shutil.copy2(src, override / "steam_api64.dll")
        with self.assertRaises(SystemExit) as e:
            compare.plugins_dir(root / "game", str(override))
        self.assertIn("refusing to run", str(e.exception))


H1 = "A" * 40
H2 = "B" * 40
H3 = "C" * 40


class GateResolution(unittest.TestCase):
    methods = {
        "Asm": [(1, False, "Ns.Foo::Bar(Int32)", "Foo", "Bar"), (2, False, "Ns.Foo::Bar(String)", "Foo", "Bar"),
                (3, True, "Ns.Gen`1::Run()", "Gen_1", "Run")],
        "Other": [(1, True, "Other.Gen`1::Run()", "Gen_1", "Run"), (2, True, "Other.Box`1::Get()", "Box_1", "Get")],
    }
    tables = {"Asm": [f"Foo_Bar_m{H1}", f"Foo_Bar_m{H2}", None], "Other": [None, None]}

    def test_one_overload(self):
        found = {f"Foo_Bar_m{H2}": [3, "C2664: x", "Asm.cpp"]}
        self.assertEqual(list(cpp_errors.resolve(found, self.tables, self.methods)), [("Asm", "Ns.Foo::Bar(String)")])

    def test_generic_unique(self):
        found = {f"Box_1_Get_m{H3}_gshared": [1, "C2440: x", "Generics__1.cpp"]}
        self.assertEqual(list(cpp_errors.resolve(found, self.tables, self.methods)), [("Other", "Other.Box`1::Get()")])

    def test_generic_ambiguous(self):
        found = {f"Gen_1_Run_m{H3}_gshared": [1, "C2440: x", "Generics__1.cpp"]}
        with self.assertRaises(cpp_errors.ResolveError) as e:
            cpp_errors.resolve(found, self.tables, self.methods)
        self.assertIn("matches 2 generic methods", str(e.exception))

    def test_no_definition(self):
        with self.assertRaises(cpp_errors.ResolveError):
            cpp_errors.resolve({None: [1, "C2059: x", "Asm.cpp"]}, self.tables, self.methods)

    def test_unlisted_fails(self):
        resolved = {("Asm", "Ns.Foo::Bar(String)"): "C2664: x"}
        with self.assertRaises(cpp_errors.ResolveError) as e:
            cpp_errors.plan_gates(resolved, set())
        self.assertIn("Ns.Foo::Bar(String)", str(e.exception))
        self.assertEqual(cpp_errors.plan_gates(resolved, {("Asm", "Ns.Foo::Bar(String)")}), [("Asm", "Ns.Foo::Bar(String)")])

    def test_codegen_table(self):
        d = fresh("codegen")
        (d / "Asm_CodeGen.c").write_text(
            "static Il2CppMethodPointer s_methodPointers[3] = \n{\n"
            f"\tFoo_Bar_m{H1},\n\tNULL,\n\tFoo_Bar_m{H2},\n}};\n", encoding="utf-8")
        self.assertEqual(cpp_errors.codegen_table(d / "Asm_CodeGen.c"), [f"Foo_Bar_m{H1}", None, f"Foo_Bar_m{H2}"])

    def test_scan_keeps_full_symbol(self):
        d = fresh("scan")
        cpp = d / "Asm__1.cpp"
        cpp.write_text(f"IL2CPP_EXTERN_C IL2CPP_METHOD_ATTR void Foo_Bar_m{H1} (int32_t a, const RuntimeMethod* method) ;\n"
                       f"IL2CPP_EXTERN_C IL2CPP_METHOD_ATTR void Foo_Bar_m{H2} (String_t* a, const RuntimeMethod* method) \n"
                       "{\n\tbad;\n}\n", encoding="utf-8")
        log = d / "il2cpp.log"
        log.write_text(f"{cpp}(4): error C2664: cannot convert\n", encoding="utf-8")
        self.assertEqual(list(cpp_errors.scan(log)), [f"Foo_Bar_m{H2}"])


class GateApply(unittest.TestCase):
    """Gate.cs on a synthetic assembly: one overload of two gated; an ambiguous or unknown name refused."""

    SOURCE = """
namespace A { public class T {} }
namespace B { public class T {} }
namespace Ns {
  public class Foo {
    public static int Bar(int x) { return x; }
    public static int Bar(string s) { return 1; }
    public static int Baz(A.T t) { return 2; }
    public static int Baz(B.T t) { return 3; }
  }
}
"""

    @classmethod
    def setUpClass(cls):
        cls.exe = driver()
        if not cls.exe:
            raise unittest.SkipTest("RecoveredRepairs.exe isn't built (build.py tools)")
        cls.dir = fresh("gate")
        (cls.dir / "Syn.cs").write_text(cls.SOURCE, encoding="utf-8")
        subprocess.run([str(CSC), "-nologo", "-target:library", f"-out:{cls.dir / 'Syn.dll'}", str(cls.dir / "Syn.cs")],
                       check=True, capture_output=True)

    def gate(self, lines):
        lst = self.dir / "list.txt"
        lst.write_text("".join(f"Syn\t{l}\n" for l in lines), encoding="utf-8")
        r = subprocess.run([str(self.exe), "gate", "Syn", str(self.dir / "Syn.dll"), str(self.dir / "out.dll"), str(lst)],
                           capture_output=True, text=True)
        return r.returncode, r.stdout

    def test_one_overload(self):
        rc, out = self.gate(["Ns.Foo::Bar(String)"])
        self.assertEqual(rc, 0, out)
        self.assertIn("GATED Ns.Foo::Bar(String)", out)
        self.assertNotIn("Bar(Int32)", out)

    def test_ambiguous_name(self):
        rc, out = self.gate(["Ns.Foo::Baz(T)"])  # A.T and B.T both print as T
        self.assertEqual(rc, 1, out)
        self.assertIn("2 methods are named", out)

    def test_unknown_name(self):
        rc, out = self.gate(["Ns.Foo::Nope()"])
        self.assertEqual(rc, 1, out)


class CompareVerdicts(unittest.TestCase):
    def make(self, name, runs=None, shipped="frame -1\nA()\nframe 0\nB(1)\n", recovered=None, log="I progress x\n"):
        root = fresh("compare-" + name)
        if runs is not None:
            (root / "runs.json").write_text(json.dumps(runs), encoding="utf-8")
        for kind, text in (("shipped", shipped), ("recovered", shipped if recovered is None else recovered)):
            (root / kind / "run").mkdir(parents=True)
            if text is not None:
                (root / kind / "trace.txt").write_text(text, encoding="utf-8")
            (root / kind / "run" / "radical.log").write_text(log, encoding="utf-8")
        return root

    def verdict(self, root):
        quiet = []
        v = compare.diff(root, out=quiet.append)
        rc = subprocess.run([sys.executable, "-I", str(TOOLS / "compare.py"), "diff", "--root", str(root)],
                            capture_output=True, text=True).returncode
        return v, rc

    OK = {"frames": 1, "exit": {"shipped": 0, "recovered": 0}, "shots": ""}

    def test_identical(self):
        self.assertEqual(self.verdict(self.make("identical", self.OK)), ("identical", 0))

    def test_diverged(self):
        self.assertEqual(self.verdict(self.make("diverged", self.OK, recovered="frame -1\nA()\nframe 0\nB(2)\n")), ("diverged", 1))

    def test_no_runs_json(self):
        self.assertEqual(self.verdict(self.make("norunsjson", None)), ("inconclusive", 3))

    def test_failed_children(self):
        runs = dict(self.OK, exit={"shipped": 1, "recovered": 1})
        self.assertEqual(self.verdict(self.make("failed", runs, shipped=None, recovered=None)), ("inconclusive", 3))

    def test_one_failed_child(self):
        runs = dict(self.OK, exit={"shipped": 0, "recovered": 3})
        self.assertEqual(self.verdict(self.make("onefailed", runs)), ("inconclusive", 3))

    def test_zero_frames(self):
        self.assertEqual(self.verdict(self.make("zeroframes", dict(self.OK, frames=0))), ("inconclusive", 3))

    def test_missing_trace(self):
        root = self.make("missingtrace", self.OK)
        (root / "recovered" / "trace.txt").unlink()
        self.assertEqual(self.verdict(root), ("inconclusive", 3))

    def test_empty_traces(self):
        self.assertEqual(self.verdict(self.make("empty", self.OK, shipped="", recovered="")), ("inconclusive", 3))

    def test_unsupported_values(self):
        t = "frame -1\nA()\nframe 0\nB(span(3)<unsupported:span element size>)\n"
        self.assertEqual(self.verdict(self.make("unsupported", self.OK, shipped=t, recovered=t)), ("inconclusive", 3))

    def test_missing_screenshot(self):
        self.assertEqual(self.verdict(self.make("shots", dict(self.OK, shots="0"))), ("inconclusive", 3))


class ReplacedStamp(unittest.TestCase):
    """build.py: each stage's output carries which pack assemblies it replaced, and a later stage run alone refuses an
    input built otherwise (package would otherwise label a build with --recovered as one with the replacement)."""

    def setUp(self):
        import build
        self.build = build
        self.dir = OUT / "stamp"
        if self.dir.exists():
            shutil.rmtree(self.dir)
        self.dir.mkdir(parents=True)

    def test_mode(self):
        self.assertEqual(self.build.replaced_mode([]), "none")
        self.assertEqual(self.build.replaced_mode(["B", "A"]), "A B")

    def test_matching_stamp_passes(self):
        self.build.write_stamp(self.dir, "Lib")
        self.build.check_stamp(self.dir, "Lib", "package", "il2cpp")

    def test_other_mode_refused(self):
        self.build.write_stamp(self.dir, "none")
        with self.assertRaises(SystemExit) as e:
            self.build.check_stamp(self.dir, "Lib", "package", "il2cpp")
        self.assertIn("was built with replacements for none, not Lib", str(e.exception))

    def test_missing_stamp_refused(self):
        with self.assertRaises(SystemExit) as e:
            self.build.check_stamp(self.dir, "Lib", "link", "repair")
        self.assertIn("has no replaced.txt", str(e.exception))

    def test_cleared_stamp_refused(self):
        self.build.write_stamp(self.dir, "Lib")
        self.build.clear_stamp(self.dir)
        with self.assertRaises(SystemExit):
            self.build.check_stamp(self.dir, "Lib", "il2cpp", "link")


if __name__ == "__main__":
    unittest.main()
