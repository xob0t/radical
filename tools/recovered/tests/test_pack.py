r"""Tests for the game pack loader (tools/recovered/pack.py, docs/game-pack.md) on synthetic packs.

    python -I -m unittest discover -s tools/recovered/tests -v

A full pack loads with its paths resolved against the pack folder and ${NAME} taken from the environment; the driver
options come out as the driver reads them; the build identity check verifies binary and metadata hashes, and legacy
game.steam_api is refused. Each of these is refused: unknown, missing or duplicate keys; a
format that isn't the integer 1; an unset variable (only where its value is used); a glob that matches nothing; a game
path that is absolute, anchored (\foo, C:foo, \\server\share) or leaves the install; metadata outside a <name>_Data
folder; a bad hash; assembly names that aren't single Windows file names or repeat ignoring case; reference strings
that aren't .dll file names; two "*" rule sets; a replacement bound by an assembly the pack doesn't have; passes with
no sources; a vita section with a bad title ID, a title on two lines, a data folder that isn't a plain path on the
Vita's storage, or a platform that isn't one of the players it may name (each pattern matched whole, so a trailing
newline is refused too). The content digest changes with any file the pack lists.

Everything is written under work/tests/recovered/pack.
"""

import copy
import json
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import fresh  # noqa: E402

import pack as packs  # noqa: E402

H = "a" * 64
FULL = {
    "format": 1,
    "name": "demo",
    "game": {
        "install": "${DEMO_GAME}",
        "binary": "GameAssembly.dll",
        "metadata": "Demo_Data/il2cpp_data/Metadata/global-metadata.dat",
        "builds": [{"name": "v1", "binary": H, "metadata": "b" * 64}],
    },
    "toolchain": {"engine": "${DEMO_TOOLS}/engine", "cecil": "${DEMO_TOOLS}/Mono.Cecil.dll"},
    "rules": ["${DEMO_TOOLS}/rules/*.cs", "rules/*.cs"],
    "pass_sources": ["passes/*.cs"],
    "gate": "gate.txt",
    "assemblies": [
        {"name": "Game", "rules": "*", "passes": ["Cut"], "forbid": ["Store"], "forbid_native": ["store_api"]},
        {"name": "Lib", "rules": "Lib_", "replacement": {"sources": ["lib/*.cs"], "references": ["mscorlib.dll"],
                                                          "bound_by": ["Game"]}},
        {"name": "Plain"},
    ],
}


