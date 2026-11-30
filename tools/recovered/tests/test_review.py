"""Tests for tools/recovered's safety checks, on synthetic inputs only (no game is run).

    python -I -m unittest discover -s tools/recovered/tests -v

- Steam: the signature check in compare.py (PowerShell) and in radical.exe (WinVerifyTrust, --check-steam-api)
  on an unsigned file, a validly signed file whose signer isn't Valve, a tampered copy of Valve's DLL and
  Valve's DLL; radical.exe refusing a synthetic game folder whose steam_api64.dll isn't Valve's, with and
  without --plugins; --plugins that doesn't exist or lacks the game's plugins.
- The compile gate: C++ symbols resolved to exactly one overload, an ambiguous generic symbol refused, an
  unlisted method refused, and Gate.cs gating one overload of two and refusing an ambiguous or unknown name.
- compare.py: failed, missing or empty runs and unsupported values are inconclusive (exit 3), never identical.

- build.py: each stage's provenance record, and the chain check every stage makes before it reads its input (pack,
  replacements, outputs, predecessor, shared toolchain); invalidation of later stages; options that can't be
  abbreviated; --api-version; toolchain values read only where they take effect.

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
from helpers import toolchain as helpers_toolchain  # noqa: E402
from unittest import mock  # noqa: E402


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

    def both(self, path, name="steam_api64.dll"):
        """The file, copied as `name` into a folder of its own (radical.exe checks only files of that name)."""
        d = self.dir / f"as-{Path(path).stem}-{name}"
        d.mkdir(exist_ok=True)
        f = d / name
        shutil.copy2(path, f)
        ps = compare.valve_signed(f)[0]
        rc = subprocess.run([str(EXE), "--check-steam-api", str(f)], capture_output=True, text=True).returncode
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

    def test_other_valve_file_refused(self):
        # Valve signs other DLLs too; radical.exe's check takes only a file named steam_api64.dll. (Valve's own DLL
        # under another name stands in for its overlay or client DLL.)
        src = valve_dll()
        if not src:
            self.skipTest("no Valve steam_api64.dll")
        for name in ("GameOverlayRenderer64.dll", "steam_api64.dll.bak", "steam_api.dll"):
            with self.subTest(name=name):
                self.assertFalse(self.both(src, name)[1])
        self.assertTrue(self.both(src, "STEAM_API64.DLL")[1])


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


class Provenance(unittest.TestCase):
    """build.py's provenance records: each stage checks the whole chain before it reads its input, so a later stage
    run alone can't take another pack's output, another --recovered choice's, a changed file or a stale link."""

    TC = {"rewind": "r", "signatures": "s", "engine": "e", "cecil": "c", "driver": "d", "csc": "k",
          "unitylinker": "u", "il2cpp": "i", "unity_libraries": "l", "player": "p"}

    def setUp(self):
        import build
        import pack as packs
        self.build, self.packs = build, packs
        self.dir = fresh("provenance")
        pd = self.dir / "pack"
        (pd / "lib").mkdir(parents=True)
        (pd / "lib" / "Lib.cs").write_text("// synthetic\n", encoding="utf-8")
        manifest = {"format": 1, "name": "demo",
                    "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
                    "assemblies": [{"name": "Game"},
                                   {"name": "Lib", "replacement": {"sources": ["lib/*.cs"], "references": ["mscorlib.dll"],
                                                                   "bound_by": ["Game"]}}]}
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.pack = packs.load(pd)
        self.a = type("A", (), {"arch": "x64", "config": "Release", "recovered": [], "game": None})()
        self.work = mock.patch.object(build, "WORK", self.dir / "work")
        self.work.start()
        self.tc = dict(self.TC)
        self.toolchain = mock.patch.object(build, "toolchain", lambda p, keys: {k: self.tc[k] for k in keys})
        self.toolchain.start()
        self.p = build.Paths(self.a, self.pack)

    def tearDown(self):
        self.toolchain.stop()
        self.work.stop()

    def stage(self, s, after):
        """Writes a stage's outputs and record as the stage would; returns the record's digest."""
        b, p = self.build, self.p
        if s == "recover":
            (p.rewind_out / "assemblies").mkdir(parents=True, exist_ok=True)
            for n in ("Game", "Lib", "mscorlib"):
                (p.rewind_out / "assemblies" / f"{n}.dll").write_bytes(f"rewind {n}".encode())
            return b.write_record(p, self.a, s, None, [f"assemblies/{n}.dll" for n in ("Game", "Lib", "mscorlib")],
                                  extra={"game": {"build": "v1", "binary": "a" * 64, "metadata": "b" * 64}})
        if s == "repair":
            p.il.mkdir(parents=True, exist_ok=True)
            for n in ("Game", "Lib"):
                (p.il / f"{n}.dll").write_bytes(f"repaired {n}".encode())
            return b.write_record(p, self.a, s, after, ["Game.dll", "Lib.dll"])
        if s == "link":
            p.linked.mkdir(parents=True, exist_ok=True)
            (p.linked / "Game.dll").write_bytes(b"linked")
            return b.write_record(p, self.a, s, after, ["linked/Game.dll"])
        if s == "il2cpp":
            for rel in b.IL2CPP_OUTPUTS:
                (p.il2cpp_out / rel).parent.mkdir(parents=True, exist_ok=True)
                (p.il2cpp_out / rel).write_bytes(rel.encode())
            return b.write_record(p, self.a, s, after, b.IL2CPP_OUTPUTS)

    def chain(self, upto):
        after = None
        for s in self.build.STAGES[:self.build.STAGES.index(upto)]:
            after = self.stage(s, after)
        return after

    def refused(self, stage, text):
        with self.assertRaises(SystemExit) as e:
            self.build.check_chain(self.p, self.a, stage)
        self.assertIn(text, str(e.exception))

    def test_whole_chain_passes(self):
        last = self.chain("package")
        self.assertEqual(self.build.check_chain(self.p, self.a, "package"), last)

    def test_missing_record(self):
        self.refused("repair", "no provenance record")
        self.chain("link")
        self.p.il.joinpath("provenance.json").unlink()
        self.refused("link", "run the repair stage first")

    def test_another_pack(self):
        # package alone can't relabel another pack's build, or one built with another version of this pack.
        self.chain("package")
        self.p.pack.digest = "0" * 64
        self.refused("package", "another pack")
        self.refused("link", "another pack")

    def test_other_replacements(self):
        self.chain("package")
        self.a.recovered = ["Lib"]
        self.refused("package", "replacements for Lib, not none")

    def test_changed_output(self):
        self.chain("package")
        (self.p.linked / "Game.dll").write_bytes(b"other")
        self.refused("package", "not the file the link stage wrote")
        self.refused("il2cpp", "not the file the link stage wrote")

    def test_planted_file(self):
        self.chain("il2cpp")
        (self.p.linked / "Extra.dll").write_bytes(b"x")
        self.refused("il2cpp", "Extra.dll wasn't written by the link stage")
        self.chain("il2cpp")
        (self.p.rewind_out / "assemblies" / "Extra.dll").write_bytes(b"x")
        self.refused("repair", "wasn't written by the recover stage")

    def test_upstream_rerun(self):
        # A repair run after link: the link record was made after the old repair record, so il2cpp refuses it.
        self.chain("il2cpp")
        (self.p.il / "Game.dll").write_bytes(b"repaired again")
        self.build.write_record(self.p, self.a, "repair", self.build.check_chain(self.p, self.a, "repair"),
                                ["Game.dll", "Lib.dll"])
        self.refused("il2cpp", "made after another repair stage's output")

    def test_invalidate(self):
        self.chain("package")
        self.p.package.mkdir(parents=True)
        (self.p.package / "GameAssembly.dll").write_bytes(b"old")
        self.build.invalidate(self.p, "repair")
        self.assertTrue(self.build.record_file(self.p, "recover")[0].is_file())
        for s in ("repair", "link", "il2cpp", "package"):
            self.assertFalse(self.build.record_file(self.p, s)[0].is_file(), s)
        self.assertFalse(self.p.package.exists())

    def test_toolchain_shared_with_upstream(self):
        # il2cpp with another Unity's class libraries than the link stage used.
        self.chain("il2cpp")
        self.tc["unity_libraries"] = "other"
        self.refused("il2cpp", "another unity_libraries")

    def test_recover_for_another_pack(self):
        self.chain("repair")
        rec_path = self.build.record_file(self.p, "recover")[0]
        rec = json.loads(rec_path.read_text(encoding="utf-8"))
        rec["game"]["binary"] = "c" * 64
        rec_path.write_text(json.dumps(rec), encoding="utf-8")
        self.refused("repair", "not a build the pack lists")
        rec["game"]["binary"] = "a" * 64
        rec["pack"]["name"] = "other"
        rec_path.write_text(json.dumps(rec), encoding="utf-8")
        self.refused("repair", "made for the pack 'other'")

    def test_record_format(self):
        self.chain("repair")
        rec_path = self.build.record_file(self.p, "recover")[0]
        rec = json.loads(rec_path.read_text(encoding="utf-8"))
        rec["format"] = 0
        rec_path.write_text(json.dumps(rec), encoding="utf-8")
        self.refused("repair", "not a format 1 record")


