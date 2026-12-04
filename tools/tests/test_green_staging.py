"""Unit tests for green host scripts: tools/texture-pack/stage.sh, tools/vita-console/build.sh,
tools/vita-engine/{build,emu}.sh, and tools/vita-il2cpp/emu.sh.

    python -I -B -m unittest discover -s tools/tests -v

Runs locally with mocked ssh/scp/flock/docker (no network, no Vita3K, no console). Live fault-injection tests
with real kernel flock and renameat2(RENAME_EXCHANGE) are run separately in scratch folders on green.
"""

import hashlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
REPO = Path(__file__).resolve().parents[2]


def _bash():
    bash = shutil.which("bash")
    if not bash and Path(r"C:\Program Files\Git\bin\bash.exe").is_file():
        bash = r"C:\Program Files\Git\bin\bash.exe"
    return bash


def _make_pack(pack_dir, manifest_name="manifest.bin", page_bytes=b"\x00" * 16):
    pack_dir.mkdir(parents=True, exist_ok=True)
    page_sha = hashlib.sha256(page_bytes).digest()
    cname = b"c0.bin"
    manifest_bytes = (
        b"RDTXPACK"
        + struct.pack("<IIIIIII", 7, 0, 1, 0, 0, 0, 1)
        + struct.pack("<H", len(cname)) + cname + struct.pack("<Q", len(page_bytes))
        + struct.pack("<HHBBHIIQ", 4, 2, 1, 0, 0, len(page_bytes), len(page_bytes), 0) + page_sha
    )
    mpath = pack_dir / manifest_name
    mpath.write_bytes(manifest_bytes)
    (pack_dir / "c0.bin").write_bytes(page_bytes)
    return mpath, hashlib.sha256(manifest_bytes).hexdigest()


