"""Exercise nested selector estimates using the managed scheduler's Unity stubs."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc


class SelectorEstimateTests(unittest.TestCase):
    def test_selector_estimates(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler (csc/mcs) not available")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "SelectorEstimates.exe"
            sources = [FMOD_DIR / "compat" / f"Fmod{x}.cs"
                       for x in ("Config", "Json", "Runtime", "Native", "Instance")]
            sources += [TESTS_DIR / "VoiceRevive.cs", TESTS_DIR / "SelectorEstimates.cs"]
            build = subprocess.run([str(csc), "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+",
                                    "-main:Radical.Fmod.SelectorEstimates", f"-out:{exe}", *map(str, sources)],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = [str(exe)] if os.name == "nt" else ["mono", str(exe)]
            result = subprocess.run(run, capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SELECTOR_ESTIMATES_OK", result.stdout)