class Options(unittest.TestCase):
    """build.py's options can't be abbreviated, so a port's wrapper that fixes --pack and --work knows every spelling."""

    def test_no_abbreviations(self):
        import build
        for argv in (["--pa", "x"], ["--wo", "x"], ["--pac=x"], ["--rewind-out", "x"], ["--recov", "Lib"]):
            with self.subTest(argv=argv):
                with self.assertRaises(SystemExit) as e, mock.patch("sys.stderr"):
                    build.parser().parse_args(argv)
                self.assertEqual(e.exception.code, 2)
        self.assertEqual(build.parser().parse_args(["--pack", "x"]).pack, "x")

    def test_api_version(self):
        r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "--api-version"], capture_output=True,
                           text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(json.loads(r.stdout), {"pipeline": 2, "run_harness": 1, "vita_target": 2})

    def test_vita_target_options(self):
        """The vpk stage is the armv7 target's only, and armv7 builds Release only; both are refused before a pack
        is read."""
        for argv, text in ((["--pack", "x", "vpk"], "the vpk stage is for --arch armv7"),
                           (["--pack", "x", "--arch", "x86", "link", "vpk"], "the vpk stage is for --arch armv7"),
                           (["--pack", "x", "--arch", "armv7", "--config", "Master"], "Release only")):
            with self.subTest(argv=argv):
                r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), *argv], capture_output=True,
                                   text=True, timeout=60)
                self.assertNotEqual(r.returncode, 0)
                self.assertIn(text, r.stderr)


