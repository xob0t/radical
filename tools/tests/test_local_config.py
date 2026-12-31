"""tools/local_config.py: where the local config is, reading it, its environment overrides and path expansion, on a
temp file only (RADICAL_LOCAL_CONFIG points every test at it; the PC's own config is never read).

    python -I -m unittest discover -s tools/tests
"""

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
TOOL = Path(__file__).resolve().parents[1] / "local_config.py"
_spec = importlib.util.spec_from_file_location("radical_local_config", TOOL)
lc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lc)


class LocalConfig(unittest.TestCase):
    def setUp(self):
        self.d = Path(tempfile.mkdtemp(prefix="radical-local-config-"))
        self.addCleanup(shutil.rmtree, self.d)
        self.file = self.d / "local.json"
        self.env = {"RADICAL_LOCAL_CONFIG": str(self.file), "KIT": "K:/kit"}

    def write(self, data):
        self.file.write_text(json.dumps(data), encoding="utf-8")

    def test_where(self):
        self.assertEqual(lc.path(self.env), self.file)
        if os.name == "nt":
            self.assertEqual(lc.path({"LOCALAPPDATA": "L:/Local"}), Path("L:/Local/radical/local.json"))
        else:
            self.assertEqual(lc.path({"XDG_CONFIG_HOME": "/x"}), Path("/x/radical/local.json"))

    def test_missing_file_is_empty_and_required_keys_refuse(self):
        self.assertEqual(lc.load(self.env), {})
        self.assertIsNone(lc.get("vita_host.ssh", env=self.env))
        for f in (lc.vita_ssh, lc.vita_root):
            with self.subTest(f=f.__name__), self.assertRaises(lc.Missing) as e:
                f(self.env)
            self.assertIn("vita_host.", str(e.exception))

    def test_values_and_overrides(self):
        self.write({"vita_host": {"ssh": "vita-host.example", "root": "/srv/vita/"}, "consoles": {}})
        self.assertEqual(lc.vita_ssh(self.env), "vita-host.example")
        self.assertEqual(lc.vita_root(self.env), "/srv/vita")
        env = dict(self.env, RADICAL_VITA_HOST="other.example", RADICAL_VITA_ROOT="/srv/other")
        self.assertEqual((lc.vita_ssh(env), lc.vita_root(env)), ("other.example", "/srv/other"))
        self.assertEqual(lc.get("consoles", env=self.env), {})
        for bad in ("relative/root", "/", "/it's"):
            self.write({"vita_host": {"root": bad}})
            with self.subTest(root=bad), self.assertRaises(lc.Missing):
                lc.vita_root(self.env)

    def test_bad_file_refused(self):
        for text in ("{not json", "[1, 2]"):
            self.file.write_text(text, encoding="utf-8")
            with self.subTest(text=text), self.assertRaises(lc.Missing):
                lc.load(self.env)
        folder = dict(self.env, RADICAL_LOCAL_CONFIG=str(self.d))  # a folder, not a file
        with self.assertRaises(lc.Missing) as e:
            lc.load(folder)
        self.assertIn("can't be read", str(e.exception))

    def test_expand(self):
        self.assertEqual(lc.expand("%KIT%/a.lock", self.env), Path("K:/kit/a.lock"))
        self.assertEqual(lc.expand("${KIT}/a.lock", self.env), Path("K:/kit/a.lock"))
        self.assertEqual(lc.expand("$KIT/a.lock", self.env), Path("K:/kit/a.lock"))
        self.assertEqual(lc.expand("~/a.lock", self.env), Path.home() / "a.lock")
        with self.assertRaises(lc.Missing):
            lc.expand("%NOT_SET_ANYWHERE%/a.lock", self.env)

    def test_psp2cgc_optional_and_override(self):
        self.assertIsNone(lc.psp2cgc(self.env))
        self.write({"psp2cgc": "%KIT%/bin/psp2cgc"})
        self.assertEqual(lc.psp2cgc(self.env), Path("K:/kit/bin/psp2cgc"))
        env = dict(self.env, RADICAL_PSP2CGC="%KIT%/other/psp2cgc")
        self.assertEqual(lc.psp2cgc(env), Path("K:/kit/other/psp2cgc"))

    def test_vita_shaderc_optional_and_override(self):
        self.assertIsNone(lc.vita_shaderc(self.env))
        self.write({"vita_shaderc": "%KIT%/bin/vita-shaderc"})
        self.assertEqual(lc.vita_shaderc(self.env), Path("K:/kit/bin/vita-shaderc"))
        env = dict(self.env, RADICAL_VITA_SHADERC="%KIT%/other/vita-shaderc")
        self.assertEqual(lc.vita_shaderc(env), Path("K:/kit/other/vita-shaderc"))

    def test_cli(self):
        def run(*args):
            env = {k: v for k, v in os.environ.items()
                   if k not in ("RADICAL_VITA_HOST", "RADICAL_VITA_ROOT", "RADICAL_PSP2CGC", "RADICAL_VITA_SHADERC")}
            env.update(self.env)
            return subprocess.run([sys.executable, "-I", str(TOOL), *args], env=env, capture_output=True, text=True)
        r = run("get", "vita_host.ssh")
        self.assertEqual(r.returncode, 3)
        self.assertIn("vita_host.ssh", r.stderr)
        r = run("get", "psp2cgc")
        self.assertEqual(r.returncode, 3)
        self.assertIn("psp2cgc", r.stderr)
        r = run("get", "vita_shaderc")
        self.assertEqual(r.returncode, 3)
        self.assertIn("vita_shaderc", r.stderr)
        self.write({"vita_host": {"ssh": "vita-host.example"}, "psp2cgc": "%KIT%/bin/psp2cgc",
                    "vita_shaderc": "%KIT%/bin/vita-shaderc"})
        r = run("get", "vita_host.ssh")
        self.assertEqual((r.returncode, r.stdout.strip()), (0, "vita-host.example"))
        r = run("get", "psp2cgc")
        self.assertEqual((r.returncode, Path(r.stdout.strip())), (0, Path("K:/kit/bin/psp2cgc")))
        r = run("get", "vita_shaderc")
        self.assertEqual((r.returncode, Path(r.stdout.strip())), (0, Path("K:/kit/bin/vita-shaderc")))
        self.assertEqual(run("path").stdout.strip(), str(self.file))


if __name__ == "__main__":
    unittest.main()