class PackLoad(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = fresh("pack")
        cls.tools = cls.root / "tools"
        (cls.tools / "rules").mkdir(parents=True)
        for n in ("B.cs", "A.cs"):
            (cls.tools / "rules" / n).write_text("// synthetic\n", encoding="utf-8")
        cls.env = {"DEMO_GAME": str(cls.root / "game"), "DEMO_TOOLS": str(cls.tools)}

    def write(self, data, name="p"):
        d = self.root / name
        for sub, names in (("rules", ["Own.cs"]), ("passes", ["Cut.cs"]), ("lib", ["Lib.cs", "Keys.cs"])):
            (d / sub).mkdir(parents=True, exist_ok=True)
            for n in names:
                if not (d / sub / n).exists():
                    (d / sub / n).write_text("// synthetic\n", encoding="utf-8")
        if not (d / "gate.txt").exists():
            (d / "gate.txt").write_text("", encoding="utf-8")
        (d / "game-pack.json").write_text(json.dumps(data), encoding="utf-8")
        return d

    def refused(self, change, text):
        data = copy.deepcopy(FULL)
        change(data)
        with self.assertRaises(packs.PackError) as e:
            packs.load(self.write(data), self.env)
        self.assertIn(text, str(e.exception))

    def test_full(self):
        p = packs.load(self.write(FULL), self.env)
        self.assertEqual(p.name, "demo")
        self.assertEqual(p.install(), (self.root / "game").resolve())
        self.assertEqual(p.metadata, Path("Demo_Data/il2cpp_data/Metadata/global-metadata.dat"))
        self.assertEqual(p.data, Path("Demo_Data"))
        self.assertFalse(hasattr(p, "steam_api"))
        self.assertEqual(p.builds, {(H, "b" * 64): "v1"})
        self.assertEqual(p.tool("engine"), (self.tools / "engine").resolve())
        self.assertIsNone(p.tool("unity"))
        self.assertEqual([f.name for f in p.rules], ["A.cs", "B.cs", "Own.cs"])  # each pattern sorted, in list order
        self.assertEqual([f.name for f in p.pass_sources], ["Cut.cs"])
        self.assertEqual(p.names(), ["Game", "Lib", "Plain"])
        self.assertEqual([f.name for f in p.assembly("Lib").replacement.sources], ["Keys.cs", "Lib.cs"])
        self.assertEqual(p.driver_args(p.assembly("Game")),
                         ["--rules", "*", "--rules-except", "Lib_", "--pass", "Cut", "--forbid", "Store",
                          "--forbid-native", "store_api"])
        self.assertEqual(p.driver_args(p.assembly("Game"), forbid_only=True),
                         ["--forbid", "Store", "--forbid-native", "store_api"])
        self.assertEqual(p.driver_args(p.assembly("Lib")), ["--rules", "Lib_"])
        self.assertEqual(p.driver_args(p.assembly("Plain")), ["--rules", "-"])
        self.assertRegex(p.digest, "^[0-9a-f]{64}$")

    def test_manifest_path_or_folder(self):
        d = self.write(FULL)
        self.assertEqual(packs.load(d / "game-pack.json", self.env).dir, packs.load(d, self.env).dir)

    def test_no_manifest(self):
        with self.assertRaises(packs.PackError):
            packs.load(self.root / "nothing-here", self.env)

    def test_unknown_key(self):
        self.refused(lambda d: d.update(extra=1), "unknown key extra")
        self.refused(lambda d: d["assemblies"][0].update(rule="*"), "unknown key rule")

    def test_missing_key(self):
        self.refused(lambda d: d["game"].pop("metadata"), "missing metadata")

    def test_format_is_the_integer_1(self):
        for bad in ("1", 1.0, True, None, 2):
            with self.subTest(bad=bad):
                self.refused(lambda d: d.update(format=bad), "format")

    def test_duplicate_keys(self):
        d = self.write(FULL, "dup")
        text = json.dumps(FULL)
        (d / "game-pack.json").write_text(text[:-1] + ', "name": "other"}', encoding="utf-8")
        with self.assertRaises(packs.PackError) as e:
            packs.load(d, self.env)
        self.assertIn("appears twice", str(e.exception))
        (d / "game-pack.json").write_text(text.replace('"binary": "GameAssembly.dll"',
                                                       '"binary": "GameAssembly.dll", "binary": "Other.dll"'),
                                          encoding="utf-8")
        with self.assertRaises(packs.PackError) as e:
            packs.load(d, self.env)
        self.assertIn("appears twice", str(e.exception))

    def test_unset_variable(self):
        self.refused(lambda d: d["rules"].append("${NOT_SET_ANYWHERE}/x.cs"), "${NOT_SET_ANYWHERE} is not set")

    def test_unset_variable_only_where_used(self):
        # A toolchain entry or install with an unset variable fails only when it is looked up: build.py looks up only
        # the tools a stage uses, and none the command line gives.
        data = copy.deepcopy(FULL)
        data["toolchain"]["rewind"] = "${NOT_SET_ANYWHERE}/rewind.exe"
        data["game"]["install"] = "${NOT_SET_EITHER}"
        p = packs.load(self.write(data, "lazy"), self.env)
        self.assertEqual(p.tool("engine"), (self.tools / "engine").resolve())
        with self.assertRaises(packs.PackError):
            p.tool("rewind")
        with self.assertRaises(packs.PackError):
            p.install()

    def test_glob_matches_nothing(self):
        self.refused(lambda d: d["rules"].append("rules/*.txt"), "matches no file")

    def test_outside_install(self):
        for bad in ("../GameAssembly.dll", "C:/x/GameAssembly.dll", "C:GameAssembly.dll", "\\GameAssembly.dll",
                    "/GameAssembly.dll", "\\\\server\\share\\GameAssembly.dll", "//server/share/GameAssembly.dll",
                    "a/../../GameAssembly.dll", "GameAssembly.dll:stream", "NUL", "a/CON/GameAssembly.dll", "x. "):
            with self.subTest(bad=bad):
                self.refused(lambda d: d["game"].update(binary=bad), "inside the game install")
        self.refused(lambda d: d["game"].update(metadata="\\Demo_Data\\il2cpp_data\\Metadata\\global-metadata.dat"),
                     "inside the game install")

    def test_legacy_steam_api_key_refused(self):
        # Legacy packs that still set game.steam_api fail with a clear message.
        self.refused(lambda d: d["game"].update(steam_api="GameOverlayRenderer64.dll"),
                     "store-agnostic")
        self.refused(lambda d: d["game"].update(steam_api="Demo_Data/Plugins/x86_64/steam_api64.dll"),
                     "game.steam_api")

    def test_metadata_layout(self):
        for bad in ("global-metadata.dat", "Demo/il2cpp_data/Metadata/global-metadata.dat",
                    "Demo_Data/Metadata/global-metadata.dat", "Demo_Data/il2cpp_data/Metadata/other.dat"):
            with self.subTest(bad=bad):
                self.refused(lambda d: d["game"].update(metadata=bad), "Unity's IL2CPP players keep it")

    def test_install_relative_to_manifest(self):
        data = copy.deepcopy(FULL)
        data["game"]["install"] = "../somewhere/game"
        p = packs.load(self.write(data, "rel"), self.env)
        self.assertEqual(p.install(), (self.root / "somewhere" / "game").resolve())
        data["game"]["install"] = "\\rooted"
        p = packs.load(self.write(data, "rel"), self.env)
        with self.assertRaises(packs.PackError):
            p.install()

    def test_bad_hash(self):
        self.refused(lambda d: d["game"]["builds"][0].update(binary="A" * 64), "SHA-256")

    def test_duplicate_assembly(self):
        self.refused(lambda d: d["assemblies"].append({"name": "Game"}), "listed twice")
        self.refused(lambda d: d["assemblies"].append({"name": "game"}), "listed twice")

    def test_assembly_names(self):
        for bad in ("a/b", "a\\b", "..", ".", "CON", "nul", "Com1", "Game.dll", "x:y", "a b", "Game ", "*", "-x"):
            with self.subTest(bad=bad):
                self.refused(lambda d: d["assemblies"][2].update(name=bad), "assemblies[2].name")
        self.refused(lambda d: d["assemblies"][0].update(forbid=["Store", "store"]), "same name")
        self.refused(lambda d: d["assemblies"][0].update(forbid=["../Store"]), "not an assembly name")
        self.refused(lambda d: d["assemblies"][0].update(forbid_native=["a/b"]), "native module")
        self.refused(lambda d: d["assemblies"][0].update(rules="../x"), "rule-name prefix")
        self.refused(lambda d: d["assemblies"][0].update(passes=["a;b"]), "class name")
        self.refused(lambda d: d["assemblies"][1]["replacement"].update(bound_by=["game", "Game"]), "same name")

    def test_reference_strings(self):
        for bad in ("../mscorlib.dll", "C:\\x\\mscorlib.dll", "\\mscorlib.dll", "Facades/netstandard.dll",
                    "mscorlib", "mscorlib.dll:x", "CON.dll", "mscorlib.dll ", "*.dll"):
            with self.subTest(bad=bad):
                self.refused(lambda d: d["assemblies"][1]["replacement"].update(references=[bad]), "references")
        self.refused(lambda d: d["assemblies"][1]["replacement"].update(references=["mscorlib.dll", "MSCORLIB.dll"]),
                     "same name")

    def test_two_catch_alls(self):
        self.refused(lambda d: d["assemblies"][2].update(rules="*"), "only one")

    def test_bound_by_unknown(self):
        self.refused(lambda d: d["assemblies"][1]["replacement"].update(bound_by=["Nope"]), "not another assembly")

    def test_passes_without_sources(self):
        self.refused(lambda d: d.pop("pass_sources"), "pass_sources lists no file")

    def test_forbids_itself(self):
        self.refused(lambda d: d["assemblies"][0].update(forbid=["Game"]), "forbids itself")
        self.refused(lambda d: d["assemblies"][0].update(forbid=["GAME"]), "forbids itself")

    def test_vita(self):
        self.assertIsNone(packs.load(self.write(FULL), self.env).vita)
        data = copy.deepcopy(FULL)
        data["vita"] = {"title_id": "DEMO00001", "title": "a" * 51, "data": "ux0:radical-data/demo/Data",
                        "platform": "WindowsPlayer"}
        self.assertEqual(packs.load(self.write(data, "vita-51"), self.env).vita.title, "a" * 51)
        data["vita"] = {"title_id": "DEMO00001", "title": "Demo (Radical)", "data": "ux0:radical-data/demo/Data",
                        "platform": "WindowsPlayer"}
        v = packs.load(self.write(data, "vita"), self.env).vita
        self.assertEqual((v.title_id, v.title, v.short_title, v.data, v.platform, v.texture_pack),
                         ("DEMO00001", "Demo (Radical)", None, "ux0:radical-data/demo/Data", "WindowsPlayer", None))
        data["vita"]["short_title"] = "Demo Short"
        v = packs.load(self.write(data, "vita-short"), self.env).vita
        self.assertEqual(v.short_title, "Demo Short")
        data["vita"]["short_title"] = "s" * 51
        self.assertEqual(packs.load(self.write(data, "vita-short-51"), self.env).vita.short_title, "s" * 51)
        data["vita"]["texture_pack"] = "ux0:radical-data/demo/texture-pack/manifest.bin"
        v = packs.load(self.write(data, "vita-pack"), self.env).vita
        self.assertEqual(v.texture_pack, "ux0:radical-data/demo/texture-pack/manifest.bin")
        self.assertIsNone(v.gc_time_slice_ms)
        for ms in (0, 3):
            data["vita"]["gc_time_slice_ms"] = ms
            self.assertEqual(packs.load(self.write(data, f"vita-gc-{ms}"), self.env).vita.gc_time_slice_ms, ms)

    def test_vita_env(self):
        base = {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data",
                "platform": "WindowsPlayer"}
        data = copy.deepcopy(FULL)
        data["vita"] = dict(base)
        self.assertEqual(packs.load(self.write(data, "vita-env-none"), self.env).vita.env, {})
        data["vita"] = dict(base, env={})
        self.assertEqual(packs.load(self.write(data, "vita-env-empty"), self.env).vita.env, {})
        # Exact 1022-byte line: "env A=" (6 bytes) + 1016 bytes = 1022 bytes.
        max_val = "x" * (packs.VITA_CONFIG_LINE_MAX_BYTES - len("env A="))
        data["vita"] = dict(base, env={
            "Z_GAME_FLAG": "hello world",
            "RADICAL_VITA_GXM_PREWARM_LPDDR_MIB": "16",
            "GAME_EMPTY": "",
            "_PRIVATE_1": "a=b;c:/d",
            "A": max_val,
        })
        v = packs.load(self.write(data, "vita-env-ok"), self.env).vita
        self.assertEqual(list(v.env.keys()), [
            "A", "GAME_EMPTY", "RADICAL_VITA_GXM_PREWARM_LPDDR_MIB", "Z_GAME_FLAG", "_PRIVATE_1",
        ])
        self.assertEqual(v.env["RADICAL_VITA_GXM_PREWARM_LPDDR_MIB"], "16")
        self.assertEqual(v.env["GAME_EMPTY"], "")
        self.assertEqual(v.env["Z_GAME_FLAG"], "hello world")
        self.assertEqual(v.env["_PRIVATE_1"], "a=b;c:/d")
        self.assertEqual(v.env["A"], max_val)

    def test_vita_env_refused(self):
        good = {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data",
                "platform": "WindowsPlayer"}
        for bad in ([], "FOO=1", 123, None, True):
            with self.subTest(env=bad):
                self.refused(lambda d: d.update(vita=dict(good, env=bad)), "vita.env: expected an object")
        for bad_name in ("", "1FOO", "foo", "FOO-BAR", "FOO BAR", "FOO=1", "FOO\n", "FOO.BAR"):
            with self.subTest(name=bad_name):
                self.refused(lambda d: d.update(vita=dict(good, env={bad_name: "1"})),
                             "not a valid environment variable name")
        for forbidden_tp in ("RADICAL_TEXTURE_PACK", "RADICAL_TEXTURE_PACK_SHA256"):
            with self.subTest(forbidden_tp=forbidden_tp):
                self.refused(lambda d: d.update(vita=dict(good, env={forbidden_tp: "ux0:radical-data/demo/m.bin"})),
                             "vita.texture_pack")
        for bad_val in (16, True, None, ["16"], {"a": "b"}):
            with self.subTest(val=bad_val):
                self.refused(lambda d: d.update(vita=dict(good, env={"RADICAL_X": bad_val})),
                             "vita.env.RADICAL_X: expected a string value")
        for bad_val in ("16\n", "16\r", "a\r\nb", "a\x00b", "a\tb", "a\x7fb", "a\u2028b", "a\u2029b", "a\u0085b"):
            with self.subTest(ctrl=bad_val):
                self.refused(lambda d: d.update(vita=dict(good, env={"RADICAL_X": bad_val})),
                             "must not contain newlines or control characters")
        for bad_val in ("16 ", " "):
            with self.subTest(trail=bad_val):
                self.refused(lambda d: d.update(vita=dict(good, env={"RADICAL_X": bad_val})),
                             "must not have trailing whitespace")
        # Lone UTF-16 surrogates (e.g. \uD800 in JSON) must raise PackError naming the variable, not UnicodeEncodeError.
        with self.assertRaises(packs.PackError) as e:
            packs.validate_vita_env({"RADICAL_SURROGATE": "\ud800"})
        self.assertIn("vita.env.RADICAL_SURROGATE", str(e.exception))
        self.assertIn("UTF-8", str(e.exception))
        d_sur = self.write(FULL, "vita-env-surrogate")
        data_sur = copy.deepcopy(FULL)
        data_sur["vita"] = dict(good, env={"RADICAL_SURROGATE": "PLACEHOLDER"})
        raw_sur = json.dumps(data_sur).replace('"PLACEHOLDER"', r'"\uD800"')
        (d_sur / "game-pack.json").write_text(raw_sur, encoding="utf-8")
        with self.assertRaises(packs.PackError) as e:
            packs.load(d_sur, self.env)
        self.assertIn("vita.env.RADICAL_SURROGATE", str(e.exception))
        self.assertIn("UTF-8", str(e.exception))
        too_long = "x" * (packs.VITA_CONFIG_LINE_MAX_BYTES - len("env A=") + 1)
        self.refused(lambda d: d.update(vita=dict(good, env={"A": too_long})), "line limit")
        # Multi-byte UTF-8 exceeding byte limit even when char count is smaller.
        utf8_too_long = "\u3042" * (packs.VITA_CONFIG_LINE_MAX_BYTES // 3)
        self.refused(lambda d: d.update(vita=dict(good, env={"A": utf8_too_long})), "line limit")
        # Duplicate keys inside vita.env are refused by JSON loader.
        d = self.write(FULL, "vita-env-dup")
        data = copy.deepcopy(FULL)
        data["vita"] = dict(good, env={"RADICAL_X": "1"})
        raw = json.dumps(data).replace('"RADICAL_X": "1"', '"RADICAL_X": "1", "RADICAL_X": "2"')
        (d / "game-pack.json").write_text(raw, encoding="utf-8")
        with self.assertRaises(packs.PackError) as e:
            packs.load(d, self.env)
        self.assertIn("appears twice", str(e.exception))

    def cg_folder(self, name, manifest, files=None):
        d = self.write(FULL, name) / "cg"
        d.mkdir(exist_ok=True)
        (d / "cg-programs.txt").write_bytes(manifest.encode("utf-8"))
        for n, data in (files if files is not None else {"a.vert.cg": b"\nvoid main() {}\n",
                                                          "a.frag.cg": b"float4 main() : COLOR { return 1; }\r\n",
                                                          "sub/b.frag.cg": b"float4 main() : COLOR { return 0; }\n"}).items():
            (d / n).parent.mkdir(parents=True, exist_ok=True)
            (d / n).write_bytes(data)
        return d

    def test_vita_cg_programs(self):
        data = copy.deepcopy(FULL)
        data["vita"] = {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data",
                        "platform": "WindowsPlayer", "cg_programs": "cg/cg-programs.txt"}
        d = self.cg_folder("vita-cg", "# T\nradical-cg-programs 1\r\n"
                           "program\tGame/A\t0\t-\ta.vert.cg\ta.frag.cg\n"
                           "program\tGame/A\t1\tK1 K2\ta.vert.cg\tsub/b.frag.cg\n"
                           "program\tGame/A\t1\tK3\ta.vert.cg\ta.frag.cg\tblend=DstColor:SrcColor blend_alpha=Zero:One\n"
                           "program\tGame/A\t1\tK4\ta.vert.cg\ta.frag.cg\tvertex_props=_Seed,_B\n",
                           {"a.vert.cg": b"#ifdef RADICAL_VERTEX_PROPS\n#endif\nvoid main() {}\n",
                            "a.frag.cg": b"uniform float _Seeds; float4 main() : COLOR { return 1; }\r\n",
                            "sub/b.frag.cg": b"float4 main() : COLOR { return 0; }\n"})
        v = packs.load(self.write(data, "vita-cg"), self.env).vita
        self.assertEqual(v.cg_programs, (d / "cg-programs.txt").resolve())
        self.assertEqual([n for n, _ in v.cg_files], ["a.vert.cg", "a.frag.cg", "sub/b.frag.cg"])
        self.assertIsNone(packs.load(self.write(FULL, "vita-cg-none"), self.env).vita)

    def test_vita_cg_programs_refused(self):
        h = "radical-cg-programs 1\n"
        for manifest, text in (("", "has no 'radical-cg-programs 1' line"),
                               ("radical-cg-programs 2\n", "expected 'radical-cg-programs 1'"),
                               (h + "program\tX\t0\t-\ta.vert.cg\n", "expected program"),
                               (h + "program\t\t0\t-\ta.vert.cg\ta.frag.cg\n", "bad shader name"),
                               (h + "program\tX\t256\t-\ta.vert.cg\ta.frag.cg\n", "pass '256'"),
                               (h + "program\tX\t01\t-\ta.vert.cg\ta.frag.cg\n", "pass '01'"),
                               (h + "program\tX\t0\tA  B\ta.vert.cg\ta.frag.cg\n", "bad keyword list"),
                               (h + "program\tX\t0\tA A\ta.vert.cg\ta.frag.cg\n", "bad keyword list"),
                               (h + "program\tX\t0\t-\t../a.vert.cg\ta.frag.cg\n", "not a plain relative file name"),
                               (h + "program\tX\t0\t-\tcg-programs.txt\ta.frag.cg\n", "not a plain relative"),
                               (h + "program\tX\t0\t-\tmissing.cg\ta.frag.cg\n", "not a file inside"),
                               (h + "program\tX\t0\t-\tempty.cg\ta.frag.cg\n", "is empty"),
                               (h + "program\tX\t0\tB A\ta.vert.cg\ta.frag.cg\n"
                                    "program\tX\t0\tA B\ta.vert.cg\ta.frag.cg\n", "a second program"),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\textra\n", "bad item"),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\top=Min\n", "needs blend="),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tvertex_props=_A\n",
                                "never tests RADICAL_VERTEX_PROPS"),
                               (h + "program\tX\t0\t-\tvp.vert.cg\tseed.frag.cg\tvertex_props=_Seed\n", "reads it"),
                               (h + "program\tX\t0\t-\tvp.vert.cg\ta.frag.cg\tvertex_props=\n", "bad vertex_props"),
                               (h + "program\tX\t0\t-\tvp.vert.cg\ta.frag.cg\tvertex_props=_A,_A\n", "twice"),
                               (h + "program\tX\t0\t-\tvp.vert.cg\ta.frag.cg\tvertex_props=_A,_B,_C,_D,_E\n",
                                "more than four"),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:Two\n", "bad blend"),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One op=Mul\n", "bad op"),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One blend=One:One\n",
                                "given twice"),
                               (h + "program\tX\t0\t-\ta.vert.cg\ta.frag.cg\tblend=One:One\tx\n", "expected program")):
            with self.subTest(manifest=manifest):
                self.cg_folder("p", manifest, {"a.vert.cg": b"void main() {}", "a.frag.cg": b"x",
                                                         "empty.cg": b" \n",
                                                         "vp.vert.cg": b"#ifdef RADICAL_VERTEX_PROPS\n#endif\n",
                                                         "seed.frag.cg": b"uniform float _Seed;"})
                self.refused(lambda d: d.update(vita={"title_id": "DEMO00001", "title": "Demo",
                                                      "data": "ux0:radical-data/demo/Data", "platform": "WindowsPlayer",
                                                      "cg_programs": "cg/cg-programs.txt"}), text)
        self.refused(lambda d: d.update(vita={"title_id": "DEMO00001", "title": "Demo",
                                              "data": "ux0:radical-data/demo/Data", "platform": "WindowsPlayer",
                                              "cg_programs": "nowhere/cg-programs.txt"}), "doesn't exist")

    def test_vita_refused(self):
        good = {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data", "platform": "WindowsPlayer"}
        for key, bad, text in (("title_id", "demo00001", "title_id"), ("title_id", "DEMO0001", "title_id"),
                               ("title_id", "DEMO00001\n", "title_id"), ("data", "ux0:radical-data/x\n", "vita.data"),
                               ("platform", "PSP2", "vita.platform"), ("platform", "WindowsPlayer\n", "vita.platform"),
                               ("title", "two\nlines", "vita.title"),
                               ("title", "a;b", "vita.title"),
                               ("title", "bad\x7fchar", "vita.title"),
                               ("title", "a" * 52, "vita.title"),
                               ("title", "\u3042" * 18, "vita.title"),  # 54 UTF-8 bytes > 51
                               ("short_title", "", "vita.short_title"),
                               ("short_title", 123, "vita.short_title"),
                               ("short_title", "two\nlines", "vita.short_title"),
                               ("short_title", "a;b", "vita.short_title"),
                               ("short_title", "bad\x7fchar", "vita.short_title"),
                               ("short_title", "s" * 52, "vita.short_title"),
                               ("short_title", "\u3042" * 18, "vita.short_title"),  # 54 UTF-8 bytes > 51
                               ("data", "ux0:../x", "vita.data"),
                               ("data", "app0:Data", "vita.data"), ("data", "ux0:a/../b", "vita.data"),
                               ("data", "C:\\Data", "vita.data"), ("data", "ux0:radical data", "vita.data"),
                               ("texture_pack", "", "vita.texture_pack"),
                               ("texture_pack", "ux0:a/../manifest.bin", "vita.texture_pack"),
                               ("texture_pack", "ux0:manifest", "vita.texture_pack"),
                               ("texture_pack", "app0:p/manifest.bin", "vita.texture_pack"),
                               ("texture_pack", "ux0:p/manifest.bin\n", "vita.texture_pack"),
                               # Outside ux0:radical-data: folders a safe eboot can't open (0x80010002), ux0:data
                               # and the root itself.
                               ("data", "ux0:app/DEMO00001/Data", "inside ux0:radical-data/"),
                               ("data", "ux0:appmeta/Data", "inside ux0:radical-data/"),
                               ("data", "ur0:data/Data", "inside ux0:radical-data/"),
                               ("data", "uma0:radical-data/demo/Data", "inside ux0:radical-data/"),
                               ("data", "ux0:radical-data", "inside ux0:radical-data/"),
                               ("data", "ux0:data/demo/Data", "inside ux0:radical-data/"),
                               ("data", "ux0:radical-datax/Data", "inside ux0:radical-data/"),
                               ("data", "ux0:radical-data/../app/Data", "vita.data"),
                               ("texture_pack", "ux0:app/DEMO00001/manifest.bin", "inside ux0:radical-data/"),
                               ("texture_pack", "imc0:radical-data/manifest.bin", "inside ux0:radical-data/"),
                               ("gc_time_slice_ms", -1, "vita.gc_time_slice_ms"),
                               ("gc_time_slice_ms", 101, "vita.gc_time_slice_ms"),
                               ("gc_time_slice_ms", 2.5, "vita.gc_time_slice_ms"),
                               ("gc_time_slice_ms", "3", "vita.gc_time_slice_ms"),
                               ("gc_time_slice_ms", True, "vita.gc_time_slice_ms")):
            with self.subTest(key=key, bad=bad):
                self.refused(lambda d: d.update(vita=dict(good, **{key: bad})), text)
        self.refused(lambda d: d.update(vita={"title_id": "DEMO00001", "title": "Demo", "platform": "WindowsPlayer"}),
                     "missing data")
        self.refused(lambda d: d.update(vita={"title_id": "DEMO00001", "title": "Demo", "data": "ux0:a/Data"}),
                     "missing platform")
        self.refused(lambda d: d.update(vita=dict(good, extra=1)), "unknown key extra")

    def test_content_digest(self):
        d = self.write(FULL, "digest")
        first = packs.load(d, self.env).digest
        self.assertEqual(packs.load(d, self.env).digest, first)
        for f in (d / "rules" / "Own.cs", d / "passes" / "Cut.cs", d / "gate.txt", d / "lib" / "Keys.cs",
                  self.tools / "rules" / "A.cs", d / "game-pack.json"):
            with self.subTest(f=f.name):
                old = f.read_bytes()
                f.write_bytes(old + b" ")
                self.assertNotEqual(packs.load(d, self.env).digest, first)
                f.write_bytes(old)
        self.assertEqual(packs.load(d, self.env).digest, first)

    def test_mono_pack_load(self):
        data = {
            "format": 1,
            "name": "mono-demo",
            "game": {
                "scripting": "mono",
                "install": "${DEMO_GAME}",
                "binary": "Demo.exe",
                "managed_dir": "Demo_Data/Managed",
                "builds": [
                    {
                        "name": "Steam v1",
                        "binary": "1" * 64,
                        "files": {
                            "Demo_Data/Managed/Assembly-CSharp.dll": "2" * 64,
                            "Demo_Data/Managed/Helper.dll": "3" * 64,
                        },
                    },
                    {
                        "name": "GOG v1",
                        "files": {
                            "Demo_Data/Managed/Assembly-CSharp.dll": "4" * 64,
                            "Demo_Data/Managed/Helper.dll": "5" * 64,
                        },
                    },
                ],
            },
            "assemblies": [
                {"name": "Assembly-CSharp"},
                {"name": "Helper"},
                {"name": "Compat", "replacement": {"sources": ["lib/*.cs"], "references": ["mscorlib.dll"],
                                                   "unsafe": True, "new_assembly": True}},
            ],
        }
        p = packs.load(self.write(data, "mono-ok"), self.env)
        self.assertEqual(p.scripting, "mono")
        self.assertTrue(p.is_mono)
        self.assertIsNone(p.metadata)
        self.assertEqual(p.binary, Path("Demo.exe"))
        self.assertEqual(p.managed_dir, Path("Demo_Data/Managed"))
        self.assertEqual(p.data, Path("Demo_Data"))
        self.assertEqual(len(p.builds), 2)
        key1 = (
            ("Demo.exe", "1" * 64),
            ("Demo_Data/Managed/Assembly-CSharp.dll", "2" * 64),
            ("Demo_Data/Managed/Helper.dll", "3" * 64),
        )
        key2 = (
            ("Demo_Data/Managed/Assembly-CSharp.dll", "4" * 64),
            ("Demo_Data/Managed/Helper.dll", "5" * 64),
        )
        self.assertEqual(p.builds[key1], "Steam v1")
        self.assertEqual(p.builds[key2], "GOG v1")
        self.assertTrue(p.assembly("Compat").replacement.unsafe)
        self.assertTrue(p.assembly("Compat").replacement.new_assembly)
        # Explicit scripting: "il2cpp" stays identical to default.
        il = copy.deepcopy(FULL)
        il["game"]["scripting"] = "il2cpp"
        p_il = packs.load(self.write(il, "explicit-il2cpp"), self.env)
        self.assertEqual(p_il.scripting, "il2cpp")
        self.assertFalse(p_il.is_mono)

    def test_mono_pack_refused(self):
        base = {
            "format": 1,
            "name": "mono-bad",
            "game": {
                "scripting": "mono",
                "managed_dir": "Demo_Data/Managed",
                "builds": [{"name": "v1", "files": {"Demo_Data/Managed/Game.dll": "a" * 64}}],
            },
            "assemblies": [{"name": "Game"}],
        }

        def check_bad(change, text):
            d = copy.deepcopy(base)
            change(d)
            with self.assertRaises(packs.PackError) as e:
                packs.load(self.write(d, "mono-bad"), self.env)
            self.assertIn(text, str(e.exception))

        check_bad(lambda d: d["game"].update(scripting="wasm"), "game.scripting")
        check_bad(lambda d: d["game"].pop("managed_dir"), "missing managed_dir")
        check_bad(lambda d: d["game"].update(managed_dir="Demo/Managed"), "Mono players keep it")
        check_bad(lambda d: d["game"].update(managed_dir="Demo_Data/Other"), "Mono players keep it")
        check_bad(lambda d: d["game"].update(metadata="Demo_Data/il2cpp_data/Metadata/global-metadata.dat"),
                  "unknown key metadata")
        check_bad(lambda d: d["game"]["builds"][0].pop("files"), "missing files")
        check_bad(lambda d: d["game"]["builds"][0].update(files={}), "non-empty object")
        check_bad(lambda d: d["game"]["builds"][0].update(files={"../escape.dll": "a" * 64}), "inside the game install")
        check_bad(lambda d: d["game"]["builds"][0].update(files={"Demo_Data/Managed/Game.dll": "Z" * 64}), "SHA-256")
        check_bad(lambda d: d["game"]["builds"][0].update(binary="b" * 64), "game.binary must be set")
        check_bad(lambda d: d["game"]["builds"][0].update(
            files={"Demo_Data/Managed/Game.dll": "a" * 64, "demo_data/managed/game.dll": "a" * 64}),
            "name the same file")
        check_bad(lambda d: d["game"]["builds"].append({"name": "dup", "files": {"Demo_Data/Managed/Game.dll": "a" * 64}}),
                  "same hashes")
        # Mono build cannot qualify on binary alone without pinning Managed/*.dll pack assemblies.
        check_bad(lambda d: (d["game"].update(binary="Demo.exe"),
                             d["game"]["builds"][0].pop("files"),
                             d["game"]["builds"][0].update(binary="b" * 64)),
                  "must pin Managed/*.dll")
        check_bad(lambda d: d["assemblies"].append({"name": "Unpinned"}),
                  "must pin every non-replaced pack assembly")


if __name__ == "__main__":
    unittest.main()
