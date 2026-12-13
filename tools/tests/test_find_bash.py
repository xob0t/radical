"""Unit tests for tools/find_bash.py: Windows WSL stub avoidance and POSIX pass-through.

    python -I -m unittest discover -s tools/tests -p test_find_bash.py -v
"""

import importlib.util
import os
import shutil
import unittest
from pathlib import Path
from unittest import mock

TOOL = Path(__file__).resolve().parents[1] / "find_bash.py"
_spec = importlib.util.spec_from_file_location("radical_find_bash_under_test", TOOL)
fb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fb)


class FindBashTest(unittest.TestCase):
    def _win_env(self, **extra):
        env = {
            "WINDIR": r"C:\Windows",
            "SystemRoot": r"C:\Windows",
            "ProgramFiles": r"C:\Program Files",
            "ProgramFiles(x86)": r"C:\Program Files (x86)",
            "LOCALAPPDATA": r"C:\Users\tester\AppData\Local",
            "PATH": r"C:\Windows\System32;C:\Users\tester\AppData\Local\Microsoft\WindowsApps",
        }
        env.update(extra)
        return env

    def test_windows_system32_and_wsl_stubs_prefer_git_bash(self):
        git_bash = r"C:\Program Files\Git\bin\bash.exe"
        stubs = (
            r"C:\Windows\System32\bash.exe",
            r"C:\Windows\SysWOW64\bash.exe",
            r"C:\Windows\Sysnative\bash.exe",
            "C:/Windows/System32/bash.EXE",
            r"C:\Users\tester\AppData\Local\Microsoft\WindowsApps\bash.EXE",
            r"C:\Program Files\WSL\bash.exe",
        )
        for stub in stubs:
            with self.subTest(stub=stub):
                def fake_which(cmd, path=None, _stub=stub):
                    if cmd == "bash" and path is None:
                        return _stub
                    return None

                with mock.patch.dict(os.environ, self._win_env(), clear=True), \
                        mock.patch.object(os, "name", "nt"), \
                        mock.patch.object(shutil, "which", side_effect=fake_which), \
                        mock.patch.object(os.path, "isfile", side_effect=lambda p: p == git_bash):
                    self.assertEqual(fb.find_bash(), git_bash)

    def test_windows_custom_non_stub_bash_kept(self):
        custom = r"D:\msys64\usr\bin\bash.exe"
        with mock.patch.dict(os.environ, self._win_env(), clear=True), \
                mock.patch.object(os, "name", "nt"), \
                mock.patch.object(shutil, "which", return_value=custom), \
                mock.patch.object(os.path, "isfile", return_value=True):
            self.assertEqual(fb.find_bash(), custom)

    def test_windows_git_relative_custom_install(self):
        for git_exe, expected in (
            (r"D:\Tools\Git\cmd\git.exe", r"D:\Tools\Git\bin\bash.exe"),
            (r"D:\Tools\Git\mingw64\bin\git.exe", r"D:\Tools\Git\bin\bash.exe"),
        ):
            with self.subTest(git_exe=git_exe):
                def fake_which(cmd, path=None, _git=git_exe):
                    if cmd == "bash" and path is None:
                        return r"C:\Windows\System32\bash.exe"
                    if cmd == "git":
                        return _git
                    return None

                with mock.patch.dict(os.environ, self._win_env(), clear=True), \
                        mock.patch.object(os, "name", "nt"), \
                        mock.patch.object(shutil, "which", side_effect=fake_which), \
                        mock.patch.object(os.path, "isfile", side_effect=lambda p: p == expected):
                    self.assertEqual(fb.find_bash(), expected)

    def test_windows_standard_locations_priority(self):
        ordered = (
            r"C:\Program Files\Git\bin\bash.exe",
            r"C:\Program Files\Git\usr\bin\bash.exe",
            r"C:\Program Files (x86)\Git\bin\bash.exe",
            r"C:\Users\tester\AppData\Local\Programs\Git\bin\bash.exe",
        )
        for target in ordered:
            with self.subTest(target=target):
                def fake_which(cmd, path=None):
                    return r"C:\Windows\System32\bash.exe" if (cmd == "bash" and path is None) else None

                with mock.patch.dict(os.environ, self._win_env(), clear=True), \
                        mock.patch.object(os, "name", "nt"), \
                        mock.patch.object(shutil, "which", side_effect=fake_which), \
                        mock.patch.object(os.path, "isfile", side_effect=lambda p: p == target):
                    self.assertEqual(fb.find_bash(), target)

    def test_windows_later_non_stub_on_path_when_no_git_bash(self):
        later = r"D:\msys64\usr\bin\bash.exe"

        def fake_which(cmd, path=None):
            if cmd != "bash":
                return None
            if path is None:
                return r"C:\Windows\System32\bash.exe"
            self.assertNotIn("System32", path)
            self.assertIn(r"D:\msys64\usr\bin", path)
            return later

        env = self._win_env(PATH=r"C:\Windows\System32;D:\msys64\usr\bin")
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(os, "name", "nt"), \
                mock.patch.object(shutil, "which", side_effect=fake_which), \
                mock.patch.object(os.path, "isfile", return_value=False):
            self.assertEqual(fb.find_bash(), later)

    def test_windows_falls_back_to_stub_when_no_native_bash(self):
        stub = r"C:\Windows\System32\bash.exe"
        with mock.patch.dict(os.environ, self._win_env(), clear=True), \
                mock.patch.object(os, "name", "nt"), \
                mock.patch.object(shutil, "which", side_effect=lambda cmd: stub if cmd == "bash" else None), \
                mock.patch.object(os.path, "isfile", return_value=False):
            self.assertEqual(fb.find_bash(), stub)

    def test_windows_none_when_no_bash_anywhere(self):
        with mock.patch.dict(os.environ, self._win_env(), clear=True), \
                mock.patch.object(os, "name", "nt"), \
                mock.patch.object(shutil, "which", return_value=None), \
                mock.patch.object(os.path, "isfile", return_value=False):
            self.assertIsNone(fb.find_bash())

    def test_windows_custom_windir_env(self):
        git_bash = r"C:\Program Files\Git\bin\bash.exe"
        stub = r"D:\WinOS\System32\bash.exe"
        env = self._win_env(WINDIR=r"D:\WinOS", SystemRoot=r"D:\WinOS")
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(os, "name", "nt"), \
                mock.patch.object(shutil, "which", side_effect=lambda cmd, path=None: stub if (cmd == "bash" and path is None) else None), \
                mock.patch.object(os.path, "isfile", side_effect=lambda p: p == git_bash):
            self.assertEqual(fb.find_bash(), git_bash)

    def test_posix_returns_which_directly(self):
        with mock.patch.object(os, "name", "posix"), \
                mock.patch.object(shutil, "which", return_value="/usr/bin/bash") as w, \
                mock.patch.object(os.path, "isfile", return_value=True):
            self.assertEqual(fb.find_bash(), "/usr/bin/bash")
            w.assert_called_once_with("bash")

        with mock.patch.object(os, "name", "posix"), \
                mock.patch.object(shutil, "which", return_value=None) as w, \
                mock.patch.object(os.path, "isfile", return_value=True):
            self.assertIsNone(fb.find_bash())
            w.assert_called_once_with("bash")


if __name__ == "__main__":
    unittest.main()
