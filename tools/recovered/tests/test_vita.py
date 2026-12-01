"""Tests for the package stage on both targets and the Vita target's build and run checks, on synthetic inputs only
(nothing is built, sent or run; ssh and docker are replaced).

    python -I -m unittest discover -s tools/recovered/tests -v

- The PC (x64) package stage on a synthetic chain: it writes its record and build-info.json, whose provenance names
  every stage before package (a regression test: the vpk stage made the chain include package's own record).
- The armv7 package stage copies exactly the files the il2cpp record lists: a cpp/extra.cpp planted in il2cpp's
  output is not packaged. vita.package_files sends exactly the package record's files and refuses a package that
  holds any other (cpp/extra.cpp planted there), a changed file, and a title ID that isn't one.
- vita.unity_digest keys on content: a same-size edit changes it. Every build passes the heap and optimization
  values, defaults too, from a fresh CMake cache; a bad --opt or CMake option is refused.
- The vpk stage checks its settings (--vita-gc-time-slice-ms, the heap, --opt) before it removes the last VPK: a bad one
  leaves that VPK and its record as they were.
- vita_result.verdict: a run passes only with this run's results folder, this run's radical.log (its run ID), a last
  "RESULT exit 0" and, with --frames, that many completed frames.

Everything is written under work/tests/recovered.
"""

import contextlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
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
from helpers import CSC, csc, fresh  # noqa: E402

