"""Exercise GC test staging with local Git repositories and standalone source copies."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
STAGE = REPO / "tools" / "dn2cpp-radical" / "stage_bdwgc.py"
GC = Path("third_party/bdwgc-upstream/extra/gc.c")


@unittest.skipUnless(shutil.which("git"), "needs git")
class StageBdwgcTest(unittest.TestCase):
    def setUp(self):
        work = REPO / "work" / "tests"
        work.mkdir(parents=True, exist_ok=True)
        tmp = tempfile.TemporaryDirectory(dir=work)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.out = self.root / "out"
        self.patch = self.root / "gc.patch"
        path = GC.as_posix()
        self.patch.write_bytes((f"diff --git a/{path} b/{path}\n--- a/{path}\n+++ b/{path}\n"
                                "@@ -1 +1 @@\n-original\n+patched\n").encode())
        self.source = self.root / "dn2cpp"
        (self.source / GC).parent.mkdir(parents=True)
        (self.source / GC).write_bytes(b"original\n")
        self.git("init", "-q")

    def git(self, *args):
        subprocess.run(["git", "-c", "core.autocrlf=false", "-c", "user.name=test", "-c", "user.email=test@example.org",
                        *args], cwd=self.source, check=True, capture_output=True)

    def stage(self, base, source=None):
        # Both a source copy and the temporary patch directory can be inside another Git repository.
        env = dict(os.environ, TMP=str(self.source), TEMP=str(self.source), TMPDIR=str(self.source))
        return subprocess.run([sys.executable, "-I", STAGE, "--dn2cpp", source or self.source, "--patch", self.patch,
                               "--base", base, "--out", self.out], capture_output=True, text=True, env=env)

    def test_missing_pin_refuses_checkout_and_git_file(self):
        self.git("commit", "--allow-empty", "--no-gpg-sign", "-qm", "unrelated history")
        missing = "1" * 40
        for gitfile in (False, True):
            with self.subTest(gitfile=gitfile):
                if gitfile:
                    self.git("init", "-q", "--separate-git-dir", self.root / "metadata")
                self.assertEqual((self.source / ".git").is_file(), gitfile)
                r = self.stage(missing)
                self.assertNotEqual(r.returncode, 0)
                self.assertIn(missing, r.stderr)
                self.assertIn(str(self.source), r.stderr)
                self.assertFalse(self.out.exists())

    def test_archive_ignores_working_tree(self):
        self.git("add", GC)
        self.git("commit", "--no-gpg-sign", "-qm", "fixture")
        (self.source / GC).write_bytes(b"unrelated edit\n")
        r = self.stage("HEAD")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual((self.out / GC).read_text(encoding="utf-8"), "patched\n")
        self.assertEqual((self.source / GC).read_bytes(), b"unrelated edit\n")

    def test_standalone_copy_inside_another_checkout(self):
        self.git("commit", "--allow-empty", "--no-gpg-sign", "-qm", "parent")
        copy = self.source / "copy"
        (copy / GC).parent.mkdir(parents=True)
        for data in (b"original\n", b"patched\n"):
            with self.subTest(data=data):
                (copy / GC).write_bytes(data)
                r = self.stage("HEAD", copy)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual((self.out / GC).read_text(encoding="utf-8"), "patched\n")
                self.assertEqual((copy / GC).read_bytes(), data)
