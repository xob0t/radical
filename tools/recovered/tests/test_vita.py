"""Tests for the package stage on both targets and the Vita target's build and run checks, on synthetic inputs only
(nothing is built, sent or run; ssh and docker are replaced).

    python -I -m unittest discover -s tools/recovered/tests -v

- The PC (x64) package stage on a synthetic chain: it writes its record and build-info.json, whose provenance names
  every stage before package (a regression test: the vpk stage made the chain include package's own record).
- The armv7 package stage (dn2cpp, the PS Vita's only backend) copies exactly the files the il2cpp record lists: a
  cpp/extra.cpp planted in the transpiler's output is not packaged. vita.package_files sends exactly the package
  record's files and refuses a package that holds any other (cpp/extra.cpp planted there), a changed file, a title ID
  that isn't one, and a package of the retired libil2cpp track. Every build passes the heap and optimization values,
  defaults too, from a fresh CMake cache; a bad --opt or CMake option is refused.
- The vpk stage checks its settings (--vita-gc-time-slice-ms, the heap, --opt) before it removes the last VPK: a bad one
  leaves that VPK and its record as they were.
- vita_result.verdict: a run passes only with this run's results folder, this run's radical.log (its run ID), a last
  "RESULT exit 0" and, with --frames, that many completed frames.

Everything is written under work/tests/recovered.
"""

import contextlib
import importlib.util
import io
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(HERE))
import build  # noqa: E402
import pack as packs  # noqa: E402
import vita  # noqa: E402
import vita_result  # noqa: E402
from helpers import CSC, OUT, csc, fresh  # noqa: E402

_fb_spec = importlib.util.spec_from_file_location("radical_find_bash", TOOLS.parent / "find_bash.py")
_find_bash_mod = importlib.util.module_from_spec(_fb_spec)
_fb_spec.loader.exec_module(_find_bash_mod)
_bash = _find_bash_mod.find_bash

# The Vita host is a placeholder (docs/local-config.md): ssh and scp are faked, and no test reads the local config.
VITA_HOST, VITA_ROOT = "vita-host.example", "/srv/vita-test"
_VITA_HOST_ENV = mock.patch.dict(os.environ, {
    "RADICAL_VITA_HOST": VITA_HOST, "RADICAL_VITA_ROOT": VITA_ROOT, "EMU_IMG": "vita3k-test",
    "RADICAL_LOCAL_CONFIG": str(Path(tempfile.gettempdir()) / "radical-test-no-local-config.json")})


def setUpModule():
    _VITA_HOST_ENV.start()


def tearDownModule():
    _VITA_HOST_ENV.stop()

TC = {"rewind": "r", "signatures": "s", "engine": "e", "cecil": "c", "driver": "d", "csc": "k",
      "unitylinker": "u", "linker_descriptors": "ld", "il2cpp": "i", "unity_libraries": "l", "player": "p",
      "radical_sources": "y", "engine_managed": "em", "dn2cpp_transpiler": "dt", "dn2cpp": "dn",
      "dn2cpp_runtime": "dr"}
DN_SOURCE = {"base": "b" * 40, "patch": "c" * 64, "tree": "d" * 40, "pinned": True}


def fake_dn2cpp_root(d):
    """A minimal runtime tree for vita.dn2cpp_files."""
    root = Path(d) / "dn2cpp"
    (root / "runtime" / "core").mkdir(parents=True, exist_ok=True)
    (root / "runtime" / "core" / "dn2cpp.h").write_text("// runtime\n", encoding="utf-8")
    (root / "third_party" / "bdwgc-upstream" / "extra").mkdir(parents=True, exist_ok=True)
    (root / "third_party" / "bdwgc-upstream" / "extra" / "gc.c").write_text("// gc\n", encoding="utf-8")
    (root / "third_party" / "zlib").mkdir(parents=True, exist_ok=True)
    (root / "third_party" / "zlib" / "inflate.c").write_text("// zlib\n", encoding="utf-8")
    (root / "third_party" / "zlib" / "zlib.h").write_text("// header\n", encoding="utf-8")
    return root


def _make_dir_link(link_path, target_path):
    """Creates a directory junction on Windows (mklink /J) or a symlink elsewhere."""
    link_path = Path(link_path)
    target_path = Path(target_path)
    if os.name == "nt":
        r = subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(link_path), str(target_path)],
            capture_output=True, text=True, check=False,
        )
        if r.returncode != 0:
            raise AssertionError(f"mklink /J {link_path} {target_path} failed: {r.stdout} {r.stderr}")
    else:
        os.symlink(target_path, link_path, target_is_directory=True)


def _remove_dir_link(link_path):
    """Removes a junction or symlink without deleting its target."""
    p = Path(link_path)
    try:
        os.lstat(p)
    except OSError:
        return
    try:
        if os.name == "nt" and not os.path.islink(p):
            os.rmdir(p)
        else:
            os.unlink(p)
    except OSError:
        pass


class Chain(unittest.TestCase):
    """A synthetic pack and the records of recover .. il2cpp, as the stages write them."""

    arch = "x64"

    def setUp(self):
        self.dir = fresh(f"vita-{self.id().rsplit('.', 1)[-1]}")
        pd = self.dir / "pack"
        pd.mkdir()
        manifest = {"format": 1, "name": "demo",
                    "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
                    "vita": {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data",
                             "platform": "WindowsPlayer",
                             "texture_pack": "ux0:radical-data/demo/texture-pack/manifest.bin"},
                    "assemblies": [{"name": "Game"}]}
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.unity = self.dir / "unity"
        variation = self.unity / "PlaybackEngines/windowsstandalonesupport/Variations/win64_player_nondevelopment_il2cpp"
        variation.mkdir(parents=True)
        (variation / "baselib.dll").write_bytes(b"baselib")
        self.dn2cpp = fake_dn2cpp_root(self.dir)
        self.a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                                "unity": str(self.unity), "dn2cpp": str(self.dn2cpp)})()
        self.patches = [mock.patch.object(build, "WORK", self.dir / "work"),
                        mock.patch.object(build, "toolchain", lambda p, keys: {k: TC[k] for k in keys})]
        for m in self.patches:
            m.start()
        self.p = build.Paths(self.a, packs.load(pd))

    def tearDown(self):
        for m in reversed(self.patches):
            m.stop()

    def chain(self):
        b, p, a = build, self.p, self.a
        (p.rewind_out / "assemblies").mkdir(parents=True)
        (p.rewind_out / "assemblies" / "Game.dll").write_bytes(b"rewind")
        after = b.write_record(p, a, "recover", None, ["assemblies/Game.dll"],
                               extra={"game": {"build": "v1", "binary": "a" * 64, "metadata": "b" * 64}})
        p.il.mkdir(parents=True)
        (p.il / "Game.dll").write_bytes(b"repaired")
        after = b.write_record(p, a, "repair", after, ["Game.dll"])
        p.linked.mkdir(parents=True)
        (p.linked / "Game.dll").write_bytes(b"linked")
        after = b.write_record(p, a, "link", after, ["linked/Game.dll"])
        outs = ["cpp/Game.cpp", "cpp/generated.cpp"] if p.vita else list(b.IL2CPP_OUTPUTS)
        for rel in outs:
            (p.il2cpp_out / rel).parent.mkdir(parents=True, exist_ok=True)
            (p.il2cpp_out / rel).write_bytes(rel.encode())
        return b.write_record(p, a, "il2cpp", after, outs)


class PcPackage(Chain):
    def test_package_writes_its_record(self):
        self.chain()
        build.stage_package(self.p, self.a)
        pkg = self.p.package
        rec = json.loads((pkg / "provenance.json").read_text(encoding="utf-8"))
        self.assertEqual(rec["stage"], "package")
        info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
        self.assertEqual(sorted(info["provenance"]), sorted(["recover", "repair", "link", "il2cpp"]))
        for s, digest in info["provenance"].items():
            self.assertEqual(digest, build.sha256(build.record_file(self.p, s)[0]), s)
        self.assertTrue((pkg / "GameAssembly.dll").is_file())
        build.check_chain(self.p, self.a, "package")  # the chain still holds


