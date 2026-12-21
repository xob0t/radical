"""Windows host startup checks on synthetic files. CTest supplies the executable of the current build."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

WORK = Path(__file__).resolve().parents[2] / "work" / "tests"


class HostRefusal(unittest.TestCase):
    """radical.exe on a synthetic game folder: store-agnostic startup, --steam-appid, --plugins and manifest checks."""

    def game(self, name, with_plugins=True):
        tmp = tempfile.TemporaryDirectory(prefix=name + "-", dir=WORK)
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        data = root / "game" / "Fake_Data"
        data.mkdir(parents=True)
        if with_plugins:
            plugins = data / "Plugins" / "x86_64"
            plugins.mkdir(parents=True)
            (plugins / "Other.dll").write_bytes(b"MZ")
        return root

    def run_host_raw(self, *argv):
        env = {k: v for k, v in os.environ.items() if not k.startswith("RADICAL_")}
        env.update(RADICAL_WINDOW="hidden", RADICAL_AUDIO="null")
        r = subprocess.run([str(EXE), *argv], capture_output=True, text=True, env=env, timeout=120)
        return r.returncode, r.stdout + r.stderr

    def run_host(self, root, *extra):
        return self.run_host_raw("--game", str(root / "game"), "--frames", "1", "--work", str(root / "w"), *extra)

    def test_no_steam_api_does_not_refuse(self):
        # A game folder with no Plugins/ and no steam_api64.dll is not refused for Steam; it proceeds to load
        # GameAssembly.dll and writes no steam_appid.txt.
        root = self.game("host-nosteam", with_plugins=False)
        rc, out = self.run_host(root)
        self.assertEqual(rc, 1, out)  # no GameAssembly.dll in the synthetic fixture
        log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertNotIn("steam_api64.dll", out + log)
        self.assertIn("LoadLibrary", log)
        self.assertFalse((root / "w" / "run" / "steam_appid.txt").exists())

    def test_steam_appid_option(self):
        for valid in ("1", "480", "4294967295"):
            with self.subTest(valid=valid):
                root = self.game(f"host-appid-{valid}", with_plugins=False)
                rc, out = self.run_host(root, "--steam-appid", valid)
                self.assertEqual(rc, 1, out)
                self.assertEqual((root / "w" / "run" / "steam_appid.txt").read_text(encoding="utf-8"), valid)
        for bad in ("not-a-number", "", "0", "0000", "-1", "+480", "4294967296", "999999999999999999999", "480x"):
            with self.subTest(bad=bad):
                rc2, out2 = self.run_host(self.game("host-bad-appid", with_plugins=False), "--steam-appid", bad)
                self.assertEqual(rc2, 2, out2)
                self.assertIn("--steam-appid", out2)

    def test_steam_appid_removed_when_omitted(self):
        root = self.game("host-appid-clear", with_plugins=False)
        appid_file = root / "w" / "run" / "steam_appid.txt"
        rc, out = self.run_host(root, "--steam-appid", "480")
        self.assertEqual(rc, 1, out)
        self.assertEqual(appid_file.read_text(encoding="utf-8"), "480")
        # A subsequent run in the same --work without --steam-appid must remove the stale file.
        rc2, out2 = self.run_host(root)
        self.assertEqual(rc2, 1, out2)
        self.assertFalse(appid_file.exists(), "stale steam_appid.txt was not removed")
        log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("LoadLibrary", log)

    def test_steam_appid_write_failure(self):
        root = self.game("host-appid-write-fail", with_plugins=False)
        # Pre-creating steam_appid.txt as a directory makes fopen(L"wb") fail reliably on Windows.
        (root / "w" / "run" / "steam_appid.txt").mkdir(parents=True)
        rc, out = self.run_host(root, "--steam-appid", "480")
        self.assertEqual(rc, 1, out)
        self.assertIn("cannot write", out)
        log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("cannot write", log)
        self.assertNotIn("LoadLibrary", log)
        # Omitting --steam-appid when a stale entry cannot be removed also fails explicitly.
        rc2, out2 = self.run_host(root)
        self.assertEqual(rc2, 1, out2)
        self.assertIn("cannot remove stale", out2)
        log2 = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("cannot remove stale", log2)
        self.assertNotIn("LoadLibrary", log2)

    def test_check_steam_api_removed(self):
        rc, out = self.run_host(self.game("host-removed"), "--check-steam-api", "steam_api64.dll")
        self.assertEqual(rc, 2, out)

    def test_plugins_missing_folder(self):
        root = self.game("host-typo")
        rc, out = self.run_host(root, "--plugins", str(root / "no-such-folder"))
        self.assertEqual(rc, 2, out)

    def test_plugins_lacking_game_plugins(self):
        root = self.game("host-lacking")
        (root / "plugins").mkdir()
        rc, out = self.run_host(root, "--plugins", str(root / "plugins"))
        self.assertEqual(rc, 2, out)
        self.assertIn("lacks the game's plugins", out)
        log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("lacks the game's plugins", log)

    def test_frames_option(self):
        for valid in ("1", "60", "2147483647"):
            with self.subTest(valid=valid):
                root = self.game(f"host-frames-ok-{valid}", with_plugins=False)
                rc, out = self.run_host_raw("--game", str(root / "game"), "--frames", valid, "--work", str(root / "w"))
                self.assertEqual(rc, 1, out)  # past CLI validation, stopped at LoadLibrary
                log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
                self.assertIn("LoadLibrary", log)
        for bad in ("", "0", "0000", "-1", "+10", "abc", "10x", "2147483648", "999999999999999999999"):
            with self.subTest(bad=bad):
                root = self.game("host-frames-bad", with_plugins=False)
                rc, out = self.run_host_raw("--game", str(root / "game"), "--frames", bad, "--work", str(root / "w"))
                self.assertEqual(rc, 2, out)
                self.assertIn("--frames", out)
        root = self.game("host-frames-missing", with_plugins=False)
        rc, out = self.run_host_raw("--game", str(root / "game"), "--work", str(root / "w"), "--frames")
        self.assertEqual(rc, 2, out)

    def test_find_data_dir_ignores_file_and_bare_suffix(self):
        # A regular file named *_Data and a directory literally named _Data must both be skipped.
        tmp = tempfile.TemporaryDirectory(prefix="host-datadir-skip-", dir=WORK)
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        game = root / "game"
        game.mkdir()
        (game / "AAA_Data").write_bytes(b"not a directory")
        (game / "_Data").mkdir()
        (game / "RealGame_Data").mkdir()
        rc, out = self.run_host(root)
        self.assertEqual(rc, 1, out)
        log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("RealGame_Data", log)
        self.assertIn("LoadLibrary", log)

        # When only a file *_Data and bare _Data exist, fail cleanly and flush radical.log.
        tmp2 = tempfile.TemporaryDirectory(prefix="host-datadir-none-", dir=WORK)
        self.addCleanup(tmp2.cleanup)
        root2 = Path(tmp2.name)
        game2 = root2 / "game"
        game2.mkdir()
        (game2 / "OnlyFile_Data").write_bytes(b"not a directory")
        (game2 / "_Data").mkdir()
        rc2, out2 = self.run_host(root2)
        self.assertEqual(rc2, 1, out2)
        log2 = (root2 / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("no *_Data folder", log2)

    def test_game_assembly_without_manifest(self):
        root = self.game("host-manifest")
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
        root = self.game("host-manifest-hash")
        build_dir = root / "build"
        meta = build_dir / "Data" / "il2cpp_data" / "Metadata"
        meta.mkdir(parents=True)
        (meta / "global-metadata.dat").write_bytes(b"metadata")
        (build_dir / "GameAssembly.dll").write_bytes(b"MZ dll")
        h = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
        args = ("--game-assembly", str(build_dir / "GameAssembly.dll"), "--il2cpp-data", str(build_dir / "Data" / "il2cpp_data"))
        (build_dir / "radical-manifest.txt").write_text(f"GameAssembly.dll {h(build_dir / 'GameAssembly.dll')}\nglobal-metadata.dat {'0' * 64}\n")
        rc, out = self.run_host(root, *args)
        self.assertEqual(rc, 2, out)
        self.assertIn("global-metadata.dat is not the one built", out)
        (build_dir / "radical-manifest.txt").write_text(f"GameAssembly.dll {h(build_dir / 'GameAssembly.dll')}\n"
                                                        f"global-metadata.dat {h(meta / 'global-metadata.dat')}\n")
        rc, out = self.run_host(root, *args)
        self.assertEqual(rc, 1, out)  # past the manifest, stopped trying to LoadLibrary the synthetic DLL
        log = (root / "w" / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
        self.assertIn("LoadLibrary", log)


if __name__ == "__main__":
    if len(sys.argv) < 2 or not Path(sys.argv[1]).is_file():
        sys.exit("usage: host_refusal_test.py <path to built radical.exe> [unittest options]")
    EXE = Path(sys.argv.pop(1)).resolve()
    WORK.mkdir(parents=True, exist_ok=True)
    unittest.main()
