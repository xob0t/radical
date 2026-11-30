"""Tests for the ownership check build.py makes before it reads a game, on synthetic game folders and a synthetic game
pack. No game file is read and nothing is run against a game.

    python -I -m unittest discover -s tools/recovered/tests -v

- No steam_api64.dll, one radical.exe's check rejects (unsigned, or signed by someone else), and Valve's (if
  RADICAL_TEST_VALVE_DLL or work/plugins/steam_api64.dll holds one) with code that isn't a build the pack lists.
- The build hashes taken from the files the pack names, in order; the Valve check before the hashes.
- radical.exe's own check: only exit 0 with its pass line counts.
- The recover stage: Rewind is given exactly the two checked files and its log must say it read them; a
  --rewind-output folder inside the game install or holding a link is refused; build.py recover refuses before it
  looks for Rewind.

Everything is written under work/tests/recovered.
"""

import hashlib
import json
import os
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import OUT, TOOLS, build, fresh, valve_dll  # noqa: E402

import pack as packs  # noqa: E402  (on the path through helpers' build import)

DATA = "Fake_Data"


def make_pack(where, builds=(("0" * 64, "1" * 64, "synthetic build"),)):
    """A minimal pack for a game laid out as Unity's IL2CPP players are, under a folder named Fake_Data."""
    where.mkdir(parents=True, exist_ok=True)
    manifest = {
        "format": 1,
        "name": "synthetic",
        "game": {
            "binary": "GameAssembly.dll",
            "metadata": f"{DATA}/il2cpp_data/Metadata/global-metadata.dat",
            "steam_api": f"{DATA}/Plugins/x86_64/steam_api64.dll",
            "builds": [{"name": n, "binary": b, "metadata": m} for b, m, n in builds],
        },
        "assemblies": [{"name": "Game"}],
    }
    (where / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
    return packs.load(where)


def sha(b):
    return hashlib.sha256(b).hexdigest()


class OwnershipCheck(unittest.TestCase):
    """build.check_game on synthetic game folders. Only radical.exe's own check decides about steam_api64.dll."""

    @classmethod
    def setUpClass(cls):
        cls.pack = make_pack(fresh("own-pack"))

    def game(self, name, steam=None, code=(b"MZ code", b"metadata")):
        root = fresh(name) / "game"
        plugins = root / DATA / "Plugins" / "x86_64"
        plugins.mkdir(parents=True)
        if steam:
            (plugins / "steam_api64.dll").write_bytes(Path(steam).read_bytes())
        meta = root / DATA / "il2cpp_data" / "Metadata"
        meta.mkdir(parents=True)
        (root / "GameAssembly.dll").write_bytes(code[0])
        (meta / "global-metadata.dat").write_bytes(code[1])
        return root

    def known(self, *codes):
        """The pack, with these (binary, metadata) bytes as known builds."""
        return make_pack(fresh("own-pack-known"), [(sha(b), sha(m), f"build {i}") for i, (b, m) in enumerate(codes)])

    def refused(self, game, text, pack=None):
        with self.assertRaises(build.Refused) as e:
            build.check_game(game, pack or self.pack)
        self.assertIn(text, str(e.exception))

    def test_no_steam_api(self):
        self.refused(self.game("own-none"), "steam_api64.dll")

    def test_unsigned(self):
        if not build.RADICAL_EXE.is_file():
            self.skipTest("no build/radical.exe")
        self.refused(self.game("own-unsigned", build.RADICAL_EXE), "is not Valve's")

    def test_other_signer(self):
        other = Path(sys.executable)  # python.org's interpreter is signed by the Python Software Foundation
        if not build.RADICAL_EXE.is_file():
            self.skipTest("no build/radical.exe")
        self.refused(self.game("own-other", other), "is not Valve's")

    def test_without_radical_exe(self):
        with mock.patch.object(build, "RADICAL_EXE", OUT / "no-such-radical.exe"):
            self.refused(self.game("own-noexe", sys.executable), "to check it with")

    def test_valve_but_other_build(self):
        src = valve_dll()
        if not build.RADICAL_EXE.is_file() or not src:
            self.skipTest("no build/radical.exe or no Valve steam_api64.dll")
        self.refused(self.game("own-otherbuild", src), "not a build the rules were written for")

    def test_build_hashes(self):
        game = self.game("own-hashes", code=(b"dll bytes", b"metadata bytes"))
        with self.assertRaises(build.Refused):
            build.game_build(game, self.pack)
        self.assertEqual(build.game_build(game, self.known((b"dll bytes", b"metadata bytes"))), "build 0")
        with self.assertRaises(build.Refused):
            build.game_build(game, self.known((b"metadata bytes", b"dll bytes")))

    def test_files_from_the_pack(self):
        game = Path("C:/somewhere/game")
        self.assertEqual(build.game_files(game, self.pack),
                         (game / "GameAssembly.dll", game / DATA / "il2cpp_data" / "Metadata" / "global-metadata.dat"))

    def test_valve_check_comes_first(self):
        # Matching code doesn't help when steam_api64.dll fails.
        game = self.game("own-order", build.RADICAL_EXE if build.RADICAL_EXE.is_file() else None, code=(b"a", b"b"))
        with self.assertRaises(build.Refused):
            build.check_game(game, self.known((b"a", b"b")))

    def test_valve_dll_passes(self):
        src = valve_dll()
        if not build.RADICAL_EXE.is_file() or not src:
            self.skipTest("no build/radical.exe or no Valve steam_api64.dll")
        ok, why = build.valve_signed(src)
        self.assertTrue(ok, why)
        self.assertEqual(why, f"{src}: {build.VALVE_OK}")

    def test_check_output(self):
        # Only exit 0 with radical.exe's own pass line counts. A wrapper that exits 0 and prints nothing, or prints
        # something else, a timeout and a launch error are refusals.
        dll = OUT / "some" / "steam_api64.dll"
        done = lambda code, out: subprocess.CompletedProcess([], code, out, "")
        cases = [
            (done(0, ""), False, "printed ''"),
            (done(0, f"{dll}: valid signature, but the signer's organization is 'X', not Valve Corp.\n"), False, "not "),
            (done(0, f"{dll}: {build.VALVE_OK}\nextra\n"), False, "printed"),
            (done(0, f"{OUT / 'other.dll'}: {build.VALVE_OK}\n"), False, "printed"),
            (done(1, f"{dll}: {build.VALVE_OK}\n"), False, build.VALVE_OK),
            (done(1, ""), False, "exit 1, no output"),
            (subprocess.TimeoutExpired("radical.exe", build.CHECK_TIMEOUT), False, "no answer"),
            (OSError("bad exe"), False, "didn't start"),
            (done(0, f"{dll}: {build.VALVE_OK}\n"), True, build.VALVE_OK),
        ]
        with mock.patch.object(build, "RADICAL_EXE", Path(__file__)):
            for result, ok, text in cases:
                with self.subTest(result=result):
                    def fake(cmd, **kw):
                        self.assertEqual(kw.get("timeout"), build.CHECK_TIMEOUT)
                        if isinstance(result, BaseException):
                            raise result
                        return result
                    with mock.patch.object(build.subprocess, "run", fake):
                        got, why = build.valve_signed(dll)
                    self.assertEqual(got, ok, why)
                    self.assertIn(text, why)

    def test_rewind_reads_the_checked_pair(self):
        # A stale copy under a shorter path in the game folder: given the folder, Rewind would pick it. It must be
        # given the two files the check hashed, and its log must say it read them.
        game = self.game("own-pair", Path(__file__), code=(b"real dll", b"real metadata"))  # valve_signed is faked
        stale = game / "a"
        stale.mkdir()
        (stale / "GameAssembly.dll").write_bytes(b"stale dll")
        (stale / "global-metadata.dat").write_bytes(b"stale metadata")
        pack = self.known((b"real dll", b"real metadata"))
        a = type("A", (), {"rewind_output": None, "game": str(game), "arch": "x64", "config": "Release",
                           "rewind": __file__, "signatures": __file__})  # exist; never run
        with mock.patch.object(build, "WORK", OUT / "own-pair"):
            p = build.Paths(a, pack)
        p.root.mkdir(parents=True)
        seen = []

        def fake_run(cmd, out=None, **kw):
            seen.append([str(c) for c in cmd])
            Path(out).write_text(f"binary:   {game / 'GameAssembly.dll'} (0.0 MB)\n"
                                 f"metadata: {stale / 'global-metadata.dat'} (0.0 MB)\n", encoding="utf-8")
            return 0

        with mock.patch.object(build, "valve_signed", lambda dll: (True, "test")), \
                mock.patch.object(build, "run", fake_run), mock.patch.object(build, "WORK", OUT):
            with self.assertRaises(SystemExit) as e:
                build.stage_recover(p, a)
        dll, meta = build.game_files(game.resolve(), pack)
        self.assertTrue(seen, str(e.exception))
        cmd = seen[0]
        self.assertEqual(cmd[1:5], ["decompile", str(dll), "--metadata", str(meta)])
        self.assertNotIn(str(game.resolve()), cmd[5:])
        # The fake log names the stale metadata: refused, and the output removed.
        self.assertIn("refusing Rewind's output", str(e.exception))
        self.assertIn(str(stale / "global-metadata.dat"), str(e.exception))
        self.assertFalse(p.rewind_out.exists())

    def test_rewind_output_in_game_refused(self):
        names = ["Game", "Lib"]
        game = self.game("own-cache")
        cache = game / "rewind" / "assemblies"
        cache.mkdir(parents=True)
        for n in names:
            (cache / f"{n}.dll").write_bytes(b"x")
        for src in (game, cache, Path(str(cache).upper())):
            with self.assertRaises(build.Refused) as e:
                build.cached_assemblies(src, game, names)
            self.assertIn("inside the game install", str(e.exception))
        outside = fresh("own-cache-ok")
        for n in names + ["Other"]:
            (outside / f"{n}.dll").write_bytes(b"x")
        src, files = build.cached_assemblies(outside, game, names)
        self.assertEqual(sorted(files), sorted(names + ["Other"]))
        self.assertTrue(all(f.parent == src for f in files.values()))
        with self.assertRaises(build.Refused) as e:
            build.cached_assemblies(outside, game, names + ["Missing"])
        self.assertIn("lacks Missing", str(e.exception))

    def test_rewind_output_link_refused(self):
        game = self.game("own-link")
        cache = fresh("own-link-cache")
        elsewhere = fresh("own-link-elsewhere")
        (cache / "Game.dll").write_bytes(b"x")
        (elsewhere / "Evil.dll").write_bytes(b"x")
        try:
            os.symlink(elsewhere / "Evil.dll", cache / "Evil.dll")
        except OSError:
            # Without the symlink privilege: a junction, which any user may make, named like a DLL.
            import _winapi
            _winapi.CreateJunction(str(elsewhere), str(cache / "Evil.dll"))
        with self.assertRaises(build.Refused) as e:
            build.cached_assemblies(cache, game, ["Game"])
        self.assertIn("outside", str(e.exception))

    def test_recover_stage_refuses(self):
        # A pack whose toolchain names no Rewind: the stage must refuse on the ownership check, before it looks for one.
        game = self.game("own-recover", build.RADICAL_EXE if build.RADICAL_EXE.is_file() else None)
        r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "recover", "--pack", str(self.pack.dir),
                            "--game", str(game), "--work", str(OUT / "own-recover" / "work")],
                           capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("refusing to read the game", r.stdout + r.stderr)
        self.assertNotIn("no rewind", (r.stdout + r.stderr).lower())

    def test_stages_need_a_pack(self):
        r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "repair", "--work", str(OUT / "nopack")],
                           capture_output=True, text=True, timeout=60)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("needs a game pack", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