class VitaPackage(Chain):
    arch = "armv7"

    def test_only_recorded_files_are_packaged(self):
        self.chain()
        (self.p.il2cpp_out / "cpp" / "extra.cpp").write_text("int planted;\n", encoding="utf-8")
        build.stage_package(self.p, self.a)
        pkg = self.p.package
        self.assertFalse((pkg / "cpp" / "extra.cpp").exists())
        self.assertEqual(sorted(f.name for f in (pkg / "cpp").iterdir()), ["Game.cpp", "generated.cpp"])
        cfg = (pkg / "radical-game.txt").read_text(encoding="utf-8")
        self.assertIn("platform WindowsPlayer\n", cfg)
        self.assertIn("texture_pack ux0:radical-data/demo/texture-pack/manifest.bin\n", cfg)
        files, digest = vita.package_files(pkg)
        self.assertEqual([n for _, n in files], ["cpp/Game.cpp", "cpp/generated.cpp", "radical-game.txt"])
        self.assertEqual(json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))["backend"], "dn2cpp")
        self.assertEqual(vita.title_id(pkg), "DEMO00001")
        # vpk/ (the vpk stage's own output) is not the package's.
        (pkg / "vpk").mkdir()
        (pkg / "vpk" / "radical_vita_game.vpk").write_bytes(b"vpk")
        self.assertEqual(vita.package_files(pkg)[1], digest)

    def test_cg_programs_are_packaged(self):
        """The pack's Cg programs (docs/vita-shaders.md): the manifest as cg/cg-programs.txt and the files it names, in
        the record, sent by vita.py, and named in radical-game.txt."""
        pd = self.p.pack.dir
        (pd / "shaders" / "sub").mkdir(parents=True)
        (pd / "shaders" / "list.txt").write_text(
            "radical-cg-programs 1\nprogram\tGame/A\t0\t-\ta.vert.cg\tsub/a.frag.cg\n", encoding="utf-8")
        (pd / "shaders" / "a.vert.cg").write_bytes(b"void main() {}\n")
        (pd / "shaders" / "sub" / "a.frag.cg").write_bytes(b"float4 main() : COLOR { return 1; }\n")
        (pd / "shaders" / "unlisted.cg").write_bytes(b"not named by the manifest")
        manifest = json.loads((pd / "game-pack.json").read_text(encoding="utf-8"))
        manifest["vita"]["cg_programs"] = "shaders/list.txt"
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.p = build.Paths(self.a, packs.load(pd))
        self.chain()
        build.stage_package(self.p, self.a)
        pkg = self.p.package
        self.assertEqual((pkg / "cg" / "cg-programs.txt").read_bytes(), (pd / "shaders" / "list.txt").read_bytes())
        self.assertEqual((pkg / "cg" / "sub" / "a.frag.cg").read_bytes(), b"float4 main() : COLOR { return 1; }\n")
        self.assertFalse((pkg / "cg" / "unlisted.cg").exists())
        cfg = (pkg / "radical-game.txt").read_text(encoding="utf-8")
        self.assertIn("cg_programs app0:cg/cg-programs.txt\n", cfg)
        info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
        self.assertEqual(info["vita"]["cg_programs"], ["a.vert.cg", "cg-programs.txt", "sub/a.frag.cg"])
        files, _ = vita.package_files(pkg)
        self.assertEqual([n for _, n in files if n.startswith("cg/")],
                         ["cg/a.vert.cg", "cg/cg-programs.txt", "cg/sub/a.frag.cg"])
        (pkg / "cg" / "a.vert.cg").write_bytes(b"changed")
        with self.assertRaisesRegex(vita.Failed, "not the file the package stage wrote"):
            vita.package_files(pkg)

    def test_first_launch_shader_jobs_are_packaged(self):
        import precompile_shaders as precomp
        self.chain()
        self.a.first_launch_shaders = True
        self.a.game = str(self.dir)
        with mock.patch.object(precomp, "first_launch_jobs", return_value=(b"RCGJ", 3)), \
                mock.patch.object(precomp, "resolve_backend", side_effect=AssertionError):
            build.stage_package(self.p, self.a)
        pkg = self.p.package
        self.assertEqual((pkg / "cg-jobs.bin").read_bytes(), b"RCGJ")
        self.assertFalse((pkg / "shader-cache.bin").exists())
        self.assertNotIn("shader_cache ", (pkg / "radical-game.txt").read_text(encoding="utf-8"))
        self.assertIn("cg-jobs.bin", [n for _, n in vita.package_files(pkg)[0]])
        info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
        self.assertEqual(info["vita"]["shader_job_count"], 3)
        with mock.patch.object(precomp, "shader_sources_digest", return_value="b" * 64):
            with self.assertRaisesRegex(vita.Failed, "shader sources"):
                vita.package_files(pkg)

    def test_precompiled_shader_cache_is_packaged(self):
        """Pre-compiled RGXC *.gxp blobs passed via --vita-shader-cache are validated, copied to shader-cache/,
        listed in provenance, sent by vita.package_files, and named in radical-game.txt."""
        import struct
        import precompile_shaders as precomp
        cache_dir = self.p.pack.dir.parent / "precomp-gxp"
        cache_dir.mkdir()
        key = 0xAABBCCDDEEFF0011
        gxp = bytearray(156)
        gxp[:4] = b"GXP\x00"
        struct.pack_into("<I", gxp, 8, len(gxp))
        gxp = bytes(gxp)
        entry = (precomp.RGXC_MAGIC
                 + struct.pack("<IQI", precomp.RGXC_SCHEMA, key, 4) + b"test"
                 + struct.pack("<IQ", len(gxp), precomp._fnv1a(gxp)) + gxp)
        (cache_dir / f"{key:016x}.gxp").write_bytes(entry)
        self.a.vita_shader_cache = str(cache_dir)
        self.chain()

        # Without PC radical.exe / *_Data, a cache missing manifest.json or missing shader_sources is refused.
        with self.assertRaises(SystemExit) as cm:
            build.stage_package(self.p, self.a)
        self.assertIn("re-run precompile_shaders.py", str(cm.exception))

        (cache_dir / "manifest.json").write_text(json.dumps({"schema": 2, "count": 1}), encoding="utf-8")
        with self.assertRaises(SystemExit) as cm:
            build.stage_package(self.p, self.a)
        self.assertIn("re-run precompile_shaders.py", str(cm.exception))

        # With a valid matching manifest.json, packaging succeeds.
        (cache_dir / "manifest.json").write_text(
            json.dumps({"schema": 2, "shader_sources": precomp.shader_sources_digest(), "count": 1}),
            encoding="utf-8",
        )
        build.stage_package(self.p, self.a)
        pkg = self.p.package
        pack_bytes = (pkg / "shader-cache.bin").read_bytes()
        self.assertEqual(pack_bytes[:4], precomp.RGXP_MAGIC)
        self.assertIn(entry, pack_bytes)
        cfg = (pkg / "radical-game.txt").read_text(encoding="utf-8")
        self.assertIn("shader_cache app0:shader-cache.bin\n", cfg)
        info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
        self.assertEqual(info["vita"]["shader_cache_count"], 1)
        self.assertEqual(info["vita"]["shader_cache_sources"], precomp.shader_sources_digest())
        files, _ = vita.package_files(pkg)
        self.assertIn("shader-cache.bin", [n for _, n in files])

        # Stale shader_cache_sources in provenance / build-info is refused when PC exact-key check is unavailable.
        prov_path = pkg / vita.PROVENANCE
        prov = json.loads(prov_path.read_text(encoding="utf-8"))
        saved_prov = prov_path.read_text(encoding="utf-8")
        prov["shader_cache_sources"] = "0" * 64
        prov_path.write_text(json.dumps(prov, indent=2) + "\n", encoding="utf-8")
        with self.assertRaisesRegex(vita.Failed, "does not match Radical's current shader sources"):
            vita.package_files(pkg)
        with self.assertRaises(SystemExit) as ce:
            build.check_chain(self.p, self.a, "vpk")
        self.assertIn("other Radical shader sources", str(ce.exception))

        # When PC --export-cg-jobs exact key check runs and confirms all exported keys are in shader-cache.bin,
        # unrelated edits (differing shader_cache_sources) are accepted by check_chain and vita.package_files.
        with mock.patch.object(build, "_verify_shader_cache_keys_if_possible", return_value=(1, [])):
            verified = {}
            build.check_chain(self.p, self.a, "vpk", _verified_out=verified)
            self.assertEqual(verified["shader_cache_sha256"], prov["outputs"]["shader-cache.bin"])
            vfiles, _ = vita.package_files(pkg, verified_shader_cache_sha256=verified["shader_cache_sha256"])
            self.assertIn("shader-cache.bin", [n for _, n in vfiles])
            with self.assertRaises(vita.Failed):
                vita.package_files(pkg, verified_shader_cache_sha256="f" * 64)

        # If exact key check reports a missing exported key, check_chain refuses with "re-run precompile_shaders.py".
        missing_job = {"key": 0x1122334455667788, "stage": 1, "label": b"Sprites/Default pass 0 fs", "source": b"", "defines": []}
        with mock.patch.object(build, "_verify_shader_cache_keys_if_possible", return_value=(2, [missing_job])):
            with self.assertRaises(SystemExit) as ce:
                build.check_chain(self.p, self.a, "vpk")
            self.assertIn("missing 1/2", str(ce.exception))
            self.assertIn("re-run precompile_shaders.py", str(ce.exception))
        prov_path.write_text(saved_prov, encoding="utf-8")

        # Passing a --vita-shader-cache folder whose manifest.json names stale shader_sources fails fast without PC check,
        # succeeds when PC exact-key check confirms all keys are present, and fails if any exported key is missing.
        (cache_dir / "manifest.json").write_text(json.dumps({"shader_sources": "0" * 64}), encoding="utf-8")
        with self.assertRaises(SystemExit) as cm:
            build.stage_package(self.p, self.a)
        self.assertIn("different Radical shader sources", str(cm.exception))
        with mock.patch.object(build, "_verify_shader_cache_keys_if_possible", return_value=(1, [])):
            build.stage_package(self.p, self.a)
        with mock.patch.object(build, "_verify_shader_cache_keys_if_possible", return_value=(2, [missing_job])):
            with self.assertRaises(SystemExit) as cm:
                build.stage_package(self.p, self.a)
            self.assertIn("missing 1/2", str(cm.exception))
            self.assertIn("re-run precompile_shaders.py", str(cm.exception))

        # Re-running package without --vita-shader-cache after a cached package warns loudly.
        (cache_dir / "manifest.json").write_text(
            json.dumps({"shader_sources": precomp.shader_sources_digest()}), encoding="utf-8"
        )
        build.stage_package(self.p, self.a)
        self.a.vita_shader_cache = None
        import io as _io
        from contextlib import redirect_stdout
        buf = _io.StringIO()
        with redirect_stdout(buf):
            build.stage_package(self.p, self.a)
        self.assertIn("WARNING: previous package included 1 pre-compiled GXP shaders", buf.getvalue())

    def test_cg_edit_refuses_the_package(self):
        """A .cg file edited (or added to the manifest) after the package stage: the vpk stage's chain check refuses the
        package, though the pack's digest (and the recovered IL) didn't change; the package stage again fixes it."""
        pd = self.p.pack.dir
        (pd / "cg").mkdir()
        (pd / "cg" / "cg-programs.txt").write_text(
            "radical-cg-programs 1\nprogram\tGame/A\t0\t-\ta.vert.cg\ta.frag.cg\n", encoding="utf-8")
        (pd / "cg" / "a.vert.cg").write_bytes(b"void main() {}\n")
        (pd / "cg" / "a.frag.cg").write_bytes(b"float4 main() : COLOR { return 1; }\n")
        manifest = json.loads((pd / "game-pack.json").read_text(encoding="utf-8"))
        manifest["vita"]["cg_programs"] = "cg/cg-programs.txt"
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.p = build.Paths(self.a, packs.load(pd))
        self.chain()
        build.stage_package(self.p, self.a)
        rec = json.loads(build.record_file(self.p, "package")[0].read_text(encoding="utf-8"))
        self.assertEqual(rec["cg_programs"], packs.cg_programs_digest(pd / "cg" / "cg-programs.txt"))
        build.check_chain(self.p, self.a, "vpk")
        digest = self.p.pack.digest
        (pd / "cg" / "a.frag.cg").write_bytes(b"float4 main() : COLOR { return 0.5; }\n")
        self.assertEqual(packs.load(pd).digest, digest)  # the recovered IL stays valid
        with self.assertRaises(SystemExit) as e:
            build.check_chain(self.p, self.a, "vpk")
        self.assertIn("other Cg programs", str(e.exception))
        build.stage_package(self.p, self.a)
        build.check_chain(self.p, self.a, "vpk")
        # A file added to the manifest.
        (pd / "cg" / "b.frag.cg").write_bytes(b"float4 main() : COLOR { return 0; }\n")
        with open(pd / "cg" / "cg-programs.txt", "a", encoding="utf-8") as f:
            f.write("program\tGame/A\t0\tFOAM\ta.vert.cg\tb.frag.cg\n")
        with self.assertRaises(SystemExit) as e:
            build.check_chain(self.p, self.a, "vpk")
        self.assertIn("other Cg programs", str(e.exception))

    def test_cg_programs_added_to_the_pack_refuse_the_package(self):
        """A package made with no Cg programs, then the pack names some: refused too."""
        self.chain()
        build.stage_package(self.p, self.a)
        self.assertIsNone(json.loads(build.record_file(self.p, "package")[0].read_text(encoding="utf-8"))["cg_programs"])
        build.check_chain(self.p, self.a, "vpk")
        pd = self.p.pack.dir
        (pd / "cg").mkdir()
        (pd / "cg" / "cg-programs.txt").write_text(
            "radical-cg-programs 1\nprogram\tGame/A\t0\t-\ta.vert.cg\ta.vert.cg\n", encoding="utf-8")
        (pd / "cg" / "a.vert.cg").write_bytes(b"void main() {}\n")
        self.p.pack.vita.cg_programs = (pd / "cg" / "cg-programs.txt").resolve()
        with self.assertRaises(SystemExit) as e:
            build.check_chain(self.p, self.a, "vpk")
        self.assertIn("other Cg programs", str(e.exception))

    def test_unrecorded_file_refused(self):
        self.chain()
        build.stage_package(self.p, self.a)
        pkg = self.p.package
        (pkg / "cpp" / "extra.cpp").write_text("int planted;\n", encoding="utf-8")
        with self.assertRaisesRegex(vita.Failed, "extra.cpp is not in the package's provenance record"):
            vita.package_files(pkg)
        (pkg / "cpp" / "extra.cpp").unlink()
        (pkg / "cpp" / "Game.cpp").write_text("changed", encoding="utf-8")
        with self.assertRaisesRegex(vita.Failed, "not the file the package stage wrote"):
            vita.package_files(pkg)

    def test_bad_vpk_setting_keeps_the_last_vpk(self):
        """A bad --vita-gc-time-slice-ms (or heap, or --opt) is refused before the vpk stage removes anything: the last
        VPK and its record stay as they were, and nothing is built (review finding: 101 deleted them first)."""
        self.chain()
        build.stage_package(self.p, self.a)
        after = build.sha256(build.record_file(self.p, "package")[0])
        self.p.vpk.mkdir()
        (self.p.vpk / "radical_vita_game.vpk").write_bytes(b"last vpk")
        build.write_record(self.p, self.a, "vpk", after, ["radical_vita_game.vpk"])
        record = build.record_file(self.p, "vpk")[0]
        before = record.read_bytes()

        def real_checks(*args, **kw):  # vita.build checks its settings first, as here; it must not get that far
            vita.settings(kw.get("heap_mb"), kw.get("opt"), kw.get("gc_time_slice_ms"))
            raise AssertionError("built")

        for gc, heap, opt in ((101, None, None), (-1, None, None), (None, -1, None), (None, 8, None), (None, None, "O2")):
            a = type("A", (), dict(vars(self.a), vita_gc_time_slice_ms=gc, vita_heap_mb=heap, vita_opt=opt,
                                   vita_host="vita-host.example", vita_jobs=1))()
            with self.subTest(gc=gc, heap=heap, opt=opt),                     mock.patch.object(build, "check_chain", return_value=after),                     mock.patch.object(vita, "build", side_effect=real_checks) as built,                     self.assertRaises(SystemExit) as e:
                build.stage_vpk(self.p, a)
            self.assertIn("vpk: --", str(e.exception))
            built.assert_not_called()
            self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"last vpk")
            self.assertEqual(record.read_bytes(), before)

    def test_invalid_package_keeps_the_last_vpk(self):
        """Finding 7: an invalid package (e.g. a stray cpp/extra.cpp) is rejected before deleting the last VPK."""
        self.chain()
        build.stage_package(self.p, self.a)
        after = build.sha256(build.record_file(self.p, "package")[0])
        self.p.vpk.mkdir()
        (self.p.vpk / "radical_vita_game.vpk").write_bytes(b"good vpk")
        build.write_record(self.p, self.a, "vpk", after, ["radical_vita_game.vpk"])
        record = build.record_file(self.p, "vpk")[0]
        before = record.read_bytes()
        # Plant an unrecorded file in cpp/ (check_chain does not check exactness of package's cpp/, vita.package_files does).
        (self.p.package / "cpp" / "extra.cpp").write_text("int stray;\n", encoding="utf-8")
        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1})()
        with mock.patch.object(vita, "build", side_effect=AssertionError("must not build")) as built, \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a)
        self.assertIn("extra.cpp is not in the package's provenance record", str(e.exception))
        built.assert_not_called()
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"good vpk")
        self.assertEqual(record.read_bytes(), before)

    def test_stage_vpk_keeps_previous_vpk_on_lock_loss(self):
        """A lock loss or checksum mismatch during vita.build leaves the previous local VPK and its record intact."""
        self.chain()
        build.stage_package(self.p, self.a)
        after = build.sha256(build.record_file(self.p, "package")[0])
        self.p.vpk.mkdir()
        (self.p.vpk / "radical_vita_game.vpk").write_bytes(b"good vpk")
        build.write_record(self.p, self.a, "vpk", after, ["radical_vita_game.vpk"])
        record = build.record_file(self.p, "vpk")[0]
        before = record.read_bytes()
        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1})()
        with mock.patch.object(vita, "build", side_effect=vita.Failed("remote lock ownership lost")), \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a)
        self.assertIn("remote lock ownership lost", str(e.exception))
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"good vpk")
        self.assertEqual(record.read_bytes(), before)

    def test_stage_vpk_records_replaced_package_and_rejects_post_upload_edit(self):
        """Finding 2: stage_vpk records the package actually uploaded under the lock (if replaced during lock wait
        with a valid package), and refuses if the package changes after upload."""
        self.chain()
        build.stage_package(self.p, self.a)
        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1})()
        pkg_rec_a = build.sha256(build.record_file(self.p, "package")[0])
        _, pkg_dig_a = vita.package_files(self.p.package)

        # Case 1: package A is replaced by valid package B while waiting for lock; vita.build uploads & returns B.
        def build_after_wait_replace(pkg, u, out, **kw):
            # Simulate a concurrent package stage writing a new valid package B before upload.
            (self.p.il2cpp_out / "cpp" / "Game.cpp").write_text("int version_b;\n", encoding="utf-8")
            il2cpp_after = build.sha256(build.record_file(self.p, "link")[0])
            outs = ["cpp/Game.cpp", "cpp/generated.cpp"]
            build.write_record(self.p, self.a, "il2cpp", il2cpp_after, outs)
            build.stage_package(self.p, self.a)
            _, dig_b, rec_b, tid_b = vita.package_snapshot(pkg)
            Path(out).mkdir(parents=True, exist_ok=True)
            (Path(out) / "radical_vita_game.vpk").write_bytes(b"vpk-b")
            return {"radical_sources": "y", "dn2cpp": "dn", "dn2cpp_source": dict(DN_SOURCE), "package": dig_b, "package_record": rec_b,
                    "title_id": tid_b, "heap_mb": 0, "opt": "-O2", "gc_time_slice_ms": 3}

        with mock.patch.object(vita, "build", side_effect=build_after_wait_replace):
            build.stage_vpk(self.p, a)
        pkg_rec_b = build.sha256(build.record_file(self.p, "package")[0])
        _, pkg_dig_b = vita.package_files(self.p.package)
        self.assertNotEqual(pkg_rec_b, pkg_rec_a)
        vpk_rec = json.loads(build.record_file(self.p, "vpk")[0].read_text(encoding="utf-8"))
        self.assertEqual(vpk_rec["after"], pkg_rec_b)
        self.assertEqual(vpk_rec["vita_build"]["package"], pkg_dig_b)

        # Case 2: package changes AFTER upload (vita.build returns B's digest, disk now holds C).
        def build_then_mutate(pkg, u, out, **kw):
            _, dig_before, rec_before, tid_before = vita.package_snapshot(pkg)
            Path(out).mkdir(parents=True, exist_ok=True)
            (Path(out) / "radical_vita_game.vpk").write_bytes(b"vpk-stale")
            # Now replace package on disk with C AFTER upload!
            (self.p.il2cpp_out / "cpp" / "Game.cpp").write_text("int version_c;\n", encoding="utf-8")
            il2cpp_after = build.sha256(build.record_file(self.p, "link")[0])
            outs = ["cpp/Game.cpp", "cpp/generated.cpp"]
            build.write_record(self.p, self.a, "il2cpp", il2cpp_after, outs)
            build.stage_package(self.p, self.a)
            return {"radical_sources": "y", "dn2cpp": "dn", "dn2cpp_source": dict(DN_SOURCE), "package": dig_before, "package_record": rec_before,
                    "title_id": tid_before, "heap_mb": 0, "opt": "-O2", "gc_time_slice_ms": 3}

        with mock.patch.object(vita, "build", side_effect=build_then_mutate), \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a)
        self.assertIn("package changed during the build", str(e.exception))
        self.assertFalse(self.p.vpk.exists())

    def test_stage_vpk_forwards_physics3d_and_navmesh(self):
        """stage_vpk forwards pack.vita.physics3d/navmesh (and CLI flags) to vita.build and records them."""
        self.chain()
        build.stage_package(self.p, self.a)
        seen = []

        def fake_build(pkg, dn, out, **kw):
            seen.append((kw.get("physics3d"), kw.get("navmesh")))
            _, dig, rec, tid = vita.package_snapshot(pkg)
            Path(out).mkdir(parents=True, exist_ok=True)
            (Path(out) / "radical_vita_game.vpk").write_bytes(b"vpk")
            return {"radical_sources": "y", "dn2cpp": "dn", "dn2cpp_source": dict(DN_SOURCE), "package": dig,
                    "package_record": rec, "title_id": tid, "heap_mb": 0, "opt": "-O2", "gc_time_slice_ms": 3,
                    "physics3d": kw.get("physics3d"), "navmesh": kw.get("navmesh")}

        base_a = {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                  "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                  "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1}
        with mock.patch.object(vita, "build", side_effect=fake_build) as remote, \
                mock.patch.object(vita, "port_version", return_value="v1.1.2") as describe:
            build.stage_vpk(self.p, type("A", (), base_a)())
            rec = json.loads(build.record_file(self.p, "vpk")[0].read_text(encoding="utf-8"))
            describe.assert_called_with(self.p.pack.dir)
            self.assertEqual(remote.call_args.kwargs["app_ver"], "01.12")
            self.assertEqual(rec["vita_build"]["app_ver"], "01.12")
            self.assertEqual(seen[-1], (False, False))
            self.assertFalse(rec["vita_build"]["physics3d"])
            self.assertFalse(rec["vita_build"]["navmesh"])

            self.p.pack.vita.physics3d = True
            self.p.pack.vita.navmesh = True
            build.stage_vpk(self.p, type("A", (), base_a)())
            rec = json.loads(build.record_file(self.p, "vpk")[0].read_text(encoding="utf-8"))
            self.assertEqual(seen[-1], (True, True))
            self.assertTrue(rec["vita_build"]["physics3d"])
            self.assertTrue(rec["vita_build"]["navmesh"])

            self.p.pack.vita.physics3d = False
            self.p.pack.vita.navmesh = False
            build.stage_vpk(self.p, type("A", (), dict(base_a, vita_physics3d=True, vita_navmesh=True))())
            rec = json.loads(build.record_file(self.p, "vpk")[0].read_text(encoding="utf-8"))
            self.assertEqual(seen[-1], (True, True))
            self.assertTrue(rec["vita_build"]["physics3d"])
            self.assertTrue(rec["vita_build"]["navmesh"])

    def test_bad_title_id_refused(self):
        self.chain()
        build.stage_package(self.p, self.a)
        cfg = self.p.package / "radical-game.txt"
        for bad in ("DEMO0001", "../../x", "DEMO00001; rm -rf /", "demo00001"):
            with self.subTest(bad=bad):
                cfg.write_text(f"title_id {bad}\n", encoding="utf-8")
                with self.assertRaisesRegex(vita.Failed, "not four capital letters"):
                    vita.title_id(self.p.package)

    def test_stage_vpk_refuses_fail_dir_junction_pointing_at_vpk(self):
        """A vpk-failed junction/symlink pointing at vpk/ must be refused before any cleanup or remote lock,
        leaving the existing VPK and its provenance record intact."""
        self.chain()
        build.stage_package(self.p, self.a)
        after = build.sha256(build.record_file(self.p, "package")[0])
        self.p.vpk.mkdir()
        (self.p.vpk / "radical_vita_game.vpk").write_bytes(b"good vpk")
        build.write_record(self.p, self.a, "vpk", after, ["radical_vita_game.vpk"])
        record = build.record_file(self.p, "vpk")[0]
        before = record.read_bytes()

        fail_link = self.p.arch_dir / "vpk-failed"
        _make_dir_link(fail_link, self.p.vpk)
        self.addCleanup(_remove_dir_link, fail_link)

        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1})()
        with mock.patch.object(vita, "remote_lock", side_effect=AssertionError("must not take lock")), \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a)
        self.assertRegex(str(e.exception), "symlink|junction|overlaps")
        self.assertTrue((self.p.vpk / "radical_vita_game.vpk").is_file(), "vpk was deleted through vpk-failed link")
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"good vpk")
        self.assertTrue(record.is_file(), "vpk provenance record was deleted through vpk-failed link")
        self.assertEqual(record.read_bytes(), before)

    def test_package_writes_short_title_when_set(self):
        self.chain()
        self.p.pack.vita.short_title = "Demo Bubble"
        build.stage_package(self.p, self.a)
        cfg = (self.p.package / "radical-game.txt").read_text(encoding="utf-8")
        self.assertIn("title Demo\n", cfg)
        self.assertIn("short_title Demo Bubble\n", cfg)
        bi = json.loads((self.p.package / "build-info.json").read_text(encoding="utf-8"))
        self.assertEqual(bi["vita"]["short_title"], "Demo Bubble")

    def test_package_writes_vita_env_sorted(self):
        self.chain()
        # No env lines emitted when vita.env is empty.
        build.stage_package(self.p, self.a)
        cfg_empty = (self.p.package / "radical-game.txt").read_text(encoding="utf-8")
        self.assertFalse(any(line.startswith("env ") for line in cfg_empty.splitlines()))
        bi_empty = json.loads((self.p.package / "build-info.json").read_text(encoding="utf-8"))
        self.assertNotIn("env", bi_empty["vita"])

        # Unsorted entries in vita.env are emitted in sorted name order.
        self.p.pack.vita.env = {
            "Z_GAME_FLAG": "on",
            "RADICAL_VITA_GXM_PREWARM_LPDDR_MIB": "16",
            "A_PREFIX_MODE": "a=b;c",
        }
        build.stage_package(self.p, self.a)
        cfg = (self.p.package / "radical-game.txt").read_text(encoding="utf-8")
        env_lines = [line for line in cfg.splitlines() if line.startswith("env ")]
        self.assertEqual(env_lines, [
            "env A_PREFIX_MODE=a=b;c",
            "env RADICAL_VITA_GXM_PREWARM_LPDDR_MIB=16",
            "env Z_GAME_FLAG=on",
        ])
        bi = json.loads((self.p.package / "build-info.json").read_text(encoding="utf-8"))
        self.assertEqual(list(bi["vita"]["env"].items()), [
            ("A_PREFIX_MODE", "a=b;c"),
            ("RADICAL_VITA_GXM_PREWARM_LPDDR_MIB", "16"),
            ("Z_GAME_FLAG", "on"),
        ])
        files, _ = vita.package_files(self.p.package)
        self.assertIn("radical-game.txt", [n for _, n in files])

        # Programmatic invalid mutation is still caught by vita_config.
        self.p.pack.vita.env = {"BAD": "line1\nline2"}
        with self.assertRaises(packs.PackError):
            build.vita_config(self.p)

    def test_stage_vpk_injects_livearea_and_records_provenance(self):
        from PIL import Image
        sys.path.insert(0, str(TOOLS.parent / "web-builder"))
        import livearea

        self.chain()
        build.stage_package(self.p, self.a)

        la_dir = self.dir / "livearea"
        la_dir.mkdir()
        icon_bytes = livearea.encode_png(livearea.indexed_png(Image.new("RGB", (128, 128), (12, 34, 56))))
        bg_bytes = livearea.encode_png(livearea.indexed_png(Image.new("RGB", (840, 500), (78, 90, 12))))
        gate_rgba = Image.new("RGBA", (280, 158), (0, 0, 0, 0))
        gate_rgba.paste((255, 255, 255, 255), (10, 10, 90, 70))
        startup_bytes = livearea.encode_png(livearea.indexed_transparent_png(gate_rgba))
        tpl_bytes = livearea.TEMPLATE_XML.encode("utf-8")
        (la_dir / "icon0.png").write_bytes(icon_bytes)
        (la_dir / "bg0.png").write_bytes(bg_bytes)
        (la_dir / "startup.png").write_bytes(startup_bytes)
        (la_dir / "template.xml").write_bytes(tpl_bytes)

        _, pkg_dig, pkg_rec, tid = vita.package_snapshot(self.p.package)

        def fake_build(pkg, u, out, **kw):
            out = Path(out)
            out.mkdir(parents=True, exist_ok=True)
            with zipfile.ZipFile(out / "radical_vita_game.vpk", "w") as zf:
                zf.writestr("eboot.bin", b"EBOOT")
                zf.writestr("sce_sys/param.sfo", b"\x00PSF")
            return {"radical_sources": "y", "dn2cpp": "dn", "dn2cpp_source": dict(DN_SOURCE), "package": pkg_dig, "package_record": pkg_rec,
                    "title_id": tid, "heap_mb": 0, "opt": "-O2", "gc_time_slice_ms": 3}

        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1,
                           "vita_livearea": str(la_dir)})()
        with mock.patch.object(vita, "build", side_effect=fake_build):
            build.stage_vpk(self.p, a)

        vpk_path = self.p.vpk / "radical_vita_game.vpk"
        vpk_rec = json.loads(build.record_file(self.p, "vpk")[0].read_text(encoding="utf-8"))
        # Provenance must hash the post-injection VPK bytes and record every injected LiveArea file digest.
        self.assertEqual(vpk_rec["outputs"]["radical_vita_game.vpk"], build.sha256(vpk_path))
        self.assertEqual(vpk_rec["vita_build"]["livearea"], {
            "sce_sys/icon0.png": build.hashlib.sha256(icon_bytes).hexdigest(),
            "sce_sys/livearea/contents/bg0.png": build.hashlib.sha256(bg_bytes).hexdigest(),
            "sce_sys/livearea/contents/startup.png": build.hashlib.sha256(startup_bytes).hexdigest(),
            "sce_sys/livearea/contents/template.xml": build.hashlib.sha256(tpl_bytes).hexdigest(),
        })
        with zipfile.ZipFile(vpk_path, "r") as zf:
            self.assertEqual(zf.read("eboot.bin"), b"EBOOT")
            self.assertEqual(zf.read("sce_sys/param.sfo"), b"\x00PSF")
            self.assertEqual(zf.read("sce_sys/icon0.png"), icon_bytes)
            self.assertEqual(zf.read("sce_sys/livearea/contents/bg0.png"), bg_bytes)

        # Invalid --vita-livearea must fail BEFORE vita.build runs and leave the existing VPK intact.
        bad_la = self.dir / "bad-livearea"
        bad_la.mkdir()
        (bad_la / "icon0.png").write_bytes(b"not a png")
        prev_vpk = vpk_path.read_bytes()
        prev_rec = build.record_file(self.p, "vpk")[0].read_bytes()
        a_bad = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                               "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                               "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1,
                               "vita_livearea": str(bad_la)})()
        with mock.patch.object(vita, "build", side_effect=AssertionError("must not build")) as built, \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a_bad)
        self.assertIn("--vita-livearea", str(e.exception))
        built.assert_not_called()
        self.assertEqual(vpk_path.read_bytes(), prev_vpk)
        self.assertEqual(build.record_file(self.p, "vpk")[0].read_bytes(), prev_rec)

    def test_game_cmake_short_title_stitle_flag(self):
        if not shutil.which("cmake") or not shutil.which("ninja"):
            self.skipTest("no cmake or ninja on PATH")
        d = fresh("vita-short-title-cmake")
        game_cmake = (Path(__file__).resolve().parents[3] / "hosts" / "vita" / "game.cmake").as_posix()
        # Stub vita.cmake and fake vita-mksfoex / vita-pack-vpk (via python) to verify exact argv passed
        # through Ninja VERBATIM without any legacy separate_arguments space-splitting.
        vitasdk = d / "vitasdk"
        (vitasdk / "share").mkdir(parents=True)
        (vitasdk / "share" / "vita.cmake").write_text(
            "function(vita_create_self out target)\n"
            "  add_custom_command(OUTPUT \"${CMAKE_CURRENT_BINARY_DIR}/${out}\" "
            "COMMAND ${CMAKE_COMMAND} -E touch \"${CMAKE_CURRENT_BINARY_DIR}/${out}\")\n"
            "  add_custom_target(${out}-self DEPENDS \"${CMAKE_CURRENT_BINARY_DIR}/${out}\")\n"
            "endfunction()\n",
            encoding="utf-8",
        )
        capture_py = d / "capture_argv.py"
        capture_py.write_text(
            "import json, pathlib, sys\n"
            "kind, out_json, *rest = sys.argv[1:]\n"
            "pathlib.Path(out_json).write_text(json.dumps(rest), encoding='utf-8')\n"
            "pathlib.Path(rest[-1]).write_bytes(b'FAKE')\n",
            encoding="utf-8",
        )
        fake_src = d / "src"
        (fake_src / "runtime" / "dn2cpp").mkdir(parents=True)
        (fake_src / "hosts" / "vita").mkdir(parents=True)
        (fake_src / "hosts" / "vita" / "game_main.cpp").write_text("int main(){return 0;}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "il2cpp_static.cpp").write_text("void x(){}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "heap.cpp").touch()
        (fake_src / "runtime" / "dn2cpp" / "dn2cpp_vita.cmake").write_text(
            "function(radical_dn2cpp_generated name dir)\n"
            "  add_library(${name} INTERFACE)\n"
            "endfunction()\n"
            "add_library(dn2cpp_vita_runtime INTERFACE)\n"
            "add_library(dn2cpp_vita_gc INTERFACE)\n"
            "add_library(radical_runtime INTERFACE)\n",
            encoding="utf-8",
        )
        game_pkg = d / "pkg"
        (game_pkg / "cpp").mkdir(parents=True)

        def run_case(name, cfg_text, build_sfo=True, app_ver=None):
            (game_pkg / "radical-game.txt").write_text(cfg_text, encoding="utf-8")
            bdir = d / f"b-{name}"
            sfo_json = d / f"sfo-{name}.json"
            vpk_json = d / f"vpk-{name}.json"
            # Generate tiny .bat wrappers on Windows (or sh on POSIX) so VITA_MKSFOEX is a single executable path.
            if os.name == "nt":
                mksfo = d / f"mksfo-{name}.cmd"
                mksfo.write_text(f'@"{sys.executable}" -I "{capture_py}" sfo "{sfo_json}" %*\r\n', encoding="utf-8")
                packvpk = d / f"packvpk-{name}.cmd"
                packvpk.write_text(f'@"{sys.executable}" -I "{capture_py}" vpk "{vpk_json}" %*\r\n', encoding="utf-8")
            else:
                mksfo = d / f"mksfo-{name}.sh"
                mksfo.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{capture_py}" sfo "{sfo_json}" "$@"\n', encoding="utf-8")
                mksfo.chmod(0o755)
                packvpk = d / f"packvpk-{name}.sh"
                packvpk.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{capture_py}" vpk "{vpk_json}" "$@"\n', encoding="utf-8")
                packvpk.chmod(0o755)
            (fake_src / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(stitle_test CXX)\n"
                f'set(VITASDK "{vitasdk.as_posix()}")\n'
                f'set(VITA_MKSFOEX "{mksfo.as_posix()}")\n'
                f'set(VITA_PACK_VPK "{packvpk.as_posix()}")\n'
                f'set(RADICAL_VITA_GAME "{game_pkg.as_posix()}")\n'
                'set(RADICAL_AOT_BACKEND "dn2cpp")\n'
                f'include("{game_cmake}")\n',
                encoding="utf-8",
            )
            rc = subprocess.run(
                ["cmake", "-S", str(fake_src), "-B", str(bdir), "-G", "Ninja", "-DRADICAL_AOT_BACKEND=dn2cpp",
                 "-DRADICAL_VITA_PACK_RELOCS=OFF", *([f"-DRADICAL_VITA_APP_VER={app_ver}"] if app_ver else [])],
                capture_output=True, text=True, timeout=60,
            )
            if rc.returncode != 0 or not build_sfo:
                return rc, None
            rb = subprocess.run(
                ["ninja", "-C", str(bdir), "radical_vita_game.vpk_param.sfo"],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
            return rc, json.loads(sfo_json.read_text(encoding="utf-8"))

        cfg = "title_id DEMO00001\ntitle Full Game Title\n"
        tagged, argv = run_case("tagged", cfg, app_ver="01.72")
        self.assertEqual(tagged.returncode, 0, tagged.stdout + tagged.stderr)
        self.assertIn("APP_VER=01.72", argv)
        invalid, _ = run_case("invalid-version", cfg, app_ver="1.7.2")
        self.assertNotEqual(invalid.returncode, 0)
        self.assertIn("RADICAL_VITA_APP_VER", invalid.stderr)
        r1, argv1 = run_case("with-stitle", "title_id DEMO00001\ntitle Full Game Title\nshort_title Short Name\n")
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        self.assertEqual(argv1[:-1], [
            "-d", "ATTRIBUTE2=12", "-s", "APP_VER=01.00", "-s", "TITLE_ID=DEMO00001",
            "-s", "STITLE=Short Name", "Full Game Title",
        ])

        r2, argv2 = run_case("without-stitle", "title_id DEMO00001\ntitle Full Game Title\n")
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertEqual(argv2[:-1], [
            "-d", "ATTRIBUTE2=12", "-s", "APP_VER=01.00", "-s", "TITLE_ID=DEMO00001", "Full Game Title",
        ])

        # CMake falsy-looking strings ("OFF", "0") must not be ignored for title or short_title.
        r_falsy, argv_falsy = run_case("falsy-stitle", "title_id DEMO00001\ntitle 0\nshort_title OFF\n")
        self.assertEqual(r_falsy.returncode, 0, r_falsy.stdout + r_falsy.stderr)
        self.assertEqual(argv_falsy[:-1], [
            "-d", "ATTRIBUTE2=12", "-s", "APP_VER=01.00", "-s", "TITLE_ID=DEMO00001",
            "-s", "STITLE=OFF", "0",
        ])

        r3, _ = run_case("too-long", f"title_id DEMO00001\ntitle Demo\nshort_title {'x' * 52}\n", build_sfo=False)
        self.assertNotEqual(r3.returncode, 0)
        self.assertIn("short_title", r3.stderr)

    def test_vita_livearea_refused_for_non_armv7(self):
        with self.assertRaises(SystemExit) as e:
            build.main(["--arch", "x64", "--vita-livearea", str(self.dir), "package"])
        self.assertIn("--vita-livearea", str(e.exception))

    def test_default_livearea_assets_valid_and_packed_by_game_cmake(self):
        sys.path.insert(0, str(TOOLS.parent / "web-builder"))
        import livearea

        repo_root = Path(__file__).resolve().parents[3]
        default_dir = repo_root / "hosts" / "vita" / "default_livearea"
        collected = livearea.collect_livearea_dir(default_dir)
        validated = livearea.validate_livearea(collected)
        self.assertEqual(validated, [
            "sce_sys/icon0.png",
            "sce_sys/livearea/contents/bg0.png",
            "sce_sys/livearea/contents/startup.png",
            "sce_sys/livearea/contents/template.xml",
            "sce_sys/pic0.png",
        ])

        if not shutil.which("cmake") or not shutil.which("ninja"):
            return
        d = fresh("vita-default-livearea-cmake")
        game_cmake = (repo_root / "hosts" / "vita" / "game.cmake").as_posix()
        vitasdk = d / "vitasdk"
        (vitasdk / "share").mkdir(parents=True)
        (vitasdk / "share" / "vita.cmake").write_text(
            "function(vita_create_self out target)\n"
            "  add_custom_command(OUTPUT \"${CMAKE_CURRENT_BINARY_DIR}/${out}\" "
            "COMMAND ${CMAKE_COMMAND} -E touch \"${CMAKE_CURRENT_BINARY_DIR}/${out}\")\n"
            "  add_custom_target(${out}-self DEPENDS \"${CMAKE_CURRENT_BINARY_DIR}/${out}\")\n"
            "endfunction()\n",
            encoding="utf-8",
        )
        capture_py = d / "capture_argv.py"
        capture_py.write_text(
            "import json, pathlib, sys\n"
            "kind, out_json, *rest = sys.argv[1:]\n"
            "pathlib.Path(out_json).write_text(json.dumps(rest), encoding='utf-8')\n"
            "pathlib.Path(rest[-1]).write_bytes(b'FAKE')\n",
            encoding="utf-8",
        )
        fake_src = d / "src"
        (fake_src / "runtime" / "dn2cpp").mkdir(parents=True)
        (fake_src / "hosts" / "vita").mkdir(parents=True)
        (fake_src / "hosts" / "vita" / "game_main.cpp").write_text("int main(){return 0;}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "heap.cpp").write_text("void h(){}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "il2cpp_static.cpp").write_text("void x(){}\n", encoding="utf-8")
        (fake_src / "runtime" / "dn2cpp" / "dn2cpp_vita.cmake").write_text(
            "function(radical_dn2cpp_generated name dir)\n"
            "  add_library(${name} INTERFACE)\n"
            "endfunction()\n"
            "add_library(dn2cpp_vita_runtime INTERFACE)\n"
            "add_library(dn2cpp_vita_gc INTERFACE)\n"
            "add_library(radical_runtime INTERFACE)\n",
            encoding="utf-8",
        )
        tlsf_dir = d / "tlsf"
        tlsf_dir.mkdir()
        (tlsf_dir / "tlsf.h").write_text("/* license */\n", encoding="utf-8")
        game_pkg = d / "pkg"
        (game_pkg / "cpp").mkdir(parents=True)
        (game_pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo Game\n", encoding="utf-8")

        sfo_json = d / "sfo.json"
        vpk_json = d / "vpk.json"
        if os.name == "nt":
            mksfo = d / "mksfo.cmd"
            mksfo.write_text(f'@"{sys.executable}" -I "{capture_py}" sfo "{sfo_json}" %*\r\n', encoding="utf-8")
            packvpk = d / "packvpk.cmd"
            packvpk.write_text(f'@"{sys.executable}" -I "{capture_py}" vpk "{vpk_json}" %*\r\n', encoding="utf-8")
        else:
            mksfo = d / "mksfo.sh"
            mksfo.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{capture_py}" sfo "{sfo_json}" "$@"\n', encoding="utf-8")
            mksfo.chmod(0o755)
            packvpk = d / "packvpk.sh"
            packvpk.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{capture_py}" vpk "{vpk_json}" "$@"\n', encoding="utf-8")
            packvpk.chmod(0o755)

        (fake_src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(default_la_test CXX)\n"
            f'set(VITASDK "{vitasdk.as_posix()}")\n'
            f'set(VITA_MKSFOEX "{mksfo.as_posix()}")\n'
            f'set(VITA_PACK_VPK "{packvpk.as_posix()}")\n'
            f'set(tlsf_SOURCE_DIR "{tlsf_dir.as_posix()}")\n'
            f'set(RADICAL_VITA_GAME "{game_pkg.as_posix()}")\n'
            'set(RADICAL_AOT_BACKEND "dn2cpp")\n'
            f'include("{game_cmake}")\n',
            encoding="utf-8",
        )
        bdir = d / "build"
        rc = subprocess.run(
            ["cmake", "-S", str(fake_src), "-B", str(bdir), "-G", "Ninja", "-DRADICAL_AOT_BACKEND=dn2cpp",
             "-DRADICAL_VITA_PACK_RELOCS=OFF"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rc.returncode, 0, rc.stdout + rc.stderr)
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        vpk_argv = json.loads(vpk_json.read_text(encoding="utf-8"))
        # Collect all -a src=dst pairs passed to vita-pack-vpk.
        packed = {}
        i = 0
        while i < len(vpk_argv):
            if vpk_argv[i] == "-a" and i + 1 < len(vpk_argv):
                src_p, _, dst_p = vpk_argv[i + 1].partition("=")
                packed[dst_p] = Path(src_p).resolve()
                i += 2
            else:
                i += 1
        for expected_dst, expected_src_name in (
            ("sce_sys/icon0.png", "icon0.png"),
            ("sce_sys/pic0.png", "pic0.png"),
            ("sce_sys/livearea/contents/bg0.png", "bg0.png"),
            ("sce_sys/livearea/contents/startup.png", "startup.png"),
            ("sce_sys/livearea/contents/template.xml", "template.xml"),
        ):
            self.assertIn(expected_dst, packed)
            self.assertEqual(packed[expected_dst], (default_dir / expected_src_name).resolve())

    def test_game_cmake_incremental_deps(self):
        """hosts/vita/game.cmake tracks radical-game.txt, cg/*, shader-cache/*, and tlsf.h for incremental builds."""
        if not shutil.which("cmake") or not shutil.which("ninja"):
            self.skipTest("no cmake or ninja on PATH")
        repo_root = Path(__file__).resolve().parents[3]
        d = fresh("vita-incremental-deps-cmake")
        game_cmake = (repo_root / "hosts" / "vita" / "game.cmake").as_posix()
        vitasdk = d / "vitasdk"
        (vitasdk / "share").mkdir(parents=True)
        (vitasdk / "share" / "vita.cmake").write_text(
            "function(vita_create_self out target)\n"
            "  add_custom_command(OUTPUT \"${CMAKE_CURRENT_BINARY_DIR}/${out}\" "
            "COMMAND ${CMAKE_COMMAND} -E touch \"${CMAKE_CURRENT_BINARY_DIR}/${out}\")\n"
            "  add_custom_target(${out}-self DEPENDS \"${CMAKE_CURRENT_BINARY_DIR}/${out}\")\n"
            "endfunction()\n",
            encoding="utf-8",
        )
        capture_py = d / "capture_argv.py"
        capture_py.write_text(
            "import json, pathlib, sys\n"
            "kind, out_json, *rest = sys.argv[1:]\n"
            "pathlib.Path(out_json).write_text(json.dumps(rest), encoding='utf-8')\n"
            "pathlib.Path(rest[-1]).write_bytes(b'FAKE')\n",
            encoding="utf-8",
        )
        fake_src = d / "src"
        (fake_src / "runtime" / "dn2cpp").mkdir(parents=True)
        (fake_src / "hosts" / "vita").mkdir(parents=True)
        (fake_src / "hosts" / "vita" / "game_main.cpp").write_text("int main(){return 0;}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "heap.cpp").write_text("void h(){}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "il2cpp_static.cpp").write_text("void x(){}\n", encoding="utf-8")
        (fake_src / "runtime" / "dn2cpp" / "dn2cpp_vita.cmake").write_text(
            "function(radical_dn2cpp_generated name dir)\n"
            "  add_library(${name} INTERFACE)\n"
            "endfunction()\n"
            "add_library(dn2cpp_vita_runtime INTERFACE)\n"
            "add_library(dn2cpp_vita_gc INTERFACE)\n"
            "add_library(radical_runtime INTERFACE)\n",
            encoding="utf-8",
        )
        tlsf_dir = d / "tlsf"
        tlsf_dir.mkdir()
        tlsf_h = tlsf_dir / "tlsf.h"
        tlsf_h.write_text("/* license v1 */\n", encoding="utf-8")
        game_pkg = d / "pkg"
        (game_pkg / "cpp").mkdir(parents=True)
        # Leave optional cg/ and shader-cache/ absent at initial configure to prove unconditional CONFIGURE_DEPENDS.
        cfg_file = game_pkg / "radical-game.txt"
        cfg_file.write_text("title_id DEMO00001\ntitle Title One\nshort_title One\n", encoding="utf-8")

        def wait_for_newer_mtime(*paths):
            latest = max(p.stat().st_mtime for p in paths if p.exists())
            while time.time() <= latest + 1.05:
                time.sleep(0.05)

        sfo_json = d / "sfo.json"
        vpk_json = d / "vpk.json"
        if os.name == "nt":
            mksfo = d / "mksfo.cmd"
            mksfo.write_text(f'@"{sys.executable}" -I "{capture_py}" sfo "{sfo_json}" %*\r\n', encoding="utf-8")
            packvpk = d / "packvpk.cmd"
            packvpk.write_text(f'@"{sys.executable}" -I "{capture_py}" vpk "{vpk_json}" %*\r\n', encoding="utf-8")
        else:
            mksfo = d / "mksfo.sh"
            mksfo.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{capture_py}" sfo "{sfo_json}" "$@"\n', encoding="utf-8")
            mksfo.chmod(0o755)
            packvpk = d / "packvpk.sh"
            packvpk.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{capture_py}" vpk "{vpk_json}" "$@"\n', encoding="utf-8")
            packvpk.chmod(0o755)

        (fake_src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(inc_deps_test CXX)\n"
            f'set(VITASDK "{vitasdk.as_posix()}")\n'
            f'set(VITA_MKSFOEX "{mksfo.as_posix()}")\n'
            f'set(VITA_PACK_VPK "{packvpk.as_posix()}")\n'
            f'set(tlsf_SOURCE_DIR "{tlsf_dir.as_posix()}")\n'
            f'set(RADICAL_VITA_GAME "{game_pkg.as_posix()}")\n'
            'set(RADICAL_AOT_BACKEND "dn2cpp")\n'
            f'include("{game_cmake}")\n',
            encoding="utf-8",
        )
        bdir = d / "build"
        rc = subprocess.run(
            ["cmake", "-S", str(fake_src), "-B", str(bdir), "-G", "Ninja", "-DRADICAL_AOT_BACKEND=dn2cpp",
             "-DRADICAL_VITA_PACK_RELOCS=OFF"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rc.returncode, 0, rc.stdout + rc.stderr)
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        self.assertIn("Title One", json.loads(sfo_json.read_text(encoding="utf-8")))
        initial_vpk_argv = json.loads(vpk_json.read_text(encoding="utf-8"))
        self.assertFalse(any("=cg/" in arg for arg in initial_vpk_argv), initial_vpk_argv)
        self.assertFalse(any("=shader-cache/" in arg for arg in initial_vpk_argv), initial_vpk_argv)

        # 1. Editing radical-game.txt (at present time, never future-dated) must reconfigure and regenerate param.sfo.
        wait_for_newer_mtime(bdir / "build.ninja", bdir / "radical_vita_game.vpk_param.sfo",
                             bdir / "radical_vita_game.vpk")
        cfg_file.write_text("title_id DEMO00002\ntitle Title Two\nshort_title Two\n", encoding="utf-8")
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        sfo_argv = json.loads(sfo_json.read_text(encoding="utf-8"))
        self.assertIn("TITLE_ID=DEMO00002", sfo_argv)
        self.assertIn("STITLE=Two", sfo_argv)
        self.assertIn("Title Two", sfo_argv)

        # 2. Creating previously absent cg/ alone must reconfigure and pack its file.
        (game_pkg / "cg").mkdir()
        (game_pkg / "cg" / "a.cg").write_text("a\n", encoding="utf-8")
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        vpk_argv = json.loads(vpk_json.read_text(encoding="utf-8"))
        self.assertTrue(any(arg.endswith("=cg/a.cg") for arg in vpk_argv), vpk_argv)
        self.assertFalse(any("=shader-cache/" in arg for arg in vpk_argv), vpk_argv)

        # 3. Adding another file to cg/ alone must reconfigure and pack both cg files.
        (game_pkg / "cg" / "b.cg").write_text("b\n", encoding="utf-8")
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        vpk_argv = json.loads(vpk_json.read_text(encoding="utf-8"))
        self.assertTrue(any(arg.endswith("=cg/a.cg") for arg in vpk_argv), vpk_argv)
        self.assertTrue(any(arg.endswith("=cg/b.cg") for arg in vpk_argv), vpk_argv)

        # 4. Creating previously absent shader-cache/ alone must reconfigure and pack its file.
        (game_pkg / "shader-cache").mkdir()
        (game_pkg / "shader-cache" / "s1.gxp").write_bytes(b"1")
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        vpk_argv = json.loads(vpk_json.read_text(encoding="utf-8"))
        self.assertTrue(any(arg.endswith("=shader-cache/s1.gxp") for arg in vpk_argv), vpk_argv)

        # 5. Adding another file to shader-cache/ alone must reconfigure and pack both cache entries.
        (game_pkg / "shader-cache" / "s2.gxp").write_bytes(b"2")
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        vpk_argv = json.loads(vpk_json.read_text(encoding="utf-8"))
        self.assertTrue(any(arg.endswith("=shader-cache/s1.gxp") for arg in vpk_argv), vpk_argv)
        self.assertTrue(any(arg.endswith("=shader-cache/s2.gxp") for arg in vpk_argv), vpk_argv)

        # 6. Prove a clean no-op build does not re-pack, then updating tlsf.h triggers a VPK rebuild.
        vpk_json.unlink()
        rb_noop = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb_noop.returncode, 0, rb_noop.stdout + rb_noop.stderr)
        self.assertFalse(vpk_json.exists(), "expected clean no-op build before touching tlsf.h")

        wait_for_newer_mtime(bdir / "radical_vita_game.vpk")
        tlsf_h.write_text("/* license v2 */\n", encoding="utf-8")
        rb = subprocess.run(
            ["ninja", "-C", str(bdir), "radical_vita_game.vpk"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        self.assertTrue(vpk_json.exists(), "touching tlsf.h did not trigger radical_vita_game.vpk rebuild")

    def test_vita_cmake_bench_mutual_exclusion_and_cg_glob(self):
        """hosts/vita/vita.cmake rejects enabling GPU_BENCH and SUBMIT_BENCH together and tracks CG programs."""
        if not shutil.which("cmake") or not shutil.which("ninja"):
            self.skipTest("no cmake or ninja on PATH")
        repo_root = Path(__file__).resolve().parents[3]
        d = fresh("vita-cmake-guards")
        vita_cmake = (repo_root / "hosts" / "vita" / "vita.cmake").as_posix()
        vitasdk = d / "vitasdk"
        (vitasdk / "share").mkdir(parents=True)
        (vitasdk / "share" / "vita.cmake").write_text(
            "function(vita_create_self out target)\nendfunction()\n"
            "function(vita_create_vpk)\n"
            "  file(WRITE \"${CMAKE_CURRENT_BINARY_DIR}/vpk_args.txt\" \"${ARGN}\")\n"
            "endfunction()\n",
            encoding="utf-8",
        )
        fake_src = d / "src"
        (fake_src / "hosts" / "vita").mkdir(parents=True)
        (fake_src / "hosts" / "vita" / "main.cpp").write_text("int main(){return 0;}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "gpu_bench.cpp").write_text("void gb(){}\n", encoding="utf-8")
        (fake_src / "hosts" / "vita" / "submit_bench.cpp").write_text("void sb(){}\n", encoding="utf-8")
        cg_dir = d / "cg"
        cg_dir.mkdir()
        (cg_dir / "cg-programs.txt").write_text("a.cg\n", encoding="utf-8")
        (cg_dir / "a.cg").write_text("a\n", encoding="utf-8")
        (fake_src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(vita_guard_test CXX)\n"
            f'set(VITASDK "{vitasdk.as_posix()}")\n'
            "add_library(radical_runtime INTERFACE)\n"
            "add_library(radical_probes INTERFACE)\n"
            f'include("{vita_cmake}")\n',
            encoding="utf-8",
        )

        # Both benchmarks enabled simultaneously must fail configure.
        r_both = subprocess.run(
            ["cmake", "-S", str(fake_src), "-B", str(d / "b-both"), "-G", "Ninja",
             "-DRADICAL_VITA_GPU_BENCH=ON", "-DRADICAL_VITA_SUBMIT_BENCH=ON"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertNotEqual(r_both.returncode, 0, r_both.stdout + r_both.stderr)
        self.assertIn("RADICAL_VITA_GPU_BENCH", r_both.stderr)
        self.assertIn("RADICAL_VITA_SUBMIT_BENCH", r_both.stderr)

        # Adding a file to RADICAL_VITA_CG_PROGRAMS must trigger CMake reconfigure via CONFIGURE_DEPENDS.
        b_cg = d / "b-cg"
        r_cg = subprocess.run(
            ["cmake", "-S", str(fake_src), "-B", str(b_cg), "-G", "Ninja",
             f"-DRADICAL_VITA_CG_PROGRAMS={cg_dir.as_posix()}"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(r_cg.returncode, 0, r_cg.stdout + r_cg.stderr)
        self.assertNotIn("cg/b.cg", (b_cg / "vpk_args.txt").read_text(encoding="utf-8"))

        (cg_dir / "b.cg").write_text("b\n", encoding="utf-8")
        rb = subprocess.run(
            ["ninja", "-C", str(b_cg), "build.ninja"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(rb.returncode, 0, rb.stdout + rb.stderr)
        self.assertIn("cg/b.cg", (b_cg / "vpk_args.txt").read_text(encoding="utf-8"))


class VitaHostConfig(unittest.TestCase):
    """The build host and its folder come from the local config (docs/local-config.md) or RADICAL_VITA_HOST and
    RADICAL_VITA_ROOT; without them a build refuses before ssh."""

    def test_refused_without_a_local_config(self):
        missing = Path(tempfile.gettempdir()) / "radical-test-no-local-config.json"
        env = {k: v for k, v in os.environ.items() if k not in ("RADICAL_VITA_HOST", "RADICAL_VITA_ROOT")}
        env["RADICAL_LOCAL_CONFIG"] = str(missing)
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(vita, "ssh", side_effect=AssertionError("ssh reached")), \
                mock.patch.object(vita, "ssh_cmd", side_effect=AssertionError("ssh reached")):
            with self.assertRaises(vita.Failed) as e:
                vita.build_host()
            self.assertIn("vita_host.ssh isn't set in the local config", str(e.exception))
            with self.assertRaises(vita.Failed) as e:
                vita.remote_base()
            self.assertIn("vita_host.root isn't set in the local config", str(e.exception))
            with self.assertRaises(vita.Failed) as e:
                vita.build("no-package", "no-dn2cpp", "no-out")
            self.assertIn("vita_host.ssh isn't set", str(e.exception))
            self.assertEqual(vita.build_host("given-host"), "given-host")

    def test_from_the_local_config(self):
        d = Path(tempfile.mkdtemp(prefix="radical-local-config-"))
        self.addCleanup(shutil.rmtree, d, True)
        cfg = d / "local.json"
        cfg.write_text(json.dumps({"vita_host": {"ssh": "builder.example", "root": "/srv/elsewhere/"}}), encoding="utf-8")
        env = {k: v for k, v in os.environ.items() if k not in ("RADICAL_VITA_HOST", "RADICAL_VITA_ROOT")}
        env["RADICAL_LOCAL_CONFIG"] = str(cfg)
        with mock.patch.dict(os.environ, env, clear=True):
            self.assertEqual(vita.build_host(), "builder.example")
            self.assertEqual(vita.remote_base(), "/srv/elsewhere/radical")
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg), "RADICAL_VITA_ROOT": "/srv/override"}):
            self.assertEqual(vita.remote_base(), "/srv/override/radical")


class AppVersion(unittest.TestCase):
    def test_release_tags_and_describe(self):
        for version, expected in (("v1.0.0", "01.00"), ("v1.7.2", "01.72"), ("v1.2", "01.20"),
                                  ("v0.4.0-22-gdd7e0b6", "00.40"), ("v2.3-dirty", "02.30"),
                                  ("v9.9.9-3-gabc123-dirty", "09.99")):
            self.assertEqual(vita.app_version(version), expected)
        for version in ("v10.2.3", "v1.11.2", "v2.0.10", "v2.2.1-rc1", "abcdef", "dev", ""):
            self.assertEqual(vita.app_version(version), "01.00")

    def test_port_tag_from_nested_pack(self):
        OUT.mkdir(parents=True, exist_ok=True)
        root = Path(self.enterContext(tempfile.TemporaryDirectory(dir=OUT, prefix="vita-version-")))
        pack = root / "recovered"
        pack.mkdir()
        for args in (["init", "-q"], ["-c", "user.name=Test", "-c", "user.email=test@example.org",
                                     "commit", "-qm", "release", "--allow-empty"], ["tag", "v1.7.2"],
                     ["tag", "assets-v5"]):
            subprocess.run(["git", "-C", str(root), *args], check=True)
        self.assertEqual(vita.port_version(pack), "v1.7.2")
        with mock.patch.object(vita.subprocess, "run", side_effect=FileNotFoundError):
            self.assertEqual(vita.port_version(pack), "dev")


class VitaBuild(unittest.TestCase):
    def setUp(self):
        # Every build reads a pinned dn2cpp checkout and publishes it; these tests are about everything around that.
        self.real_dn2cpp_files, self.real_publish_dn2cpp = vita.dn2cpp_files, vita.publish_dn2cpp
        self.dn_patches = [mock.patch.object(vita, "dn2cpp_source", lambda root, **kw: dict(DN_SOURCE)),
                           mock.patch.object(vita, "dn2cpp_files", return_value=[]),
                           mock.patch.object(vita, "publish_dn2cpp",
                                             return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16))]
        for m in self.dn_patches:
            m.start()
            self.addCleanup(m.stop)

    def test_libil2cpp_package_refused(self):
        """A package of the retired libil2cpp track (its record names no backend, it holds il2cpp_data) is refused."""
        pkg = fresh("vita-libil2cpp-package") / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
        outs = {"cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
                "radical-game.txt": vita.sha256(pkg / "radical-game.txt")}
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "outputs": outs}), encoding="utf-8")
        with self.assertRaisesRegex(vita.Failed, "retired"):
            vita.package_files(pkg)
        with self.assertRaisesRegex(vita.Failed, "dn2cpp only"):
            vita.build(pkg, "dn2cpp", pkg.parent / "out", backend="il2cpp")

    def test_stage_vpk_detects_dn2cpp_change_during_build(self):
        """stage_vpk's post-build check: the dn2cpp the build host had must still be the checkout's."""
        d = fresh("vita-vpk-dn2cpp-drift")
        pd = d / "pack"
        pd.mkdir()
        manifest = {"format": 1, "name": "demo",
                    "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
                    "vita": {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data",
                             "platform": "WindowsPlayer"},
                    "assemblies": [{"name": "Game"}]}
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        dn = fake_dn2cpp_root(d)
        a = type("A", (), {"arch": "armv7", "config": "Release", "recovered": [], "game": None, "dn2cpp": str(dn),
                           "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "vita-host.example", "vita_jobs": 1})()
        digests = iter(["dn-after"])

        with mock.patch.object(build, "WORK", d / "work"):
            p = build.Paths(a, packs.load(pd))
            # Create a minimal valid armv7 package so pre-build validation passes.
            p.package.mkdir(parents=True, exist_ok=True)
            (p.package / "cpp").mkdir()
            (p.package / "cpp" / "generated.cpp").write_text("int x;\n", encoding="utf-8")
            (p.package / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
            pkg_rec = build.write_record(p, a, "package", "il2cpp-rec", ["cpp/generated.cpp", "radical-game.txt"],
                                         toolchain_keys=())
            _, pkg_dig = vita.package_files(p.package)

            def fake_build(pkg, dn2cpp, out, **kw):
                out = Path(out)
                out.mkdir(parents=True, exist_ok=True)
                (out / "radical_vita_game.vpk").write_bytes(b"vpk")
                # The build host had dn-before; the checkout changed during the build.
                return {"radical_sources": "src", "dn2cpp": "dn-before", "dn2cpp_source": dict(DN_SOURCE),
                        "heap_mb": 0, "opt": "-O2", "gc_time_slice_ms": 3, "package": pkg_dig,
                        "package_record": pkg_rec, "title_id": "DEMO00001"}

            with mock.patch.object(build, "check_chain", return_value=pkg_rec), \
                    mock.patch.object(vita, "build", side_effect=fake_build), \
                    mock.patch.object(vita, "source_files", return_value=[]), \
                    mock.patch.object(vita, "dn2cpp_digest", side_effect=lambda root: next(digests)), \
                    mock.patch.object(vita, "content_digest", side_effect=lambda files: "src" if not files else vita.tar_and_digest(files)[1]), \
                    self.assertRaises(SystemExit) as e:
                build.stage_vpk(p, a)
        self.assertIn("dn2cpp changed during the build", str(e.exception))
        self.assertFalse(p.vpk.exists())

    def test_send_stamps_exact_tar_digest(self):
        """Findings 1 & 3: send() uses a unique temp dir, verifies unpacked tree before writing .sha256.v2,
        ignores legacy .sha256 markers, and stamps .sha256.v2 with the digest of the exact bytes put into the tar."""
        import io
        import re
        import tarfile
        d = fresh("vita-send-tar")
        f = d / "a.txt"
        f.write_bytes(b"state-A")
        files = [(f, "a.txt")]
        sent_cmds = []
        sent_stdin = []

        def fake_ssh(host, cmd, stdin=None, **kw):
            if stdin is None:
                # Must read versioned DIGEST_MARKER (.sha256.v2), never legacy .sha256.
                self.assertIn(vita.DIGEST_MARKER, cmd)
                # Mutate the file after the initial remote check, before tar_and_digest reads it.
                f.write_bytes(b"state-B")
                return ""
            sent_cmds.append(cmd)
            sent_stdin.append(stdin)
            return ""

        fake_lock = vita._Lock("/srv/vita-test/radical/locks/game-DEMO00001.owner", "tok123", None)
        with mock.patch.object(vita, "ssh", side_effect=fake_ssh):
            uploaded, digest = vita.send("vita-host.example", files, "/srv/vita-test/radical/game/DEMO00001/src", lock=fake_lock)
            # Second upload must pick a distinct unique temp dir (never a shared .new dir).
            vita.send("vita-host.example", files, "/srv/vita-test/radical/game/DEMO00001/src", lock=fake_lock)
        self.assertTrue(uploaded)
        with tarfile.open(fileobj=io.BytesIO(sent_stdin[0]), mode="r:gz") as tf:
            archived = tf.extractfile("a.txt").read()
        self.assertEqual(archived, b"state-B")
        want_b = vita.content_digest(files)
        self.assertEqual(digest, want_b)
        cmd0, cmd1 = sent_cmds[0], sent_cmds[1]
        self.assertNotIn(".new", cmd0)
        tmps0 = re.findall(r"/src\.tmp-[0-9a-f]+", cmd0)
        tmps1 = re.findall(r"/src\.tmp-[0-9a-f]+", cmd1)
        self.assertTrue(tmps0 and tmps1 and tmps0[0] != tmps1[0], (tmps0, tmps1))
        # Remote tree verification runs BEFORE the digest marker is written, and lock owner token is checked before swap.
        verify_idx = cmd0.index("unpacked digest")
        marker_idx = cmd0.index(f"{want_b} >")
        owner_idx = cmd0.index("tok123")
        swap_idx = cmd0.index("mv -T")
        self.assertLess(verify_idx, marker_idx)
        self.assertLess(marker_idx, owner_idx)
        self.assertLess(owner_idx, swap_idx)

    def test_publish_dn2cpp_verifies_before_marker_and_uses_v2_dir(self):
        """publish_dn2cpp verifies the unpacked tree before stamping .sha256.v2, and VERIFY_TREE agrees with
        tar_and_digest on multi-part dn2cpp_files()."""
        import io
        import subprocess
        import tarfile
        d = fresh("vita-publish-dn2cpp")
        files = self.real_dn2cpp_files(fake_dn2cpp_root(d))
        want = vita.content_digest(files)
        cmds = []
        sent_tar = []

        def fake_ssh(host, cmd, stdin=None, **kw):
            cmds.append(cmd)
            if stdin is not None:
                sent_tar.append(stdin)
                return ""
            if "cat " in cmd:
                self.assertIn(vita.DIGEST_MARKER, cmd)
                # Return empty before upload, matching digest on post-publish readback.
                return want if any("tar xzf" in c for c in cmds) else ""
            return ""

        with mock.patch.object(vita, "ssh", side_effect=fake_ssh):
            published, dig, rdir = self.real_publish_dn2cpp("vita-host.example", files)
        self.assertTrue(published)
        self.assertEqual(dig, want)
        self.assertIn("dn2cpp-v2-", rdir)
        upload = next(c for c in cmds if "tar xzf" in c)
        self.assertLess(upload.index("unpacked digest"), upload.index(f"{want} >"))
        # Extract the uploaded tar locally and run VERIFY_TREE against it to confirm exact digest parity.
        unpacked = d / "unpacked"
        unpacked.mkdir()
        with tarfile.open(fileobj=io.BytesIO(sent_tar[0]), mode="r:gz") as tf:
            tf.extractall(unpacked)
        r = subprocess.run([sys.executable, "-I", "-c", vita.VERIFY_TREE, str(unpacked), want],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_retime_loaded_dynamically_after_lock(self):
        """Finding 12: retime.py is loaded on demand (not at module import time)."""
        self.assertFalse(hasattr(vita, "RETIME"))
        self.assertIn("filecmp.cmp", vita.retime_script())

    def test_build_reacquires_lock_when_title_id_changes_during_wait(self):
        """Finding 2: if package A is replaced by package B (different title_id) while waiting for A's lock,
        vita.build releases A's lock, takes B's lock, and builds/returns B's title and digests."""
        d = fresh("vita-title-swap")
        pkg = d / "pkg"
        dn = fake_dn2cpp_root(d)

        def write_pkg(tid, code):
            if pkg.exists():
                import shutil
                shutil.rmtree(pkg)
            (pkg / "cpp").mkdir(parents=True)
            (pkg / "cpp" / "Game.cpp").write_text(code, encoding="utf-8")
            (pkg / "radical-game.txt").write_text(f"title_id {tid}\ntitle {tid}\n", encoding="utf-8")
            outs = {
                "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
                "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
            }
            (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "backend": "dn2cpp", "outputs": outs}), encoding="utf-8")

        write_pkg("AAAA00001", "int a;\n")
        locks_taken = []
        sent_targets = []
        docker_cmds = []
        scp_sources = []
        swapped = [False]
        vpk_bytes = b"vpk-b"
        import hashlib
        vpk_sha = hashlib.sha256(vpk_bytes).hexdigest()

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            locks_taken.append(name)
            if name == "game-AAAA00001-dn2cpp" and not swapped[0]:
                swapped[0] = True
                write_pkg("BBBB00002", "int b;\n")
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", f"tok-{name}", None)

        out = d / "out"

        def fake_ssh(host, cmd, stdin=None, **kw):
            if "game-BBBB00002-dn2cpp.owner" in cmd and cmd.startswith("cat "):
                return "tok-game-BBBB00002-dn2cpp\n"
            return ""

        def fake_run(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                docker_cmds.append(cmd[-1])
                line = f"{vita.ARTIFACT_SHA_PREFIX}tok-game-BBBB00002-dn2cpp radical_vita_game.vpk {vpk_sha}\n"
                return type("R", (), {"returncode": 0, "stdout": line.encode("utf-8")})()
            if cmd[0] == "scp" and cmd[-2].endswith("radical_vita_game.vpk"):
                scp_sources.append(cmd[-2])
                Path(cmd[-1]).write_bytes(vpk_bytes)
            return type("R", (), {"returncode": 0, "stdout": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", side_effect=lambda h, fl, rd, *a, **k: (sent_targets.append(rd), (False, vita.content_digest(fl)))[1]), \
                mock.patch.object(vita, "_run_remote", side_effect=fake_run):
            used = vita.build(pkg, dn, out)

        self.assertEqual(locks_taken, ["game-AAAA00001-dn2cpp", "game-BBBB00002-dn2cpp"])
        self.assertEqual(used["title_id"], "BBBB00002")
        _, want_dig, want_rec, _ = vita.package_snapshot(pkg)
        self.assertEqual(used["package"], want_dig)
        self.assertEqual(used["package_record"], want_rec)
        self.assertTrue(all("/game/BBBB00002-dn2cpp/" in t for t in sent_targets), sent_targets)
        self.assertIn("--label radical.game-build=BBBB00002-dn2cpp", docker_cmds[0])
        self.assertEqual(len(scp_sources), 1)
        self.assertIn("/game/BBBB00002-dn2cpp/out-tok-game-BBBB00002-dn2cpp/radical_vita_game.vpk", scp_sources[0])
        self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), vpk_bytes)

    def test_lock_loss_during_download_fails_and_keeps_previous_vpk(self):
        """If the lock is lost during VPK download (another build takes the lock and replaces the output, or the lock
        SSH session drops, or the owner token changes), vita.build fails and leaves the previous local VPK intact."""
        import hashlib
        d = fresh("vita-lock-loss-download")
        pkg = d / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
        outs = {
            "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "backend": "dn2cpp", "outputs": outs}), encoding="utf-8")
        dn = fake_dn2cpp_root(d)

        build1_vpk = b"build-1-vpk"
        build1_sha = hashlib.sha256(build1_vpk).hexdigest()
        build2_vpk = b"build-2-other-vpk"
        prev_vpk = b"previous-local-vpk"

        cases = (
            ("replaced_vpk_and_owner_changed", build2_vpk, "tok-build-2", None),
            ("owner_changed_during_download", build1_vpk, "tok-build-2", None),
            ("session_dropped_during_download", build1_vpk, "tok-build-1", 255),
        )
        for label, downloaded_bytes, owner_after_scp, poll_after_scp in cases:
            with self.subTest(case=label):
                out = d / f"out-{label}"
                out.mkdir()
                (out / "radical_vita_game.vpk").write_bytes(prev_vpk)
                state = {"owner": "tok-build-1", "poll": None}

                class FakeProc:
                    def poll(self):
                        return state["poll"]

                @contextlib.contextmanager
                def fake_lock(host, name, **kw):
                    yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-build-1", FakeProc())

                def fake_ssh(host, cmd, stdin=None, **kw):
                    if ".owner" in cmd and cmd.startswith("cat "):
                        return state["owner"] + "\n"
                    return ""

                def fake_run(cmd, desc="", **kw):
                    if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                        prefix = getattr(vita, "ARTIFACT_SHA_PREFIX", "RADICAL_ARTIFACT_SHA256 ")
                        line = f"{prefix}tok-build-1 radical_vita_game.vpk {build1_sha}\n"
                        return type("R", (), {"returncode": 0, "stdout": line.encode("utf-8")})()
                    if cmd[0] == "scp" and cmd[-2].endswith("radical_vita_game.vpk"):
                        # Simulate lock loss occurring during the scp download.
                        state["owner"] = owner_after_scp
                        state["poll"] = poll_after_scp
                        Path(cmd[-1]).write_bytes(downloaded_bytes)
                    return type("R", (), {"returncode": 0, "stdout": b""})()

                with mock.patch.object(vita, "remote_lock", fake_lock), \
                        mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                        mock.patch.object(vita, "source_files", return_value=[]), \
                        mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                        mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                        mock.patch.object(vita, "_run_remote", side_effect=fake_run), \
                        self.assertRaises(vita.Failed):
                    vita.build(pkg, dn, out)
                # The previous local VPK must remain intact and untouched, with no temp dir left behind.
                self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), prev_vpk)
                self.assertEqual([p.name for p in out.iterdir()], ["radical_vita_game.vpk"])

    def test_lock_ownership_checked_on_cache_hit_orphan_sweep_and_container(self):
        """Self-review lock-loss checks: send() checks lock ownership even on a digest cache hit, orphan sweep checks
        owner token before docker ps / docker rm, and the container script verifies owner token and input markers."""
        d = fresh("vita-lock-steps")
        f = d / "a.txt"
        f.write_bytes(b"same")
        files = [(f, "a.txt")]
        digest = vita.content_digest(files)

        # 1. send() cache hit must check lock.check_alive() and include lock token in remote cat command.
        class DeadProc:
            def poll(self):
                return 255

        dead_lock = vita._Lock("/srv/vita-test/radical/locks/game-DEMO00001.owner", "tok-dead", DeadProc())
        with mock.patch.object(vita, "ssh", return_value=digest + "\n"), \
                self.assertRaisesRegex(vita.Failed, "ssh session ended"):
            vita.send("vita-host.example", files, "/srv/vita-test/radical/game/DEMO00001/src", lock=dead_lock)

        seen_cat_cmds = []
        live_lock = vita._Lock("/srv/vita-test/radical/locks/game-DEMO00001.owner", "tok-live", None)
        with mock.patch.object(vita, "ssh", side_effect=lambda h, cmd, **kw: (seen_cat_cmds.append(cmd), digest + "\n")[1]):
            uploaded, got = vita.send("vita-host.example", files, "/srv/vita-test/radical/game/DEMO00001/src", lock=live_lock)
        self.assertFalse(uploaded)
        self.assertEqual(got, digest)
        self.assertEqual(len(seen_cat_cmds), 1)
        self.assertIn("tok-live", seen_cat_cmds[0])
        self.assertIn("game-DEMO00001.owner", seen_cat_cmds[0])

        # 2. Orphan sweep and docker run script must both check owner token before mutating remote state.
        ssh_cmds = []
        docker_cmds = []

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-step", None)

        def fake_ssh(host, cmd, **kw):
            ssh_cmds.append(cmd)
            if ".owner" in cmd and cmd.startswith("cat "):
                return "tok-step\n"
            return ""

        def fake_run(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                docker_cmds.append(cmd[-1])
            return type("R", (), {"returncode": 1, "stdout": b""})()

        with mock.patch.object(vita, "title_id", return_value="DEMO00001"), \
                mock.patch.object(vita, "package_files", return_value=([], "p" * 64)), \
                mock.patch.object(vita, "package_snapshot", return_value=([], "p" * 64, "r" * 64, "DEMO00001")), \
                mock.patch.object(vita, "dn2cpp_files", return_value=[]), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=fake_run), \
                self.assertRaises(vita.Failed):
            vita.build(d / "pkg", d / "dn2cpp", d / "out")

        orphan_cmd = next(c for c in ssh_cmds if "docker ps -aq" in c)
        self.assertLess(orphan_cmd.index("tok-step"), orphan_cmd.index("docker ps -aq"))
        self.assertIn("rm -rf /srv/vita-test/radical/game/DEMO00001-dn2cpp/out-*", orphan_cmd)
        self.assertEqual(len(docker_cmds), 1)
        self.assertLess(docker_cmds[0].index("tok-step"), docker_cmds[0].index("rm -f build/CMakeCache.txt"))
        self.assertIn("/w/locks/game-DEMO00001-dn2cpp.owner", docker_cmds[0])
        self.assertIn("/w/game/DEMO00001-dn2cpp/out-tok-step", docker_cmds[0])
        self.assertIn("s" * 64, docker_cmds[0])
        self.assertIn("p" * 64, docker_cmds[0])

    def test_build_hashes_inside_lock_and_cleans_orphans_first(self):
        """Findings 1, 2 & 3: inside remote_lock, orphan containers are removed (without pipe-masking docker ps
        failure) before sync, files are read inside the lock, and an abnormal exit removes this build's container."""
        d = fresh("vita-lock-order")
        src_file = d / "src.cpp"
        src_file.write_bytes(b"before-lock")
        dn = fake_dn2cpp_root(d)
        events = []
        orphan_cmds = []

        @contextlib.contextmanager
        def lock_that_edits(*args, **kw):
            # Simulate an edit made while waiting for the remote lock.
            src_file.write_bytes(b"inside-lock")
            events.append("locked")
            yield

        def fake_ssh(host, cmd, stdin=None, **kw):
            if "docker ps -aq --filter label=" in cmd:
                events.append("clean-orphans")
                orphan_cmds.append(cmd)
                return ""
            if "cat " in cmd:
                return ""
            events.append("ssh-upload")
            return ""

        run_cmds = []

        def fake_run(cmd, desc="", **kw):
            run_cmds.append(cmd[-1])
            if "docker run" in cmd[-1]:
                events.append("docker-run")
                raise KeyboardInterrupt("ctrl-c")
            if "docker rm -f" in cmd[-1]:
                events.append("cleanup-on-abort")
            return type("R", (), {"returncode": 0})()

        with mock.patch.object(vita, "title_id", return_value="DEMO00001"), \
                mock.patch.object(vita, "package_files", return_value=([], "p")), \
                mock.patch.object(vita, "package_snapshot", return_value=([], "p", "r", "DEMO00001")), \
                mock.patch.object(vita, "source_files", return_value=[(src_file, "src.cpp")]), \
                mock.patch.object(vita, "remote_lock", lock_that_edits), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "publish_dn2cpp", side_effect=lambda h, fl: (events.append("publish-dn2cpp"), (False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16))[1]), \
                mock.patch.object(vita, "send", side_effect=lambda h, fl, rd, *a, **k: (events.append(f"send:{Path(rd).name}"), (False, vita.content_digest(fl)))[1]), \
                mock.patch.object(vita, "_run_remote", side_effect=fake_run):
            with self.assertRaises(KeyboardInterrupt):
                vita.build(d / "pkg", dn, d / "out")
        self.assertEqual(events[:5], ["locked", "clean-orphans", "publish-dn2cpp", "send:src", "send:pkg"])
        self.assertIn("cleanup-on-abort", events)
        self.assertTrue(any("docker rm -f radical-game-build-demo00001-dn2cpp-" in c for c in run_cmds))
        # Finding 3: orphan sweep must not pipe docker ps into xargs (which masks docker ps failure).
        self.assertEqual(len(orphan_cmds), 1)
        self.assertNotIn("|", orphan_cmds[0])
        self.assertIn("set -e;", orphan_cmds[0])

    def test_game_cmake_utf8_title_and_51_byte_limit(self):
        """Finding 10: hosts/vita/game.cmake reads radical-game.txt as UTF-8 and enforces the 51-byte STITLE limit."""
        import shutil
        import subprocess
        if not shutil.which("cmake"):
            self.skipTest("no cmake on PATH")
        game_cmake = (Path(__file__).resolve().parents[3] / "hosts" / "vita" / "game.cmake").as_posix()
        cases = [
            ("cafe", "Caf\u00e9 Racer", True, "Caf\u00e9 Racer"),
            ("ascii51", "a" * 51, True, "a" * 51),
            ("utf8_51", "\u3042" * 17, True, "\u3042" * 17),
            ("ascii52", "a" * 52, False, "51"),
            ("utf8_54", "\u3042" * 18, False, "51"),
            ("semicolon", "a;b", False, "title may not contain"),
        ]
        for label, title, expect_ok, expect_text in cases:
            with self.subTest(label=label):
                d = fresh(f"vita-title-cmake-{label}")
                vitasdk = d / "vitasdk"
                (vitasdk / "share").mkdir(parents=True)
                (vitasdk / "share" / "vita.cmake").write_text(
                    "function(vita_create_self)\nendfunction()\n",
                    encoding="utf-8",
                )
                (d / "runtime" / "dn2cpp").mkdir(parents=True)
                (d / "runtime" / "dn2cpp" / "dn2cpp_vita.cmake").write_text(
                    "function(radical_dn2cpp_generated name dir)\n"
                    "  add_library(${name} INTERFACE)\n"
                    "endfunction()\n"
                    "add_library(dn2cpp_vita_runtime INTERFACE)\n"
                    "add_library(dn2cpp_vita_gc INTERFACE)\n",
                    encoding="utf-8",
                )
                (d / "hosts" / "vita").mkdir(parents=True)
                (d / "hosts" / "vita" / "game_main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
                (d / "hosts" / "vita" / "il2cpp_static.cpp").write_text("void s() {}\n", encoding="utf-8")
                (d / "hosts" / "vita" / "heap.cpp").touch()
                pkg = d / "pkg"
                (pkg / "cpp").mkdir(parents=True)
                (pkg / "radical-game.txt").write_text(f"title_id DEMO00001\ntitle {title}\n", encoding="utf-8")
                (d / "CMakeLists.txt").write_text(
                    "cmake_minimum_required(VERSION 3.20)\n"
                    "project(title_test C CXX)\n"
                    f'set(VITASDK "{vitasdk.as_posix()}")\n'
                    f'set(RADICAL_VITA_GAME "{pkg.as_posix()}")\n'
                    "add_library(radical_runtime INTERFACE)\n"
                    f'include("{game_cmake}")\n'
                    'message(STATUS "VPK_NAME=[${_title}]")\n',
                    encoding="utf-8",
                )
                r = subprocess.run(
                    ["cmake", "-S", str(d), "-B", str(d / "b"), "-G", "Ninja"],
                    capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
                )
                out = r.stdout + r.stderr
                if expect_ok:
                    self.assertEqual(r.returncode, 0, out)
                    self.assertIn(f"VPK_NAME=[{expect_text}]", out)
                else:
                    self.assertNotEqual(r.returncode, 0, out)
                    self.assertIn(expect_text, out)

    def test_source_files_excludes_docs_and_tools(self):
        """Finding 10d: source_files() includes only what the Vita VPK build compiles, not docs/ or tools/."""
        names = [name for _, name in vita.source_files()]
        self.assertIn("CMakeLists.txt", names)
        self.assertTrue(any(n.startswith("runtime/") for n in names))
        self.assertTrue(any(n.startswith("hosts/vita/") for n in names))
        self.assertTrue(any(n.startswith("runtime/dn2cpp/gc/") for n in names))
        self.assertFalse(any(n.startswith("il2cpp-vita/") for n in names))
        # The one file of tools/ the build runs: the relocation packer (hosts/vita/relpack.cmake).
        self.assertIn("tools/vita/relpack/relpack.py", names)
        names = [n for n in names if n != "tools/vita/relpack/relpack.py"]
        for forbidden in ("docs/", "tools/", "tests/", "hosts/pc/"):
            self.assertFalse(any(n.startswith(forbidden) for n in names), forbidden)

    def test_dn2cpp_cmake_runtime_inputs_and_options(self):
        """Check the Vita runtime target without requiring a cross compiler."""
        import shutil
        import subprocess
        if not shutil.which("cmake"):
            self.skipTest("no cmake on PATH")
        d = fresh("vita-opt-cmake")
        dn2cpp_cmake = (Path(__file__).resolve().parents[3] / "runtime" / "dn2cpp" / "dn2cpp_vita.cmake").as_posix()
        dn = fake_dn2cpp_root(d)
        shim = dn / "runtime/core/intrinsics/dn2cpp_zlib_native.cpp"
        shim.parent.mkdir()
        shim.touch()
        (d / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(opt_test C CXX)\n"
            f'include("{dn2cpp_cmake}")\n'
            'foreach(prop SOURCES COMPILE_DEFINITIONS INCLUDE_DIRECTORIES)\n'
            '  get_target_property(items dn2cpp_vita_runtime ${prop})\n'
            '  foreach(item IN LISTS items)\n'
            '    message(STATUS "${prop}=${item}")\n'
            '  endforeach()\n'
            'endforeach()\n'
            'list(GET RADICAL_DN2CPP_FLAGS 0 _f0)\n'
            'list(GET RADICAL_DN2CPP_FLAGS 1 _f1)\n'
            'list(GET RADICAL_DN2CPP_FLAGS 2 _f2)\n'
            'message(STATUS "SPLIT_OPT=${_f0}|${_f1}|${_f2}")\n'
            'string(JOIN " " _common_str ${RADICAL_DN2CPP_COMMON_FLAGS})\n'
            'string(JOIN " " _gcode_str ${RADICAL_DN2CPP_GAME_CODE_OPTIONS})\n'
            'message(STATUS "COMMON_FLAGS=${_common_str}")\n'
            'message(STATUS "GAME_CODE_OPTIONS=${_gcode_str}")\n'
            'message(STATUS "GC_DIR=${VITA_GC_DIR}")\n',
            encoding="utf-8",
        )
        r = subprocess.run(
            ["cmake", "-S", str(d), "-B", str(d / "b"), "-G", "Ninja",
             f"-DDN2CPP_ROOT={dn.as_posix()}", "-DRADICAL_DN2CPP_OPT=-O2 -fno-inline -fomit-frame-pointer"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn(f"SOURCES={shim.as_posix()}\n", r.stdout)
        self.assertIn(f"SOURCES={dn.as_posix()}/third_party/zlib/inflate.c\n", r.stdout)
        self.assertIn("COMPILE_DEFINITIONS=DN2CPP_USE_ZLIB=1\n", r.stdout)
        self.assertIn(f"INCLUDE_DIRECTORIES={dn.as_posix()}/third_party/zlib\n", r.stdout)
        self.assertIn("SPLIT_OPT=-O2|-fno-inline|-fomit-frame-pointer", r.stdout)
        for prefix in ("COMMON_FLAGS=", "GAME_CODE_OPTIONS="):
            line = next(l for l in r.stdout.splitlines() if prefix in l)
            self.assertIn("-fno-math-errno", line)
            self.assertIn("-fno-trapping-math", line)
            self.assertIn("-ffp-contract=off", line)
            self.assertNotIn("-ffast-math", line)
            self.assertNotIn("-funsafe-math-optimizations", line)
        # The GC platform layer is runtime/dn2cpp/gc by default.
        self.assertRegex(r.stdout, r"GC_DIR=.*/runtime/dn2cpp/gc\n")

    def test_settings_explicit(self):
        self.assertEqual(vita.settings(),
                         {"heap_mb": 0, "opt": "-O2", "gc_time_slice_ms": 3, "test_controls": False, "lto": True,
                          "physics3d": False, "navmesh": False})
        self.assertEqual(vita.settings(0)["heap_mb"], 0)
        self.assertEqual(vita.settings(128)["heap_mb"], 128)
        self.assertEqual(vita.settings(160, "-Os", 0),
                         {"heap_mb": 160, "opt": "-Os", "gc_time_slice_ms": 0, "test_controls": False, "lto": True,
                          "physics3d": False, "navmesh": False})
        self.assertEqual(vita.settings(None, None, 7)["gc_time_slice_ms"], 7)
        self.assertTrue(vita.settings(test_controls=True)["test_controls"])
        self.assertFalse(vita.settings(lto=False)["lto"])
        self.assertTrue(vita.settings(physics3d=True)["physics3d"])
        self.assertTrue(vita.settings(navmesh=True)["navmesh"])
        for bad in (1, "yes", None):
            with self.subTest(test_controls=bad), self.assertRaises(vita.Failed):
                vita.settings(test_controls=bad)
        for bad in (1, "off", "ON"):
            with self.subTest(lto=bad), self.assertRaises(vita.Failed):
                vita.settings(lto=bad)
        for bad in (1, "on", "ON"):
            with self.subTest(physics3d=bad), self.assertRaises(vita.Failed):
                vita.settings(physics3d=bad)
            with self.subTest(navmesh=bad), self.assertRaises(vita.Failed):
                vita.settings(navmesh=bad)
        for heap, opt, gc in ((-1, None, None), (-16, None, None), (1, None, None), (8, None, None), (15, None, None),
                              (401, None, None), (True, None, None), (False, None, None),
                              (None, "-O2; rm -rf /", None), (None, "O2", None),
                              (None, "-O2 $(x)", None), (None, None, -1), (None, None, 101),
                              (None, None, "3"), (None, None, True)):
            with self.subTest(heap=heap, opt=opt, gc=gc), self.assertRaises(vita.Failed):
                vita.settings(heap, opt, gc)

    def test_every_build_passes_its_settings(self):
        """The defaults go to CMake too, from a fresh cache, so a custom heap or -Os from the last build can't stay."""
        pkg = fresh("vita-cmake") / "pkg"
        commands = []
        logs = []

        def run(cmd, desc="", **kw):
            commands.append(cmd[-1] if isinstance(cmd, list) else cmd)
            return type("R", (), {"returncode": 1})()

        with mock.patch.object(vita, "title_id", return_value="DEMO00001"), \
                mock.patch.object(vita, "package_files", return_value=([], "p")), \
                mock.patch.object(vita, "package_snapshot", return_value=([], "p", "r", "DEMO00001")), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "remote_lock", lambda *a, **k: contextlib.nullcontext()), \
                mock.patch.object(vita, "ssh", return_value=""), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "log", side_effect=logs.append), \
                mock.patch.object(vita, "_run_remote", run):
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out")
            docker = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_VITA_HEAP_MB=0", docker)
            self.assertTrue(any("soft heap budget auto," in line for line in logs), logs)
            self.assertIn("-DRADICAL_DN2CPP_OPT=-O2", docker)
            self.assertIn("-DRADICAL_AOT_BACKEND=dn2cpp", docker)
            self.assertIn("-DDN2CPP_ROOT=/w/dn2cpp-v2-" + "u" * 16, docker)
            self.assertIn("-DRADICAL_GC_INCREMENTAL=ON", docker)
            self.assertIn("-DRADICAL_GC_TIME_SLICE_MS=3", docker)
            self.assertNotIn("UNITY_IL2CPP", docker)
            # Test controls: OFF unless asked for, and always given, so a cached ON can't carry over.
            self.assertIn("-DRADICAL_VITA_TEST_CONTROLS=OFF", docker)
            # Engine-only LTO: ON by default, always passed explicitly, and controllable via lto=False.
            self.assertIn("-DRADICAL_VITA_LTO=ON", docker)
            # 3D physics and NavMesh: OFF by default so 2D VPKs stay unchanged, always passed explicitly.
            self.assertIn("-DRADICAL_PHYSICS3D=OFF", docker)
            self.assertIn("-DRADICAL_NAVMESH=OFF", docker)
            commands.clear()
            logs.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", heap_mb=128)
            docker_128 = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_VITA_HEAP_MB=128", docker_128)
            self.assertTrue(any("soft heap budget 128 MiB," in line for line in logs), logs)
            commands.clear()
            logs.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", heap_mb=0)
            docker_0 = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_VITA_HEAP_MB=0", docker_0)
            self.assertTrue(any("soft heap budget auto," in line for line in logs), logs)
            commands.clear()
            with self.assertRaisesRegex(vita.Failed, "--heap-mb -1"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", heap_mb=-1)
            self.assertEqual(commands, [])
            commands.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", physics3d=True, navmesh=True)
            docker_3d = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_PHYSICS3D=ON", docker_3d)
            self.assertIn("-DRADICAL_NAVMESH=ON", docker_3d)
            self.assertNotIn("-DRADICAL_PHYSICS3D=OFF", docker_3d)
            self.assertNotIn("-DRADICAL_NAVMESH=OFF", docker_3d)
            commands.clear()
            with self.assertRaisesRegex(vita.Failed, "--physics3d"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", extra=["-DRADICAL_PHYSICS3D=ON"])
            with self.assertRaisesRegex(vita.Failed, "--navmesh"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", extra=["-DRADICAL_NAVMESH=ON"])
            commands.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", lto=False)
            docker_nolto = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_VITA_LTO=OFF", docker_nolto)
            self.assertNotIn("-DRADICAL_VITA_LTO=ON", docker_nolto)
            commands.clear()
            with self.assertRaisesRegex(vita.Failed, "--no-lto"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", extra=["-DRADICAL_VITA_LTO=OFF"])
            commands.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", test_controls=True)
            docker_on = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_VITA_TEST_CONTROLS=ON", docker_on)
            self.assertNotIn("-DRADICAL_VITA_TEST_CONTROLS=OFF", docker_on)
            commands.clear()
            with self.assertRaisesRegex(vita.Failed, "test_controls"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", extra=["-DRADICAL_VITA_TEST_CONTROLS=ON"])
            commands.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", gc_time_slice_ms=0)
            docker = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_GC_INCREMENTAL=OFF", docker)
            commands.clear()
            # The GC mode is the time slice's, not a CMake option of its own.
            with self.assertRaisesRegex(vita.Failed, "--gc-time-slice-ms"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", extra=["-DRADICAL_GC_INCREMENTAL=OFF"])
            self.assertEqual(commands, [])
            self.assertIn("rm -f build/CMakeCache.txt", docker)
            self.assertIn("--label radical.game-build=DEMO00001-dn2cpp", docker)
            self.assertNotIn("docker rm -f radical-game-build-demo00001-dn2cpp ", docker)
            with self.assertRaisesRegex(vita.Failed, "-DNAME=value only"):
                vita.build(pkg, "dn2cpp", pkg.parent / "out", extra=["-DX=1;id"])

    def test_parse_effective_lto_and_build_py_flag(self):
        """parse_effective_lto reads CMake's effective RADICAL_VITA_LTO marker and build.py exposes --vita-no-lto."""
        bid = "bid123"
        out = f"line1\nRADICAL_BUILD_LTO {bid} OFF\nRADICAL_BUILD_LTO other ON\nline2\n"
        _, visible, _, _ = vita.parse_build_output(out, bid)
        self.assertEqual(visible, ["line1", "RADICAL_BUILD_LTO other ON", "line2"])
        self.assertFalse(vita.parse_effective_lto(out, bid, default=True))
        self.assertTrue(vita.parse_effective_lto(f"RADICAL_BUILD_LTO {bid} ON\n", bid, default=False))
        self.assertTrue(vita.parse_effective_lto("no marker\n", bid, default=True))

        args_default = build.parser().parse_args(["--arch", "armv7", "vpk"])
        self.assertFalse(args_default.vita_no_lto)
        self.assertFalse(args_default.vita_physics3d)
        self.assertFalse(args_default.vita_navmesh)
        args_nolto = build.parser().parse_args(["--arch", "armv7", "--vita-no-lto", "--vita-physics3d", "--vita-navmesh", "vpk"])
        self.assertTrue(args_nolto.vita_no_lto)
        self.assertTrue(args_nolto.vita_physics3d)
        self.assertTrue(args_nolto.vita_navmesh)

    def test_stale_fail_logs_cleared_and_no_misleading_hint(self):
        """vpk-failed/ is cleared at the start of each attempt, out/ stays intact on failure, and the error never
        says 'see ...build.log' unless that file was fetched from this attempt."""
        import hashlib
        d = fresh("vita-stale-fail-logs")
        pkg = d / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
        outs = {
            "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "backend": "dn2cpp", "outputs": outs}), encoding="utf-8")
        dn = fake_dn2cpp_root(d)

        out = d / "out"
        out.mkdir()
        (out / "radical_vita_game.vpk").write_bytes(b"good-vpk")
        (out / "build.log").write_text("previous-good-build-log\n", encoding="utf-8")
        fail_dir = d / "vpk-failed"
        fail_dir.mkdir()
        (fail_dir / "build.log").write_text("stale-from-earlier-attempt\n", encoding="utf-8")
        (fail_dir / "cmake.log").write_text("stale-cmake\n", encoding="utf-8")

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-stale", None)

        def fake_ssh(host, cmd, **kw):
            if ".owner" in cmd and "cat " in cmd:
                return "tok-stale\n"
            return ""

        # Case 1: remote fails without producing any log -> fail_dir cleared, out untouched, no "see ...build.log" hint.
        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", return_value=type("R", (), {"returncode": 1, "stdout": b""})()), \
                self.assertRaises(vita.Failed) as e:
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertFalse(fail_dir.exists())
        self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), b"good-vpk")
        self.assertEqual((out / "build.log").read_text(encoding="utf-8"), "previous-good-build-log\n")
        self.assertIn("no build log was produced", str(e.exception))
        self.assertNotIn("build.log", str(e.exception))

        # Case 2: cmake fails and only cmake.log is fetched -> hint names cmake.log, not build.log.
        cmake_bytes = b"CMake Error: bad option\n"
        cmake_sha = hashlib.sha256(cmake_bytes).hexdigest()

        def fake_run_cmake(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                line = f"{vita.ARTIFACT_SHA_PREFIX}tok-stale cmake.log {cmake_sha}\n"
                return type("R", (), {"returncode": 1, "stdout": line.encode("utf-8")})()
            if cmd[0] == "scp" and cmd[-2].endswith("/cmake.log"):
                Path(cmd[-1]).write_bytes(cmake_bytes)
            return type("R", (), {"returncode": 0, "stdout": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=fake_run_cmake), \
                self.assertRaises(vita.Failed) as e2:
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertIn(str(fail_dir / "cmake.log"), str(e2.exception))
        self.assertNotIn("build.log", str(e2.exception))
        self.assertEqual((fail_dir / "cmake.log").read_bytes(), cmake_bytes)
        self.assertEqual((out / "build.log").read_text(encoding="utf-8"), "previous-good-build-log\n")

    def test_deadlines_scaled_transfer_orphan_and_build_timeout(self):
        """Transfer timeouts scale with payload bytes (120 s + bytes / 64 KiB/s), orphan sweep gets 300 s,
        docker run is wrapped in remote timeout -k 30 7200 with bounded docker rm -f and matching local deadline."""
        import hashlib
        d = fresh("vita-deadlines")
        self.assertEqual(vita.transfer_timeout(0), 120)
        self.assertEqual(vita.transfer_timeout(64 * 1024 * 100), 220)
        self.assertEqual(vita.transfer_timeout(41 * 1024 * 1024), 120 + 41 * 16)

        # 1. send() passes scaled transfer timeout for upload.
        big = d / "big.bin"
        big.write_bytes(b"A" * (1024 * 1024))
        upload_timeouts = []

        def fake_ssh_send(host, cmd, stdin=None, timeout=None, **kw):
            if stdin is not None:
                upload_timeouts.append(timeout)
            return ""

        with mock.patch.object(vita, "ssh", side_effect=fake_ssh_send):
            vita.send("vita-host.example", [(big, "big.bin")], "/srv/vita-test/radical/game/DEMO00001/src")
        self.assertEqual(upload_timeouts, [vita.transfer_timeout(1024 * 1024)])

        # 2. publish_dn2cpp() passes scaled transfer timeout for upload.
        dn_timeouts = []
        d_want = vita.content_digest([(big, "big.bin")])

        def fake_ssh_dn2cpp(host, cmd, stdin=None, timeout=None, **kw):
            if stdin is not None:
                dn_timeouts.append(timeout)
                return ""
            return d_want if dn_timeouts else ""

        with mock.patch.object(vita, "ssh", side_effect=fake_ssh_dn2cpp):
            self.real_publish_dn2cpp("vita-host.example", [(big, "big.bin")])
        self.assertEqual(dn_timeouts, [vita.transfer_timeout(1024 * 1024)])

        # 3. build() uses 300 s for orphan sweep, remote timeout -k 30 7200 + bounded docker rm -f + local 7320 s,
        # and scaled scp timeout from remote artifact size.
        pkg = d / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
        outs = {
            "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "backend": "dn2cpp", "outputs": outs}), encoding="utf-8")
        dn = fake_dn2cpp_root(d)

        vpk_bytes = b"vpk"
        vpk_sha = hashlib.sha256(vpk_bytes).hexdigest()
        seen = {"orphan_timeout": None, "docker_cmd": None, "docker_timeout": None, "scp_timeout": None,
                "cleanup_rm_cmds": []}

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-dl", None)

        def fake_ssh_build(host, cmd, timeout=None, **kw):
            if "docker ps -aq" in cmd:
                seen["orphan_timeout"] = timeout
            if "wc -c" in cmd:
                return f"radical_vita_game.vpk {20 * 1024 * 1024}\n"
            if ".owner" in cmd and "cat " in cmd:
                return "tok-dl\n"
            return ""

        def fake_run_build(cmd, desc="", timeout=None, **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                seen["docker_cmd"] = cmd[-1]
                seen["docker_timeout"] = timeout
                line = f"{vita.ARTIFACT_SHA_PREFIX}tok-dl radical_vita_game.vpk {vpk_sha}\n"
                return type("R", (), {"returncode": 0, "stdout": line.encode("utf-8")})()
            if cmd[0] == "scp":
                seen["scp_timeout"] = timeout
                Path(cmd[-1]).write_bytes(vpk_bytes)
            return type("R", (), {"returncode": 0, "stdout": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh_build), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=fake_run_build):
            vita.build(pkg, dn, d / "out", app_ver="01.72")

        self.assertIn("-DRADICAL_VITA_APP_VER=01.72", seen["docker_cmd"])
        self.assertEqual(seen["orphan_timeout"], vita.SSH_ORPHAN_TIMEOUT)
        self.assertEqual(vita.SSH_ORPHAN_TIMEOUT, 300)
        self.assertIn(f"timeout -k 30 {vita.SSH_BUILD_REMOTE_TIMEOUT} docker run", seen["docker_cmd"])
        self.assertIn(f"timeout -k 10 {vita.SSH_CLEANUP_TIMEOUT} docker rm -f", seen["docker_cmd"])
        self.assertEqual(seen["docker_timeout"], vita.SSH_BUILD_TIMEOUT)
        self.assertEqual(seen["scp_timeout"], vita.transfer_timeout(20 * 1024 * 1024))

        # 4. Remote timeout exit code 124 produces a clear timeout error message and bounded follow-up docker rm -f.
        def fake_run_timeout(cmd, desc="", timeout=None, **kw):
            if cmd[0] == "ssh" and "docker rm -f" in cmd[-1] and "docker run" not in cmd[-1]:
                seen["cleanup_rm_cmds"].append((cmd[-1], timeout))
                return type("R", (), {"returncode": 0, "stdout": b""})()
            return type("R", (), {"returncode": 124, "stdout": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh_build), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=fake_run_timeout), \
                self.assertRaisesRegex(vita.Failed, "build exceeded the 2 h limit"):
            vita.build(pkg, dn, d / "out2")
        self.assertEqual(len(seen["cleanup_rm_cmds"]), 1)
        self.assertIn("timeout -k 5 20 docker rm -f", seen["cleanup_rm_cmds"][0][0])
        self.assertEqual(seen["cleanup_rm_cmds"][0][1], vita.SSH_CLEANUP_TIMEOUT)

    @staticmethod
    def _make_valid_pkg_and_dn2cpp(d, tid="DEMO00001"):
        pkg = d / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "radical-game.txt").write_text(f"title_id {tid}\ntitle Demo\n", encoding="utf-8")
        outs = {
            "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "backend": "dn2cpp", "outputs": outs}), encoding="utf-8")
        dn = fake_dn2cpp_root(d)
        return pkg, dn

    def test_standalone_refuses_fail_dir_junction_and_overlap(self):
        """Standalone <out>-failed junctions/symlinks, overlapping fail_out paths, and link entries inside fail_dir
        are refused before deleting anything; normal cleanup removes only known .log files."""
        d = fresh("vita-fail-dir-safety")
        pkg, dn = self._make_valid_pkg_and_dn2cpp(d)
        out = d / "out"
        out.mkdir()
        (out / "radical_vita_game.vpk").write_bytes(b"good-vpk")
        (out / "build.log").write_text("good-log\n", encoding="utf-8")

        # 1. Standalone <out>-failed junction pointing back at <out>.
        fail_link = d / "out-failed"
        _make_dir_link(fail_link, out)
        self.addCleanup(_remove_dir_link, fail_link)
        with mock.patch.object(vita, "remote_lock", side_effect=AssertionError("must not take lock")), \
                self.assertRaisesRegex(vita.Failed, "symlink|junction"):
            vita.build(pkg, dn, out)
        self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), b"good-vpk")
        self.assertEqual((out / "build.log").read_text(encoding="utf-8"), "good-log\n")
        _remove_dir_link(fail_link)

        # 2. Overlapping fail_out paths (same, child, parent of out or package).
        for label, bad_fail in (
            ("same-as-out", out),
            ("inside-out", out / "sub"),
            ("contains-out-and-pkg", d),
            ("same-as-pkg", pkg),
            ("inside-pkg", pkg / "sub"),
        ):
            with self.subTest(overlap=label), \
                    mock.patch.object(vita, "remote_lock", side_effect=AssertionError("must not take lock")), \
                    self.assertRaisesRegex(vita.Failed, "overlaps"):
                vita.build(pkg, dn, out, fail_out=bad_fail)
            self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), b"good-vpk")
            self.assertTrue((pkg / "provenance.json").is_file())

        # 3. Normal fail_dir cleanup removes only known .log files, leaving unrelated files intact, and refuses a
        # link planted at build.log without following or deleting its target.
        fail_dir = d / "vpk-failed"
        fail_dir.mkdir()
        (fail_dir / "build.log").write_text("stale-build\n", encoding="utf-8")
        (fail_dir / "cmake.log").write_text("stale-cmake\n", encoding="utf-8")
        (fail_dir / "keep.txt").write_text("do-not-delete\n", encoding="utf-8")

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-safe", None)

        def fake_ssh(host, cmd, **kw):
            return "tok-safe\n" if ".owner" in cmd and "cat " in cmd else ""

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", return_value=type("R", (), {"returncode": 1, "stdout": b""})()), \
                self.assertRaises(vita.Failed):
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertFalse((fail_dir / "build.log").exists())
        self.assertFalse((fail_dir / "cmake.log").exists())
        self.assertEqual((fail_dir / "keep.txt").read_text(encoding="utf-8"), "do-not-delete\n")

        # Link planted at fail_dir/build.log pointing to another folder must be refused, never followed.
        victim = d / "victim"
        victim.mkdir()
        (victim / "important.txt").write_text("precious\n", encoding="utf-8")
        log_link = fail_dir / "build.log"
        _make_dir_link(log_link, victim)
        self.addCleanup(_remove_dir_link, log_link)
        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=AssertionError("must not run build")), \
                self.assertRaisesRegex(vita.Failed, "symlink|junction"):
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertEqual((victim / "important.txt").read_text(encoding="utf-8"), "precious\n")

    def test_fail_log_cleanup_waits_for_remote_lock(self):
        """A second attempt must not clear failure logs before taking remote_lock, so it cannot erase the first
        attempt's logs while they are being fetched."""
        d = fresh("vita-fail-log-lock-order")
        pkg, dn = self._make_valid_pkg_and_dn2cpp(d)
        out = d / "out"
        fail_dir = d / "vpk-failed"
        fail_dir.mkdir()
        (fail_dir / "build.log").write_text("attempt-1-log\n", encoding="utf-8")

        # 1. Failing to acquire remote_lock must leave existing failure logs untouched.
        with mock.patch.object(vita, "remote_lock", side_effect=vita.Failed("stayed held")), \
                self.assertRaisesRegex(vita.Failed, "stayed held"):
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertEqual((fail_dir / "build.log").read_text(encoding="utf-8"), "attempt-1-log\n")

        # 2. Cleanup runs only after remote_lock yields (not before entering remote_lock).
        observed = {"before_yield": None, "inside_build": None}

        @contextlib.contextmanager
        def observing_lock(host, name, **kw):
            observed["before_yield"] = (fail_dir / "build.log").is_file()
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-order", None)

        def fake_ssh(host, cmd, **kw):
            if "docker ps -aq" in cmd:
                observed["inside_build"] = (fail_dir / "build.log").exists()
            return "tok-order\n" if ".owner" in cmd and "cat " in cmd else ""

        with mock.patch.object(vita, "remote_lock", observing_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", return_value=type("R", (), {"returncode": 1, "stdout": b""})()), \
                self.assertRaises(vita.Failed):
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertTrue(observed["before_yield"], "stale fail log was erased before remote_lock was acquired")
        self.assertFalse(observed["inside_build"], "stale fail log was not cleared after remote_lock was acquired")

    def test_scp_error_includes_stderr_and_preserves_build_failure(self):
        """scp errors include captured stderr, and failure-log download errors/timeouts preserve the original build
        failure (exit status and stage) as the primary error."""
        import hashlib
        d = fresh("vita-scp-diagnostics")
        pkg, dn = self._make_valid_pkg_and_dn2cpp(d)
        out = d / "out"
        fail_dir = d / "vpk-failed"

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-scp", None)

        def fake_ssh(host, cmd, **kw):
            return "tok-scp\n" if ".owner" in cmd and "cat " in cmd else ""

        # 1. Successful build where VPK scp fails -> includes exit code and captured stderr.
        vpk_sha = hashlib.sha256(b"vpk").hexdigest()

        def run_vpk_scp_fail(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                line = f"{vita.ARTIFACT_SHA_PREFIX}tok-scp radical_vita_game.vpk {vpk_sha}\n"
                return type("R", (), {"returncode": 0, "stdout": line.encode("utf-8"), "stderr": b""})()
            if cmd[0] == "scp":
                return type("R", (), {"returncode": 1, "stdout": b"",
                                      "stderr": b"scp: /srv/vita-test/radical/game/DEMO00001/out-tok-scp/radical_vita_game.vpk: Permission denied\n"})()
            return type("R", (), {"returncode": 0, "stdout": b"", "stderr": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=run_vpk_scp_fail), \
                self.assertRaises(vita.Failed) as e1:
            vita.build(pkg, dn, out, fail_out=fail_dir)
        self.assertIn("exit 1", str(e1.exception))
        self.assertIn("Permission denied", str(e1.exception))

        # 2. Failed ninja build where fetching build.log times out -> primary error names exit 2 & ninja, plus timeout.
        log_sha = hashlib.sha256(b"err\n").hexdigest()

        def run_fail_log_timeout(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                out_s = (
                    f"{vita.ARTIFACT_SHA_PREFIX}tok-scp build.log {log_sha}\n"
                    f"RADICAL_BUILD_STAGE tok-scp ninja\n"
                )
                return type("R", (), {"returncode": 2, "stdout": out_s.encode("utf-8"), "stderr": b""})()
            if cmd[0] == "scp":
                raise vita.Failed("scp vita-host.example:/srv/vita-test/.../build.log: timed out after 120 s")
            return type("R", (), {"returncode": 0, "stdout": b"", "stderr": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=run_fail_log_timeout), \
                self.assertRaises(vita.Failed) as e2:
            vita.build(pkg, dn, out, fail_out=fail_dir)
        msg2 = str(e2.exception)
        self.assertIn("exit 2", msg2)
        self.assertIn("ninja", msg2)
        self.assertIn("timed out after 120 s", msg2)
        self.assertLess(msg2.index("exit 2"), msg2.index("timed out after 120 s"))

        # 3. Failed cmake build where scp exits 1 with stderr -> primary error names exit 1 & cmake, plus stderr.
        def run_fail_log_scp_err(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                out_s = (
                    f"{vita.ARTIFACT_SHA_PREFIX}tok-scp cmake.log {log_sha}\n"
                    f"RADICAL_BUILD_STAGE tok-scp cmake\n"
                )
                return type("R", (), {"returncode": 1, "stdout": out_s.encode("utf-8"), "stderr": b""})()
            if cmd[0] == "scp":
                return type("R", (), {"returncode": 1, "stdout": b"",
                                      "stderr": b"ssh: connect to host vita-host.example: Connection reset by peer\n"})()
            return type("R", (), {"returncode": 0, "stdout": b"", "stderr": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=run_fail_log_scp_err), \
                self.assertRaises(vita.Failed) as e3:
            vita.build(pkg, dn, out, fail_out=fail_dir)
        msg3 = str(e3.exception)
        self.assertIn("exit 1", msg3)
        self.assertIn("cmake", msg3)
        self.assertIn("Connection reset by peer", msg3)
        self.assertNotIn("no build log was produced", msg3)

    def test_docker_hard_timeout_137_reported_as_2h_limit(self):
        """Both soft (124) and hard (137) Docker timeouts record the deadline marker and report 'build exceeded the
        2 h limit', while a non-timeout exit 137 (e.g. OOM) stays a generic exit 137 failure."""
        d = fresh("vita-docker-timeout-137")
        pkg, dn = self._make_valid_pkg_and_dn2cpp(d)
        out = d / "out"

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/srv/vita-test/radical/locks/{name}.owner", "tok-tmo", None)

        def fake_ssh(host, cmd, **kw):
            return "tok-tmo\n" if ".owner" in cmd and "cat " in cmd else ""

        # 1. Soft timeout (124) and hard timeout (137) with marker both report "build exceeded the 2 h limit".
        for rc in (124, 137):
            with self.subTest(timeout_rc=rc):
                def run_tmo(cmd, desc="", _rc=rc, **kw):
                    if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                        marker = f"RADICAL_BUILD_TIMEOUT tok-tmo {_rc}\n"
                        return type("R", (), {"returncode": _rc, "stdout": marker.encode("utf-8")})()
                    return type("R", (), {"returncode": 0, "stdout": b""})()

                with mock.patch.object(vita, "remote_lock", fake_lock), \
                        mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                        mock.patch.object(vita, "source_files", return_value=[]), \
                        mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                        mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                        mock.patch.object(vita, "_run_remote", side_effect=run_tmo), \
                        self.assertRaisesRegex(vita.Failed, "build exceeded the 2 h limit"):
                    vita.build(pkg, dn, out)

        # 2. Non-timeout exit 137 (no marker, e.g. OOM kill) reports generic exit 137, not the 2 h limit.
        def run_oom(cmd, desc="", **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                return type("R", (), {"returncode": 137, "stdout": b""})()
            return type("R", (), {"returncode": 0, "stdout": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_dn2cpp", return_value=(False, "u" * 64, "/srv/vita-test/radical/dn2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita, "_run_remote", side_effect=run_oom), \
                self.assertRaises(vita.Failed) as e_oom:
            vita.build(pkg, dn, out)
        self.assertIn("exit 137", str(e_oom.exception))
        self.assertNotIn("2 h limit", str(e_oom.exception))

        # 3. Exercise the actual remote wrapper shell snippet with GNU timeout (soft 124, hard 137, early SIGKILL 137).
        bash = _bash()
        if bash:
            has_tmo = subprocess.run([bash, "-c", "command -v timeout >/dev/null"], capture_output=True).returncode == 0
            if has_tmo:
                # Soft timeout -> 124 + marker.
                cmd124 = vita._remote_build_wrapper("sleep 10", "dummy-container", "bid1",
                                                     remote_timeout=1, kill_after=1, cleanup_timeout=1)
                r124 = subprocess.run([bash, "-c", cmd124], capture_output=True, text=True, timeout=15)
                self.assertEqual(r124.returncode, 124, r124.stdout + r124.stderr)
                self.assertIn("RADICAL_BUILD_TIMEOUT bid1 124", r124.stdout)

                # Hard timeout (ignores SIGTERM) -> 137 + marker.
                cmd137 = vita._remote_build_wrapper("bash -c 'trap \"\" TERM; sleep 10'", "dummy-container", "bid2",
                                                     remote_timeout=1, kill_after=1, cleanup_timeout=1)
                r137 = subprocess.run([bash, "-c", cmd137], capture_output=True, text=True, timeout=15)
                self.assertEqual(r137.returncode, 137, r137.stdout + r137.stderr)
                self.assertIn("RADICAL_BUILD_TIMEOUT bid2 137", r137.stdout)

                # Early SIGKILL (well before deadline) -> 137 WITHOUT marker.
                cmd_oom = vita._remote_build_wrapper("bash -c 'kill -9 $$'", "dummy-container", "bid3",
                                                      remote_timeout=30, kill_after=1, cleanup_timeout=1)
                r_oom = subprocess.run([bash, "-c", cmd_oom], capture_output=True, text=True, timeout=15)
                self.assertEqual(r_oom.returncode, 137, r_oom.stdout + r_oom.stderr)
                self.assertNotIn("RADICAL_BUILD_TIMEOUT", r_oom.stdout)


FAKE_SSH_CS = r"""
using System;
using System.Diagnostics;
using System.IO;
using System.Security.Cryptography;
using System.Threading;
static class FakeSsh {
    static int Main(string[] args) {
        string mode = Environment.GetEnvironmentVariable("FAKE_SSH_MODE") ?? "ok";
        string pidFile = Environment.GetEnvironmentVariable("FAKE_SSH_PID");
        if (!string.IsNullOrEmpty(pidFile))
            File.WriteAllText(pidFile, Process.GetCurrentProcess().Id.ToString());
        if (mode == "read_stdin") {
            Console.In.ReadToEnd();
            Console.WriteLine("STDIN_CLOSED_OK");
            return 0;
        }
        if (mode == "sleep") {
            Thread.Sleep(30000);
            return 0;
        }
        if (mode == "spawn_stderr_holder") {
            string childPidFile = Environment.GetEnvironmentVariable("FAKE_SSH_CHILD_PID");
            var psi = new ProcessStartInfo(Process.GetCurrentProcess().MainModule.FileName, "");
            psi.UseShellExecute = false;
            psi.EnvironmentVariables["FAKE_SSH_MODE"] = "sleep";
            if (!string.IsNullOrEmpty(childPidFile))
                psi.EnvironmentVariables["FAKE_SSH_PID"] = childPidFile;
            Process child = Process.Start(psi);
            if (!string.IsNullOrEmpty(childPidFile) && child != null)
                File.WriteAllText(childPidFile, child.Id.ToString());
            Console.Error.WriteLine("HOLDING_STDERR");
            Console.Error.Flush();
            Thread.Sleep(30000);
            return 0;
        }
        if (mode == "spawn_child_wait_exit") {
            string childPidFile = Environment.GetEnvironmentVariable("FAKE_SSH_CHILD_PID");
            string triggerFile = Environment.GetEnvironmentVariable("FAKE_SSH_EXIT_TRIGGER");
            var psi = new ProcessStartInfo(Process.GetCurrentProcess().MainModule.FileName, "");
            psi.UseShellExecute = false;
            psi.EnvironmentVariables["FAKE_SSH_MODE"] = "sleep";
            if (!string.IsNullOrEmpty(childPidFile))
                psi.EnvironmentVariables["FAKE_SSH_PID"] = childPidFile;
            Process child = Process.Start(psi);
            if (!string.IsNullOrEmpty(childPidFile) && child != null)
                File.WriteAllText(childPidFile, child.Id.ToString());
            for (int i = 0; i < 1500; i++) {
                if (!string.IsNullOrEmpty(triggerFile) && File.Exists(triggerFile))
                    return 0;
                Thread.Sleep(20);
            }
            return 0;
        }
        if (mode == "record_args") {
            foreach (string a in args) Console.WriteLine(a);
            return 0;
        }
        if (mode == "echo_stdin") {
            Console.Write(Console.In.ReadToEnd());
            return 0;
        }
        if (mode == "stdin_sha256") {
            using (var sha = SHA256.Create())
            using (var s = Console.OpenStandardInput()) {
                byte[] hash = sha.ComputeHash(s);
                Console.WriteLine(BitConverter.ToString(hash).Replace("-", "").ToLowerInvariant());
            }
            return 0;
        }
        if (mode == "save_tar_stdin") {
            string cmd = args.Length > 0 ? args[args.Length - 1] : "";
            if (cmd.IndexOf("tar xzf -", StringComparison.Ordinal) >= 0) {
                string outFile = Environment.GetEnvironmentVariable("FAKE_SSH_TAR_OUT");
                using (var src = Console.OpenStandardInput())
                using (var dst = File.Create(outFile))
                    src.CopyTo(dst);
            }
            return 0;
        }
        return 0;
    }
}
"""


class VitaSshHang(unittest.TestCase):
    """Real-process regression tests for the Windows ssh/scp hang (open inherited stdin, missing timeout, and
    grandchildren holding stderr open)."""

    @classmethod
    def setUpClass(cls):
        cls.dir = fresh("vita-ssh-hang")
        cls.fake_bin = cls.dir / "bin"
        cls.fake_bin.mkdir()
        if os.name == "nt":
            if not CSC.is_file():
                raise unittest.SkipTest("no csc.exe to build fake ssh.exe")
            src = cls.dir / "FakeSsh.cs"
            src.write_text(FAKE_SSH_CS, encoding="utf-8")
            csc(cls.fake_bin / "ssh.exe", src)
            shutil.copy2(cls.fake_bin / "ssh.exe", cls.fake_bin / "scp.exe")
        else:
            py = (
                f"#!{sys.executable}\n"
                "import hashlib, os, sys, time\n"
                "mode = os.environ.get('FAKE_SSH_MODE', 'ok')\n"
                "pf = os.environ.get('FAKE_SSH_PID')\n"
                "if pf:\n"
                "    open(pf, 'w').write(str(os.getpid()))\n"
                "if mode == 'read_stdin':\n"
                "    sys.stdin.read()\n"
                "    print('STDIN_CLOSED_OK')\n"
                "elif mode == 'sleep':\n"
                "    time.sleep(30)\n"
                "elif mode == 'spawn_stderr_holder':\n"
                "    import subprocess\n"
                "    cpf = os.environ.get('FAKE_SSH_CHILD_PID')\n"
                "    cenv = dict(os.environ, FAKE_SSH_MODE='sleep')\n"
                "    if cpf: cenv['FAKE_SSH_PID'] = cpf\n"
                "    child = subprocess.Popen([sys.executable, __file__], env=cenv)\n"
                "    if cpf: open(cpf, 'w').write(str(child.pid))\n"
                "    sys.stderr.write('HOLDING_STDERR\\n'); sys.stderr.flush()\n"
                "    time.sleep(30)\n"
                "elif mode == 'spawn_child_wait_exit':\n"
                "    import subprocess\n"
                "    cpf = os.environ.get('FAKE_SSH_CHILD_PID')\n"
                "    trig = os.environ.get('FAKE_SSH_EXIT_TRIGGER')\n"
                "    cenv = dict(os.environ, FAKE_SSH_MODE='sleep')\n"
                "    if cpf: cenv['FAKE_SSH_PID'] = cpf\n"
                "    child = subprocess.Popen([sys.executable, __file__], env=cenv)\n"
                "    if cpf: open(cpf, 'w').write(str(child.pid))\n"
                "    for _ in range(1500):\n"
                "        if trig and os.path.exists(trig): sys.exit(0)\n"
                "        time.sleep(0.02)\n"
                "elif mode == 'record_args':\n"
                "    for a in sys.argv[1:]: print(a)\n"
                "elif mode == 'echo_stdin':\n"
                "    sys.stdout.write(sys.stdin.read())\n"
                "elif mode == 'stdin_sha256':\n"
                "    print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())\n"
                "elif mode == 'save_tar_stdin':\n"
                "    if sys.argv and 'tar xzf -' in sys.argv[-1]:\n"
                "        open(os.environ['FAKE_SSH_TAR_OUT'], 'wb').write(sys.stdin.buffer.read())\n"
            )
            for name in ("ssh", "scp"):
                p = cls.fake_bin / name
                p.write_text(py, encoding="utf-8", newline="\n")
                p.chmod(0o755)

    def _env(self, mode, pid_file=None, child_pid_file=None, tar_out=None, exit_trigger=None):
        env = dict(os.environ, PATH=f"{self.fake_bin}{os.pathsep}{os.environ.get('PATH', '')}", FAKE_SSH_MODE=mode)
        if pid_file is not None:
            env["FAKE_SSH_PID"] = str(pid_file)
        else:
            env.pop("FAKE_SSH_PID", None)
        if child_pid_file is not None:
            env["FAKE_SSH_CHILD_PID"] = str(child_pid_file)
        else:
            env.pop("FAKE_SSH_CHILD_PID", None)
        if tar_out is not None:
            env["FAKE_SSH_TAR_OUT"] = str(tar_out)
        else:
            env.pop("FAKE_SSH_TAR_OUT", None)
        if exit_trigger is not None:
            env["FAKE_SSH_EXIT_TRIGGER"] = str(exit_trigger)
        else:
            env.pop("FAKE_SSH_EXIT_TRIGGER", None)
        return env

    @staticmethod
    def _pid_alive(pid):
        if os.name == "nt":
            import ctypes
            PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
            STILL_ACTIVE = 259
            h = ctypes.windll.kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
            if not h:
                return False
            try:
                code = ctypes.c_ulong()
                if ctypes.windll.kernel32.GetExitCodeProcess(h, ctypes.byref(code)):
                    return code.value == STILL_ACTIVE
                return False
            finally:
                ctypes.windll.kernel32.CloseHandle(h)
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False

    def test_ssh_and_scp_do_not_hang_on_open_stdin(self):
        """A fake ssh/scp that waits on open stdin finishes immediately even when the caller's stdin stays open."""
        for label, snippet in (
            ("ssh", f'import sys; sys.path.insert(0, {str(TOOLS)!r}); import vita; print(vita.ssh("vita-host.example", "cat /x").strip())'),
            ("ssh_run", f'import sys; sys.path.insert(0, {str(TOOLS)!r}); import vita; r = vita.ssh_run("vita-host.example", "docker run x", capture="stdout"); print(r.stdout.decode().strip())'),
            ("scp", f'import sys; sys.path.insert(0, {str(TOOLS)!r}); import vita; r = vita.scp("vita-host.example", "/x", "dst"); print(r.stdout.decode().strip())'),
        ):
            with self.subTest(call=label):
                p = subprocess.Popen(
                    [sys.executable, "-I", "-c", snippet],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                    env=self._env("read_stdin"),
                )
                try:
                    # Keep p.stdin OPEN while waiting: child must close ssh/scp stdin itself (DEVNULL).
                    p.wait(timeout=10)
                    out = p.stdout.read().decode("utf-8", "replace")
                    err = p.stderr.read().decode("utf-8", "replace")
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
                    self.fail(f"vita.{label} hung waiting on inherited open stdin")
                finally:
                    for pipe in (p.stdin, p.stdout, p.stderr):
                        if pipe is not None:
                            try:
                                pipe.close()
                            except OSError:
                                pass
                self.assertEqual(p.returncode, 0, out + err)
                self.assertIn("STDIN_CLOSED_OK", out)

    def test_ssh_and_scp_timeout_kills_process_and_raises_failed(self):
        """A fake ssh/scp that sleeps past the timeout returns near the timeout, kills the process, and raises Failed."""
        import time
        for label, call in (
            ("ssh", lambda: vita.ssh("vita-host.example", "sleep 30", timeout=0.5)),
            ("scp", lambda: vita.scp("vita-host.example", "/x", str(self.dir / "dst"), timeout=0.5)),
        ):
            with self.subTest(call=label):
                pid_file = self.dir / f"sleep-{label}.pid"
                if pid_file.exists():
                    pid_file.unlink()
                t0 = time.monotonic()
                with mock.patch.dict(os.environ, self._env("sleep", pid_file), clear=True), \
                        self.assertRaisesRegex(vita.Failed, "timed out after 0.5 s"):
                    call()
                elapsed = time.monotonic() - t0
                self.assertLess(elapsed, 6.0)
                if pid_file.is_file():
                    pid = int(pid_file.read_text(encoding="utf-8").strip())
                    for _ in range(20):
                        if not self._pid_alive(pid):
                            break
                        time.sleep(0.05)
                    self.assertFalse(self._pid_alive(pid), f"timed-out fake {label} process {pid} still alive")

    def test_ssh_and_scp_timeout_kills_child_holding_stderr_open(self):
        """When a fake scp/ssh spawns a child that holds stderr open past the timeout, _run_remote returns near the
        timeout and kills the whole process tree."""
        import time
        for label, call in (
            ("scp", lambda: vita.scp("vita-host.example", "/x", str(self.dir / "dst-tree"), timeout=0.5)),
            ("ssh", lambda: vita.ssh("vita-host.example", "sleep 30", timeout=0.5)),
        ):
            with self.subTest(call=label):
                pid_file = self.dir / f"tree-parent-{label}.pid"
                child_pid_file = self.dir / f"tree-child-{label}.pid"
                for pf in (pid_file, child_pid_file):
                    if pf.exists():
                        pf.unlink()
                t0 = time.monotonic()
                with mock.patch.dict(os.environ, self._env("spawn_stderr_holder", pid_file, child_pid_file), clear=True), \
                        self.assertRaisesRegex(vita.Failed, "timed out after 0.5 s"):
                    call()
                elapsed = time.monotonic() - t0
                self.assertLess(elapsed, 6.0, f"{label} hung past timeout waiting on child holding stderr open ({elapsed:.1f} s)")
                self.assertTrue(child_pid_file.is_file(), f"child process was never spawned in fake {label}")
                for role, pf in (("parent", pid_file), ("child", child_pid_file)):
                    pid = int(pf.read_text(encoding="utf-8").strip())
                    for _ in range(40):
                        if not self._pid_alive(pid):
                            break
                        time.sleep(0.05)
                    self.assertFalse(self._pid_alive(pid), f"timed-out fake {label} {role} process {pid} still alive")

    def test_ssh_scp_and_lock_options_and_tar_stdin(self):
        """Helpers pass BatchMode, ConnectTimeout, keepalives, and -n (only when stdin is None); tar-upload binary
        stdin arrives intact."""
        import hashlib
        import tarfile
        with mock.patch.dict(os.environ, self._env("record_args"), clear=True):
            args_no_stdin = vita.ssh("vita-host.example", "echo hi").splitlines()
            args_with_stdin = vita.ssh("vita-host.example", "cat", stdin=b"hello").splitlines()
            scp_args = vita.scp("vita-host.example", "/remote/a", str(self.dir / "a")).stdout.decode("utf-8").splitlines()
        for opt_pair in (("-o", "BatchMode=yes"), ("-o", "ConnectTimeout=20"),
                         ("-o", "ServerAliveInterval=15"), ("-o", "ServerAliveCountMax=3")):
            for argv in (args_no_stdin, args_with_stdin, scp_args):
                idx = argv.index(opt_pair[1])
                self.assertEqual(argv[idx - 1], opt_pair[0])
        self.assertIn("-n", args_no_stdin)
        self.assertNotIn("-n", args_with_stdin)
        self.assertNotIn("-n", scp_args)
        self.assertEqual(args_no_stdin[-2:], ["vita-host.example", "echo hi"])
        self.assertEqual(scp_args[0], "-q")
        # Text stdin piping works end-to-end.
        with mock.patch.dict(os.environ, self._env("echo_stdin"), clear=True):
            self.assertEqual(vita.ssh("vita-host.example", "cat", stdin=b"payload-123"), "payload-123")
        # Real binary gzip'd tar piped through vita.send() arrives byte-for-byte intact.
        src_dir = self.dir / "tar-src"
        src_dir.mkdir(exist_ok=True)
        payload = bytes(range(256)) * 128 + b"\r\n\x00\x1f\x8b"
        (src_dir / "data.bin").write_bytes(payload)
        files = [(src_dir / "data.bin", "data.bin")]
        tar_bytes, want_digest, _ = vita.tar_and_digest(files)
        with mock.patch.dict(os.environ, self._env("stdin_sha256"), clear=True):
            got_sha = vita.ssh("vita-host.example", "sha256sum", stdin=tar_bytes).strip()
        self.assertEqual(got_sha, hashlib.sha256(tar_bytes).hexdigest())
        received_tar = self.dir / "received.tar.gz"
        with mock.patch.dict(os.environ, self._env("save_tar_stdin", tar_out=received_tar), clear=True):
            uploaded, got_digest = vita.send("vita-host.example", files, "/srv/vita-test/radical/game/DEMO00001/src")
        self.assertTrue(uploaded)
        self.assertEqual(got_digest, want_digest)
        with tarfile.open(received_tar, "r:gz") as tf:
            self.assertEqual(tf.extractfile("data.bin").read(), payload)
        # remote_lock uses SSH_OPTS without -n and keeps stdin=PIPE.
        lock_cmd = vita.ssh_cmd("vita-host.example", "flock ...", has_stdin=True)
        self.assertEqual(lock_cmd[0], "ssh")
        for opt_pair in (("-o", "BatchMode=yes"), ("-o", "ConnectTimeout=20"),
                         ("-o", "ServerAliveInterval=15"), ("-o", "ServerAliveCountMax=3")):
            idx = lock_cmd.index(opt_pair[1])
            self.assertEqual(lock_cmd[idx - 1], opt_pair[0])
        self.assertNotIn("-n", lock_cmd)

    @staticmethod
    def _force_kill_pid(pid):
        if os.name == "nt":
            subprocess.run(["taskkill", "/F", "/PID", str(pid)],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        else:
            try:
                os.kill(pid, 9)
            except OSError:
                pass

    def test_timeout_kills_descendant_after_parent_exits_before_cleanup(self):
        """If scp/ssh exits between wait() timing out and cleanup running while a descendant keeps running,
        the Windows Job Object (or POSIX process group) still kills the descendant."""
        import time
        pid_file = self.dir / "orphan-parent.pid"
        child_pid_file = self.dir / "orphan-child.pid"
        trigger = self.dir / "orphan-exit.trigger"
        for p in (pid_file, child_pid_file, trigger):
            if p.exists():
                p.unlink()

        real_kill_tree = vita._kill_tree
        seen = {"parent_dead_before_kill": False, "child_alive_before_kill": False}

        def kill_after_parent_exits(proc, *args, **kwargs):
            # Force the parent to exit BEFORE _kill_tree runs, simulating scp exiting between timeout and cleanup.
            trigger.write_text("exit\n", encoding="utf-8")
            proc.wait(timeout=5)
            parent_pid = int(pid_file.read_text(encoding="utf-8").strip())
            child_pid = int(child_pid_file.read_text(encoding="utf-8").strip())
            for _ in range(40):
                if not self._pid_alive(parent_pid):
                    break
                time.sleep(0.02)
            seen["parent_dead_before_kill"] = not self._pid_alive(parent_pid)
            seen["child_alive_before_kill"] = self._pid_alive(child_pid)
            return real_kill_tree(proc, *args, **kwargs)

        child_pid = None
        try:
            env = self._env("spawn_child_wait_exit", pid_file, child_pid_file, exit_trigger=trigger)
            with mock.patch.dict(os.environ, env, clear=True), \
                    mock.patch.object(vita, "_kill_tree", side_effect=kill_after_parent_exits), \
                    self.assertRaisesRegex(vita.Failed, "timed out after 0.5 s"):
                vita.scp("vita-host.example", "/x", str(self.dir / "dst-orphan"), timeout=0.5)
            self.assertTrue(child_pid_file.is_file(), "descendant process was never spawned")
            child_pid = int(child_pid_file.read_text(encoding="utf-8").strip())
            self.assertTrue(seen["parent_dead_before_kill"], "parent did not exit before cleanup")
            self.assertTrue(seen["child_alive_before_kill"], "descendant was not still running when parent exited")
            for _ in range(40):
                if not self._pid_alive(child_pid):
                    break
                time.sleep(0.05)
            self.assertFalse(self._pid_alive(child_pid), f"descendant process {child_pid} survived timeout cleanup")
        finally:
            if child_pid is not None and self._pid_alive(child_pid):
                self._force_kill_pid(child_pid)

    def test_windows_job_fallback_to_taskkill(self):
        """If the Windows Job Object cannot be created, timeout cleanup falls back to taskkill /T /F."""
        import time
        if os.name != "nt":
            self.skipTest("Windows-only fallback test")
        pid_file = self.dir / "fallback-parent.pid"
        child_pid_file = self.dir / "fallback-child.pid"
        for pf in (pid_file, child_pid_file):
            if pf.exists():
                pf.unlink()
        with mock.patch.dict(os.environ, self._env("spawn_stderr_holder", pid_file, child_pid_file), clear=True), \
                mock.patch.object(vita._WinJob, "create", return_value=None), \
                self.assertRaisesRegex(vita.Failed, "timed out after 0.5 s"):
            vita.scp("vita-host.example", "/x", str(self.dir / "dst-fallback"), timeout=0.5)
        self.assertTrue(child_pid_file.is_file())
        for role, pf in (("parent", pid_file), ("child", child_pid_file)):
            pid = int(pf.read_text(encoding="utf-8").strip())
            for _ in range(40):
                if not self._pid_alive(pid):
                    break
                time.sleep(0.05)
            self.assertFalse(self._pid_alive(pid), f"fallback taskkill left {role} {pid} alive")


class VitaResult(unittest.TestCase):
    def setUp(self):
        self.d = fresh("vita-result")
        self.run = "/srv/vita-test/out/20261130-120000-i44"

    def write(self, log, report=None):
        (self.d / "radical.log").write_text(log, encoding="utf-8")
        if report is not None:
            (self.d / "icall-report.txt").write_text(report, encoding="utf-8")

    def verdict(self, rc=0, folder=None, frames=None, run_id="R1", clear_saves=False, save_error=None,
                fetch_error=None):
        return vita_result.verdict(self.d, run_id, 44, rc, self.run if folder is None else folder, frames, clear_saves,
                                   save_error, fetch_error)

    def test_pass(self):
        self.write("I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 0\n", "Frames completed: 600\n")
        self.assertIsNone(self.verdict(frames=600))
        self.assertIsNone(self.verdict())

    def test_clear_saves_needs_host_line(self):
        base = "I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 0\n"
        self.write(base)
        self.assertIsNone(self.verdict(clear_saves=False))
        self.assertIn("clear", self.verdict(clear_saves=True))
        self.write("I host     saves cleared: ux0:data/radical/Demo Game (2 files, 0 folders removed)\n" + base)
        self.assertIsNone(self.verdict(clear_saves=True))

    def test_fetch_error_fails_verdict(self):
        self.write("I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 0\n")
        self.assertIn("scp exit 1", self.verdict(fetch_error="fetching vita3k.log failed (scp exit 1)"))

    def test_saves_product(self):
        line = ("I host     persistentDataPath ux0:data/radical/Terminator 2D_ NO FATE (there); temporaryCachePath "
                "ux0:data/radical/Terminator 2D_ NO FATE/temp (there); dataPath ...")
        self.assertEqual(vita_result.saves_product(line), "Terminator 2D_ NO FATE")
        tricky = ("I host     persistentDataPath ux0:data/radical/Demo (there); Deluxe (there); temporaryCachePath "
                  "ux0:data/radical/Demo (there); Deluxe/temp (there); dataPath ux0:radical-data/demo/Data (there); "
                  "streamingAssetsPath ux0:radical-data/demo/Data/StreamingAssets (none (the game has none)); "
                  "PlayerPrefs ux0:data/radical/Demo (there); Deluxe/PlayerPrefs.txt")
        self.assertEqual(vita_result.saves_product(tricky), "Demo (there); Deluxe")
        tricky_missing = ("I host     persistentDataPath ux0:data/radical/Demo (MISSING); Deluxe (MISSING); "
                          "temporaryCachePath ux0:data/radical/Demo (MISSING); Deluxe/temp (MISSING); dataPath x")
        self.assertEqual(vita_result.saves_product(tricky_missing), "Demo (MISSING); Deluxe")
        self.assertIsNone(vita_result.saves_product(
            "I host     persistentDataPath ux0:data/radical/Demo (there); temporaryCachePath "
            "ux0:data/radical/Other/temp (there); dataPath x"))
        self.assertIsNone(vita_result.saves_product("no such line"))
        self.assertIsNone(vita_result.saves_product(
            "persistentDataPath ux0:data/radical/a/b (there); temporaryCachePath ux0:data/radical/a/b/temp (there); dataPath x"))
        self.assertIsNone(vita_result.saves_product(
            "persistentDataPath ux0:data/radical/.. (there); temporaryCachePath ux0:data/radical/../temp (there); dataPath x"))
        self.write(line + "\n")
        buf = io.StringIO()
        with mock.patch.object(sys, "stdout", buf):
            rc = vita_result.main(["--saves-product", str(self.d / "radical.log")])
        self.assertEqual(rc, 0)
        self.assertEqual(buf.getvalue().strip(), "Terminator 2D_ NO FATE")

    def test_saves_product_utf8_on_ascii_stdout(self):
        """Printing a non-ASCII product name writes UTF-8 even when stdout uses an ASCII/Windows codepage."""
        product = "Caf\u00e9 (there); \u65e5\u672c\u8a9e"
        self.write(
            f"I host     persistentDataPath ux0:data/radical/{product} (there); "
            f"temporaryCachePath ux0:data/radical/{product}/temp (there); dataPath x\n"
        )
        raw = io.BytesIO()
        wrapped = io.TextIOWrapper(raw, encoding="ascii")
        with mock.patch.object(sys, "stdout", wrapped):
            rc = vita_result.main(["--saves-product", str(self.d / "radical.log")])
        self.assertEqual(rc, 0)
        self.assertEqual(raw.getvalue().decode("utf-8").strip(), product)

    def test_vita_emu_relative_path_and_radical_lock(self):
        """Relative `bash tools/recovered/vita_emu.sh` resolves its own dir, and the client lock vita3k-<n> is taken
        through Radical's own tools/vita-console/lock.py (no other checkout is needed)."""
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        repo = TOOLS.parents[1]
        fake_bin = self.d / "bin"
        fake_bin.mkdir()
        (fake_bin / "python").write_text("#!/bin/sh\nprintf '%s\\n' \"$@\"\n", encoding="utf-8", newline="\n")
        vpk = self.d / "dummy.vpk"
        vpk.write_bytes(b"PK")
        out = self.d / "out"
        env = dict(os.environ)
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'case "$(command -v python)" in "$FAKE_BIN"/*) ;; *) echo "python not intercepted: $(command -v python)" >&2; exit 99 ;; esac\n'
            'bash tools/recovered/vita_emu.sh --vpk "$2" --out "$3" --clear-saves\n'
        )
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(vpk), str(out)],
                           cwd=str(repo), env=env, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        lines = r.stdout.splitlines()
        # python -I <radical>/tools/vita-console/lock.py run vita3k-44 "radical: vita game run" --wait 1800 -- bash ...
        self.assertEqual(lines[0], "-I")
        self.assertTrue(lines[1].endswith("/tools/vita-console/lock.py"), lines[1])
        self.assertEqual(lines[2:5], ["run", "vita3k-44", "radical: vita game run"])
        self.assertIn("--inner", lines)
        inner_idx = lines.index("--inner")
        script_arg = lines[inner_idx - 1]
        self.assertTrue(script_arg.endswith("/tools/recovered/vita_emu.sh"), script_arg)
        # Absolute either way: Git Bash may resolve it as /c/... or C:/... depending on the bash found.
        self.assertRegex(script_arg, r"^(/|[A-Za-z]:/)", script_arg)
        # A game run takes no engine-probe options.
        r = subprocess.run([bash, "-c", wrapper.replace("--clear-saves", "--data t2d"), "_", str(fake_bin), str(vpk),
                            str(out)], cwd=str(repo), env=env, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 2, r.stderr + r.stdout)
        self.assertIn("--probes", r.stderr)

    def _run_vita_emu_inner(self, tag, product_line, create_save=None, check_mode="normal", tar_mode="normal",
                            scp_mode="normal"):
        """Helper to run tools/recovered/vita_emu.sh --inner with mocked ssh/scp under a single-session flock."""
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        repo = TOOLS.parents[1]
        case_dir = self.d / tag
        case_dir.mkdir(parents=True)
        vpk = case_dir / "demo.vpk"
        key, val = b"TITLE_ID\0", b"DEMO00001\0"
        sfo = (struct.pack("<4sIIII", b"\0PSF", 0x00000101, 36, 36 + len(key), 1)
               + struct.pack("<HHIII", 0, 0x0204, len(val), len(val), 0) + key + val)
        with zipfile.ZipFile(vpk, "w") as z:
            z.writestr("sce_sys/param.sfo", sfo)
            z.writestr("radical-game.txt", "data ux0:radical-data/demo/Data\n")

        remote_run = case_dir / "remote_run"
        (remote_run / "ux0-data" / "radical" / "Other Game").mkdir(parents=True)
        (remote_run / "ux0-data" / "radical" / "Other Game" / "secret.dat").write_bytes(b"other")
        if create_save is not None:
            (remote_run / "ux0-data" / "radical" / create_save).mkdir(parents=True)
            (remote_run / "ux0-data" / "radical" / create_save / "save.dat").write_bytes(b"mine")
        game_out = remote_run / "ux0-data" / "radical-game" / "DEMO00001"
        game_out.mkdir(parents=True)

        fake_bin = case_dir / "bin_inner"
        fake_bin.mkdir()
        ssh_log = case_dir / "ssh.log"
        runcfg_log = case_dir / "run.txt"
        staged_dir = case_dir / "staged_tar"
        staged_dir.mkdir()
        run_folder = "/srv/vita-test/out/20261201-120000-i44"
        product_log_file = case_dir / "product_line.txt"
        product_log_file.write_text(product_line, encoding="utf-8", newline="\n")
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            'shift\n'
            f"printf '%s\\n---\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            'case "$*" in\n'
            '  *vita3k-inst-*docker*run*)\n'
            f"    tar -C '{staged_dir.as_posix()}' -xf -\n"
            f"    cp '{(staged_dir / 'meta' / 'run.txt').as_posix()}' '{runcfg_log.as_posix()}'\n"
            f"    RID=$(sed -n 's/^env RADICAL_RUN_ID=//p' '{runcfg_log.as_posix()}')\n"
            f"    {{\n"
            f"      printf 'I host     saves cleared: ux0:data/radical/Demo Game (0 files, 0 folders removed)\\n'\n"
            f"      cat '{product_log_file.as_posix()}'\n"
            f"      printf 'I host     env RADICAL_RUN_ID=%s\\nI host     RESULT exit 0\\n' \"$RID\"\n"
            f"    }} > '{(game_out / 'radical.log').as_posix()}'\n"
            f"    printf 'Frames completed: 10\\n' > '{(game_out / 'icall-report.txt').as_posix()}'\n"
            f'    echo "== {run_folder}"\n'
            '    echo "== LOG PRESENT"\n'
            '    echo "== DATA PRESENT"\n'
            '    ;;\n'
            '  *"echo PRESENT; else echo ABSENT"*)\n'
            f'    if [ "{check_mode}" = "drop" ]; then cat >/dev/null; exit 255; fi\n'
            '    p=$(cat)\n'
            f"    if [ -d '{(remote_run / 'ux0-data' / 'radical').as_posix()}'/\"$p\" ]; then echo PRESENT; else echo ABSENT; fi\n"
            '    ;;\n'
            '  *"tar -C "*"/ux0-data/radical"*)\n'
            f'    if [ "{tar_mode}" = "fail" ]; then cat >/dev/null; exit 255; fi\n'
            '    p=$(cat)\n'
            f"    tar -C '{(remote_run / 'ux0-data' / 'radical').as_posix()}' -cf - -- \"$p\"\n"
            '    ;;\n'
            'esac\n',
            encoding="utf-8",
            newline="\n",
        )
        (fake_bin / "scp").write_text(
            "#!/bin/sh\n"
            'for a in "$@"; do last="$a"; done\n'
            f'if [ "{scp_mode}" = "fail-log" ] && echo "$*" | grep -q "vita3k.log"; then exit 1; fi\n'
            f'if [ "{scp_mode}" = "fail-data" ] && echo "$*" | grep -q "radical-game/DEMO00001"; then exit 1; fi\n'
            'case "$*" in\n'
            '  *"/ux0-data/radical-game/DEMO00001/."*|*"/ux0-data/radical-game/DEMO00001/*"*)\n'
            f"    cp -r '{game_out.as_posix()}'/* \"$last\"/\n"
            '    ;;\n'
            '  *"/vita3k.log"*)\n'
            '    printf "ok\\n" > "$last/vita3k.log"\n'
            '    ;;\n'
            'esac\n',
            encoding="utf-8",
            newline="\n",
        )
        out = case_dir / "out_inner"
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'case "$(command -v ssh)" in "$FAKE_BIN"/*) ;; *) echo "ssh not intercepted" >&2; exit 99 ;; esac\n'
            'bash tools/recovered/vita_emu.sh --inner --vpk "$2" --out "$3" --frames 10 --clear-saves\n'
        )
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(vpk), str(out)],
                           cwd=str(repo), stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           encoding="utf-8", errors="replace", check=False)
        return r, out / "20261201-120000-i44", runcfg_log, ssh_log

    def test_vita_emu_inner_clear_saves_and_scoped_save_fetch(self):
        """--clear-saves writes `clear_saves 1` into run.txt (never `rm -rf ux0-data/radical`), holds both remote
        instance + title locks in one ssh session, sweeps by label before and after wait $DPID, uses bounded
        EEXIST-only RUN_DIR creation, and fetches only the game's own save folder."""
        product = "Demo (there); Deluxe"
        pline = (
            f"I host     persistentDataPath ux0:data/radical/{product} (there); "
            f"temporaryCachePath ux0:data/radical/{product}/temp (there); "
            f"dataPath ux0:radical-data/demo/Data (there); "
            f"streamingAssetsPath ux0:radical-data/demo/Data/StreamingAssets (none (the game has none)); "
            f"PlayerPrefs ux0:data/radical/{product}/PlayerPrefs.txt\n"
        )
        r, dest, runcfg_log, ssh_log = self._run_vita_emu_inner("scoped", pline, create_save=product)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("PASS:", r.stdout)
        runcfg = runcfg_log.read_text(encoding="utf-8")
        self.assertIn("clear_saves 1\n", runcfg)
        ssh_cmds = ssh_log.read_text(encoding="utf-8")
        self.assertNotRegex(ssh_cmds, r"rm -rf /srv/vita-test/inst/44/ux0-data/radical(?![-A-Za-z0-9_])")
        self.assertIn("vita3k-inst-$N.lock", ssh_cmds)
        self.assertIn("app-$TITLE.lock", ssh_cmds)
        self.assertIn('--label "$RUN_LABEL"', ssh_cmds)
        self.assertIn("FileExistsError", ssh_cmds)
        self.assertNotIn("while ! mkdir", ssh_cmds)
        # Sweep by label appears before wait "$DPID", after wait "$DPID" inside cleanup_remote, and after wait in main.
        self.assertGreaterEqual(ssh_cmds.count('--filter "label=$RUN_LABEL"'), 3)
        self.assertNotIn('docker rm -f "$NAME"', ssh_cmds)
        self.assertNotIn("docker rm -f vita3k-44", ssh_cmds)
        self.assertEqual((dest / "saves" / product / "save.dat").read_bytes(), b"mine")
        self.assertFalse((dest / "saves" / "Other Game").exists())

    def test_vita_emu_does_not_swallow_scp_errors(self):
        """scp errors for vita3k.log or game output fail the run loudly instead of being swallowed."""
        pline = (
            "I host     persistentDataPath ux0:data/radical/Demo (there); "
            "temporaryCachePath ux0:data/radical/Demo/temp (there); dataPath x\n"
        )
        r, _, _, _ = self._run_vita_emu_inner("scp_fail_log", pline, create_save="Demo", scp_mode="fail-log")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("FAIL:", r.stdout)
        self.assertIn("vita3k.log", r.stdout)

        r, _, _, _ = self._run_vita_emu_inner("scp_fail_data", pline, create_save="Demo", scp_mode="fail-data")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("FAIL:", r.stdout)
        self.assertIn("radical-game/DEMO00001", r.stdout)

    def test_vita_emu_refuses_instance_zero(self):
        """--instance 0 uses Vita3K's shared default config and container name 'vita3k', so vita_emu.sh refuses it."""
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        repo = TOOLS.parents[1]
        vpk = self.d / "zero.vpk"
        vpk.write_bytes(b"PK")
        r = subprocess.run(
            [bash, str(repo / "tools" / "recovered" / "vita_emu.sh"),
             "--vpk", str(vpk), "--out", str(self.d / "out_zero"), "--instance", "0"],
            cwd=str(repo), capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("instance 0", r.stderr)

    def test_vita_emu_save_collection_edge_cases(self):
        """Save collection handles non-ASCII product names, skips cleanly when absent or unknown, and fails loudly
        on SSH connection drop during folder check or failed tar transfer (without leaving partial saves)."""
        non_ascii = "Caf\u00e9"
        pline_utf8 = (
            f"I host     persistentDataPath ux0:data/radical/{non_ascii} (there); "
            f"temporaryCachePath ux0:data/radical/{non_ascii}/temp (there); dataPath x\n"
        )
        r, dest, _, _ = self._run_vita_emu_inner("utf8", pline_utf8, create_save=non_ascii)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("PASS:", r.stdout)
        self.assertEqual((dest / "saves" / non_ascii / "save.dat").read_bytes(), b"mine")

        r, dest, _, _ = self._run_vita_emu_inner("absent", pline_utf8, create_save=None)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("PASS:", r.stdout)
        self.assertFalse((dest / "saves").exists())

        r, dest, _, _ = self._run_vita_emu_inner("unknown", "", create_save=None)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("PASS:", r.stdout)
        self.assertFalse((dest / "saves").exists())

        r, dest, _, _ = self._run_vita_emu_inner("check_drop", pline_utf8, create_save=non_ascii, check_mode="drop")
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn("PASS:", r.stdout)
        self.assertIn("FAIL:", r.stdout)
        self.assertIn("checking saves", r.stdout)

        r, dest, _, _ = self._run_vita_emu_inner("tar_fail", pline_utf8, create_save=non_ascii, tar_mode="fail")
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn("PASS:", r.stdout)
        self.assertIn("FAIL:", r.stdout)
        self.assertIn("transferring saves", r.stdout)
        self.assertFalse((dest / "saves").exists())
        self.assertEqual(list(dest.glob(".saves.tmp.*")), [])

    def test_refusals(self):
        self.write("I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 0\n", "Frames completed: 599\n")
        self.assertIn("exited 3", self.verdict(rc=3))
        self.assertIn("no results folder", self.verdict(folder=""))
        self.assertIn("not a folder of instance 44", self.verdict(folder="/srv/vita-test/out/20261130-120000-i45"))
        self.assertIn("not this run's", self.verdict(run_id="R2"))
        self.assertIn("599 frames completed, not 600", self.verdict(frames=600))
        self.write("I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 1\n")
        self.assertIn("RESULT exit 1", self.verdict())
        self.write("I host     env RADICAL_RUN_ID=R1\nE native   abort()\n")
        self.assertIn("no RESULT line", self.verdict())
        self.write("I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 0\n")
        (self.d / "icall-report.txt").unlink()
        self.assertIn("no frames completed", self.verdict(frames=10))
        (self.d / "radical.log").unlink()
        self.assertIn("no radical.log", self.verdict())

    def test_older_run_id_prefix(self):
        """A run ID that only starts like this run's is another run's."""
        self.write("I host     env RADICAL_RUN_ID=R12\nI host     RESULT exit 0\n")
        self.assertIn("not this run's", self.verdict(run_id="R1"))


class VitaDn2Cpp(unittest.TestCase):
    """Clean-room dn2cpp backend in tools/recovered/vita.py and build.py."""

    def setUp(self):
        self.d = fresh("vita-dn2cpp-unit")

    def _make_dn2cpp_root(self):
        return fake_dn2cpp_root(self.d)

    def _make_dn2cpp_package(self, include_il2cpp_data=False, backend="dn2cpp"):
        pkg = self.d / f"pkg-{backend}-{int(include_il2cpp_data)}"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "generated.cpp").write_text("// gen\n", encoding="utf-8")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\ndata ux0:data/demo\n", encoding="utf-8")
        outs = {
            "cpp/generated.cpp": vita.sha256(pkg / "cpp" / "generated.cpp"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        if include_il2cpp_data:
            (pkg / "il2cpp_data" / "Metadata").mkdir(parents=True)
            (pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat").write_bytes(b"META")
            outs["il2cpp_data/Metadata/global-metadata.dat"] = vita.sha256(
                pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat"
            )
        rec = {"format": 1, "stage": "package", "backend": backend, "outputs": outs}
        (pkg / vita.PROVENANCE).write_text(json.dumps(rec), encoding="utf-8")
        return pkg

    def test_dn2cpp_files_and_package_validation(self):
        dn = self._make_dn2cpp_root()
        files = vita.dn2cpp_files(dn)
        names = [name for _, name in files]
        self.assertIn("runtime/core/dn2cpp.h", names)
        self.assertIn("third_party/bdwgc-upstream/extra/gc.c", names)
        self.assertIn("third_party/zlib/inflate.c", names)
        self.assertIn("third_party/zlib/zlib.h", names)
        self.assertEqual([name for _, name in vita.dn2cpp_files(dn, vita.DN2CPP_PC_PARTS)],
                         ["runtime/core/dn2cpp.h", "third_party/bdwgc-upstream/extra/gc.c"])

        pkg = self._make_dn2cpp_package()
        pfiles, pdigest = vita.package_files(pkg, backend="dn2cpp")
        self.assertEqual([n for _, n in pfiles], ["cpp/generated.cpp", "radical-game.txt"])
        self.assertEqual(len(pdigest), 64)

        # Mismatched backend refused
        with self.assertRaises(vita.Failed):
            vita.package_files(pkg, backend="il2cpp")

        # dn2cpp package containing Unity il2cpp_data refused
        bad_pkg = self._make_dn2cpp_package(include_il2cpp_data=True)
        with self.assertRaises(vita.Failed) as ctx:
            vita.package_files(bad_pkg, backend="dn2cpp")
        self.assertIn("il2cpp_data", str(ctx.exception))

    def _git(self, root, *args):
        subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True)

    def _make_pinned_repo(self):
        """A git checkout standing in for dn2cpp: (root, base commit, patch file). The patch edits one file and adds
        another, as Radical's does."""
        root = self._make_dn2cpp_root()

        def writable(func, path, _exc):  # git writes its objects read-only, which Windows won't delete
            os.chmod(path, stat.S_IWRITE)
            func(path)
        self.addCleanup(shutil.rmtree, root, onexc=writable)
        self._git(root, "init", "-q")
        self._git(root, "config", "core.autocrlf", "false")
        (root / ".gitignore").write_text("bin/\n", encoding="utf-8")
        self._git(root, "add", "-A")
        self._git(root, "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "base")
        base = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"], check=True, capture_output=True,
                              text=True).stdout.strip()
        (root / "runtime" / "core" / "dn2cpp.h").write_text("// runtime, patched\n", encoding="utf-8")
        (root / "runtime" / "core" / "added.cpp").write_text("// added by the patch\n", encoding="utf-8")
        self._git(root, "add", "-N", "runtime/core/added.cpp")
        patch = self.d / "radical.patch"
        patch.write_bytes(subprocess.run(["git", "-C", str(root), "diff"], check=True, capture_output=True).stdout)
        self._git(root, "reset", "-q")
        return root, base, patch

    def test_dn2cpp_source_pins_base_and_patch(self):
        root, base, patch = self._make_pinned_repo()
        src = vita.dn2cpp_source(root, base=base, patch=patch)
        self.assertTrue(src["pinned"])
        self.assertEqual(src["base"], base)
        self.assertEqual(src["patch"], vita.sha256(patch))
        # Ignored build output doesn't count.
        (root / "bin").mkdir()
        (root / "bin" / "x.o").write_bytes(b"obj")
        self.assertEqual(vita.dn2cpp_source(root, base=base, patch=patch), src)
        # The checkout's own index is left alone: the untracked file the patch adds stays untracked.
        st = subprocess.run(["git", "-C", str(root), "status", "--porcelain"], check=True, capture_output=True,
                            text=True).stdout
        self.assertIn("?? runtime/core/added.cpp", st)

    def test_dn2cpp_source_refuses_other_checkouts(self):
        root, base, patch = self._make_pinned_repo()
        env = {k: v for k, v in os.environ.items() if k != "RADICAL_DN2CPP_UNPINNED"}
        # An edit the patch doesn't have (the checkout starts pinned).
        h = root / "runtime" / "core" / "dn2cpp.h"
        h.write_text("// runtime, patched, and edited\n", encoding="utf-8")
        with mock.patch.dict(os.environ, env, clear=True):
            with self.assertRaises(vita.Failed) as ctx:
                vita.dn2cpp_source(root, base=base, patch=patch)
            self.assertIn("runtime/core/dn2cpp.h", str(ctx.exception))
            self.assertIn("RADICAL_DN2CPP_UNPINNED", str(ctx.exception))
            # Unpatched: the base alone (what a fresh worktree's work/dn2cpp is).
            self._git(root, "checkout", "-q", "--", ".")
            (root / "runtime" / "core" / "added.cpp").unlink()
            with self.assertRaises(vita.Failed) as ctx:
                vita.dn2cpp_source(root, base=base, patch=patch)
            self.assertIn("2 file(s) differ", str(ctx.exception))
            # Another patch.
            other = self.d / "other.patch"
            other.write_bytes(patch.read_bytes().replace(b"patched", b"repatched"))
            subprocess.run(["git", "-C", str(root), "apply", str(patch)], check=True)
            with self.assertRaises(vita.Failed):
                vita.dn2cpp_source(root, base=base, patch=other)
            # Another base commit.
            with self.assertRaises(vita.Failed) as ctx:
                vita.dn2cpp_source(root, base="0" * 40, patch=patch)
        # Unpinned on request, and recorded as such.
        h.write_text("// work in progress on the patch\n", encoding="utf-8")
        with mock.patch.dict(os.environ, {**env, "RADICAL_DN2CPP_UNPINNED": "1"}, clear=True):
            src = vita.dn2cpp_source(root, base=base, patch=patch)
        self.assertFalse(src["pinned"])

    def test_vita_build_dn2cpp_refuses_unpinned_checkout_before_the_lock(self):
        dn = self._make_dn2cpp_root()  # not a git checkout at all
        pkg = self._make_dn2cpp_package()
        locks = []

        @contextlib.contextmanager
        def fake_lock(host, name, wait=vita.LOCK_WAIT):
            locks.append(name)
            yield None

        env = {k: v for k, v in os.environ.items() if k != "RADICAL_DN2CPP_UNPINNED"}
        with mock.patch.dict(os.environ, env, clear=True), mock.patch.object(vita, "remote_lock", fake_lock):
            with self.assertRaises(vita.Failed):
                vita.build(pkg, dn, self.d / "out")
        self.assertEqual(locks, [])

    def test_armv7_builds_with_dn2cpp_only(self):
        """dn2cpp is the PS Vita's only AOT backend and its default; il2cpp stays PC's default."""
        self.assertEqual(build.default_backend("armv7"), "dn2cpp")
        self.assertEqual(build.default_backend("x64"), "il2cpp")
        with self.assertRaises(SystemExit) as e:
            build.main(["--arch", "armv7", "--backend", "il2cpp", "link"])
        self.assertIn("retired", str(e.exception))
        a = type("A", (), {"arch": "armv7", "config": "Release", "recovered": [], "game": None, "backend": None})()
        p = build.Paths(a)
        self.assertEqual((p.backend, p.dn2cpp_backend), ("dn2cpp", True))
        self.assertTrue(str(p.package).replace("\\", "/").endswith("recovered-build/armv7-dn2cpp"), p.package)

    def test_vita_build_dn2cpp_passes_backend_and_skips_unity(self):
        dn = self._make_dn2cpp_root()
        pkg = self._make_dn2cpp_package()
        out = self.d / "out"
        seen = {"locks": [], "docker": []}

        @contextlib.contextmanager
        def fake_lock(host, name, wait=vita.LOCK_WAIT):
            seen["locks"].append(name)
            yield vita._Lock(f"{vita.remote_base()}/locks/{name}.owner", "tok123", None)

        def fake_ssh_run(host, cmd, stdin=None, capture=True, timeout=vita.SSH_SHORT_TIMEOUT):
            if "docker run" in cmd:
                seen["docker"].append(cmd)
                vpk_sha = vita.sha256(pkg / "radical-game.txt")
                stdout = f"{vita.ARTIFACT_SHA_PREFIX}tok123 radical_vita_game.vpk {vpk_sha}\n".encode("utf-8")
                return subprocess.CompletedProcess(["ssh"], 0, stdout, b"")
            return subprocess.CompletedProcess(["ssh"], 0, b"tok123\n", b"")

        def fake_scp(host, remote_path, dst, timeout=vita.SSH_TRANSFER_TIMEOUT):
            shutil.copy2(pkg / "radical-game.txt", dst)
            return subprocess.CompletedProcess(["scp"], 0, b"", b"")

        source = {"base": "b" * 40, "patch": "c" * 64, "tree": "d" * 40, "pinned": True}
        with mock.patch.object(vita, "remote_lock", fake_lock), \
             mock.patch.object(vita, "ssh", lambda *a, **kw: ""), \
             mock.patch.object(vita, "ssh_run", fake_ssh_run), \
             mock.patch.object(vita, "scp", fake_scp), \
             mock.patch.object(vita, "verify_remote_lock", lambda *a, **kw: None), \
             mock.patch.object(vita, "dn2cpp_source", lambda root: dict(source)), \
             mock.patch.object(vita, "publish_dn2cpp", lambda h, fl: (False, "e" * 64, "/srv/vita-test/radical/dn2cpp-v2-eeeeeeeeeeeeeeee")), \
             mock.patch.object(vita, "send", lambda *a, **kw: (False, "f" * 64)), \
             mock.patch.object(vita, "source_files", lambda: [(pkg / "radical-game.txt", "CMakeLists.txt")]):
            used = vita.build(pkg, dn, out)

        self.assertEqual(seen["locks"], ["game-DEMO00001-dn2cpp"])
        self.assertEqual(used["backend"], "dn2cpp")
        # The record names the pinned source and the files the build host had, not the files alone.
        self.assertEqual(used["dn2cpp"], vita.dn2cpp_fingerprint(source, "e" * 64))
        self.assertNotEqual(used["dn2cpp"], vita.dn2cpp_fingerprint({**source, "pinned": False}, "e" * 64))
        self.assertEqual(used["dn2cpp_source"], {**source, "files": "e" * 64})
        self.assertNotIn("libil2cpp", used)
        self.assertEqual(len(seen["docker"]), 1)
        cmd = seen["docker"][0]
        self.assertIn("-DRADICAL_AOT_BACKEND=dn2cpp", cmd)
        self.assertIn("-DDN2CPP_ROOT=/w/dn2cpp-v2-eeeeeeeeeeeeeeee", cmd)
        self.assertNotIn("-DUNITY_IL2CPP", cmd)

    def test_dn2cpp_transpiler_provenance_tracks_runtime_and_corelib(self):
        import build as build_mod

        dn = self.d / "dn2cpp-prov"
        (dn / "src" / "Dn2Cpp.Transpiler").mkdir(parents=True)
        (dn / "src" / "Dn2Cpp.Transpiler" / "Dn2Cpp.Transpiler.csproj").write_text("<Project/>\n", encoding="utf-8")
        (dn / "src" / "Dn2Cpp.Transpiler" / "Main.cs").write_text("// t\n", encoding="utf-8")
        (dn / "src" / "Dn2Cpp.Runtime").mkdir(parents=True)
        (dn / "src" / "Dn2Cpp.Runtime" / "Dn2Cpp.Runtime.csproj").write_text("<Project/>\n", encoding="utf-8")
        rt_cs = dn / "src" / "Dn2Cpp.Runtime" / "Helpers.cs"
        rt_cs.write_text("// rt v1\n", encoding="utf-8")

        proj_dir = self.d / "rad-proj"
        proj_dir.mkdir(parents=True)
        proj = proj_dir / "RadicalDn2Cpp.csproj"
        proj.write_text("<Project><PropertyGroup><TargetFramework>net11.0</TargetFramework></PropertyGroup></Project>\n",
                        encoding="utf-8")
        (proj_dir / "Program.cs").write_text("// p\n", encoding="utf-8")

        dotnet_root = self.d / "dotnet"
        fw_dir = dotnet_root / "shared" / "Microsoft.NETCore.App" / "11.0.0-rc.3"
        fw_dir.mkdir(parents=True)
        dotnet_exe = dotnet_root / "dotnet.exe"
        dotnet_exe.write_bytes(b"EXE")
        corelib = fw_dir / "System.Private.CoreLib.dll"
        corelib.write_bytes(b"CORELIB_V1")

        fake_p = type("P", (), {"dn2cpp": dn, "dn2cpp_project": proj, "dotnet": dotnet_exe})()
        source = {"base": "b" * 40, "patch": "c" * 64, "tree": "d" * 40, "pinned": True}
        pin = mock.patch.object(vita, "dn2cpp_source", lambda root: dict(source))
        pin.start()
        self.addCleanup(pin.stop)
        d1 = build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"]

        # A package can be compiled in a fresh worktree, or one with other SDK builds.
        for project in (proj_dir, dn / "src" / "Dn2Cpp.Transpiler", dn / "src" / "Dn2Cpp.Runtime"):
            for output in ("obj/Release/net11.0/AssemblyInfo.cs", "obj/Debug/GlobalUsings.g.cs", "bin/Debug/Temp.csproj"):
                generated = project / output
                generated.parent.mkdir(parents=True, exist_ok=True)
                generated.write_text("generated", encoding="utf-8")
        self.assertEqual(build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"], d1)

        # Only SDK output roots are excluded. Nested sources and project files are inputs.
        nested = proj_dir / "src" / "obj" / "Helper.cs"
        for path in (nested, proj_dir / "Extra.csproj", fw_dir / "bin" / "Other.dll"):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"input")
            self.assertNotEqual(build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"], d1)
            path.unlink()

        # Another dn2cpp source (another patch, or an unpinned checkout) invalidates the transpiler digest.
        source["patch"] = "e" * 64
        self.assertNotEqual(build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"], d1)
        source["patch"] = "c" * 64
        self.assertEqual(build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"], d1)

        # Changing Dn2Cpp.Runtime invalidates the transpiler digest.
        rt_cs.write_text("// rt v2\n", encoding="utf-8")
        d2 = build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"]
        self.assertNotEqual(d1, d2)

        # Changing System.Private.CoreLib.dll invalidates the transpiler digest.
        corelib.write_bytes(b"CORELIB_V2")
        d3 = build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"]
        self.assertNotEqual(d2, d3)

        # SemVer ordering: stable 11.0.0 must be selected over prerelease 11.0.0-rc.3.
        stable_dir = dotnet_root / "shared" / "Microsoft.NETCore.App" / "11.0.0"
        stable_dir.mkdir(parents=True)
        (stable_dir / "System.Private.CoreLib.dll").write_bytes(b"CORELIB_STABLE")
        selected = build_mod.dotnet_framework_dir(dotnet_exe, target_major=11)
        self.assertEqual(selected.name, "11.0.0")
        d4 = build_mod.toolchain(fake_p, ("dn2cpp_transpiler",))["dn2cpp_transpiler"]
        self.assertNotEqual(d3, d4)

        # Closure missing check accepts BCL references and refuses missing Unity/game dependencies.
        build_mod.check_dn2cpp_closure_missing("Assembly-CSharp\nmissing mscorlib\nmissing System.Core\nmissing netstandard\n")
        with self.assertRaises(build_mod.Refused) as ctx:
            build_mod.check_dn2cpp_closure_missing("Assembly-CSharp\nmissing mscorlib\nmissing UnityEngine.AudioModule\n")
        self.assertIn("UnityEngine.AudioModule", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
