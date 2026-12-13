"""vita_emu.sh refuses data and schemas folders outside ux0:radical-data before it reaches the Vita host: radical-game.txt's
data, RADICAL_DATA and RADICAL_SCHEMAS given with --env (which win over it in the guest), and a --stage-request that
isn't a file there, lacks its --stage-lock, or comes with RADICAL_DATA. Only refusals are run:
a path that passes would go on to ssh, so none is given here. ssh is also put out of reach: PATH starts with a folder
whose ssh fails the test. The Vita host is a placeholder (RADICAL_VITA_HOST, RADICAL_VITA_ROOT, EMU_IMG), with no
local config (RADICAL_LOCAL_CONFIG names a missing file); without them the run refuses before ssh.

    python -I -m unittest discover -s tools/recovered/tests -v
"""

import importlib.util
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
ROOT = TOOLS.parent.parent
WORK = ROOT / "work" / "tests" / "recovered" / "vita_emu_paths"
VITA_HOST, VITA_ROOT = "vita-host.example", "/srv/vita-test"


def param_sfo(title_id):
    """A param.sfo with one TITLE_ID entry (utf8, fmt 0x0204), as vita_emu.sh reads it."""
    key = b"TITLE_ID\0"
    value = title_id.encode("ascii") + b"\0"
    keys_off = 20 + 16
    data_off = keys_off + ((len(key) + 3) & ~3)
    head = b"\0PSF" + struct.pack("<IIII", 0x101, keys_off, data_off, 1)
    entry = struct.pack("<HHIII", 0, 0x0204, len(value), 16, 0)
    return head + entry + key.ljust(data_off - keys_off, b"\0") + value.ljust(16, b"\0")


_fb_spec = importlib.util.spec_from_file_location("radical_find_bash", ROOT / "tools" / "find_bash.py")
_find_bash_mod = importlib.util.module_from_spec(_fb_spec)
_fb_spec.loader.exec_module(_find_bash_mod)
find_bash = _find_bash_mod.find_bash


