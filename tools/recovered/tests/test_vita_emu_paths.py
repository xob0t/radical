"""vita_emu.sh refuses data and schemas folders outside ux0:radical-data before it reaches green: radical-game.txt's
data, RADICAL_DATA and RADICAL_SCHEMAS given with --env (which win over it in the guest), and a --stage-request that
isn't a file there, lacks its --stage-lock, or comes with RADICAL_DATA. Only refusals are run:
a path that passes would go on to ssh, so none is given here. ssh is also put out of reach: PATH starts with a folder
whose ssh fails the test.

    python -I -m unittest discover -s tools/recovered/tests -v
"""

import os
import shutil
import struct
import subprocess
import unittest
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
ROOT = TOOLS.parent.parent
WORK = ROOT / "work" / "tests" / "recovered" / "vita_emu_paths"


def param_sfo(title_id):
    """A param.sfo with one TITLE_ID entry (utf8, fmt 0x0204), as vita_emu.sh reads it."""
    key = b"TITLE_ID\0"
    value = title_id.encode("ascii") + b"\0"
    keys_off = 20 + 16
    data_off = keys_off + ((len(key) + 3) & ~3)
    head = b"\0PSF" + struct.pack("<IIII", 0x101, keys_off, data_off, 1)
    entry = struct.pack("<HHIII", 0, 0x0204, len(value), 16, 0)
    return head + entry + key.ljust(data_off - keys_off, b"\0") + value.ljust(16, b"\0")


def find_bash():
    if os.name != "nt":
        return shutil.which("bash")
    for p in (r"C:\Program Files\Git\bin\bash.exe", r"C:\Program Files\Git\usr\bin\bash.exe"):
        if Path(p).is_file():
            return p
    return shutil.which("bash")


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

    def run_emu(self, data, *envs, _extra=(), _allow_ssh=False):
        args = [str(TOOLS / "vita_emu.sh"), "--inner", "--vpk", str(self.vpk(data)), "--out", str(WORK / "out")]
        for e in envs:
            args += ["--env", e]
        args += list(_extra)
        bin_dir = self.fake_bin.as_posix()
        if os.name == "nt":  # Git Bash's form of the folder
            drive, rest = bin_dir.split(":", 1)
            bin_dir = f"/{drive.lower()}{rest}"
        # The trap goes first on the script's PATH, set inside bash (Git Bash rebuilds PATH from Windows' own).
        r = subprocess.run([find_bash(), "-c", f'PATH="{bin_dir}:$PATH"; exec bash "$@"', "_", *args],
                           capture_output=True, text=True, check=False, timeout=120)
        if not _allow_ssh:
            self.assertNotIn("ssh reached", r.stderr)
        return r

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

    def test_a_trailing_slash_is_dropped_before_green_checks_the_folder(self):
        # `dir/` would hide a link from green's `-L` check (RADICAL_DATA naming the switchable Data link): the folder
        # reaches green, and run.txt, without it. Here ssh records what it was given and refuses, as green's preflight
        # does (exit 77), so the run stops there.
        record = WORK / "ssh.args"
        (self.fake_bin / "ssh").write_text(
            f"#!/bin/sh\nprintf '%s\\n' \"$@\" > '{record.as_posix()}'\ncat > '{record.as_posix()}.stdin'\nexit 77\n",
            newline="\n")
        r = self.run_emu("ux0:radical-data/game/Data/", "RADICAL_DATA=ux0:radical-data/game/Data/",
                         "RADICAL_SCHEMAS=ux0:radical-data/game/typetrees/", _allow_ssh=True)
        self.assertEqual(r.returncode, 1, r.stderr)
        args = record.read_text()
        self.assertIn("'/opt/vita3k/data/Vita3K/ux0/radical-data/game/Data' 'ux0:radical-data/game/Data'", args)
        self.assertIn("'/opt/vita3k/data/Vita3K/ux0/radical-data/game/typetrees'", args)
        self.assertNotIn("Data/'", args)
        import io
        import tarfile
        with tarfile.open(fileobj=io.BytesIO((WORK / "ssh.args.stdin").read_bytes())) as t:
            runcfg = t.extractfile("meta/run.txt").read().decode()
        self.assertIn("env RADICAL_DATA=ux0:radical-data/game/Data\n", runcfg)
        self.assertIn("env RADICAL_SCHEMAS=ux0:radical-data/game/typetrees\n", runcfg)


if __name__ == "__main__":
    unittest.main()
