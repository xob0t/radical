"""Tests for the ownership check build.py makes before it reads a game, on synthetic game folders and a synthetic game
pack. No game file is read and nothing is run against a game.

    python -I -m unittest discover -s tools/recovered/tests -v

- No steam_api64.dll, one radical.exe's check rejects (unsigned, or signed by someone else), and Valve's (if
  RADICAL_TEST_VALVE_DLL or work/plugins/steam_api64.dll holds one) with code that isn't a build the pack lists.
- The build hashes taken from the files the pack names, in order; the Valve check before the hashes.
- radical.exe's own check: only exit 0 with its pass line counts.
- The files checked: steam_api64.dll is <data>/Plugins/x86_64/steam_api64.dll beside the metadata, whatever the pack
  says; every file is resolved, and one behind a junction out of the install, or one that isn't a regular file, is
  refused; an anchored path is never joined onto the install.
- The recover stage: Rewind is given exactly the two checked files and its log must say it read them; build.py
  recover refuses before it looks for Rewind.
- --rewind-output: only a recover stage's output with its provenance record is taken, for a build the pack lists,
  each file the one recorded and no other; a folder in the game install, a link out of it, the port's old cache (no
  record) are refused; and importing still runs the ownership check on the install.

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
        self.assertEqual(build.game_build(game, self.known((b"dll bytes", b"metadata bytes")))[0], "build 0")
        with self.assertRaises(build.Refused):
            build.game_build(game, self.known((b"metadata bytes", b"dll bytes")))

    def test_files_from_the_pack(self):
        game = self.game("own-files")
        r = game.resolve()
        self.assertEqual(build.game_files(game, self.pack),
                         (r / "GameAssembly.dll", r / DATA / "il2cpp_data" / "Metadata" / "global-metadata.dat"))

    def test_steam_api_is_derived(self):
        # The file checked is <data>/Plugins/x86_64/steam_api64.dll beside the metadata, whatever else is signed.
        game = self.game("own-derived", Path(__file__))
        self.assertEqual(build.steam_api_file(game, self.pack),
                         (game / DATA / "Plugins" / "x86_64" / "steam_api64.dll").resolve())
        seen = []
        with mock.patch.object(build, "valve_signed", lambda dll: (seen.append(dll), (True, "test"))[1]):
            build.check_game(game, self.known((b"MZ code", b"metadata")))
        self.assertEqual(seen, [(game / DATA / "Plugins" / "x86_64" / "steam_api64.dll").resolve()])

    def junction(self, link, target):
        import _winapi
        _winapi.CreateJunction(str(target), str(link))

    def test_junction_out_of_the_install(self):
        # A junction in the install that leads out of it: the files behind it are not the install's.
        outside = fresh("own-junction-outside")
        meta = outside / "Metadata"
        meta.mkdir()
        (meta / "global-metadata.dat").write_bytes(b"metadata")
        game = self.game("own-junction", Path(__file__))
        import shutil
        shutil.rmtree(game / DATA / "il2cpp_data")
        (game / DATA / "il2cpp_data").mkdir()
        self.junction(game / DATA / "il2cpp_data" / "Metadata", meta)
        pack = self.known((b"MZ code", b"metadata"))
        with mock.patch.object(build, "valve_signed", lambda dll: (True, "test")):
            with self.assertRaises(build.Refused) as e:
                build.check_game(game, pack)
        self.assertIn("outside the install", str(e.exception))

    def test_steam_api_junction_out_of_the_install(self):
        outside = fresh("own-junction-steam")
        (outside / "steam_api64.dll").write_bytes(Path(__file__).read_bytes())
        game = self.game("own-junction-steam-game")
        import shutil
        shutil.rmtree(game / DATA / "Plugins" / "x86_64")
        self.junction(game / DATA / "Plugins" / "x86_64", outside)
        with mock.patch.object(build, "valve_signed", lambda dll: (True, "test")):
            with self.assertRaises(build.Refused) as e:
                build.check_game(game, self.known((b"MZ code", b"metadata")))
        self.assertIn("outside the install", str(e.exception))

    def test_not_a_regular_file(self):
        game = self.game("own-dir-dll")
        (game / DATA / "Plugins" / "x86_64" / "steam_api64.dll").mkdir()
        with mock.patch.object(build, "valve_signed", lambda dll: (True, "test")):
            with self.assertRaises(build.Refused) as e:
                build.check_game(game, self.known((b"MZ code", b"metadata")))
        self.assertIn("not a regular file", str(e.exception))

    def test_anchored_path_cant_leave(self):
        # A path the loader would refuse, given to the check directly: still refused, never joined onto nothing.
        game = self.game("own-anchored").resolve()
        for rel in ("\\Windows\\notepad.exe", "C:Windows\\notepad.exe", "..\\x", "C:\\Windows\\notepad.exe"):
            with self.subTest(rel=rel):
                with self.assertRaises(build.Refused):
                    build.install_file(game, rel)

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

    def recovered(self, name, pack, code=(b"MZ code", b"metadata"), names=("Game",)):
        """A recover stage's output, with its provenance record, as stage_recover writes it."""
        work = fresh(name)
        a = type("A", (), {"rewind_output": None, "game": None, "arch": "x64", "config": "Release", "recovered": []})
        with mock.patch.object(build, "WORK", work):
            p = build.Paths(a, pack)
            asm = p.rewind_out / "assemblies"
            asm.mkdir(parents=True)
            for n in names:
                (asm / f"{n}.dll").write_bytes(f"assembly {n}".encode())
            game = {"build": "build 0", "binary": sha(code[0]), "metadata": sha(code[1]), "steam_api": "0" * 64}
            build.write_record(p, a, "recover", None, [f"assemblies/{n}.dll" for n in names], toolchain_keys=(),
                               extra={"game": game})
        return p.rewind_out

    def test_rewind_output_needs_provenance(self):
        # The port's old cache, or any folder of DLLs with no record from a recover stage that checked the install.
        game = self.game("own-cache-game")
        pack = self.known((b"MZ code", b"metadata"))
        bare = fresh("own-cache-bare")
        (bare / "assemblies").mkdir()
        (bare / "assemblies" / "Game.dll").write_bytes(b"x")
        for src in (bare, bare / "assemblies"):
            with self.assertRaises(build.Refused) as e:
                build.cached_recovery(src, game, pack)
            self.assertIn("no provenance.json", str(e.exception))
        good = self.recovered("own-cache-good", pack)
        src, rec, files = build.cached_recovery(good, game, pack)
        self.assertEqual(sorted(files), ["Game"])
        self.assertEqual(build.cached_recovery(good / "assemblies", game, pack)[0], src)

    def test_rewind_output_must_fit(self):
        game = self.game("own-cache-fit")
        pack = self.known((b"MZ code", b"metadata"))
        other_build = self.recovered("own-cache-otherbuild", pack, code=(b"other", b"code"))
        with self.assertRaises(build.Refused) as e:
            build.cached_recovery(other_build, game, pack)
        self.assertIn("not a build the pack lists", str(e.exception))
        tampered = self.recovered("own-cache-tampered", pack)
        (tampered / "assemblies" / "Game.dll").write_bytes(b"changed")
        with self.assertRaises(build.Refused) as e:
            build.cached_recovery(tampered, game, pack)
        self.assertIn("is not the file", str(e.exception))
        extra = self.recovered("own-cache-extra", pack)
        (extra / "assemblies" / "Planted.dll").write_bytes(b"x")
        with self.assertRaises(build.Refused) as e:
            build.cached_recovery(extra, game, pack)
        self.assertIn("Planted.dll", str(e.exception))
        lacking = self.recovered("own-cache-lacking", make_pack(fresh("own-pack-two"), [(sha(b"MZ code"), sha(b"metadata"), "b")]),
                                 names=("Other",))
        with self.assertRaises(build.Refused):
            build.cached_recovery(lacking, game, pack)

    def test_rewind_output_in_game_refused(self):
        pack = self.known((b"MZ code", b"metadata"))
        game = self.game("own-cache-in")
        inside = game / "rewind"
        good = self.recovered("own-cache-in-src", pack)
        import shutil
        shutil.copytree(good, inside)
        for src in (inside, inside / "assemblies", Path(str(inside).upper())):
            with self.assertRaises(build.Refused) as e:
                build.cached_recovery(src, game, pack)
            self.assertIn("inside the game install", str(e.exception))

    def test_rewind_output_link_refused(self):
        pack = self.known((b"MZ code", b"metadata"))
        game = self.game("own-link")
        cache = self.recovered("own-link-cache", pack)
        elsewhere = fresh("own-link-elsewhere")
        (elsewhere / "assembly Game").write_bytes(b"assembly Game")
        (cache / "assemblies" / "Game.dll").unlink()
        import _winapi
        _winapi.CreateJunction(str(elsewhere), str(cache / "assemblies" / "Game.dll"))
        with self.assertRaises(build.Refused) as e:
            build.cached_recovery(cache, game, pack)
        self.assertIn("outside", str(e.exception))

    def test_rewind_output_runs_the_ownership_check(self):
        # Importing a recorded output still reads the install first: build.py recover --rewind-output refuses an
        # install whose steam_api64.dll isn't Valve's, however good the record.
        pack_dir = fresh("own-import-pack")
        pack = make_pack(pack_dir, [(sha(b"MZ code"), sha(b"metadata"), "build 0")])
        good = self.recovered("own-import-src", pack)
        game = self.game("own-import-game", build.RADICAL_EXE if build.RADICAL_EXE.is_file() else None)
        r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "recover", "--pack", str(pack_dir),
                            "--game", str(game), "--rewind-output", str(good),
                            "--work", str(OUT / "own-import" / "work")], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("refusing to read the game", r.stdout + r.stderr)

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
