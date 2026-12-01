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
    return p if p.is_file() else None


def tampered(src, dst):
    data = bytearray(src.read_bytes())
    data[len(data) // 2] ^= 0xFF  # inside the signed image, so the hash no longer matches
    dst.write_bytes(bytes(data))
    return dst


class CompareChecks(unittest.TestCase):
    """Finding 8: compare.py reuses build.py's radical.exe --check-steam-api + containment checks, and takes --schemas."""

    def test_plugins_dir_refuses_junction_outside_install(self):
        import _winapi
        root = fresh("compare-junction")
        outside = root / "outside"
        outside.mkdir()
        (outside / "steam_api64.dll").write_bytes(b"fake")
        game = root / "game"
        (game / "Fake_Data" / "Plugins").mkdir(parents=True)
        _winapi.CreateJunction(str(outside), str(game / "Fake_Data" / "Plugins" / "x86_64"))
        with mock.patch.object(compare, "valve_signed", return_value=(True, "ok")), \
                self.assertRaises(SystemExit) as e:
            compare.plugins_dir(game, None)
        self.assertIn("outside the install", str(e.exception))

    def test_schemas_option_forwarded(self):
        root = fresh("compare-schemas")
        custom = root / "my-schemas"
        custom.mkdir()
        seen = []

        def fake_run(cmd, **kw):
            seen.append(cmd)
            return type("R", (), {"returncode": 0})()

        a = type("A", (), {"game": root / "game", "frames": 5, "shots": "", "trace_frames": "",
                           "input_script": None, "schemas": str(custom), "build": str(root / "b")})()
        with mock.patch.object(compare.subprocess, "run", side_effect=fake_run):
            compare.run_one("shipped", root / "out", a, root / "plugins")
        self.assertEqual(len(seen), 1)
        idx = seen[0].index("--schemas")
        self.assertEqual(seen[0][idx + 1], str(custom.resolve()))

    def test_valve_signed_decodes_utf8_on_non_ascii_path(self):
        """Finding 9: valve_signed decodes radical.exe's UTF-8 stdout so non-ASCII paths pass."""
        import build
        dll = Path(r"C:\games\Café\Data\Plugins\x86_64\steam_api64.dll")
        seen = {}

        def fake_run(cmd, **kw):
            seen.update(kw)
            self.assertEqual(kw.get("encoding"), "utf-8")
            return type("R", (), {"returncode": 0, "stdout": f"{dll}: {build.VALVE_OK}\n", "stderr": ""})()

        with mock.patch.object(Path, "is_file", return_value=True), \
                mock.patch.object(build.subprocess, "run", side_effect=fake_run):
            ok, why = compare.valve_signed(dll)
        self.assertTrue(ok, why)
        self.assertIn("Café", why)


class SignatureFiles(unittest.TestCase):
    """The same files through compare.valve_signed (build.valve_signed) and radical.exe's WinVerifyTrust check."""

    def both(self, path, name="steam_api64.dll"):
        """The file, copied as `name` into a folder of its own (radical.exe checks only files of that name)."""
        d = self.dir / f"as-{Path(path).stem}-{name}"
        d.mkdir(exist_ok=True)
        f = d / name
        shutil.copy2(path, f)
        via_compare = compare.valve_signed(f)[0]
        rc = subprocess.run([str(EXE), "--check-steam-api", str(f)], capture_output=True, text=True).returncode
        return via_compare, rc == 0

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

    def test_valve_non_ascii_path(self):
        """Finding 9 (end-to-end): real radical.exe --check-steam-api on a non-ASCII folder path."""
        src = valve_dll()
        if not src:
            self.skipTest("no Valve steam_api64.dll")
        d = self.dir / "Caf\u00e9"
        d.mkdir(exist_ok=True)
        f = d / "steam_api64.dll"
        shutil.copy2(src, f)
        ok, why = compare.valve_signed(f)
        self.assertTrue(ok, why)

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

    def test_scan_parentheses_in_path(self):
        """Finding 6: paths containing parentheses (e.g. Program Files (x86)) match ERR, HEADER_ERR and NOTE."""
        d = fresh("scan-parens") / "Program Files (x86)" / "work"
        d.mkdir(parents=True)
        cpp = d / "Asm__1.cpp"
        cpp.write_text(f"IL2CPP_EXTERN_C IL2CPP_METHOD_ATTR void Foo_Bar_m{H1} (int32_t a, const RuntimeMethod* method) \n"
                       "{\n\tbad1;\n}\n"
                       f"IL2CPP_EXTERN_C IL2CPP_METHOD_ATTR void Foo_Bar_m{H2} (String_t* a, const RuntimeMethod* method) \n"
                       "{\n\tbad2;\n}\n", encoding="utf-8")
        hdr = d / "libil2cpp" / "helper.h"
        log = d / "il2cpp.log"
        log.write_text(
            f"{cpp}(3): error C2664: direct error\n"
            f"{hdr}(12): error C2440: template error\n"
            f"{cpp}(7): note: see reference to function template instantiation 'void f<int>()'\n",
            encoding="utf-8",
        )
        self.assertEqual(list(cpp_errors.scan(log)), [f"Foo_Bar_m{H1}", f"Foo_Bar_m{H2}"])

    def test_scan_does_not_span_quoted_diagnostic(self):
        """Finding 11: ERR/HEADER_ERR/NOTE must not pull diagnostic text into the filename."""
        d = fresh("scan-quoted")
        cpp = d / "Asm__1.cpp"
        cpp.write_text(f"IL2CPP_EXTERN_C IL2CPP_METHOD_ATTR void Foo_Bar_m{H1} (int32_t a, const RuntimeMethod* method) \n"
                       "{\n\tbad1;\n}\n"
                       f"IL2CPP_EXTERN_C IL2CPP_METHOD_ATTR void Foo_Bar_m{H2} (String_t* a, const RuntimeMethod* method) \n"
                       "{\n\tbad2;\n}\n", encoding="utf-8")
        log = d / "il2cpp.log"
        log.write_text(
            # Warning or non-cpp diagnostic quoting a cpp(line): error string must not match ERR.
            f"{d / 'other.c'}(10): error C1000: while building {cpp}(7): error C2664: quoted\n"
            f"{cpp}(3): warning C4000: note {cpp}(7): error C2664: quoted\n"
            # Direct error whose text quotes another cpp(line): error must keep the real file/line (line 3 -> H1).
            f"{cpp}(3): error C2664: cannot convert; see {cpp}(7): error C2440: inner\n",
            encoding="utf-8",
        )
        self.assertEqual(list(cpp_errors.scan(log)), [f"Foo_Bar_m{H1}"])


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
          "unitylinker": "u", "linker_descriptors": "ld", "il2cpp": "i", "unity_libraries": "l", "player": "p",
          "libil2cpp": "x", "radical_sources": "y"}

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

    def test_radical_api_validated(self):
        """Finding 4: radical_api in provenance records is validated by read_record and check_chain."""
        self.chain("link")
        rec_path = self.build.record_file(self.p, "repair")[0]
        rec = json.loads(rec_path.read_text(encoding="utf-8"))
        rec["radical_api"] = 999
        rec_path.write_text(json.dumps(rec), encoding="utf-8")
        self.refused("link", "Radical pipeline API 999")

    def test_vpk_switches_unity_refused(self):
        """Finding 4: vpk checks upstream Unity keys (link/il2cpp) so switching --unity is refused."""
        self.a.arch = "armv7"
        self.p = self.build.Paths(self.a, self.pack)
        after = self.chain("il2cpp")
        for rel in ("cpp/Game.cpp", "Data/Metadata/global-metadata.dat"):
            (self.p.il2cpp_out / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.p.il2cpp_out / rel).write_bytes(rel.encode())
        after = self.build.write_record(self.p, self.a, "il2cpp", after,
                                        ["cpp/Game.cpp", "Data/Metadata/global-metadata.dat"])
        self.p.package.mkdir(parents=True, exist_ok=True)
        (self.p.package / "radical-game.txt").write_text("title_id DEMO00001\n", encoding="utf-8")
        self.build.write_record(self.p, self.a, "package", after, ["radical-game.txt"])
        self.build.check_chain(self.p, self.a, "vpk")
        for key in ("unity_libraries", "unitylinker", "linker_descriptors", "il2cpp"):
            with self.subTest(key=key):
                old = self.tc[key]
                self.tc[key] = "unity-B"
                try:
                    self.refused("vpk", f"another {key}")
                finally:
                    self.tc[key] = old

    def test_driver_and_engine_edits_seen_downstream(self):
        """Finding 4: driver edits (always) and engine edits (when configured) invalidate downstream stages."""
        self.chain("package")
        self.tc["driver"] = "edited-driver"
        self.refused("link", "another driver")
        self.refused("package", "another driver")
        self.tc["driver"] = self.TC["driver"]
        self.a.engine = str(self.dir / "engine")
        self.p = self.build.Paths(self.a, self.pack)
        self.tc["engine"] = "edited-engine"
        self.refused("link", "another engine")

    def test_replacement_references_checked(self):
        """Finding 4: replacement_references in repair's record is verified by downstream stages."""
        unity = self.dir / "unity"
        bcl = unity / "MonoBleedingEdge/lib/mono/unityaot-win32"
        bcl.mkdir(parents=True)
        mscorlib = bcl / "mscorlib.dll"
        mscorlib.write_bytes(b"mscorlib-v1")
        self.a.unity = str(unity)
        self.p = self.build.Paths(self.a, self.pack)
        after = self.stage("recover", None)
        self.p.il.mkdir(parents=True, exist_ok=True)
        for n in ("Game", "Lib"):
            (self.p.il / f"{n}.dll").write_bytes(f"repaired {n}".encode())
        self.build.write_record(
            self.p, self.a, "repair", after, ["Game.dll", "Lib.dll"],
            extra={"gate": None, "replacement_references": {"Lib": {"mscorlib.dll": self.build.sha256(mscorlib)}}},
        )
        self.build.check_chain(self.p, self.a, "link")
        mscorlib.write_bytes(b"mscorlib-v2")
        self.refused("link", "replacement references")

    def test_il2cpp_and_linker_descriptors_hashed(self):
        """Findings 4 & 6: Unity toolchain hashes deploy (incl. monolinker.dll, bee_backend.exe), LinkerDescriptors,
        libil2cpp/external, and hashes class library / player contents rather than mtimes."""
        unity = self.dir / "real-unity"
        deploy = unity / "il2cpp/build/deploy"
        bee = deploy / "bee_backend/win-x64"
        bee.mkdir(parents=True)
        (deploy / "UnityLinker.exe").write_bytes(b"linker-exe")
        (deploy / "monolinker.dll").write_bytes(b"monolinker-v1")
        (deploy / "il2cpp.exe").write_bytes(b"exe")
        (deploy / "Unity.IL2CPP.Compile.dll").write_bytes(b"dll-v1")
        (bee / "bee_backend.exe").write_bytes(b"bee-v1")
        desc = unity / "il2cpp/LinkerDescriptors"
        desc.mkdir(parents=True)
        (desc / "mscorlib.xml").write_text("<linker/>", encoding="utf-8")
        (unity / "il2cpp/libil2cpp").mkdir(parents=True)
        (unity / "il2cpp/libil2cpp/a.cpp").write_bytes(b"lib-v1")
        (unity / "il2cpp/external/bdwgc").mkdir(parents=True)
        (unity / "il2cpp/external/bdwgc/gc.c").write_bytes(b"gc-v1")
        bcl = unity / "MonoBleedingEdge/lib/mono/unityaot-win32"
        bcl.mkdir(parents=True)
        mscorlib = bcl / "mscorlib.dll"
        mscorlib.write_bytes(b"mscorlib-v1")
        managed = unity / "PlaybackEngines/windowsstandalonesupport/Variations/il2cpp/Managed"
        managed.mkdir(parents=True)
        (managed / "UnityEngine.dll").write_bytes(b"eng-v1")
        player = unity / "PlaybackEngines/windowsstandalonesupport/Variations/win64_player_nondevelopment_il2cpp"
        player.mkdir(parents=True)
        (player / "baselib.dll").write_bytes(b"base-v1")
        a = type("A", (), {"arch": "x64", "config": "Release", "recovered": [], "unity": str(unity)})()
        p = self.build.Paths(a, self.pack)
        self.toolchain.stop()
        try:
            keys = ("unitylinker", "il2cpp", "linker_descriptors", "unity_libraries", "player")
            tc1 = self.build.toolchain(p, keys)
            # Touching a byte-identical class library or player file must NOT change content hashes.
            st = mscorlib.stat()
            os.utime(mscorlib, ns=(st.st_atime_ns, st.st_mtime_ns + 5_000_000_000))
            self.assertEqual(self.build.toolchain(p, ("unity_libraries",))["unity_libraries"], tc1["unity_libraries"])
            # Same-size content edit in a class library MUST change unity_libraries.
            mscorlib.write_bytes(b"mscorlib-v2")
            self.assertNotEqual(self.build.toolchain(p, ("unity_libraries",))["unity_libraries"], tc1["unity_libraries"])
            # monolinker.dll edit changes unitylinker.
            (deploy / "monolinker.dll").write_bytes(b"monolinker-v2")
            self.assertNotEqual(self.build.toolchain(p, ("unitylinker",))["unitylinker"], tc1["unitylinker"])
            # bee_backend.exe and external/bdwgc edits change il2cpp.
            tc_before_bee = self.build.toolchain(p, ("il2cpp",))["il2cpp"]
            (bee / "bee_backend.exe").write_bytes(b"bee-v2")
            tc_after_bee = self.build.toolchain(p, ("il2cpp",))["il2cpp"]
            self.assertNotEqual(tc_after_bee, tc_before_bee)
            (unity / "il2cpp/external/bdwgc/gc.c").write_bytes(b"gc-v2")
            self.assertNotEqual(self.build.toolchain(p, ("il2cpp",))["il2cpp"], tc_after_bee)
            # LinkerDescriptors edit changes linker_descriptors.
            (desc / "mscorlib.xml").write_text("<linker><assembly/></linker>", encoding="utf-8")
            self.assertNotEqual(self.build.toolchain(p, ("linker_descriptors",))["linker_descriptors"],
                                tc1["linker_descriptors"])
        finally:
            self.toolchain.start()

    def test_shared_gate_coexists_with_armv7_and_detects_drift(self):
        """Finding 5: gate-work.txt lives with the shared recovered/il output, so armv7 link reuses a gated x64
        build's IL and gates while x64 stays intact, and tampering with gate-work.txt is caught."""
        a_vita = type("A", (), {"arch": "armv7", "config": "Release", "recovered": [], "game": None})()
        p_vita = self.build.Paths(a_vita, self.pack)
        self.assertEqual(self.p.gate, self.p.root / "gate-work.txt")
        self.assertEqual(p_vita.gate, self.p.gate)
        # Write a gate for a gated x64 build, complete x64 through package.
        self.p.gate.parent.mkdir(parents=True, exist_ok=True)
        self.p.gate.write_text("Game\tNs.T::M()\n", encoding="utf-8")
        after = self.stage("recover", None)
        self.p.il.mkdir(parents=True, exist_ok=True)
        for n in ("Game", "Lib"):
            (self.p.il / f"{n}.dll").write_bytes(f"repaired {n}".encode())
        after = self.build.write_record(self.p, self.a, "repair", after, ["Game.dll", "Lib.dll"],
                                        extra={"gate": self.build.file_or_none(self.p.gate)})
        after = self.stage("link", after)
        after = self.stage("il2cpp", after)
        # armv7 link can reuse the shared gated repair output directly!
        self.build.check_chain(p_vita, a_vita, "link")
        # Write armv7 link record and verify x64 can still resume package without interference.
        p_vita.linked.mkdir(parents=True, exist_ok=True)
        (p_vita.linked / "Game.dll").write_bytes(b"linked-armv7")
        self.build.write_record(p_vita, a_vita, "link", self.build.check_chain(p_vita, a_vita, "link"),
                                ["linked/Game.dll"])
        self.build.check_chain(p_vita, a_vita, "il2cpp")
        self.build.check_chain(self.p, self.a, "package")
        # Editing or deleting gate-work.txt after repair is caught for both targets.
        self.p.gate.write_text("Game\tNs.T::Other()\n", encoding="utf-8")
        self.refused("link", "another gate list")
        with self.assertRaises(SystemExit) as e:
            self.build.check_chain(p_vita, a_vita, "link")
        self.assertIn("another gate list", str(e.exception))

    def test_recover_refuses_self_import_without_deleting(self):
        """Finding 1: --rewind-output pointing at the current work/recovered/rewind (or its assemblies/ subfolder)
        is refused before anything is deleted."""
        self.chain("package")
        self.p.package.mkdir(parents=True, exist_ok=True)
        (self.p.package / "GameAssembly.dll").write_bytes(b"keep-me")
        rec_path = self.build.record_file(self.p, "recover")[0]
        rec_before = rec_path.read_bytes()
        asm_before = (self.p.rewind_out / "assemblies" / "Game.dll").read_bytes()
        game_dir = self.dir / "fake-game"
        game_dir.mkdir(exist_ok=True)
        checked = self.build.Checked("v1", game_dir / "GameAssembly.dll", game_dir / "meta",
                                     game_dir / "steam_api64.dll",
                                     {"binary": "a" * 64, "metadata": "b" * 64, "steam_api": "c" * 64})
        for target in (self.p.rewind_out, self.p.rewind_out / "assemblies"):
            with self.subTest(target=target):
                a_self = type("A", (), {"arch": "x64", "config": "Release", "recovered": [],
                                        "game": str(game_dir), "rewind_output": str(target)})()
                p_self = self.build.Paths(a_self, self.pack)
                with mock.patch.object(self.build, "check_game", return_value=checked), \
                        self.assertRaises(SystemExit) as e:
                    self.build.stage_recover(p_self, a_self)
                self.assertIn("overlaps this build's recovery folder", str(e.exception))
                self.assertEqual(rec_path.read_bytes(), rec_before)
                self.assertEqual((self.p.rewind_out / "assemblies" / "Game.dll").read_bytes(), asm_before)
                self.assertTrue((self.p.package / "GameAssembly.dll").is_file())

    def test_recover_validates_before_invalidating(self):
        """Finding 5: stage_recover validates inputs before deleting existing recover..package records."""
        self.chain("package")
        self.p.package.mkdir(parents=True, exist_ok=True)
        (self.p.package / "GameAssembly.dll").write_bytes(b"keep-me")
        rec_before = self.build.record_file(self.p, "recover")[0].read_bytes()
        a_bad = type("A", (), {"arch": "x64", "config": "Release", "recovered": [], "game": None,
                               "rewind_output": None})()
        p_bad = self.build.Paths(a_bad, self.pack)
        with self.assertRaises(SystemExit):
            self.build.stage_recover(p_bad, a_bad)
        self.assertEqual(self.build.record_file(self.p, "recover")[0].read_bytes(), rec_before)
        self.assertTrue((self.p.package / "GameAssembly.dll").is_file())

    def test_repair_validates_before_invalidating_and_deleting_gate(self):
        """Finding 5: stage_repair checks engine/cecil/unity before check_chain, invalidation, or deleting gate."""
        self.chain("package")
        self.p.package.mkdir(parents=True, exist_ok=True)
        (self.p.package / "GameAssembly.dll").write_bytes(b"keep-me")
        self.p.gate.parent.mkdir(parents=True, exist_ok=True)
        self.p.gate.write_text("Game\tNs.T::M()\n", encoding="utf-8")
        repair_rec = self.build.record_file(self.p, "repair")[0].read_bytes()
        # Missing engine/cecil must exit cleanly (not TypeError) and leave outputs & gate untouched.
        with self.assertRaises(SystemExit) as e:
            self.build.stage_repair(self.p, self.a)
        self.assertIn("no engine, cecil", str(e.exception))
        self.assertEqual(self.build.record_file(self.p, "repair")[0].read_bytes(), repair_rec)
        self.assertTrue(self.p.gate.is_file())
        self.assertTrue((self.p.package / "GameAssembly.dll").is_file())
        # With engine/cecil given, missing unity (needed for Lib's replacement) also exits before deleting anything.
        a_no_unity = type("A", (), {"arch": "x64", "config": "Release", "recovered": [], "game": None,
                                    "engine": str(self.dir / "e"), "cecil": str(self.dir / "c.dll")})()
        p_no_unity = self.build.Paths(a_no_unity, self.pack)
        with self.assertRaises(SystemExit) as e:
            self.build.stage_repair(p_no_unity, a_no_unity)
        self.assertIn("no unity", str(e.exception))
        self.assertEqual(self.build.record_file(self.p, "repair")[0].read_bytes(), repair_rec)
        self.assertTrue(self.p.gate.is_file())
        self.assertTrue((self.p.package / "GameAssembly.dll").is_file())

    def test_il2cpp_missing_ildump_exits_cleanly(self):
        """Finding 10c: stage_il2cpp checks p.ildump exists before running it to map C++ errors."""
        self.a.unity = str(self.dir / "unity")
        self.p = self.build.Paths(self.a, self.pack)
        self.chain("il2cpp")
        # Override check_chain to pass (since unity doesn't have real mscorlib in this minimal dir) and simulate
        # il2cpp failing with a C++ error while ILDump.exe does not exist.
        cpp_file = self.p.il2cpp_out / "cpp" / "Game.cpp"

        def fake_run(cmd, out=None, **kw):
            cpp_file.parent.mkdir(parents=True, exist_ok=True)
            cpp_file.write_text(f"IL2CPP_EXTERN_C void Foo_Bar_m{H1} ()\n{{\n\tbad;\n}}\n", encoding="utf-8")
            Path(out).write_text(f"{cpp_file}(3): error C2664: bad\n", encoding="utf-8")
            return 1

        with mock.patch.object(self.build, "check_chain", return_value="after"), \
                mock.patch.object(self.build, "run", side_effect=fake_run), \
                self.assertRaises(SystemExit) as e:
            self.build.stage_il2cpp(self.p, self.a)
        self.assertIn("ILDump.exe", str(e.exception))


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
        self.assertEqual(json.loads(r.stdout), {"pipeline": 3, "run_harness": 1, "vita_target": 5})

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