class ToolchainOverrides(unittest.TestCase):
    """A tool given on the command line wins, and the pack's value for it, or for a tool no stage that runs uses, is
    never read: an unset ${NAME} there is no error."""

    def test_lazy(self):
        import build
        import pack as packs
        d = fresh("toolchain-lazy")
        manifest = {"format": 1, "name": "demo",
                    "game": {"install": "${NOT_SET_GAME}", "binary": "GameAssembly.dll",
                             "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
                    "toolchain": {"engine": "${NOT_SET_TOOLS}/engine", "cecil": "${NOT_SET_TOOLS}/Mono.Cecil.dll",
                                  "rewind": "${NOT_SET_TOOLS}/rewind.exe"},
                    "assemblies": [{"name": "Game"}]}
        (d / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        pack = packs.load(d, env={})
        a = type("A", (), {"arch": "x64", "config": "Release", "engine": str(d / "e"), "cecil": str(d / "c.dll"),
                           "game": str(d / "g")})()
        p = build.Paths(a, pack)
        self.assertEqual(p.engine, (d / "e").resolve())
        self.assertEqual(p.cecil, (d / "c.dll").resolve())
        self.assertEqual(p.game, (d / "g").resolve())
        with self.assertRaises(SystemExit) as e:
            p.rewind
        self.assertIn("NOT_SET_TOOLS", str(e.exception))
        t = helpers_toolchain()
        if t:
            # The tools stage end to end: the pack's engine and Cecil need ${NOT_SET_TOOLS}; the command line's win.
            r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "tools", "--pack", str(d),
                                "--engine", t["engine"], "--cecil", t["cecil"], "--work", str(d / "work")],
                               capture_output=True, text=True, timeout=300,
                               env={k: v for k, v in os.environ.items() if not k.startswith("NOT_SET")})
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
