"""Tests for the store-agnostic build identity check build.py makes before it reads a game, on synthetic game folders
and a synthetic game pack. No game file is read and nothing is run against a game.

    python -I -m unittest discover -s tools/recovered/tests -v

- Build identity passes with no Plugins folder and no steam_api64.dll when binary and metadata match a build the pack
  lists (including multiple store builds such as Steam and GOG), and fails when hashes don't match or a file is missing.
- The build hashes are taken from the files the pack names, in order.
- Every file is resolved, and one behind a junction out of the install, or one that isn't a regular file, is refused;
  an anchored path is never joined onto the install.
- The recover stage: Rewind is given exactly the two checked files and its log must say it read them; build.py
  recover refuses before it looks for Rewind.
- --rewind-output: only a recover stage's output with its provenance record is taken, for a build the pack lists,
  each file the one recorded and no other; a folder in the game install, a link out of it, and a folder with no record
  are refused; and importing still runs the build identity check on the install.

Everything is written under work/tests/recovered.
"""

import hashlib
import json
import shutil
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import OUT, TOOLS, build, fresh  # noqa: E402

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


class BuildIdentityCheck(unittest.TestCase):
    """build.check_game on synthetic game folders: store-agnostic SHA-256 build identity and install containment."""

    @classmethod
    def setUpClass(cls):
        cls.pack = make_pack(fresh("own-pack"))

    def game(self, name, code=(b"MZ code", b"metadata")):
        root = fresh(name) / "game"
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

    def test_passes_without_steam_api(self):
        # No Plugins/ folder and no steam_api64.dll: matching binary and metadata pass.
        game = self.game("own-nosteam", code=(b"gog dll", b"gog metadata"))
        pack = make_pack(fresh("own-pack-stores"), [
            (sha(b"steam dll"), sha(b"steam metadata"), "Steam build 1"),
            (sha(b"gog dll"), sha(b"gog metadata"), "GOG build 1"),
        ])
        checked = build.check_game(game, pack)
        self.assertEqual(checked.build, "GOG build 1")
        self.assertEqual(checked.hashes, {"binary": sha(b"gog dll"), "metadata": sha(b"gog metadata")})
        self.assertFalse(hasattr(checked, "steam_api"))

    def test_unknown_build_refused(self):
        self.refused(self.game("own-otherbuild"), "not a build the pack lists")

    def test_missing_files_refused(self):
        game = self.game("own-missing")
        (game / "GameAssembly.dll").unlink()
        self.refused(game, "GameAssembly.dll")
        game2 = self.game("own-missing-meta")
        (game2 / DATA / "il2cpp_data" / "Metadata" / "global-metadata.dat").unlink()
        self.refused(game2, "global-metadata.dat")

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

    def junction(self, link, target):
        import _winapi
        _winapi.CreateJunction(str(target), str(link))

    def test_junction_out_of_the_install(self):
        # A junction in the install that leads out of it: the files behind it are not the install's.
        outside = fresh("own-junction-outside")
        meta = outside / "Metadata"
        meta.mkdir()
        (meta / "global-metadata.dat").write_bytes(b"metadata")
        game = self.game("own-junction")
        shutil.rmtree(game / DATA / "il2cpp_data")
        (game / DATA / "il2cpp_data").mkdir()
        self.junction(game / DATA / "il2cpp_data" / "Metadata", meta)
        pack = self.known((b"MZ code", b"metadata"))
        with self.assertRaises(build.Refused) as e:
            build.check_game(game, pack)
        self.assertIn("outside the install", str(e.exception))

    def test_not_a_regular_file(self):
        game = self.game("own-dir-dll")
        (game / "GameAssembly.dll").unlink()
        (game / "GameAssembly.dll").mkdir()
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

    def test_rewind_reads_the_checked_pair(self):
        # A stale copy under a shorter path in the game folder: given the folder, Rewind would pick it. It must be
        # given the two files the check hashed, and its log must say it read them.
        game = self.game("own-pair", code=(b"real dll", b"real metadata"))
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

        with mock.patch.object(build, "run", fake_run), mock.patch.object(build, "WORK", OUT):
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
            game = {"build": "build 0", "binary": sha(code[0]), "metadata": sha(code[1])}
            build.write_record(p, a, "recover", None, [f"assemblies/{n}.dll" for n in names], toolchain_keys=(),
                               extra={"game": game})
        return p.rewind_out

    def test_rewind_output_needs_provenance(self):
        # Any folder of DLLs with no record from a recover stage that checked the install is refused.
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

    def test_rewind_output_runs_the_build_check(self):
        # Importing a recorded output still checks the install's build identity first.
        pack_dir = fresh("own-import-pack")
        pack = make_pack(pack_dir, [(sha(b"MZ code"), sha(b"metadata"), "build 0")])
        good = self.recovered("own-import-src", pack)
        game = self.game("own-import-game", code=(b"other dll", b"other metadata"))
        r = subprocess.run([sys.executable, "-I", str(TOOLS / "build.py"), "recover", "--pack", str(pack_dir),
                            "--game", str(game), "--rewind-output", str(good),
                            "--work", str(OUT / "own-import" / "work")], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("refusing to read the game", r.stdout + r.stderr)

    def test_recover_stage_refuses(self):
        # A pack whose toolchain names no Rewind: the stage must refuse on build identity, before it looks for Rewind.
        game = self.game("own-recover")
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


class MonoBuildIdentityAndRecover(unittest.TestCase):
    """Direct-Mono pack mode: SHA-256 build identity over game.builds[*].files and Rewind-free stage_recover."""

    def make_mono_game(self, name, dlls=None, extra_files=None):
        root = fresh(name) / "game"
        managed = root / DATA / "Managed"
        managed.mkdir(parents=True)
        for fname, content in (dlls or {"Game.dll": b"game il", "Helper.dll": b"helper il", "mscorlib.dll": b"bcl"}).items():
            (managed / fname).write_bytes(content)
        for rel, content in (extra_files or {}).items():
            p = root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(content)
        return root

    def make_mono_pack(self, where, builds, assemblies=("Game",), binary=None):
        where.mkdir(parents=True, exist_ok=True)
        game_obj = {
            "scripting": "mono",
            "managed_dir": f"{DATA}/Managed",
            "builds": builds,
        }
        if binary is not None:
            game_obj["binary"] = binary
        manifest = {
            "format": 1,
            "name": "mono-synthetic",
            "game": game_obj,
            "assemblies": [{"name": n} for n in assemblies],
        }
        (where / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        return packs.load(where)

    def test_mono_check_game_and_recover_without_rewind(self):
        game = self.make_mono_game("mono-rec-ok",
                                   dlls={"Game.dll": b"game v1", "Helper.dll": b"helper v1",
                                         "UnityEngine.CoreModule.dll": b"ue", "Unpinned.dll": b"rogue"},
                                   extra_files={"Game.exe": b"exe v1"})
        pack = self.make_mono_pack(
            fresh("mono-pack-ok"),
            builds=[{
                "name": "Mono Steam v1",
                "binary": sha(b"exe v1"),
                "files": {
                    f"{DATA}/Managed/Game.dll": sha(b"game v1"),
                    f"{DATA}/Managed/Helper.dll": sha(b"helper v1"),
                    f"{DATA}/Managed/UnityEngine.CoreModule.dll": sha(b"ue"),
                },
            }],
            assemblies=("Game", "Helper"),
            binary="Game.exe",
        )
        checked = build.check_game(game, pack)
        self.assertEqual(checked.build, "Mono Steam v1")
        self.assertIsNone(checked.metadata)
        self.assertEqual(checked.hashes["files"][f"{DATA}/Managed/Game.dll"], sha(b"game v1"))
        self.assertEqual(checked.hashes["files"]["Game.exe"], sha(b"exe v1"))

        work = fresh("mono-rec-work")
        a = type("A", (), {"rewind_output": None, "game": str(game), "arch": "x64", "config": "Release",
                           "backend": "dn2cpp", "recovered": []})()
        with mock.patch.object(build, "WORK", work):
            p = build.Paths(a, pack)
            p.root.mkdir(parents=True, exist_ok=True)
            build.stage_recover(p, a)
            asm_dir = p.rewind_out / "assemblies"
            # Unpinned.dll must NOT be staged into rewind/assemblies/.
            self.assertEqual(sorted(f.name for f in asm_dir.glob("*.dll")),
                             ["Game.dll", "Helper.dll", "UnityEngine.CoreModule.dll"])
            self.assertEqual((asm_dir / "Game.dll").read_bytes(), b"game v1")
            rec = json.loads((p.rewind_out / build.PROVENANCE).read_text(encoding="utf-8"))
            self.assertEqual(rec["scripting"], "mono")
            self.assertEqual(rec["toolchain"], {})
            self.assertEqual(rec["game"]["build"], "Mono Steam v1")
            # Provenance chain check for repair succeeds cleanly against this recover record.
            build.check_recover_record(rec, pack)
            build.check_outputs(rec, p.rewind_out, "recover", exact=(asm_dir, "*.dll"))

    def test_mono_refuses_unknown_build_and_junction_escape(self):
        game = self.make_mono_game("mono-rec-bad", dlls={"Game.dll": b"wrong bytes"})
        pack = self.make_mono_pack(
            fresh("mono-pack-bad"),
            builds=[{"name": "v1", "files": {f"{DATA}/Managed/Game.dll": sha(b"expected bytes")}}],
        )
        with self.assertRaises(build.Refused) as e:
            build.check_game(game, pack)
        self.assertIn("not a build the pack lists", str(e.exception))

        # Junction pointing outside install must be refused.
        outside = fresh("mono-junction-outside")
        (outside / "Game.dll").write_bytes(b"expected bytes")
        game2 = fresh("mono-junction-game") / "game"
        (game2 / DATA).mkdir(parents=True)
        import _winapi
        _winapi.CreateJunction(str(outside), str(game2 / DATA / "Managed"))
        with self.assertRaises(build.Refused) as e:
            build.check_game(game2, pack)
        self.assertIn("outside the install", str(e.exception))

    def test_mono_refuses_rewind_output_flag(self):
        game = self.make_mono_game("mono-no-rewind-out", dlls={"Game.dll": b"g"})
        pack = self.make_mono_pack(
            fresh("mono-pack-no-rw"),
            builds=[{"name": "v1", "files": {f"{DATA}/Managed/Game.dll": sha(b"g")}}],
        )
        work = fresh("mono-no-rw-work")
        a = type("A", (), {"rewind_output": str(work / "old"), "game": str(game), "arch": "x64", "config": "Release",
                           "backend": "dn2cpp", "recovered": []})()
        with mock.patch.object(build, "WORK", work):
            p = build.Paths(a, pack)
            p.root.mkdir(parents=True, exist_ok=True)
            with self.assertRaises(SystemExit) as e:
                build.stage_recover(p, a)
            self.assertIn("--rewind-output", str(e.exception))


if __name__ == "__main__":
    unittest.main()