class StageScript(unittest.TestCase):
    """tools/texture-pack/stage.sh: request-as-commit-point, reader holds, legacy migration, reconciliation,
    and CLI/path validation."""

    def _setup_stage_harness(self):
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        d = Path(tempfile.mkdtemp(prefix="radical-stage-"))
        self.addCleanup(shutil.rmtree, d, True)
        ssh_log = d / "ssh.log"
        remote_root = d / "remote-root"
        remote_root.mkdir()
        fake_bin = d / "bin"
        fake_bin.mkdir()
        (fake_bin / "flock").write_text(
            "#!/bin/sh\n"
            'while [ $# -gt 0 ]; do case "$1" in -E|-w) shift 2 ;; *) shift; break ;; esac; done\n'
            'exec "$@"\n',
            encoding="utf-8",
            newline="\n",
        )
        # Python shim that emulates POSIX symlinks on Windows AND provides a fake fcntl.flock keyed by
        # `<hold_path>.locked` marker files (or inode-shared markers via os.stat().st_ino) so reader holds
        # and hard-linked legacy holds are exercised directly through the real remote Python code.
        shim_py = fake_bin / "py_shim.py"
        shim_py.write_text(
            "import os, pathlib, sys, types\n"
            "SYM_PREFIX = b'__RADICAL_TEST_SYMLINK__:'\n"
            "_orig_islink = os.path.islink\n"
            "_orig_isdir = os.path.isdir\n"
            "_orig_isfile = os.path.isfile\n"
            "_orig_readlink = os.readlink\n"
            "_orig_symlink = os.symlink\n"
            "_orig_replace = os.replace\n"
            "def _is_fake_link(p):\n"
            "    s = os.fspath(p)\n"
            "    if not _orig_isfile(s):\n"
            "        return False\n"
            "    try:\n"
            "        with open(s, 'rb') as fh:\n"
            "            return fh.read(len(SYM_PREFIX)) == SYM_PREFIX\n"
            "    except OSError:\n"
            "        return False\n"
            "def _islink(p):\n"
            "    return _orig_islink(p) or _is_fake_link(p)\n"
            "def _readlink(p):\n"
            "    if _is_fake_link(p):\n"
            "        with open(os.fspath(p), 'rb') as fh:\n"
            "            return fh.read()[len(SYM_PREFIX):].decode('utf-8')\n"
            "    return _orig_readlink(p)\n"
            "def _symlink(src, dst, *a, **kw):\n"
            "    with open(os.fspath(dst), 'wb') as fh:\n"
            "        fh.write(SYM_PREFIX + os.fsencode(src))\n"
            "def _isdir(p):\n"
            "    if _is_fake_link(p):\n"
            "        return _orig_isdir(os.path.join(os.path.dirname(os.fspath(p)), _readlink(p)))\n"
            "    return _orig_isdir(p)\n"
            "def _isfile(p):\n"
            "    if _is_fake_link(p):\n"
            "        return False\n"
            "    return _orig_isfile(p)\n"
            "def _replace(src, dst):\n"
            "    if (os.environ.get('TEST_FAIL_REQ_PUBLISH') == '1'\n"
            "            and len(sys.argv) > 1 and sys.argv[1] == 'publish'\n"
            "            and os.path.basename(os.fspath(dst)) == 'texture-pack.request'):\n"
            "        raise OSError('injected request write failure')\n"
            "    if (os.environ.get('TEST_TERM_REQ_PUBLISH') == '1'\n"
            "            and len(sys.argv) > 1 and sys.argv[1] == 'publish'\n"
            "            and os.path.basename(os.fspath(dst)) == 'texture-pack.request'):\n"
            "        sys.exit(143)\n"
            "    if (os.environ.get('TEST_FAIL_POST_EXCHANGE') == '1'\n"
            "            and len(sys.argv) > 1 and sys.argv[1] == 'publish'\n"
            "            and os.path.basename(os.fspath(src)).startswith('texture-pack.link-new.')\n"
            "            and os.path.basename(os.fspath(dst)) == 'texture-pack'):\n"
            "        raise OSError('injected swap failure')\n"
            "    if (os.environ.get('TEST_FAIL_ROLLBACK') == '1'\n"
            "            and len(sys.argv) > 1 and sys.argv[1] == 'publish'\n"
            "            and os.path.basename(os.fspath(src)).startswith('texture-pack.legacy.')\n"
            "            and os.path.basename(os.fspath(dst)) == 'texture-pack'):\n"
            "        raise OSError('injected rollback failure')\n"
            "    return _orig_replace(src, dst)\n"
            "os.replace = _replace\n"
            "if os.name == 'nt':\n"
            "    os.path.islink = _islink\n"
            "    os.path.isdir = _isdir\n"
            "    os.path.isfile = _isfile\n"
            "    os.readlink = _readlink\n"
            "    os.symlink = _symlink\n"
            "    # Fake fcntl module: a hold file containing b'HELD' simulates an active reader flock.\n"
            "    fake_fcntl = types.ModuleType('fcntl')\n"
            "    fake_fcntl.LOCK_EX = 2\n"
            "    fake_fcntl.LOCK_NB = 4\n"
            "    def _flock(fd, op):\n"
            "        pos = os.lseek(fd, 0, os.SEEK_CUR)\n"
            "        os.lseek(fd, 0, os.SEEK_SET)\n"
            "        data = os.read(fd, 64)\n"
            "        os.lseek(fd, pos, os.SEEK_SET)\n"
            "        if b'HELD' in data:\n"
            "            raise BlockingIOError('reader holds flock')\n"
            "    fake_fcntl.flock = _flock\n"
            "    sys.modules['fcntl'] = fake_fcntl\n"
            "assert sys.argv[1] == '-c'\n"
            "code = sys.argv[2]\n"
            "sys.argv = ['-c'] + sys.argv[3:]\n"
            "exec(compile(code, '<remote>', 'exec'), {'__name__': '__main__'})\n",
            encoding="utf-8",
            newline="\n",
        )
        py_posix = sys.executable.replace("\\", "/")
        shim_win = str(shim_py).replace("\\", "/")
        (fake_bin / "python3").write_text(
            f'#!/bin/sh\nexec "{py_posix}" -I "{shim_win}" "$@"\n',
            encoding="utf-8",
            newline="\n",
        )
        return bash, d, ssh_log, remote_root, fake_bin, py_posix

    def _read_sym(self, path):
        if path.is_symlink():
            return os.readlink(path)
        raw = path.read_bytes()
        self.assertTrue(raw.startswith(b"__RADICAL_TEST_SYMLINK__:"), raw)
        return raw[len(b"__RADICAL_TEST_SYMLINK__:"):].decode("utf-8")

    def test_cli_validation_and_trailing_slash_normalization(self):
        bash, d, ssh_log, remote_root, fake_bin, _ = self._setup_stage_harness()
        pack_dir = d / "pack"
        mpath, _ = _make_pack(pack_dir, "manifest.bin", b"\x11" * 16)

        # 1. --clear combined with manifest or --all is rejected with exit 2 before ssh.
        for args in (["--clear", str(mpath)], [str(mpath), "--clear"], ["--clear", "--all"], [str(mpath), str(mpath)]):
            with self.subTest(args=args):
                r = subprocess.run([bash, "tools/texture-pack/stage.sh", *args],
                                   cwd=str(REPO), capture_output=True, text=True, check=False)
                self.assertEqual(r.returncode, 2, r.stderr + r.stdout)

        # 2. RADICAL_STAGE_ROOT="/" and RADICAL_STAGE_LOCK="/" (or trailing slash) are rejected.
        for bad_env in ({"RADICAL_STAGE_ROOT": "/"}, {"RADICAL_STAGE_LOCK": "/"}, {"RADICAL_STAGE_LOCK": "/tmp/lock/"}):
            with self.subTest(bad_env=bad_env):
                r = subprocess.run([bash, "tools/texture-pack/stage.sh", "--clear"],
                                   cwd=str(REPO), env=dict(os.environ, **bad_env),
                                   capture_output=True, text=True, check=False)
                self.assertEqual(r.returncode, 2, r.stderr + r.stdout)

        # 3. Trailing slashes on default RADICAL_STAGE_ROOT normalize so the default lock path is chosen.
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            f"printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RADICAL_STAGE_ROOT="/opt/vita3k/data/Vita3K/ux0/radical-data///"\n'
            'bash tools/texture-pack/stage.sh --clear\n'
        )
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        logged = ssh_log.read_text(encoding="utf-8")
        self.assertIn("/opt/vita3k/radical/locks/stage-texture-pack.lock", logged)
        self.assertIn("'/opt/vita3k/data/Vita3K/ux0/radical-data'", logged)
        self.assertNotIn("radical-data/", logged.split("'/opt/vita3k/data/Vita3K/ux0/radical-data'")[0][-20:])

    def test_publish_request_commit_holds_migration_reconcile_and_clear(self):
        bash, d, ssh_log, remote_root, fake_bin, py_posix = self._setup_stage_harness()
        pack_dir = d / "pack"
        mpath, sha1 = _make_pack(pack_dir, "my 'pack' manifest.bin", b"\x11" * 16)
        (pack_dir / "c0.bin").unlink()

        def active_dir():
            return remote_root / self._read_sym(remote_root / "texture-pack")

        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RADICAL_STAGE_ROOT=$(cygpath -u "$2" 2>/dev/null || echo "$2")\n'
            f"ssh() {{ shift; printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'; bash -c \"$*\"; }}\n"
            "export -f ssh\n"
            'bash tools/texture-pack/stage.sh "$3" --all\n'
        )

        # 1. Missing, truncated, and corrupted local containers fail BEFORE ssh.
        for bad_bytes in (None, b"\x11" * 10, b"\x99" * 16):
            if bad_bytes is not None:
                (pack_dir / "c0.bin").write_bytes(bad_bytes)
            r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath)],
                               cwd=str(REPO), capture_output=True, text=True, check=False)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("failed manifest verification", r.stderr)
            self.assertFalse(ssh_log.exists())

        # 2. Held legacy real directory: migration MUST be deferred while texture-pack.hold is held so path-based
        #    readers under texture-pack/ are not redirected into the new version.
        (pack_dir / "c0.bin").write_bytes(b"\x11" * 16)
        legacy_dir = remote_root / "texture-pack"
        legacy_dir.mkdir()
        (legacy_dir / "manifest.bin").write_bytes(b"old-legacy")
        (remote_root / "texture-pack.hold").write_bytes(b"HELD\n")
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("migration deferred", r.stdout)
        # Request file STILL commits the new immutable versioned directory!
        v1_candidates = [p for p in remote_root.iterdir()
                         if p.name.startswith(f"texture-pack.v-{sha1[:16]}-") and not p.name.endswith(".hold")]
        self.assertEqual(len(v1_candidates), 1)
        v1_dir = v1_candidates[0]
        want_req1 = f"{sha1} ux0:radical-data/{v1_dir.name}/manifest.bin"
        self.assertEqual((remote_root / "texture-pack.request").read_text(encoding="utf-8").strip(), want_req1)
        # Legacy directory and its hold MUST stay untouched in place while held!
        self.assertTrue(legacy_dir.is_dir() and not legacy_dir.is_symlink())
        self.assertEqual((legacy_dir / "manifest.bin").read_bytes(), b"old-legacy")
        self.assertTrue((remote_root / "texture-pack.hold").is_file())
        self.assertEqual([p for p in remote_root.iterdir() if p.name.startswith("texture-pack.legacy.")], [])

        # Release the legacy hold; next publish migrates the legacy dir to symlink + removes it and texture-pack.hold!
        (remote_root / "texture-pack.hold").write_bytes(b"")
        # Also test full content_sha256 verification when vdir already exists (Nit 7b):
        # tamper content_sha256 (keeping the first 16 hex chars equal so the dir name still matches) -> must replace!
        verified_path = v1_dir / ".radical-verified"
        vdoc = json.loads(verified_path.read_text(encoding="utf-8"))
        orig_csha = vdoc["content_sha256"]
        vdoc["content_sha256"] = orig_csha[:16] + ("0" * 48 if orig_csha[16:] != "0" * 48 else "1" * 48)
        verified_path.write_text(json.dumps(vdoc, sort_keys=True) + "\n", encoding="utf-8")
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual(active_dir(), v1_dir)
        # Replaced with the real full content_sha256, and unheld legacy dir + hold are now removed!
        self.assertEqual(json.loads((v1_dir / ".radical-verified").read_text(encoding="utf-8"))["content_sha256"], orig_csha)
        self.assertEqual([p for p in remote_root.iterdir() if p.name.startswith("texture-pack.legacy.")], [])
        self.assertFalse((remote_root / "texture-pack.hold").exists())

        # 3. Request update failure during publish() leaves prior request AND symlink untouched (single commit point),
        #    and SystemExit(143) during publish() survives without being turned into exit code 1.
        pack2 = d / "pack2"
        mpath2, sha2 = _make_pack(pack2, "manifest.bin", b"\x22" * 16)
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath2)],
                           cwd=str(REPO), env=dict(os.environ, TEST_FAIL_REQ_PUBLISH="1"),
                           capture_output=True, text=True, check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("prior active version untouched", r.stderr)
        self.assertEqual(active_dir(), v1_dir)
        self.assertEqual((remote_root / "texture-pack.request").read_text(encoding="utf-8").strip(), want_req1)

        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath2)],
                           cwd=str(REPO), env=dict(os.environ, TEST_TERM_REQ_PUBLISH="1"),
                           capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 143, r.stderr + r.stdout)
        self.assertEqual(active_dir(), v1_dir)
        self.assertEqual((remote_root / "texture-pack.request").read_text(encoding="utf-8").strip(), want_req1)

        # 4. Reader holds v1 while staging publishes pack2 AND pack3 with KEEP=1: v1 MUST stay on disk!
        (remote_root / f"{v1_dir.name}.hold").write_bytes(b"HELD\n")
        pack3 = d / "pack3"
        mpath3, sha3 = _make_pack(pack3, "manifest.bin", b"\x33" * 16)
        env_keep1 = dict(os.environ, RADICAL_STAGE_KEEP="1")
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath2)],
                           cwd=str(REPO), env=env_keep1, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        v2_dir = active_dir()
        self.assertTrue(v1_dir.is_dir())  # held!
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath3)],
                           cwd=str(REPO), env=env_keep1, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        v3_dir = active_dir()
        self.assertTrue(v1_dir.is_dir())       # still held!
        self.assertFalse(v2_dir.exists())      # unheld v2 pruned!
        self.assertTrue(v3_dir.is_dir())       # active v3
        want_req3 = f"{sha3} ux0:radical-data/{v3_dir.name}/manifest.bin"
        self.assertEqual((remote_root / "texture-pack.request").read_text(encoding="utf-8").strip(), want_req3)

        # 5. Simulate kill between request commit (v3) and convenience symlink update (still pointing to v1):
        #    reconcile on the next run (even with a broken tar stream) heals the symlink to v3!
        (remote_root / "texture-pack").write_bytes(b"__RADICAL_TEST_SYMLINK__:" + v1_dir.name.encode("utf-8"))
        partial_wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RADICAL_STAGE_ROOT=$(cygpath -u "$2" 2>/dev/null || echo "$2")\n'
            'ssh() {\n'
            '  shift\n'
            f'  "{py_posix}" -I -c "\n'
            'import io, sys, tarfile\n'
            'raw = sys.stdin.buffer.read()\n'
            'out = io.BytesIO()\n'
            'with tarfile.open(fileobj=io.BytesIO(raw)) as src, tarfile.open(fileobj=out, mode=\\"w\\") as dst:\n'
            '    for m in src.getmembers():\n'
            '        if m.name != \\"c0.bin\\":\n'
            '            dst.addfile(m, src.extractfile(m))\n'
            'sys.stdout.buffer.write(out.getvalue())\n'
            '" | bash -c "$*"\n'
            '}\n'
            "export -f ssh\n"
            'bash tools/texture-pack/stage.sh "$3" --all\n'
        )
        r = subprocess.run([bash, "-c", partial_wrapper, "_", str(fake_bin), str(remote_root), str(mpath2)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(active_dir(), v3_dir)
        self.assertEqual((remote_root / "texture-pack.request").read_text(encoding="utf-8").strip(), want_req3)

        # 6. --clear while reader holds v1: removes request, symlink, and unheld v3, but KEEPS held v1!
        clear_wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RADICAL_STAGE_ROOT=$(cygpath -u "$2" 2>/dev/null || echo "$2")\n'
            f"ssh() {{ shift; printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'; bash -c \"$*\"; }}\n"
            "export -f ssh\n"
            'bash tools/texture-pack/stage.sh --clear\n'
        )
        r = subprocess.run([bash, "-c", clear_wrapper, "_", str(fake_bin), str(remote_root)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertFalse((remote_root / "texture-pack.request").exists())
        self.assertFalse((remote_root / "texture-pack").exists())
        self.assertFalse(v3_dir.exists())
        self.assertTrue(v1_dir.is_dir())  # held by reader!

        # 7. Interrupted --clear (request removed, leftover symlink still points to v1, plus partial texture-pack.new):
        #    reconcile removes leftover symlink and NEVER resurrects texture-pack.request or promotes texture-pack.new!
        (remote_root / "texture-pack").write_bytes(b"__RADICAL_TEST_SYMLINK__:" + v1_dir.name.encode("utf-8"))
        partial_new = remote_root / "texture-pack.new"
        partial_new.mkdir()
        (partial_new / "manifest.bin").write_bytes(mpath.read_bytes())
        r = subprocess.run([bash, "-c", partial_wrapper, "_", str(fake_bin), str(remote_root), str(mpath2)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertFalse((remote_root / "texture-pack.request").exists())
        self.assertFalse((remote_root / "texture-pack").exists())

        # 8. Release v1 hold and run --clear again: v1 and its .hold file are now removed cleanly.
        (remote_root / f"{v1_dir.name}.hold").write_bytes(b"")
        r = subprocess.run([bash, "-c", clear_wrapper, "_", str(fake_bin), str(remote_root)],
                           cwd=str(REPO), capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual(list(remote_root.glob("texture-pack.v-*")), [])

    def test_legacy_migration_hold_preserved_when_exchanged_and_cleaned_on_rollback(self):
        bash, d, ssh_log, remote_root, fake_bin, _ = self._setup_stage_harness()
        pack_dir = d / "pack"
        mpath, _ = _make_pack(pack_dir, "manifest.bin", b"\x44" * 16)
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RADICAL_STAGE_ROOT=$(cygpath -u "$2" 2>/dev/null || echo "$2")\n'
            f"ssh() {{ shift; printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'; bash -c \"$*\"; }}\n"
            "export -f ssh\n"
            'bash tools/texture-pack/stage.sh "$3" --all\n'
        )
        # Case A: symlink swap fails after dest moved to legacy, and rollback SUCCEEDS -> legacy restored, new_hold removed.
        legacy_dir = remote_root / "texture-pack"
        legacy_dir.mkdir()
        (legacy_dir / "manifest.bin").write_bytes(b"old-a")
        (remote_root / "texture-pack.hold").write_bytes(b"")
        r = subprocess.run(
            [bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath)],
            cwd=str(REPO),
            env=dict(os.environ, TEST_FAIL_POST_EXCHANGE="1"),
            capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertTrue(legacy_dir.is_dir())
        self.assertEqual((legacy_dir / "manifest.bin").read_bytes(), b"old-a")
        self.assertEqual([p for p in remote_root.iterdir() if p.name.startswith("texture-pack.legacy.")], [])
        self.assertTrue((remote_root / "texture-pack.hold").is_file())

        # Case B: symlink swap fails AND rollback ALSO fails -> dest stays at legacy, so <legacy>.hold MUST NOT be unlinked!
        # Remove texture-pack.request left by Case A so reconcile does not migrate before publish().
        (remote_root / "texture-pack.request").unlink()
        r = subprocess.run(
            [bash, "-c", wrapper, "_", str(fake_bin), str(remote_root), str(mpath)],
            cwd=str(REPO),
            env=dict(os.environ, TEST_FAIL_POST_EXCHANGE="1", TEST_FAIL_ROLLBACK="1"),
            capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("rollback of legacy dir also failed", r.stderr)
        legacy_dirs = [p for p in remote_root.iterdir() if p.name.startswith("texture-pack.legacy.") and not p.name.endswith(".hold")]
        self.assertEqual(len(legacy_dirs), 1)
        self.assertTrue((remote_root / f"{legacy_dirs[0].name}.hold").is_file())

        # Also verify rename_exchange falls back on ENOSYS, EINVAL, EOPNOTSUPP in stage.sh.
        stage_src = (REPO / "tools" / "texture-pack" / "stage.sh").read_text(encoding="utf-8")
        self.assertIn("if err in (errno.ENOSYS, errno.EINVAL, errno.EOPNOTSUPP):", stage_src)


class BuildAndEmuScripts(unittest.TestCase):
    """tools/vita-console/build.sh, tools/vita-engine/{build,emu}.sh, and tools/vita-il2cpp/emu.sh."""

    def test_console_build_resolves_relative_out_from_launch_dir_and_locks(self):
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        d = Path(tempfile.mkdtemp(prefix="radical-build-out-"))
        self.addCleanup(shutil.rmtree, d, True)
        launch = d / "launch"
        launch.mkdir()
        fake_bin = d / "bin"
        fake_bin.mkdir()
        ssh_log = d / "ssh.log"
        ssh_count = d / "ssh.count"
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            f"printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            f"echo 1 >> '{ssh_count.as_posix()}'\n"
            "cat >/dev/null\n"
            "printf 'FAKE_VPK_BYTES'\n",
            encoding="utf-8",
            newline="\n",
        )
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'case "$(command -v ssh)" in "$FAKE_BIN"/*) ;; *) echo "ssh not intercepted: $(command -v ssh)" >&2; exit 99 ;; esac\n'
            'bash "$2" --out rel-out\n'
        )
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-console" / "build.sh")],
                           cwd=str(launch), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual((launch / "rel-out" / "radical_console_agent.vpk").read_bytes(), b"FAKE_VPK_BYTES")
        self.assertEqual(len(ssh_count.read_text(encoding="utf-8").splitlines()), 1)
        ssh_cmds = ssh_log.read_text(encoding="utf-8")
        self.assertIn("flock -E 75 -w", ssh_cmds)
        self.assertIn('--name "$CNAME" --label "$LABEL"', ssh_cmds)
        self.assertLess(ssh_cmds.index("docker ps -aq --filter"), ssh_cmds.index("tar -C"))

        # Distinct flock exit code 75 maps to 3; ordinary remote exit 3 is NOT misreported as lock held.
        for ssh_rc, want_rc, want_msg in ((75, 3, "stayed held"), (3, 3, "")):
            (fake_bin / "ssh").write_text(f"#!/bin/sh\ncat >/dev/null\nexit {ssh_rc}\n", encoding="utf-8", newline="\n")
            r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-console" / "build.sh")],
                               cwd=str(launch), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, want_rc)
            if want_msg:
                self.assertIn(want_msg, r.stderr)
            else:
                self.assertNotIn("stayed held", r.stderr)

    def test_engine_build_and_emu_work_resolution_and_cmake_args(self):
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        d = Path(tempfile.mkdtemp(prefix="radical-engine-build-"))
        self.addCleanup(shutil.rmtree, d, True)
        launch = d / "launch"
        launch.mkdir()
        fake_bin = d / "bin"
        fake_bin.mkdir()
        ssh_log = d / "ssh.log"
        argv_log = d / "cmake-argv.txt"
        out_tar = d / "out.tar"
        with tarfile.open(out_tar, "w") as tf:
            for name, body in (("radical_vita.vpk", b"PK-ENGINE"), ("build-Release.log", b"ok\n")):
                info = tarfile.TarInfo(name)
                info.size = len(body)
                tf.addfile(info, io.BytesIO(body))

        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            "shift\n"
            f"printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            "cat >/dev/null\n"
            f"cat '{out_tar.as_posix()}'\n",
            encoding="utf-8",
            newline="\n",
        )
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'bash "$2" --work rel-eng -- "-DFOO=hello world" "-DBAR=a\'b"\n'
        )
        r = subprocess.run([bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-engine" / "build.sh")],
                           cwd=str(launch), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual((launch / "rel-eng" / "out" / "radical_vita.vpk").read_bytes(), b"PK-ENGINE")
        self.assertEqual((launch / "rel-eng" / "out" / "build.log").read_bytes(), b"ok\n")
        ssh_cmd = ssh_log.read_text(encoding="utf-8")
        self.assertIn("flock -E 75 -w", ssh_cmd)
        self.assertLess(ssh_cmd.index("docker ps -aq --filter"), ssh_cmd.index("tar -C"))
        self.assertIn("'-DFOO=hello world'", ssh_cmd)
        self.assertIn("'-DBAR=a'\\''b'", ssh_cmd)

        probe_dir = d / "argv_probe"
        probe_dir.mkdir()
        (probe_dir / "src").mkdir()
        (fake_bin / "flock").write_text(
            "#!/bin/sh\n"
            'while [ $# -gt 0 ]; do case "$1" in -E|-w) shift 2 ;; *) shift; break ;; esac; done\n'
            'exec "$@"\n',
            encoding="utf-8",
            newline="\n",
        )
        (fake_bin / "docker").write_text(
            "#!/bin/sh\n"
            'if [ "$1" = ps ] || [ "$1" = rm ]; then exit 0; fi\n'
            'while [ $# -gt 0 ]; do\n'
            '  if [ "$1" = "_" ]; then shift 3; break; fi\n'
            '  shift\n'
            'done\n'
            f"printf '%s\\n' \"$@\" > '{argv_log.as_posix()}'\n",
            encoding="utf-8",
            newline="\n",
        )
        (fake_bin / "ssh").write_text("#!/bin/sh\nshift\nbash -c \"$*\"\n", encoding="utf-8", newline="\n")
        probe_wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RADICAL_BUILD_REMOTE=$(cygpath -u "$2" 2>/dev/null || echo "$2")\n'
            'export RADICAL_BUILD_LOCK="$RADICAL_BUILD_REMOTE/engine.lock"\n'
            'SUM=$(cd "$4" && LIST=$(mktemp) && git ls-files -co --exclude-standard -z | grep -zv "^work/" > "$LIST" && '
            'xargs -0 sha1sum < "$LIST" | sha1sum | cut -c1-40 && rm -f "$LIST")\n'
            'printf "%s\\n" "$SUM" > "$RADICAL_BUILD_REMOTE/src/.sha1"\n'
            'bash "$3" --work rel-eng2 -- "-DFOO=hello world" "-DBAR=a\'b"\n'
        )
        r = subprocess.run(
            [bash, "-c", probe_wrapper, "_", str(fake_bin), str(probe_dir),
             str(REPO / "tools" / "vita-engine" / "build.sh"), str(REPO)],
            cwd=str(launch), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        # Without --cg, build.sh clears the cached Cg-programs path first; the caller's args follow intact.
        self.assertEqual(argv_log.read_text(encoding="utf-8").splitlines(),
                         ["-DRADICAL_VITA_CG_PROGRAMS=", "-DFOO=hello world", "-DBAR=a'b"])

        locks = d / "fake-rubinite"
        (locks / "tools" / "downgrade").mkdir(parents=True)
        (locks / "tools" / "downgrade" / "lock.py").write_text("# stub\n", encoding="utf-8")
        (fake_bin / "uv").write_text("#!/bin/sh\nprintf '%s\\n' \"$@\"\n", encoding="utf-8", newline="\n")
        emu_wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'export RUBINITE_VITA="$2"\n'
            'bash "$3" --work rel-eng\n'
        )
        r = subprocess.run(
            [bash, "-c", emu_wrapper, "_", str(fake_bin), str(locks), str(REPO / "tools" / "vita-engine" / "emu.sh")],
            cwd=str(launch), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        lines = r.stdout.splitlines()
        self.assertIn("--inner", lines)
        work_indices = [i for i, tok in enumerate(lines) if tok == "--work"]
        self.assertGreaterEqual(len(work_indices), 2)
        resolved_work = lines[work_indices[-1] + 1]
        self.assertTrue(resolved_work.startswith("/"), resolved_work)
        self.assertTrue(resolved_work.endswith("/launch/rel-eng"), resolved_work)

    def test_engine_emu_locks_holds_cleanup_order_and_scp_errors(self):
        """tools/vita-engine/emu.sh refuses --instance 0, acquires remote locks + texture-pack reader hold,
        sweeps by label before & after wait $DPID, uses bounded EEXIST-only mkdir, and fails on scp errors."""
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        d = Path(tempfile.mkdtemp(prefix="radical-engine-emu-"))
        self.addCleanup(shutil.rmtree, d, True)
        work = d / "work"
        (work / "out").mkdir(parents=True)
        (work / "out" / "radical_vita.vpk").write_bytes(b"PK")
        fake_bin = d / "bin"
        fake_bin.mkdir()
        ssh_log = d / "ssh.log"
        ssh_count = d / "ssh.count"

        # 1. --instance 0 refused before lock or ssh
        r = subprocess.run(
            [bash, str(REPO / "tools" / "vita-engine" / "emu.sh"), "--work", str(work), "--instance", "0"],
            cwd=str(REPO), capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("instance 0", r.stderr)

        # 2. Failed shot in --inner exits non-zero and inspects remote script guarantees
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            "shift\n"
            f"printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            f"echo 1 >> '{ssh_count.as_posix()}'\n"
            "cat >/dev/null\n"
            "exit 124\n",
            encoding="utf-8",
            newline="\n",
        )
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'bash "$2" --inner --work "$3" --instance 42 --seconds 10\n'
        )
        r = subprocess.run(
            [bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-engine" / "emu.sh"), str(work)],
            cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 124, r.stderr + r.stdout)
        self.assertEqual(len(ssh_count.read_text(encoding="utf-8").splitlines()), 1)
        cmd = ssh_log.read_text(encoding="utf-8")
        self.assertIn("vita3k-inst-$N.lock", cmd)
        self.assertIn("app-$TITLE.lock", cmd)
        self.assertIn("flock -s 7", cmd)
        self.assertIn("7>&- 8>&- 9>&-", cmd)
        self.assertIn('TP_PIN="none"', cmd)
        self.assertIn('printf "%s\\n" "$TP_PIN" > "$DATA/texture-pack.request"', cmd)
        self.assertIn("FileExistsError", cmd)
        self.assertNotIn("while ! mkdir", cmd)
        self.assertGreaterEqual(cmd.count('--filter "label=$RUN_LABEL"'), 3)
        self.assertNotIn('docker rm -f "$NAME"', cmd)
        self.assertNotIn("ls -td /opt/vita3k/out", cmd)

        # 2b. RADICAL_STAGE_LOCK="/" is rejected before ssh.
        r = subprocess.run(
            [bash, str(REPO / "tools" / "vita-engine" / "emu.sh"), "--inner", "--work", str(work), "--instance", "42"],
            cwd=str(REPO), env=dict(os.environ, RADICAL_STAGE_LOCK="/"),
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 2)

        # 3. scp failure is NOT swallowed (must exit non-zero and report error)
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            'echo "== /opt/vita3k/out/20261201-120000-i42"\n'
            'echo "== LOG PRESENT"\n'
            'echo "== DATA PRESENT"\n'
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        (fake_bin / "scp").write_text("#!/bin/sh\nexit 1\n", encoding="utf-8", newline="\n")
        r = subprocess.run(
            [bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-engine" / "emu.sh"), str(work)],
            cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("scp exit 1", r.stderr)

    def test_il2cpp_emu_locks_labels_instance_zero_and_scp_errors(self):
        """tools/vita-il2cpp/emu.sh matches the other emulator scripts: refuses instance 0, holds remote instance
        and title locks in one ssh session, sweeps by label before & after wait $DPID, and fails on scp errors."""
        bash = _bash()
        if not bash:
            self.skipTest("no bash available")
        d = Path(tempfile.mkdtemp(prefix="radical-il2cpp-emu-"))
        self.addCleanup(shutil.rmtree, d, True)
        work = d / "work"
        (work / "out").mkdir(parents=True)
        (work / "out" / "radical_il2cpp_test.vpk").write_bytes(b"PK")
        fake_bin = d / "bin"
        fake_bin.mkdir()
        ssh_log = d / "ssh.log"
        ssh_count = d / "ssh.count"

        # 1. --instance 0 refused before lock or ssh
        r = subprocess.run(
            [bash, str(REPO / "tools" / "vita-il2cpp" / "emu.sh"), "--work", str(work), "--instance", "0"],
            cwd=str(REPO), capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("instance 0", r.stderr)

        # 2. --inner shot mode holds remote instance + title locks, uses unique label, bounded mkdir, no ls -td
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            "shift\n"
            f"printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            f"echo 1 >> '{ssh_count.as_posix()}'\n"
            "cat >/dev/null\n"
            "exit 124\n",
            encoding="utf-8",
            newline="\n",
        )
        wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'bash "$2" --inner --work "$3" --instance 40 --seconds 10\n'
        )
        r = subprocess.run(
            [bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-il2cpp" / "emu.sh"), str(work)],
            cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 124, r.stderr + r.stdout)
        self.assertEqual(len(ssh_count.read_text(encoding="utf-8").splitlines()), 1)
        cmd = ssh_log.read_text(encoding="utf-8")
        self.assertIn("vita3k-inst-$N.lock", cmd)
        self.assertIn("app-$TITLE.lock", cmd)
        self.assertIn('--label "$RUN_LABEL"', cmd)
        self.assertIn("FileExistsError", cmd)
        self.assertGreaterEqual(cmd.count('--filter "label=$RUN_LABEL"'), 3)
        self.assertNotIn("docker rm -f $NAME", cmd)
        self.assertNotIn('docker rm -f "$NAME"', cmd)
        self.assertNotIn("ls -td /opt/vita3k/out", cmd)

        # 3. scp failure in shot mode is NOT swallowed
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            'echo "== /opt/vita3k/out/20261201-120000-i40"\n'
            'echo "== LOG PRESENT"\n'
            'echo "== DATA PRESENT"\n'
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        (fake_bin / "scp").write_text("#!/bin/sh\nexit 1\n", encoding="utf-8", newline="\n")
        r = subprocess.run(
            [bash, "-c", wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-il2cpp" / "emu.sh"), str(work)],
            cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("scp exit 1", r.stderr)

        # 4. --gdb mode runs in single ssh session with safe argv quoting and --label
        ssh_log.unlink()
        ssh_count.unlink()
        (fake_bin / "ssh").write_text(
            "#!/bin/sh\n"
            "shift\n"
            f"printf '%s\\n' \"$*\" >> '{ssh_log.as_posix()}'\n"
            f"echo 1 >> '{ssh_count.as_posix()}'\n"
            "cat >/dev/null\n"
            "echo gdb-ok\n"
            "exit 0\n",
            encoding="utf-8",
            newline="\n",
        )
        gdb_wrapper = (
            'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
            'export PATH="$FAKE_BIN:$PATH"\n'
            'bash "$2" --inner --work "$3" --instance 40 --gdb "break __wrap_abort" --gdb "print \'x\'"\n'
        )
        r = subprocess.run(
            [bash, "-c", gdb_wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-il2cpp" / "emu.sh"), str(work)],
            cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual(len(ssh_count.read_text(encoding="utf-8").splitlines()), 1)
        gdb_cmd = ssh_log.read_text(encoding="utf-8")
        self.assertIn("'break __wrap_abort'", gdb_cmd)
        self.assertIn("'print '\\''x'\\'''", gdb_cmd)
        self.assertIn('rm -f -- "/opt/vita3k/out/vnc-i$N.log"', gdb_cmd)

        # 5. WORK_BASE containing a single quote (and space) is safely escaped with sq().
        quoted_work = d / "work 'quoted'"
        (quoted_work / "out").mkdir(parents=True)
        (quoted_work / "out" / "radical_il2cpp_test.vpk").write_bytes(b"PK")
        ssh_log.unlink()
        r = subprocess.run(
            [bash, "-c", gdb_wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-il2cpp" / "emu.sh"), str(quoted_work)],
            cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
        )
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("'work '\\''quoted'\\'''", ssh_log.read_text(encoding="utf-8"))

        # 6. In --gdb and --hostgdb, SHOT_RC is checked before TAR_RC (so a broken pipe tar exit 141 doesn't mask ssh error).
        (fake_bin / "tar").write_text("#!/bin/sh\nexit 141\n", encoding="utf-8", newline="\n")
        (fake_bin / "ssh").write_text("#!/bin/sh\nexit 42\n", encoding="utf-8", newline="\n")
        for flag in ("--hostgdb", "--gdb 'break main'"):
            with self.subTest(flag=flag):
                rc_wrapper = (
                    'FAKE_BIN=$(cygpath -u "$1" 2>/dev/null || echo "$1")\n'
                    'export PATH="$FAKE_BIN:$PATH"\n'
                    f'bash "$2" --inner --work "$3" --instance 40 {flag}\n'
                )
                r = subprocess.run(
                    [bash, "-c", rc_wrapper, "_", str(fake_bin), str(REPO / "tools" / "vita-il2cpp" / "emu.sh"), str(work)],
                    cwd=str(REPO), stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False,
                )
                self.assertEqual(r.returncode, 42, r.stderr + r.stdout)


if __name__ == "__main__":
    unittest.main()
