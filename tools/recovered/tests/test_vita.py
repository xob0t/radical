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
import json
import sys
import unittest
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
from helpers import fresh  # noqa: E402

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
            with mock.patch.object(build, "check_chain", return_value="after"), \
                    mock.patch.object(vita, "build", side_effect=fake_build), \
                    mock.patch.object(vita, "source_files", return_value=[]), \
                    mock.patch.object(vita, "content_digest", side_effect=lambda files: "src" if not files else vita.tar_and_digest(files)[1]), \
                    self.assertRaises(SystemExit) as e:
                build.stage_vpk(p, a)
        self.assertIn("libil2cpp changed during the build", str(e.exception))
        self.assertFalse(p.vpk.exists())

    def test_send_stamps_exact_tar_digest(self):
        """Finding 1: send() stamps .sha256 with the digest of the exact bytes put into the tar."""
        import io
        import tarfile
        d = fresh("vita-send-tar")
        f = d / "a.txt"
        f.write_bytes(b"state-A")
        files = [(f, "a.txt")]
        sent = {}

        def fake_ssh(host, cmd, stdin=None, **kw):
            if "cat " in cmd:
                # Mutate the file after the initial remote check, before tar_and_digest reads it.
                f.write_bytes(b"state-B")
                return ""
            sent["cmd"] = cmd
            sent["stdin"] = stdin
            return ""

        with mock.patch.object(vita, "ssh", side_effect=fake_ssh):
            uploaded, digest = vita.send("green", files, "/opt/vita3k/radical/game/DEMO00001/src")
        self.assertTrue(uploaded)
        with tarfile.open(fileobj=io.BytesIO(sent["stdin"]), mode="r:gz") as tf:
            archived = tf.extractfile("a.txt").read()
        self.assertEqual(archived, b"state-B")
        want_b = vita.content_digest(files)
        self.assertEqual(digest, want_b)
        self.assertIn(f"echo {want_b} >", sent["cmd"])

    def test_build_hashes_inside_lock_and_cleans_orphans_first(self):
        """Findings 1 & 2: inside remote_lock, orphan containers are removed before sync, files are read inside the
        lock, and an abnormal exit removes this build's container."""
        d = fresh("vita-lock-order")
        src_file = d / "src.cpp"
        src_file.write_bytes(b"before-lock")
        unity = d / "unity"
        for part in vita.UNITY_PARTS:
            (unity / "il2cpp" / part).mkdir(parents=True)
            (unity / "il2cpp" / part / "a.c").write_text("u1", encoding="utf-8")
        (unity / "il2cpp" / "libil2cpp" / "il2cpp-api.h").write_text("x", encoding="utf-8")
        events = []

        @contextlib.contextmanager
        def lock_that_edits(*args, **kw):
            # Simulate an edit made while waiting for the remote lock.
            src_file.write_bytes(b"inside-lock")
            events.append("locked")
            yield

        def fake_ssh(host, cmd, stdin=None, **kw):
            if "docker ps -aq --filter label=" in cmd:
                events.append("clean-orphans")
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
                mock.patch.object(vita, "source_files", return_value=[(src_file, "src.cpp")]), \
                mock.patch.object(vita, "remote_lock", lock_that_edits), \
                mock.patch.object(vita, "ssh", side_effect=fake_ssh), \
                mock.patch.object(vita, "publish_unity", side_effect=lambda h, fl: (events.append("publish-unity"), (False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-" + "u" * 16))[1]), \
                mock.patch.object(vita, "send", side_effect=lambda h, fl, rd, *a, **k: (events.append(f"send:{Path(rd).name}"), (False, vita.content_digest(fl)))[1]), \
                mock.patch.object(vita.subprocess, "run", side_effect=fake_run):
            with self.assertRaises(KeyboardInterrupt):
                vita.build(d / "pkg", unity, d / "out")
        self.assertEqual(events[:5], ["locked", "clean-orphans", "publish-unity", "send:src", "send:pkg"])
        self.assertIn("cleanup-on-abort", events)
        self.assertTrue(any("docker rm -f radical-game-build-demo00001-" in c for c in run_cmds))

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
                mock.patch.object(vita, "unity_files", return_value=[]), \
                mock.patch.object(vita, "source_files", return_value=[]), \
                mock.patch.object(vita, "remote_lock", lambda *a, **k: contextlib.nullcontext()), \
                mock.patch.object(vita, "ssh", return_value=""), \
                mock.patch.object(vita, "publish_unity", return_value=(False, "u" * 64, "/opt/vita3k/radical/unity-il2cpp-" + "u" * 16)), \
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


class VitaResult(unittest.TestCase):
    def setUp(self):
        self.d = fresh("vita-result")
        self.run = "/opt/vita3k/out/20261130-120000-i44"

    def write(self, log, report=None):
        (self.d / "radical.log").write_text(log, encoding="utf-8")
        if report is not None:
            (self.d / "icall-report.txt").write_text(report, encoding="utf-8")

    def verdict(self, rc=0, folder=None, frames=None, run_id="R1"):
        return vita_result.verdict(self.d, run_id, 44, rc, self.run if folder is None else folder, frames)

    def test_pass(self):
        self.write("I host     env RADICAL_RUN_ID=R1\nI host     RESULT exit 0\n", "Frames completed: 600\n")
        self.assertIsNone(self.verdict(frames=600))
        self.assertIsNone(self.verdict())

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
