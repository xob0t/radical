"""Tests for the saved-bindings reader of InControl's replacement (tools/recovered/incontrol, SavedBindings.Parse),
which PlayerActionSet.Load runs on the controller strings of the game's settings before it changes any action.
Synthetic blobs only; no game file is read.

    python -I -m unittest discover -s tools/recovered/tests -v

The replacement is compiled as build.py compiles it (Unity's class libraries and engine modules from the T2D port's
Unity extraction), and a small driver on the .NET Framework calls the reader by reflection: the reader touches no
Unity API. A blob in InControl's format (base64 of "BIND", version, actions, bindings) loads; one with a key
combination of -1 or 9 keys, a negative or impossible action or binding count, an unknown binding type, or cut short
is refused, so Load keeps the default bindings instead of throwing later where the menu reads a binding's name.

Everything is written under work/tests/recovered/incontrol.
"""

import base64
import struct
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from test_platform import fresh, paths  # noqa: E402

sys.path.insert(0, str(HERE.parent))
import build  # noqa: E402

DRIVER = r"""
using System;
using System.Collections;
using System.IO;
using System.Reflection;

static class Driver
{
    static int Main(string[] args)
    {
        Assembly a = Assembly.LoadFrom(args[0]);
        MethodInfo parse = a.GetType("InControl.SavedBindings").GetMethod("Parse", BindingFlags.Static | BindingFlags.NonPublic);
        foreach (string line in File.ReadAllLines(args[1]))
        {
            try
            {
                var actions = (IList)parse.Invoke(null, new object[] { line });
                int bindings = 0;
                foreach (object entry in actions)
                    bindings += ((ICollection)entry.GetType().GetProperty("Value").GetValue(entry, null)).Count;
                Console.WriteLine("ok " + actions.Count + " " + bindings);
            }
            catch (TargetInvocationException e)
            {
                Console.WriteLine("refused " + e.InnerException.GetType().Name + ": " + e.InnerException.Message);
            }
        }
        return 0;
    }
}
"""

DEVICE, KEY, MOUSE, UNKNOWN = 1, 2, 3, 4


def string(s):
    b = s.encode("utf-8")
    assert len(b) < 128
    return bytes([len(b)]) + b


def combo(include=(), include_size=None, exclude_size=0, version=2):
    data = 0
    for i, k in enumerate(include):
        data |= k << (8 * i)
    out = struct.pack("<iQ", len(include) if include_size is None else include_size, data)
    if version == 2:
        out += struct.pack("<iQ", exclude_size, 0)
    return out


def blob(actions, version=2, count=None):
    """actions: [(name, [binding bytes...], binding count or None)]"""
    out = b"BIND" + struct.pack("<H", version) + struct.pack("<i", len(actions) if count is None else count)
    for name, bindings, n in actions:
        out += string(name) + struct.pack("<i", len(bindings) if n is None else n) + b"".join(bindings)
    return base64.b64encode(out).decode("ascii")


def device(control):
    return struct.pack("<ii", DEVICE, control)


def key(*keys, **kw):
    return struct.pack("<i", KEY) + combo(keys, **kw)


GOOD = blob([("Melee", [key(47), device(21)], None), ("Jump", [key(61)], None), ("Look", [struct.pack("<iii", UNKNOWN, 3, 1), struct.pack("<ii", MOUSE, 1)], None)])
GOOD_V1 = blob([("Melee", [struct.pack("<i", KEY) + combo((47,), version=1)], None)], version=1)


class SavedBindings(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        p = paths()
        if not p.csc.is_file() or not (p.bcl / "mscorlib.dll").is_file() or not (p.engine_managed / "UnityEngine.CoreModule.dll").is_file():
            raise unittest.SkipTest("no csc or no Unity 6000.0.60f1 extraction in the T2D port")
        cls.dir = fresh("incontrol")
        p.root = cls.dir  # build_incontrol logs to <root>/incontrol-build.log
        cls.dll = cls.dir / "InControl.dll"
        build.build_incontrol(p, cls.dll)
        (cls.dir / "Driver.cs").write_text(DRIVER, encoding="utf-8")
        cls.driver = cls.dir / "Driver.exe"
        r = subprocess.run([str(p.csc), "-nologo", f"-out:{cls.driver}", str(cls.dir / "Driver.cs")], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout

    def parse(self, *blobs):
        (self.dir / "blobs.txt").write_text("\n".join(blobs) + "\n", encoding="ascii")
        r = subprocess.run([str(self.driver), str(self.dll), str(self.dir / "blobs.txt")], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout.strip().splitlines()

    def test_good_blobs_load(self):
        self.assertEqual(self.parse(GOOD, GOOD_V1), ["ok 3 5", "ok 1 1"])

    def test_include_size_minus_one(self):
        out = self.parse(blob([("Melee", [key(47, include_size=-1)], None)]))
        self.assertEqual(out, ["refused InvalidDataException: A key combination's include size is -1, not 0 to 8."])

    def test_include_size_nine(self):
        out = self.parse(blob([("Melee", [key(47, include_size=9)], None)]))
        self.assertEqual(out, ["refused InvalidDataException: A key combination's include size is 9, not 0 to 8."])

    def test_exclude_size_minus_one(self):
        out = self.parse(blob([("Melee", [key(47, exclude_size=-1)], None)]))
        self.assertEqual(out, ["refused InvalidDataException: A key combination's exclude size is -1, not 0 to 8."])

    def test_bad_counts(self):
        out = self.parse(blob([("Melee", [key(47)], None)], count=-1),
                         blob([("Melee", [key(47)], None)], count=0x7FFFFFFF),
                         blob([("Melee", [key(47)], -1)]),
                         blob([("Melee", [key(47)], 0x7FFFFFFF)]))
        self.assertEqual(len(out), 4)
        for line in out:
            self.assertRegex(line, r"^refused InvalidDataException: The (action|binding) count is -?\d+, more than the \d+ bytes left hold\.$")

    def test_bad_binding_type_and_short_data(self):
        out = self.parse(blob([("Melee", [struct.pack("<ii", 9, 0)], None)]), GOOD[:-12] + "AAAA", "not base64!")
        self.assertEqual(out[0], "refused InvalidDataException: Don't know how to load BindingSourceType: 9")
        self.assertTrue(out[1].startswith("refused EndOfStreamException") or out[1].startswith("refused InvalidDataException"), out[1])
        self.assertTrue(out[2].startswith("refused FormatException"), out[2])

    def test_a_late_error_refuses_the_whole_blob(self):
        # The first action is fine, the second is bad: nothing is returned, so Load changes no action.
        out = self.parse(blob([("Jump", [key(61)], None), ("Melee", [key(47, include_size=-1)], None)]))
        self.assertTrue(out[0].startswith("refused InvalidDataException"), out[0])


if __name__ == "__main__":
    unittest.main()