TC = {"rewind": "r", "signatures": "s", "engine": "e", "cecil": "c", "driver": "d", "csc": "k",
      "unitylinker": "u", "linker_descriptors": "ld", "il2cpp": "i", "unity_libraries": "l", "player": "p",
      "libil2cpp": "x", "radical_sources": "y"}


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
        self.a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                                "unity": str(self.unity)})()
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
        outs = (["cpp/Game.cpp", "cpp/Game_CodeGen.c", "Data/Metadata/global-metadata.dat",
                 "Data/Resources/mscorlib.dll-resources.dat"] if p.vita else list(b.IL2CPP_OUTPUTS))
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
        self.assertEqual(sorted(f.name for f in (pkg / "cpp").iterdir()), ["Game.cpp", "Game_CodeGen.c"])
        cfg = (pkg / "radical-game.txt").read_text(encoding="utf-8")
        self.assertIn("platform WindowsPlayer\n", cfg)
        self.assertIn("texture_pack ux0:radical-data/demo/texture-pack/manifest.bin\n", cfg)
        files, digest = vita.package_files(pkg)
        self.assertEqual([n for _, n in files], ["cpp/Game.cpp", "cpp/Game_CodeGen.c",
                                                 "il2cpp_data/Metadata/global-metadata.dat",
                                                 "il2cpp_data/Resources/mscorlib.dll-resources.dat",
                                                 "radical-game.txt"])
        self.assertEqual(vita.title_id(pkg), "DEMO00001")
        # vpk/ (the vpk stage's own output) is not the package's.
        (pkg / "vpk").mkdir()
        (pkg / "vpk" / "radical_vita_game.vpk").write_bytes(b"vpk")
        self.assertEqual(vita.package_files(pkg)[1], digest)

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

        for gc, heap, opt in ((101, None, None), (-1, None, None), (None, 8, None), (None, None, "O2")):
            a = type("A", (), dict(vars(self.a), vita_gc_time_slice_ms=gc, vita_heap_mb=heap, vita_opt=opt,
                                   vita_host="green", vita_jobs=1))()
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
                           "vita_opt": None, "vita_host": "green", "vita_jobs": 1})()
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
        for part in vita.UNITY_PARTS:
            (self.unity / "il2cpp" / part).mkdir(parents=True, exist_ok=True)
            (self.unity / "il2cpp" / part / "a.c").write_text("abc", encoding="utf-8")
        (self.unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        after = build.sha256(build.record_file(self.p, "package")[0])
        self.p.vpk.mkdir()
        (self.p.vpk / "radical_vita_game.vpk").write_bytes(b"good vpk")
        build.write_record(self.p, self.a, "vpk", after, ["radical_vita_game.vpk"])
        record = build.record_file(self.p, "vpk")[0]
        before = record.read_bytes()
        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "green", "vita_jobs": 1})()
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
        for part in vita.UNITY_PARTS:
            (self.unity / "il2cpp" / part).mkdir(parents=True, exist_ok=True)
            (self.unity / "il2cpp" / part / "a.c").write_text("abc", encoding="utf-8")
        (self.unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "green", "vita_jobs": 1})()
        pkg_rec_a = build.sha256(build.record_file(self.p, "package")[0])
        _, pkg_dig_a = vita.package_files(self.p.package)

        # Case 1: package A is replaced by valid package B while waiting for lock; vita.build uploads & returns B.
        def build_after_wait_replace(pkg, u, out, **kw):
            # Simulate a concurrent package stage writing a new valid package B before upload.
            (self.p.il2cpp_out / "cpp" / "Game.cpp").write_text("int version_b;\n", encoding="utf-8")
            il2cpp_after = build.sha256(build.record_file(self.p, "link")[0])
            outs = ["cpp/Game.cpp", "cpp/Game_CodeGen.c", "Data/Metadata/global-metadata.dat",
                    "Data/Resources/mscorlib.dll-resources.dat"]
            build.write_record(self.p, self.a, "il2cpp", il2cpp_after, outs)
            build.stage_package(self.p, self.a)
            _, dig_b, rec_b, tid_b = vita.package_snapshot(pkg)
            Path(out).mkdir(parents=True, exist_ok=True)
            (Path(out) / "radical_vita_game.vpk").write_bytes(b"vpk-b")
            return {"radical_sources": "y", "libil2cpp": "x", "package": dig_b, "package_record": rec_b,
                    "title_id": tid_b, "heap_mb": 192, "opt": "-O2", "gc_time_slice_ms": 3}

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
            outs = ["cpp/Game.cpp", "cpp/Game_CodeGen.c", "Data/Metadata/global-metadata.dat",
                    "Data/Resources/mscorlib.dll-resources.dat"]
            build.write_record(self.p, self.a, "il2cpp", il2cpp_after, outs)
            build.stage_package(self.p, self.a)
            return {"radical_sources": "y", "libil2cpp": "x", "package": dig_before, "package_record": rec_before,
                    "title_id": tid_before, "heap_mb": 192, "opt": "-O2", "gc_time_slice_ms": 3}

        with mock.patch.object(vita, "build", side_effect=build_then_mutate), \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a)
        self.assertIn("package changed during the build", str(e.exception))
        self.assertFalse(self.p.vpk.exists())

    def test_stage_vpk_swaps_atomically_and_preserves_previous_on_failure(self):
        """stage_vpk builds into a sibling staging dir, validates and writes provenance there, and swaps it into
        p.vpk as one unit: interruptions or post-build validation failures leave the previous p.vpk intact."""
        self.chain()
        build.stage_package(self.p, self.a)
        for part in vita.UNITY_PARTS:
            (self.unity / "il2cpp" / part).mkdir(parents=True, exist_ok=True)
            (self.unity / "il2cpp" / part / "a.c").write_text("abc", encoding="utf-8")
        (self.unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        after = build.sha256(build.record_file(self.p, "package")[0])
        _, pkg_dig = vita.package_files(self.p.package)
        a = type("A", (), {"arch": self.arch, "config": "Release", "recovered": [], "game": None,
                           "unity": str(self.unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "green", "vita_jobs": 1})()

        # Seed a complete previous good build in p.vpk.
        self.p.vpk.mkdir()
        (self.p.vpk / "radical_vita_game.vpk").write_bytes(b"old-vpk")
        (self.p.vpk / "build.log").write_text("old-good-log\n", encoding="utf-8")
        (self.p.vpk / "old-only.txt").write_text("stale\n", encoding="utf-8")
        build.write_record(self.p, a, "vpk", after, ["radical_vita_game.vpk"])
        old_rec = (self.p.vpk / "provenance.json").read_bytes()

        seen_outs = []
        seen_fail_outs = []

        def fake_build(pkg, u, out, **kw):
            out = Path(out)
            seen_outs.append(out)
            seen_fail_outs.append(kw.get("fail_out"))
            out.mkdir(parents=True, exist_ok=True)
            (out / "radical_vita_game.vpk").write_bytes(b"new-vpk")
            (out / "build.log").write_text("new-good-log\n", encoding="utf-8")
            return {"radical_sources": "y", "libil2cpp": "x", "package": pkg_dig, "package_record": after,
                    "title_id": "DEMO00001", "heap_mb": 192, "opt": "-O2", "gc_time_slice_ms": 3}

        # 1. Interruption while writing provenance.json leaves p.vpk completely untouched (no mixed files)
        #    and removes the sibling staging directory.
        with mock.patch.object(vita, "build", side_effect=fake_build), \
                mock.patch.object(build, "write_record", side_effect=KeyboardInterrupt("interrupted")), \
                self.assertRaises(KeyboardInterrupt):
            build.stage_vpk(self.p, a)
        self.assertNotEqual(seen_outs[-1], self.p.vpk)
        self.assertEqual(seen_outs[-1].parent, self.p.vpk.parent)
        self.assertFalse(seen_outs[-1].exists())
        self.assertEqual(seen_fail_outs[-1], self.p.arch_dir / "vpk-failed")
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"old-vpk")
        self.assertEqual((self.p.vpk / "build.log").read_text(encoding="utf-8"), "old-good-log\n")
        self.assertEqual((self.p.vpk / "provenance.json").read_bytes(), old_rec)

        # 2. Post-build validation failure (libil2cpp changed) preserves the previous good p.vpk intact.
        def fake_build_drift(pkg, u, out, **kw):
            res = fake_build(pkg, u, out, **kw)
            res["libil2cpp"] = "different-digest"
            return res

        with mock.patch.object(vita, "build", side_effect=fake_build_drift), \
                self.assertRaises(SystemExit) as e:
            build.stage_vpk(self.p, a)
        self.assertIn("libil2cpp changed during the build", str(e.exception))
        self.assertFalse(seen_outs[-1].exists())
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"old-vpk")
        self.assertEqual((self.p.vpk / "provenance.json").read_bytes(), old_rec)

        # 3. Failed second os.replace inside swap_dir restores the previous p.vpk backup cleanly.
        real_replace = os.replace
        calls = [0]

        def fail_second_replace(src, dst):
            calls[0] += 1
            if calls[0] == 2:
                raise OSError("simulated swap failure")
            return real_replace(src, dst)

        with mock.patch.object(vita, "build", side_effect=fake_build), \
                mock.patch.object(vita.os, "replace", side_effect=fail_second_replace), \
                self.assertRaises(OSError):
            build.stage_vpk(self.p, a)
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"old-vpk")
        self.assertEqual((self.p.vpk / "provenance.json").read_bytes(), old_rec)

        # 4. Successful build swaps the complete directory (with provenance.json already inside) as one unit,
        #    dropping old-only.txt and leaving no staging dirs in package.
        with mock.patch.object(vita, "build", side_effect=fake_build):
            build.stage_vpk(self.p, a)
        self.assertEqual((self.p.vpk / "radical_vita_game.vpk").read_bytes(), b"new-vpk")
        self.assertEqual((self.p.vpk / "build.log").read_text(encoding="utf-8"), "new-good-log\n")
        self.assertFalse((self.p.vpk / "old-only.txt").exists())
        new_rec = json.loads((self.p.vpk / "provenance.json").read_text(encoding="utf-8"))
        self.assertEqual(new_rec["outputs"]["radical_vita_game.vpk"], vita.sha256(self.p.vpk / "radical_vita_game.vpk"))
        # No leftover staging directories in p.package (package_files must still pass cleanly).
        vita.package_files(self.p.package)

    def test_stage_repair_passes_bind_search_dirs(self):
        """stage_repair passes rewind/assemblies and Unity's managed folders via --search to RecoveredRepairs bind."""
        d = fresh("repair-bind-search")
        pd = d / "pack"
        pd.mkdir()
        (pd / "Repl.cs").write_text("public class R {}\n", encoding="utf-8")
        manifest = {"format": 1, "name": "demo",
                    "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
                    "assemblies": [
                        {"name": "Game"},
                        {"name": "Lib", "replacement": {"sources": ["Repl.cs"], "references": ["mscorlib.dll"],
                                                        "bound_by": ["Game"]}},
                    ]}
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        unity = d / "unity"
        for sub in ("MonoBleedingEdge/lib/mono/unityaot-win32/Facades",
                    "PlaybackEngines/windowsstandalonesupport/Variations/il2cpp/Managed"):
            (unity / sub).mkdir(parents=True)
        (unity / "MonoBleedingEdge/lib/mono/unityaot-win32/mscorlib.dll").write_bytes(b"bcl")
        a = type("A", (), {"arch": "x64", "config": "Release", "recovered": [], "game": None,
                           "unity": str(unity), "engine": str(d / "eng"), "cecil": str(d / "cecil.dll")})()
        (d / "eng").mkdir()
        (d / "cecil.dll").write_bytes(b"c")
        bind_cmds = []

        def fake_run(cmd, cwd=None, env=None, out=None, ok=(0,)):
            if len(cmd) >= 2 and cmd[1] == "bind":
                bind_cmds.append([str(c) for c in cmd])
                if out:
                    Path(out).write_text("Lib: 0 types, 0 members referenced; 0 unresolved\n", encoding="utf-8")
            elif len(cmd) >= 2 and cmd[1] == "gaps":
                Path(cmd[3]).write_text("", encoding="utf-8")
            elif len(cmd) >= 2 and cmd[1] == "apply":
                Path(cmd[4]).write_bytes(b"repaired")
                if out:
                    Path(out).write_text("", encoding="utf-8")
            return 0

        with mock.patch.object(build, "WORK", d / "work"), \
                mock.patch.object(build, "toolchain", lambda p, keys: {k: TC[k] for k in keys}), \
                mock.patch.object(build, "check_chain", return_value="recover-digest"), \
                mock.patch.object(build, "build_repairs", return_value=d / "RecoveredRepairs.exe"), \
                mock.patch.object(build, "build_replacement", side_effect=lambda p, asm, out: Path(out).write_bytes(b"repl")), \
                mock.patch.object(build, "run", side_effect=fake_run):
            p = build.Paths(a, packs.load(pd))
            (p.rewind_out / "assemblies").mkdir(parents=True)
            (p.rewind_out / "assemblies" / "Game.dll").write_bytes(b"game")
            (p.rewind_out / "assemblies" / "Lib.dll").write_bytes(b"lib")
            build.stage_repair(p, a)
        self.assertEqual(len(bind_cmds), 1)
        cmd = bind_cmds[0]
        searched = [cmd[i + 1] for i in range(len(cmd) - 1) if cmd[i] == "--search"]
        self.assertEqual(searched, [
            str(p.rewind_out / "assemblies"),
            str(p.engine_managed),
            str(p.bcl),
            str(p.bcl / "Facades"),
        ])

    def test_bad_title_id_refused(self):
        self.chain()
        build.stage_package(self.p, self.a)
        cfg = self.p.package / "radical-game.txt"
        for bad in ("DEMO0001", "../../x", "DEMO00001; rm -rf /", "demo00001"):
            with self.subTest(bad=bad):
                cfg.write_text(f"title_id {bad}\n", encoding="utf-8")
                with self.assertRaisesRegex(vita.Failed, "not four capital letters"):
                    vita.title_id(self.p.package)