@unittest.skipIf(find_bash() is None, "no bash")
class VitaEmuPaths(unittest.TestCase):
    def setUp(self):
        shutil.rmtree(WORK, ignore_errors=True)
        WORK.mkdir(parents=True)
        self.fake_bin = WORK / "bin"
        self.fake_bin.mkdir()
        trap = self.fake_bin / "ssh"
        trap.write_text("#!/bin/sh\necho 'ssh reached' >&2\nexit 99\n", newline="\n")
        trap.chmod(0o755)

    def vpk(self, data):
        p = WORK / "game.vpk"
        with zipfile.ZipFile(p, "w") as z:
            z.writestr("sce_sys/param.sfo", param_sfo("RADI00001"))
            z.writestr("radical-game.txt", f"title_id RADI00001\ndata {data}\n")
        return p

    def run_emu(self, data, *envs, _extra=(), _allow_ssh=False, _host=True):
        args = [str(TOOLS / "vita_emu.sh"), "--inner", "--vpk", str(self.vpk(data)), "--out", str(WORK / "out")]
        for e in envs:
            args += ["--env", e]
        args += list(_extra)
        bin_dir = self.fake_bin.as_posix()
        if os.name == "nt":  # Git Bash's form of the folder
            drive, rest = bin_dir.split(":", 1)
            bin_dir = f"/{drive.lower()}{rest}"
        # The trap goes first on the script's PATH, set inside bash (Git Bash rebuilds PATH from Windows' own).
        env = {k: v for k, v in os.environ.items()
               if k not in ("RADICAL_VITA_HOST", "RADICAL_VITA_ROOT", "EMU_IMG", "RADICAL_STAGE_ROOT")}
        env["RADICAL_LOCAL_CONFIG"] = str(Path(tempfile.gettempdir()) / "radical-test-no-local-config.json")
        if _host:
            env.update(RADICAL_VITA_HOST=VITA_HOST, RADICAL_VITA_ROOT=VITA_ROOT, EMU_IMG="vita3k-test")
        r = subprocess.run([find_bash(), "-c", f'PATH="{bin_dir}:$PATH"; exec bash "$@"', "_", *args],
                           capture_output=True, text=True, check=False, timeout=120, env=env)
        if not _allow_ssh:
            self.assertNotIn("ssh reached", r.stderr)
        return r

    def test_no_vita_host_configured(self):
        # No local config and no RADICAL_VITA_HOST: refused before ssh, naming the key.
        r = self.run_emu("ux0:radical-data/game/Data", _host=False)
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn("vita_host.ssh isn't set in the local config", r.stderr)

    def test_data_outside_the_staging_root(self):
        for bad in ("ux0:radical-data/../app/X", "ux0:data/game/Data", "ux0:radical-data/a/./b", "ux0:radical-data//a"):
            r = self.run_emu(bad)
            self.assertEqual(r.returncode, 1, (bad, r.stderr))
            self.assertIn("is not a folder inside ux0:radical-data", r.stderr)

    def test_radical_data_outside_the_staging_root(self):
        for bad in ("ux0:radical-data/../app", "uma0:radical-data/game/Data", "ux0:radical-data/game/..",
                    "ux0:radical-data/"):
            r = self.run_emu("ux0:radical-data/game/Data", f"RADICAL_DATA={bad}")
            self.assertEqual(r.returncode, 2, (bad, r.stderr))
            self.assertIn("--env RADICAL_DATA", r.stderr)

    def test_radical_schemas_outside_the_staging_root(self):
        r = self.run_emu("ux0:radical-data/game/Data", "RADICAL_DATA=ux0:radical-data/game/Data.v-1",
                         "RADICAL_SCHEMAS=ux0:radical-data/../typetrees")
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn("--env RADICAL_SCHEMAS", r.stderr)

    def test_stage_request_checks(self):
        cases = [
            (("--stage-request", "ux0:radical-data/game/stage.request"), "go together"),
            (("--stage-lock", "stage-game"), "go together"),
            (("--stage-request", "ux0:radical-data/../stage.request", "--stage-lock", "stage-game"),
             "is not a file inside ux0:radical-data"),
            (("--stage-request", "ux0:radical-data/game/", "--stage-lock", "stage-game"),
             "is not a file inside ux0:radical-data"),
            (("--stage-request", "ux0:radical-data/game/stage.request", "--stage-lock", "../x"), "--stage-lock takes"),
            (("--stage-request", "ux0:radical-data/game/stage.request", "--stage-lock", "stage-game",
              "--env", "RADICAL_DATA=ux0:radical-data/game/Data.v-1"), "give no --env RADICAL_DATA"),
        ]
        for extra, message in cases:
            r = self.run_emu("ux0:radical-data/game/Data", _extra=extra)
            self.assertEqual(r.returncode, 2, (extra, r.stderr))
            self.assertIn(message, r.stderr, extra)

    def test_a_trailing_slash_is_dropped_before_the_vita_host_checks_the_folder(self):
        # `dir/` would hide a link from the Vita host's `-L` check (RADICAL_DATA naming the switchable Data link): the
        # folder reaches the host, and run.txt, without it. Here ssh records what it was given and refuses, as the
        # host's preflight
        # does (exit 77), so the run stops there.
        record = WORK / "ssh.args"
        (self.fake_bin / "ssh").write_text(
            f"#!/bin/sh\nprintf '%s\\n' \"$@\" > '{record.as_posix()}'\ncat > '{record.as_posix()}.stdin'\nexit 77\n",
            newline="\n")
        r = self.run_emu("ux0:radical-data/game/Data/", "RADICAL_DATA=ux0:radical-data/game/Data/",
                         "RADICAL_SCHEMAS=ux0:radical-data/game/typetrees/", _allow_ssh=True)
        self.assertEqual(r.returncode, 1, r.stderr)
        args = record.read_text()
        self.assertEqual(args.splitlines()[0], VITA_HOST)
        self.assertIn(f"'{VITA_ROOT}/data/Vita3K/ux0/radical-data/game/Data' 'ux0:radical-data/game/Data'", args)
        self.assertIn(f"'{VITA_ROOT}/data/Vita3K/ux0/radical-data/game/typetrees'", args)
        self.assertTrue(args.rstrip().endswith(f"'{VITA_ROOT}'"), args[-200:])
        self.assertNotIn("Data/'", args)
        import io
        import tarfile
        with tarfile.open(fileobj=io.BytesIO((WORK / "ssh.args.stdin").read_bytes())) as t:
            runcfg = t.extractfile("meta/run.txt").read().decode()
        self.assertIn("env RADICAL_DATA=ux0:radical-data/game/Data\n", runcfg)
        self.assertIn("env RADICAL_SCHEMAS=ux0:radical-data/game/typetrees\n", runcfg)
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=English\n", runcfg)

    def test_system_language_override_and_disable(self):
        record = WORK / "ssh.lang"
        (self.fake_bin / "ssh").write_text(
            f"#!/bin/sh\ncat > '{record.as_posix()}.stdin'\nexit 77\n",
            newline="\n")
        import io
        import tarfile

        def read_runcfg(*envs, extra=()):
            r = self.run_emu("ux0:radical-data/game/Data", *envs, _extra=extra, _allow_ssh=True)
            self.assertEqual(r.returncode, 1, r.stderr)
            with tarfile.open(fileobj=io.BytesIO((WORK / "ssh.lang.stdin").read_bytes())) as t:
                return t.extractfile("meta/run.txt").read().decode()

        self.assertNotIn("RADICAL_SYSTEM_LANGUAGE", read_runcfg(extra=("--no-system-language",)))
        self.assertNotIn("RADICAL_SYSTEM_LANGUAGE", read_runcfg(extra=("--system-language", "none")))
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=Japanese\n", read_runcfg(extra=("--system-language", "Japanese")))
        runcfg_env = read_runcfg("RADICAL_SYSTEM_LANGUAGE=Russian")
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=Russian\n", runcfg_env)
        self.assertEqual(runcfg_env.count("RADICAL_SYSTEM_LANGUAGE="), 1)


if __name__ == "__main__":
    unittest.main()
