"""Studio parameter scope and value readback with synthetic, silent events."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc


class ParameterTests(unittest.TestCase):
    def test_parameter_readback_csharp5(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "ParameterReadback.exe"
            sources = [FMOD_DIR / "compat" / f"Fmod{name}.cs" for name in ("Config", "Json", "Runtime", "Native", "Instance")]
            cmd = [str(csc), "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+", f"-out:{exe}",
                   "-main:Radical.Fmod.ParameterReadback", *map(str, sources),
                   str(TESTS_DIR / "Fmod201Features.cs"), str(TESTS_DIR / "ParameterReadback.cs")]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = [str(exe)] if os.name == "nt" else ["mono", str(exe)]
            result = subprocess.run(run, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PARAMETER_READBACK_OK", result.stdout)