class VitaBuild(unittest.TestCase):
    def test_unity_digest_is_content(self):
        d = fresh("vita-unity")
        for part in vita.UNITY_PARTS:
            (d / "il2cpp" / part).mkdir(parents=True)
            (d / "il2cpp" / part / "a.c").write_text("abc", encoding="utf-8")
        (d / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        first = vita.unity_digest(d)
        (d / "il2cpp" / "libil2cpp" / "a.c").write_text("abd", encoding="utf-8")  # same name, same size
        self.assertNotEqual(vita.unity_digest(d), first)

    def test_stage_vpk_detects_libil2cpp_change_during_build(self):
        """Finding 1: unity_digest is not memoized, so stage_vpk's post-build libil2cpp check actually fires."""
        d = fresh("vita-vpk-libil2cpp-drift")
        pd = d / "pack"
        pd.mkdir()
        manifest = {"format": 1, "name": "demo",
                    "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
                             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
                    "vita": {"title_id": "DEMO00001", "title": "Demo", "data": "ux0:radical-data/demo/Data",
                             "platform": "WindowsPlayer"},
                    "assemblies": [{"name": "Game"}]}
        (pd / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        unity = d / "unity"
        for part in vita.UNITY_PARTS:
            (unity / "il2cpp" / part).mkdir(parents=True)
            (unity / "il2cpp" / part / "a.c").write_text("abc", encoding="utf-8")
        (unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        a = type("A", (), {"arch": "armv7", "config": "Release", "recovered": [], "game": None,
                           "unity": str(unity), "vita_gc_time_slice_ms": None, "vita_heap_mb": None,
                           "vita_opt": None, "vita_host": "green", "vita_jobs": 1})()
        before_u = vita.unity_digest(unity)

        def fake_build(pkg, u, out, **kw):
            out = Path(out)
            out.mkdir(parents=True, exist_ok=True)
            (out / "radical_vita_game.vpk").write_bytes(b"vpk")
            # Edit libil2cpp on disk during the build; return the digest that was actually built.
            (unity / "il2cpp" / "libil2cpp" / "a.c").write_text("xyz", encoding="utf-8")
            return {"radical_sources": "src", "libil2cpp": before_u, "heap_mb": 192, "opt": "-O2",
                    "gc_time_slice_ms": 3}

        with mock.patch.object(build, "WORK", d / "work"):
            p = build.Paths(a, packs.load(pd))
            # Create a minimal valid armv7 package so pre-build validation passes.
            p.package.mkdir(parents=True, exist_ok=True)
            (p.package / "cpp").mkdir()
            (p.package / "cpp" / "Game.cpp").write_text("int x;\n", encoding="utf-8")
            (p.package / "il2cpp_data" / "Metadata").mkdir(parents=True)
            (p.package / "il2cpp_data" / "Metadata" / "global-metadata.dat").write_bytes(b"meta")
            (p.package / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
            pkg_rec = build.write_record(p, a, "package", "il2cpp-rec",
                                         ["cpp/Game.cpp", "il2cpp_data/Metadata/global-metadata.dat", "radical-game.txt"],
                                         toolchain_keys=())
            _, pkg_dig = vita.package_files(p.package)

            def fake_build_full(pkg, u, out, **kw):
                res = fake_build(pkg, u, out, **kw)
                res.update(package=pkg_dig, package_record=pkg_rec, title_id="DEMO00001")
                return res

            with mock.patch.object(build, "check_chain", return_value=pkg_rec), \
                    mock.patch.object(vita, "build", side_effect=fake_build_full), \
                    mock.patch.object(vita, "source_files", return_value=[]), \
                    mock.patch.object(vita, "content_digest", side_effect=lambda files: "src" if not files else vita.tar_and_digest(files)[1]), \
                    self.assertRaises(SystemExit) as e:
                build.stage_vpk(p, a)
        self.assertIn("libil2cpp changed during the build", str(e.exception))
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

        fake_lock = vita._Lock("/opt/vita3k/radical/locks/game-DEMO00001.owner", "tok123", None)
        with mock.patch.object(vita, "ssh", side_effect=fake_ssh):
            uploaded, digest = vita.send("green", files, "/opt/vita3k/radical/game/DEMO00001/src", lock=fake_lock)
            # Second upload must pick a distinct unique temp dir (never a shared .new dir).
            vita.send("green", files, "/opt/vita3k/radical/game/DEMO00001/src", lock=fake_lock)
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

    def test_publish_unity_verifies_before_marker_and_uses_v2_dir(self):
        """Finding 3: publish_unity ignores legacy unity-il2cpp-* / .sha256, verifies before stamping .sha256.v2,
        and VERIFY_TREE agrees with tar_and_digest on multi-part unity_files()."""
        import io
        import subprocess
        import tarfile
        d = fresh("vita-publish-unity")
        for part in vita.UNITY_PARTS:
            (d / "il2cpp" / part).mkdir(parents=True)
            (d / "il2cpp" / part / "a.c").write_text(part, encoding="utf-8")
        (d / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        files = vita.unity_files(d)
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
            published, dig, rdir = vita.publish_unity("green", files)
        self.assertTrue(published)
        self.assertEqual(dig, want)
        self.assertIn("unity-il2cpp-v2-", rdir)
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
        unity = d / "unity"
        for part in vita.UNITY_PARTS:
            (unity / "il2cpp" / part).mkdir(parents=True)
            (unity / "il2cpp" / part / "a.c").write_text("u", encoding="utf-8")
        (unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")

        def write_pkg(tid, code):
            if pkg.exists():
                import shutil
                shutil.rmtree(pkg)
            (pkg / "cpp").mkdir(parents=True)
            (pkg / "cpp" / "Game.cpp").write_text(code, encoding="utf-8")
            (pkg / "il2cpp_data" / "Metadata").mkdir(parents=True)
            (pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat").write_bytes(b"meta")
            (pkg / "radical-game.txt").write_text(f"title_id {tid}\ntitle {tid}\n", encoding="utf-8")
            outs = {
                "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
                "il2cpp_data/Metadata/global-metadata.dat": vita.sha256(pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat"),
                "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
            }
            (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "outputs": outs}), encoding="utf-8")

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
            if name == "game-AAAA00001" and not swapped[0]:
                swapped[0] = True
                write_pkg("BBBB00002", "int b;\n")
            yield vita._Lock(f"/opt/vita3k/radical/locks/{name}.owner", f"tok-{name}", None)

        out = d / "out"

        def fake_ssh(host, cmd, stdin=None, **kw):
            if "game-BBBB00002.owner" in cmd and "cat " in cmd:
                return "tok-game-BBBB00002\n"
            return ""

        def fake_run(cmd, **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                docker_cmds.append(cmd[-1])
                line = f"{vita.ARTIFACT_SHA_PREFIX}tok-game-BBBB00002 radical_vita_game.vpk {vpk_sha}\n"
                return type("R", (), {"returncode": 0, "stdout": line.encode("utf-8")})()
            if cmd[0] == "scp" and cmd[-2].endswith("radical_vita_game.vpk"):
                scp_sources.append(cmd[-2])
                Path(cmd[-1]).write_bytes(vpk_bytes)
            return type("R", (), {"returncode": 0, "stdout": b""})()

        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_unity", return_value=(False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", side_effect=lambda h, fl, rd, *a, **k: (sent_targets.append(rd), (False, vita.content_digest(fl)))[1]), \
                mock.patch.object(vita.subprocess, "run", side_effect=fake_run):
            used = vita.build(pkg, unity, out)

        self.assertEqual(locks_taken, ["game-AAAA00001", "game-BBBB00002"])
        self.assertEqual(used["title_id"], "BBBB00002")
        _, want_dig, want_rec, _ = vita.package_snapshot(pkg)
        self.assertEqual(used["package"], want_dig)
        self.assertEqual(used["package_record"], want_rec)
        self.assertTrue(all("/game/BBBB00002/" in t for t in sent_targets), sent_targets)
        self.assertIn("--label radical.game-build=BBBB00002", docker_cmds[0])
        self.assertEqual(len(scp_sources), 1)
        self.assertIn("/game/BBBB00002/out-tok-game-BBBB00002/radical_vita_game.vpk", scp_sources[0])
        self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), vpk_bytes)

    def test_lock_loss_during_download_fails_and_keeps_previous_vpk(self):
        """If the lock is lost during VPK download (another build takes the lock and replaces the output, or the lock
        SSH session drops, or the owner token changes), vita.build fails and leaves the previous local VPK intact."""
        import hashlib
        d = fresh("vita-lock-loss-download")
        pkg = d / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "il2cpp_data" / "Metadata").mkdir(parents=True)
        (pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat").write_bytes(b"meta")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
        outs = {
            "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
            "il2cpp_data/Metadata/global-metadata.dat": vita.sha256(pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "outputs": outs}), encoding="utf-8")
        unity = d / "unity"
        for part in vita.UNITY_PARTS:
            (unity / "il2cpp" / part).mkdir(parents=True)
            (unity / "il2cpp" / part / "a.c").write_text("u", encoding="utf-8")
        (unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")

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
                    yield vita._Lock(f"/opt/vita3k/radical/locks/{name}.owner", "tok-build-1", FakeProc())

                def fake_ssh(host, cmd, stdin=None, **kw):
                    if ".owner" in cmd and "cat " in cmd:
                        return state["owner"] + "\n"
                    return ""

                def fake_run(cmd, **kw):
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
                        mock.patch.object(vita, "publish_unity", return_value=(False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-v2-" + "u" * 16)), \
                        mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                        mock.patch.object(vita.subprocess, "run", side_effect=fake_run), \
                        self.assertRaises(vita.Failed):
                    vita.build(pkg, unity, out)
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

        dead_lock = vita._Lock("/opt/vita3k/radical/locks/game-DEMO00001.owner", "tok-dead", DeadProc())
        with mock.patch.object(vita, "ssh", return_value=digest + "\n"), \
                self.assertRaisesRegex(vita.Failed, "ssh session ended"):
            vita.send("green", files, "/opt/vita3k/radical/game/DEMO00001/src", lock=dead_lock)

        seen_cat_cmds = []
        live_lock = vita._Lock("/opt/vita3k/radical/locks/game-DEMO00001.owner", "tok-live", None)
        with mock.patch.object(vita, "ssh", side_effect=lambda h, cmd, **kw: (seen_cat_cmds.append(cmd), digest + "\n")[1]):
            uploaded, got = vita.send("green", files, "/opt/vita3k/radical/game/DEMO00001/src", lock=live_lock)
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
            yield vita._Lock(f"/opt/vita3k/radical/locks/{name}.owner", "tok-step", None)

        def fake_ssh(host, cmd, **kw):
            ssh_cmds.append(cmd)
            if ".owner" in cmd and "cat " in cmd:
                return "tok-step\n"
            return ""

        def fake_run(cmd, **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                docker_cmds.append(cmd[-1])
            return type("R", (), {"returncode": 1, "stdout": b""})()

        with mock.patch.object(vita, "title_id", return_value="DEMO00001"), \
                mock.patch.object(vita, "package_files", return_value=([], "p" * 64)), \
                mock.patch.object(vita, "package_snapshot", return_value=([], "p" * 64, "r" * 64, "DEMO00001")), \
                mock.patch.object(vita, "unity_files", return_value=[]), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "publish_unity", return_value=(False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita.subprocess, "run", side_effect=fake_run), \
                self.assertRaises(vita.Failed):
            vita.build(d / "pkg", d / "unity", d / "out")

        orphan_cmd = next(c for c in ssh_cmds if "docker ps -aq" in c)
        self.assertLess(orphan_cmd.index("tok-step"), orphan_cmd.index("docker ps -aq"))
        self.assertIn("flock -E 75 -n /opt/vita3k/radical/locks/game-DEMO00001.lock true", orphan_cmd)
        self.assertNotIn("rm -rf /opt/vita3k/radical/game/DEMO00001/out-*", orphan_cmd)
        self.assertIn("for d in /opt/vita3k/radical/game/DEMO00001/out-*", orphan_cmd)
        self.assertIn('if [ "$base" = "out-$cur" ]; then continue; fi;', orphan_cmd)
        self.assertEqual(len(docker_cmds), 1)
        self.assertLess(docker_cmds[0].index("tok-step"), docker_cmds[0].index("rm -f build/CMakeCache.txt"))
        self.assertIn("/w/locks/game-DEMO00001.owner", docker_cmds[0])
        self.assertIn("flock -E 75 -n /w/locks/game-DEMO00001.lock true", docker_cmds[0])
        self.assertIn("/w/game/DEMO00001/out-tok-step", docker_cmds[0])
        self.assertIn("s" * 64, docker_cmds[0])
        self.assertIn("p" * 64, docker_cmds[0])

    def test_build_hashes_inside_lock_and_cleans_orphans_first(self):
        """Findings 1, 2 & 3: inside remote_lock, orphan containers are removed (without pipe-masking docker ps
        failure) before sync, files are read inside the lock, and an abnormal exit removes this build's container."""
        d = fresh("vita-lock-order")
        src_file = d / "src.cpp"
        src_file.write_bytes(b"before-lock")
        unity = d / "unity"
        for part in vita.UNITY_PARTS:
            (unity / "il2cpp" / part).mkdir(parents=True)
            (unity / "il2cpp" / part / "a.c").write_text("u1", encoding="utf-8")
        (unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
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

        def fake_run(cmd, **kw):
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
                mock.patch.object(vita, "publish_unity", side_effect=lambda h, fl: (events.append("publish-unity"), (False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-v2-" + "u" * 16))[1]), \
                mock.patch.object(vita, "send", side_effect=lambda h, fl, rd, *a, **k: (events.append(f"send:{Path(rd).name}"), (False, vita.content_digest(fl)))[1]), \
                mock.patch.object(vita.subprocess, "run", side_effect=fake_run):
            with self.assertRaises(KeyboardInterrupt):
                vita.build(d / "pkg", unity, d / "out")
        self.assertEqual(events[:5], ["locked", "clean-orphans", "publish-unity", "send:src", "send:pkg"])
        self.assertIn("cleanup-on-abort", events)
        self.assertTrue(any("docker rm -f radical-game-build-demo00001-" in c for c in run_cmds))
        # Finding 3: orphan sweep must not pipe docker ps into xargs (which masks docker ps failure).
        self.assertEqual(len(orphan_cmds), 1)
        self.assertNotIn("xargs", orphan_cmds[0])
        self.assertNotRegex(orphan_cmds[0], r"docker ps[^;]*\|(?!\|)")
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
                    "function(vita_create_self)\nendfunction()\n"
                    "function(vita_create_vpk)\n"
                    '  set(_args "${ARGN}")\n'
                    '  list(FIND _args "NAME" _i)\n'
                    "  math(EXPR _j \"${_i} + 1\")\n"
                    "  list(GET _args ${_j} _vpk_name)\n"
                    '  message(STATUS "VPK_NAME=[${_vpk_name}]")\n'
                    "endfunction()\n",
                    encoding="utf-8",
                )
                (d / "il2cpp-vita").mkdir()
                (d / "il2cpp-vita" / "il2cpp.cmake").write_text(
                    "set(RADICAL_IL2CPP_WRITE_BARRIERS 1)\n"
                    "function(radical_il2cpp_generated name dir)\n"
                    "  add_library(${name} INTERFACE)\n"
                    "endfunction()\n",
                    encoding="utf-8",
                )
                (d / "hosts" / "vita").mkdir(parents=True)
                (d / "hosts" / "vita" / "game_main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
                (d / "hosts" / "vita" / "il2cpp_static.cpp").write_text("void s() {}\n", encoding="utf-8")
                pkg = d / "pkg"
                (pkg / "cpp").mkdir(parents=True)
                (pkg / "il2cpp_data" / "Metadata").mkdir(parents=True)
                (pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat").write_bytes(b"m")
                (pkg / "radical-game.txt").write_text(f"title_id DEMO00001\ntitle {title}\n", encoding="utf-8")
                (d / "CMakeLists.txt").write_text(
                    "cmake_minimum_required(VERSION 3.20)\n"
                    "project(title_test C CXX)\n"
                    f'set(VITASDK "{vitasdk.as_posix()}")\n'
                    f'set(RADICAL_VITA_GAME "{pkg.as_posix()}")\n'
                    "add_library(radical_runtime INTERFACE)\n"
                    f'include("{game_cmake}")\n',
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
        self.assertTrue(any(n.startswith("il2cpp-vita/") for n in names))
        for forbidden in ("docs/", "tools/", "tests/", "hosts/pc/"):
            self.assertFalse(any(n.startswith(forbidden) for n in names), forbidden)

    def test_il2cpp_cmake_splits_radical_opt(self):
        """Finding 3: multi-flag RADICAL_OPT is split into separate compiler arguments via separate_arguments."""
        import shutil
        import subprocess
        if not shutil.which("cmake"):
            self.skipTest("no cmake on PATH")
        d = fresh("vita-opt-cmake")
        il2cpp_cmake = (Path(__file__).resolve().parents[3] / "il2cpp-vita" / "il2cpp.cmake").as_posix()
        unity = d / "unity_il2cpp"
        (unity / "libil2cpp").mkdir(parents=True)
        (unity / "external" / "zlib").mkdir(parents=True)
        (unity / "external" / "xxHash").mkdir(parents=True)
        (unity / "external" / "xxHash" / "xxhash.c").write_text("int x;\n", encoding="utf-8")
        (d / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(opt_test C CXX)\n"
            f'include("{il2cpp_cmake}")\n'
            'list(GET RADICAL_IL2CPP_FLAGS 0 _f0)\n'
            'list(GET RADICAL_IL2CPP_FLAGS 1 _f1)\n'
            'list(GET RADICAL_IL2CPP_FLAGS 2 _f2)\n'
            'message(STATUS "SPLIT_OPT=${_f0}|${_f1}|${_f2}")\n',
            encoding="utf-8",
        )
        r = subprocess.run(
            ["cmake", "-S", str(d), "-B", str(d / "b"), "-G", "Ninja",
             f"-DUNITY_IL2CPP={unity.as_posix()}", "-DRADICAL_OPT=-O2 -fno-inline -fomit-frame-pointer"],
            capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("SPLIT_OPT=-O2|-fno-inline|-fomit-frame-pointer", r.stdout)

    def test_settings_explicit(self):
        self.assertEqual(vita.settings(), {"heap_mb": 192, "opt": "-O2", "gc_time_slice_ms": 3})
        self.assertEqual(vita.settings(160, "-Os", 0), {"heap_mb": 160, "opt": "-Os", "gc_time_slice_ms": 0})
        for heap, opt, gc in ((8, None, None), (None, "-O2; rm -rf /", None), (None, "O2", None),
                              (None, "-O2 $(x)", None), (None, None, -1), (None, None, 101), (None, None, "3"),
                              (None, None, True)):
            with self.subTest(heap=heap, opt=opt, gc=gc), self.assertRaises(vita.Failed):
                vita.settings(heap, opt, gc)

    def test_every_build_passes_its_settings(self):
        """The defaults go to CMake too, from a fresh cache, so a custom heap or -Os from the last build can't stay."""
        pkg = fresh("vita-cmake") / "pkg"
        commands = []

        def run(cmd, **kw):
            commands.append(cmd[-1] if isinstance(cmd, list) else cmd)
            return type("R", (), {"returncode": 1})()

        with mock.patch.object(vita, "title_id", return_value="DEMO00001"), \
                mock.patch.object(vita, "package_files", return_value=([], "p")), \
                mock.patch.object(vita, "package_snapshot", return_value=([], "p", "r", "DEMO00001")), \
                mock.patch.object(vita, "unity_files", return_value=[]), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "remote_lock", lambda *a, **k: contextlib.nullcontext()), \
                mock.patch.object(vita, "ssh", return_value=""), \
                mock.patch.object(vita, "publish_unity", return_value=(False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita.subprocess, "run", run):
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "unity", pkg.parent / "out")
            docker = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_VITA_HEAP_MB=192", docker)
            self.assertIn("-DRADICAL_OPT=-O2", docker)
            self.assertIn("-DRADICAL_GC_INCREMENTAL=ON", docker)
            self.assertIn("-DRADICAL_GC_TIME_SLICE_MS=3", docker)
            commands.clear()
            with self.assertRaises(vita.Failed):
                vita.build(pkg, "unity", pkg.parent / "out", gc_time_slice_ms=0)
            docker0 = next(c for c in commands if "docker run" in c)
            self.assertIn("-DRADICAL_GC_INCREMENTAL=OFF", docker0)
            with self.assertRaisesRegex(vita.Failed, "--gc-time-slice-ms"):
                vita.build(pkg, "unity", pkg.parent / "out", extra=["-DRADICAL_GC_INCREMENTAL=OFF"])
            self.assertIn("rm -f build/CMakeCache.txt", docker)
            self.assertIn("--label radical.game-build=DEMO00001", docker)
            self.assertNotIn("docker rm -f radical-game-build-demo00001 ", docker)
            with self.assertRaisesRegex(vita.Failed, "-DNAME=value only"):
                vita.build(pkg, "unity", pkg.parent / "out", extra=["-DX=1;id"])

    def test_failed_build_preserves_previous_out_and_logs(self):
        """A failed remote build writes its logs into fail_out / <out>-failed and never overwrites a previous good
        build's VPK or logs in place."""
        import hashlib
        d = fresh("vita-fail-preserves-logs")
        pkg = d / "pkg"
        (pkg / "cpp").mkdir(parents=True)
        (pkg / "cpp" / "Game.cpp").write_text("int a;\n", encoding="utf-8")
        (pkg / "il2cpp_data" / "Metadata").mkdir(parents=True)
        (pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat").write_bytes(b"meta")
        (pkg / "radical-game.txt").write_text("title_id DEMO00001\ntitle Demo\n", encoding="utf-8")
        outs = {
            "cpp/Game.cpp": vita.sha256(pkg / "cpp" / "Game.cpp"),
            "il2cpp_data/Metadata/global-metadata.dat": vita.sha256(pkg / "il2cpp_data" / "Metadata" / "global-metadata.dat"),
            "radical-game.txt": vita.sha256(pkg / "radical-game.txt"),
        }
        (pkg / "provenance.json").write_text(json.dumps({"stage": "package", "outputs": outs}), encoding="utf-8")
        unity = d / "unity"
        for part in vita.UNITY_PARTS:
            (unity / "il2cpp" / part).mkdir(parents=True)
            (unity / "il2cpp" / part / "a.c").write_text("u", encoding="utf-8")
        (unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")

        out = d / "out"
        out.mkdir()
        (out / "radical_vita_game.vpk").write_bytes(b"prev-good-vpk")
        (out / "build.log").write_text("prev-good-build-log\n", encoding="utf-8")
        (out / "cmake.log").write_text("prev-good-cmake-log\n", encoding="utf-8")
        fail_log = b"error: broken C++\n"
        fail_cmake = b"cmake ok\n"
        fail_log_sha = hashlib.sha256(fail_log).hexdigest()
        fail_cmake_sha = hashlib.sha256(fail_cmake).hexdigest()

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield vita._Lock(f"/opt/vita3k/radical/locks/{name}.owner", "tok-fail", None)

        def fake_ssh(host, cmd, **kw):
            if ".owner" in cmd and "cat " in cmd:
                return "tok-fail\n"
            return ""

        def fake_run(cmd, **kw):
            if cmd[0] == "ssh" and "docker run" in cmd[-1]:
                lines = (f"{vita.ARTIFACT_SHA_PREFIX}tok-fail build.log {fail_log_sha}\n"
                         f"{vita.ARTIFACT_SHA_PREFIX}tok-fail cmake.log {fail_cmake_sha}\n")
                return type("R", (), {"returncode": 1, "stdout": lines.encode("utf-8")})()
            if cmd[0] == "scp" and cmd[-2].endswith("/build.log"):
                Path(cmd[-1]).write_bytes(fail_log)
            elif cmd[0] == "scp" and cmd[-2].endswith("/cmake.log"):
                Path(cmd[-1]).write_bytes(fail_cmake)
            return type("R", (), {"returncode": 0, "stdout": b""})()

        fail_dir = d / "custom-failed"
        with mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "publish_unity", return_value=(False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-v2-" + "u" * 16)), \
                mock.patch.object(vita, "send", return_value=(False, "s" * 64)), \
                mock.patch.object(vita.subprocess, "run", side_effect=fake_run), \
                self.assertRaises(vita.Failed) as e:
            vita.build(pkg, unity, out, fail_out=fail_dir)
        self.assertIn(str(fail_dir / "build.log"), str(e.exception))
        self.assertEqual((fail_dir / "build.log").read_bytes(), fail_log)
        self.assertEqual((fail_dir / "cmake.log").read_bytes(), fail_cmake)
        # Previous good build in out/ is completely untouched.
        self.assertEqual((out / "radical_vita_game.vpk").read_bytes(), b"prev-good-vpk")
        self.assertEqual((out / "build.log").read_text(encoding="utf-8"), "prev-good-build-log\n")
        self.assertEqual((out / "cmake.log").read_text(encoding="utf-8"), "prev-good-cmake-log\n")

    def test_lock_check_and_out_sweep_enforce_flock_and_live_owner(self):
        """lock_check_sh rejects a stale .owner file when flock is not held, and the out-* sweep only removes
        directories belonging to dead owners (never a live owner's out-<token>)."""
        bash = shutil.which("bash")
        if not bash and Path(r"C:\Program Files\Git\bin\bash.exe").is_file():
            bash = r"C:\Program Files\Git\bin\bash.exe"
        if not bash:
            self.skipTest("no bash available")
        d = fresh("vita-flock-sweep")
        locks = d / "locks"
        locks.mkdir()
        game = d / "game"
        game.mkdir()
        lock_file = locks / "game-DEMO00001.lock"
        owner_file = locks / "game-DEMO00001.owner"
        lock_file.write_text("", encoding="utf-8")
        owner_file.write_text("tok-a\n", encoding="utf-8")
        fake_bin = d / "bin"
        fake_bin.mkdir()
        # Controllable flock stub: exits 75 (LOCK_BUSY_RC) when HELD_LOCK_FLAG exists, else 0 (lock unlocked).
        held_flag = d / "lock.held"
        (fake_bin / "flock").write_text(
            "#!/bin/sh\n"
            f"if [ -f '{held_flag.as_posix()}' ]; then exit 75; fi\n"
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        lock = vita._Lock(owner_file.as_posix(), "tok-a", None, lock_path=lock_file.as_posix())
        check_sh = vita.lock_check_sh(lock)

        def run_sh(script):
            wrapper = (
                f'FAKE_BIN=$(cygpath -u "{fake_bin.as_posix()}" 2>/dev/null || echo "{fake_bin.as_posix()}")\n'
                'export PATH="$FAKE_BIN:$PATH"\n'
                f"{script}\n"
            )
            return subprocess.run([bash, "-c", wrapper], stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                  timeout=30)

        # 1. Stale .owner (token matches, but flock is NOT held) -> fails with LOCK_LOST_RC (42).
        r = run_sh(f"set -e; {check_sh} echo OK")
        self.assertEqual(r.returncode, vita.LOCK_LOST_RC, r.stdout + r.stderr)
        self.assertNotIn("OK", r.stdout)

        # 2. Flock held AND token matches -> succeeds.
        held_flag.write_text("1", encoding="utf-8")
        r = run_sh(f"set -e; {check_sh} echo OK")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("OK", r.stdout)

        # 3. Safe out-* sweep: capture the exact sweep command vita.build generates.
        sweeps = []

        def capture_ssh(host, cmd, **kw):
            if "docker ps -aq" in cmd:
                sweeps.append(cmd)
                raise vita.Failed("stop")
            return ""

        @contextlib.contextmanager
        def fake_lock(host, name, **kw):
            yield lock

        with mock.patch.object(vita, "title_id", return_value="DEMO00001"), \
                mock.patch.object(vita, "package_files", return_value=([], "p")), \
                mock.patch.object(vita, "package_snapshot", return_value=([], "p", "r", "DEMO00001")), \
                mock.patch.object(vita, "unity_files", return_value=[]), \
                mock.patch.object(vita, "remote_lock", fake_lock), \
                mock.patch.object(vita, "ssh", side_effect=capture_ssh), \
                self.assertRaises(vita.Failed):
            vita.build(d / "pkg", d / "unity", d / "out")
        sweep_cmd = sweeps[0].replace("/opt/vita3k/radical/game/DEMO00001", game.as_posix())
        # Stub docker ps to print nothing so we exercise the out-* loop directly.
        (fake_bin / "docker").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8", newline="\n")

        # 3a. With flock held and owner == tok-a: removes dead out-dead1, preserves our own out-tok-a.
        (game / "out-dead1").mkdir()
        (game / "out-dead1" / "stale").write_text("x", encoding="utf-8")
        (game / "out-tok-a").mkdir()
        (game / "out-tok-a" / "mine").write_text("y", encoding="utf-8")
        r = run_sh(sweep_cmd)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse((game / "out-dead1").exists())
        self.assertTrue((game / "out-tok-a" / "mine").is_file())

        # 3b. With flock NOT held (stale .owner): aborts with 42 and removes nothing.
        held_flag.unlink()
        (game / "out-other").mkdir()
        r = run_sh(sweep_cmd)
        self.assertEqual(r.returncode, vita.LOCK_LOST_RC, r.stdout + r.stderr)
        self.assertTrue((game / "out-other").exists())

        # 3c. With another live owner (tok-b) holding the lock: aborts with 42 and preserves out-tok-b.
        held_flag.write_text("1", encoding="utf-8")
        owner_file.write_text("tok-b\n", encoding="utf-8")
        (game / "out-tok-b").mkdir()
        (game / "out-tok-b" / "live").write_text("z", encoding="utf-8")
        r = run_sh(sweep_cmd)
        self.assertEqual(r.returncode, vita.LOCK_LOST_RC, r.stdout + r.stderr)
        self.assertTrue((game / "out-tok-b" / "live").is_file())


FAKE_SSH_CS = r"""
using System;
using System.Diagnostics;
using System.IO;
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
        if (mode == "record_args") {
            foreach (string a in args) Console.WriteLine(a);
            return 0;
        }
        if (mode == "echo_stdin") {
            Console.Write(Console.In.ReadToEnd());
            return 0;
        }
        return 0;
    }
}
"""


class VitaSshHang(unittest.TestCase):
    """Real-process regression tests for the Windows ssh/scp hang (open inherited stdin & missing timeout)."""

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
                "import os, sys, time\n"
                "mode = os.environ.get('FAKE_SSH_MODE', 'ok')\n"
                "pf = os.environ.get('FAKE_SSH_PID')\n"
                "if pf:\n"
                "    open(pf, 'w').write(str(os.getpid()))\n"
                "if mode == 'read_stdin':\n"
                "    sys.stdin.read()\n"
                "    print('STDIN_CLOSED_OK')\n"
                "elif mode == 'sleep':\n"
                "    time.sleep(30)\n"
                "elif mode == 'record_args':\n"
                "    for a in sys.argv[1:]: print(a)\n"
                "elif mode == 'echo_stdin':\n"
                "    sys.stdout.write(sys.stdin.read())\n"
            )
            for name in ("ssh", "scp"):
                p = cls.fake_bin / name
                p.write_text(py, encoding="utf-8", newline="\n")
                p.chmod(0o755)

    def _env(self, mode, pid_file=None):
        env = dict(os.environ, PATH=f"{self.fake_bin}{os.pathsep}{os.environ.get('PATH', '')}", FAKE_SSH_MODE=mode)
        if pid_file is not None:
            env["FAKE_SSH_PID"] = str(pid_file)
        else:
            env.pop("FAKE_SSH_PID", None)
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
        """A fake ssh/scp that never exits until its stdin closes finishes immediately even when the caller's stdin
        stays open (would hang indefinitely on main)."""
        for label, snippet in (
            ("ssh", f'import sys; sys.path.insert(0, {str(TOOLS)!r}); import vita; print(vita.ssh("green", "cat /x").strip())'),
            ("ssh_run", f'import sys; sys.path.insert(0, {str(TOOLS)!r}); import vita; r = vita.ssh_run("green", "docker run x", capture="stdout"); print(r.stdout.decode().strip())'),
            ("scp", f'import sys; sys.path.insert(0, {str(TOOLS)!r}); import vita; r = vita.scp("green", "/x", "dst"); print(r.stdout.decode().strip())'),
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
                    try:
                        p.stdin.close()
                    except OSError:
                        pass
                self.assertEqual(p.returncode, 0, out + err)
                self.assertIn("STDIN_CLOSED_OK", out)

    def test_ssh_and_scp_timeout_kills_process_and_raises_failed(self):
        """A fake ssh/scp that sleeps past the timeout is killed and raises a clear vita.Failed."""
        import time
        for label, call in (
            ("ssh", lambda: vita.ssh("green", "sleep 30", timeout=0.5)),
            ("scp", lambda: vita.scp("green", "/x", str(self.dir / "dst"), timeout=0.5)),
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
                self.assertLess(elapsed, 10.0)
                if pid_file.is_file():
                    pid = int(pid_file.read_text(encoding="utf-8").strip())
                    # Give the OS a moment to finalize process termination after kill().
                    for _ in range(20):
                        if not self._pid_alive(pid):
                            break
                        time.sleep(0.05)
                    self.assertFalse(self._pid_alive(pid), f"timed-out fake {label} process {pid} still alive")

    def test_ssh_scp_and_lock_options(self):
        """Factored helpers pass BatchMode, ConnectTimeout, keepalives, and -n (only when stdin is None)."""
        with mock.patch.dict(os.environ, self._env("record_args"), clear=True):
            args_no_stdin = vita.ssh("green", "echo hi").splitlines()
            args_with_stdin = vita.ssh("green", "cat", stdin=b"hello").splitlines()
            scp_args = vita.scp("green", "/remote/a", str(self.dir / "a")).stdout.decode("utf-8").splitlines()
        for opt_pair in (("-o", "BatchMode=yes"), ("-o", "ConnectTimeout=20"),
                         ("-o", "ServerAliveInterval=15"), ("-o", "ServerAliveCountMax=3")):
            for argv in (args_no_stdin, args_with_stdin, scp_args):
                idx = argv.index(opt_pair[1])
                self.assertEqual(argv[idx - 1], opt_pair[0])
        self.assertIn("-n", args_no_stdin)
        self.assertNotIn("-n", args_with_stdin)
        self.assertNotIn("-n", scp_args)
        self.assertEqual(args_no_stdin[-2:], ["green", "echo hi"])
        self.assertEqual(scp_args[0], "-q")
        # Stdin piping still works end-to-end when stdin is supplied.
        with mock.patch.dict(os.environ, self._env("echo_stdin"), clear=True):
            self.assertEqual(vita.ssh("green", "cat", stdin=b"payload-123"), "payload-123")
        # remote_lock uses SSH_OPTS without -n and keeps stdin=PIPE.
        lock_cmd = vita.ssh_cmd("green", "flock ...", has_stdin=True)
        self.assertEqual(lock_cmd[0], "ssh")
        self.assertIn("BatchMode=yes", lock_cmd)
        self.assertIn("ConnectTimeout=20", lock_cmd)
        self.assertIn("ServerAliveInterval=15", lock_cmd)
        self.assertIn("ServerAliveCountMax=3", lock_cmd)
        self.assertNotIn("-n", lock_cmd)


class VitaResult(unittest.TestCase):
    def setUp(self):
        self.d = fresh("vita-result")
        self.run = "/opt/vita3k/out/20261130-120000-i44"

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

    def test_vita_emu_relative_path_and_rubinite_vita_env(self):
        """Relative `bash tools/recovered/vita_emu.sh` resolves its own dir before cd $LOCKDIR and honors RUBINITE_VITA."""
        bash = shutil.which("bash")
        if not bash and Path(r"C:\Program Files\Git\bin\bash.exe").is_file():
            bash = r"C:\Program Files\Git\bin\bash.exe"
        if not bash:
            self.skipTest("no bash available")
        repo = TOOLS.parents[1]
        locks = self.d / "fake-rubinite-vita"
        (locks / "tools" / "downgrade").mkdir(parents=True)
        (locks / "tools" / "downgrade" / "lock.py").write_text("# stub\n", encoding="utf-8")
        fake_bin = self.d / "bin"
        fake_bin.mkdir()
        (fake_bin / "uv").write_text("#!/bin/sh\nprintf '%s\\n' \"$@\"\n", encoding="utf-8", newline="\n")
        vpk = self.d / "dummy.vpk"
        vpk.write_bytes(b"PK")
        out = self.d / "out"
        env = dict(os.environ, RUBINITE_VITA=str(locks))
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'case "$(command -v uv)" in "$FAKE_BIN"/*) ;; *) echo "uv not intercepted: $(command -v uv)" >&2; exit 99 ;; esac\n'
            'bash tools/recovered/vita_emu.sh --vpk "$2" --out "$3" --clear-saves\n'
        )
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(vpk), str(out)],
                           cwd=str(repo), env=env, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        lines = r.stdout.splitlines()
        self.assertIn("--inner", lines)
        inner_idx = lines.index("--inner")
        script_arg = lines[inner_idx - 1]
        self.assertTrue(script_arg.endswith("/tools/recovered/vita_emu.sh"), script_arg)
        # Absolute either way: Git Bash may resolve it as /c/... or C:/... depending on the bash found.
        self.assertRegex(script_arg, r"^(/|[A-Za-z]:/)", script_arg)

    def _run_vita_emu_inner(self, tag, product_line, create_save=None, check_mode="normal", tar_mode="normal",
                            scp_mode="normal"):
        """Helper to run tools/recovered/vita_emu.sh --inner with mocked ssh/scp under a single-session flock."""
        bash = shutil.which("bash")
        if not bash and Path(r"C:\Program Files\Git\bin\bash.exe").is_file():
            bash = r"C:\Program Files\Git\bin\bash.exe"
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
        run_folder = "/opt/vita3k/out/20261201-120000-i44"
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
        self.assertNotRegex(ssh_cmds, r"rm -rf /opt/vita3k/inst/44/ux0-data/radical(?![-A-Za-z0-9_])")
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
        bash = shutil.which("bash")
        if not bash and Path(r"C:\Program Files\Git\bin\bash.exe").is_file():
            bash = r"C:\Program Files\Git\bin\bash.exe"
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
        self.assertIn("not a folder of instance 44", self.verdict(folder="/opt/vita3k/out/20261130-120000-i45"))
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


if __name__ == "__main__":
    unittest.main()
