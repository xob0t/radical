"""Exercise the generator and Shader.Find together on stripped format-17 files, one process per pack."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import shader_catalog as catalog

EXE = ".exe" if os.name == "nt" else ""
DUMP = ROOT / "build" / ("radical-dump" + EXE)
TEST = ROOT / "build" / ("radical_shader_catalog_test" + EXE)
VERSION = "6000.0.99f1"


def string(value):
    data = value.encode()
    return struct.pack("<I", len(data)) + data


def schema():
    # Minimal RTTS with Shader.m_ParsedForm.m_Name and BuildSettings.scenes.
    chars = [(0, "string", "data", -1), (1, "Array", "Array", -1),
             (2, "int", "size", 4), (2, "char", "data", 1)]
    classes = {
        48: [(0, "Shader", "Base", -1), (1, "SerializedShader", "m_ParsedForm", -1),
             (2, "string", "m_Name", -1)] + [(n + 2, t, k, s) for n, t, k, s in chars[1:]],
        141: [(0, "BuildSettings", "Base", -1), (1, "vector", "scenes", -1),
              (2, "Array", "Array", -1), (3, "int", "size", 4)] + [(n + 3, t, k, s) for n, t, k, s in chars],
    }
    words = sorted({w for nodes in classes.values() for _, t, k, _ in nodes for w in (t, k)})
    buf = b"RTTS" + struct.pack("<I", 1) + string(VERSION) + string("test")
    buf += struct.pack("<I", len(words)) + b"".join(map(string, words)) + struct.pack("<II", 0, len(classes))
    for cid, nodes in classes.items():
        buf += struct.pack("<iIIIQI", cid, words.index(nodes[0][1]), 0, 0, 0, len(nodes))
        for level, t, k, size in nodes:
            align = 0x4000 if t == "Array" and level > 2 else 0
            buf += struct.pack("<BBhIIiI", level, 0, 1, words.index(t), words.index(k), size, align)
    return buf


def serialized(*names, externals=(), scenes=0):
    payloads = [string(n) + bytes(-len(n.encode()) % 4) for n in names]
    if scenes:
        payloads = [struct.pack("<I", scenes) + bytes(4 * scenes)]
    meta = VERSION.encode() + b"\0" + struct.pack("<i?i", 5, False, 1)
    # Unity OldTypeHash of the two synthetic layouts above (TypeTree::finish).
    layout = "fe3a15f96dde87cd4e361e9074587cd8" if scenes else "ba9d49c44a3125324083028ab2112db9"
    meta += struct.pack("<iBh16sI", 141 if scenes else 48, 0, -1, bytes.fromhex(layout), len(payloads))
    meta += bytes(-len(meta) % 4)
    data = b""
    for i, payload in enumerate(payloads):
        meta += struct.pack("<qIII", i + 1, len(data), len(payload), 0)
        data += payload
    meta += struct.pack("<II", 0, len(externals))
    for path in externals:
        meta += bytes(21) + path.encode() + b"\0"
    meta += b"\0"
    offset = 20 + len(meta)
    return struct.pack(">IIII4x", len(meta), offset + len(data), 17, offset) + meta + data


class CatalogTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.data = Path(self.temp.name)
        self.path = self.data / "radical-shaders.bin"
        (self.data / "Resources").mkdir()
        for name, blob in {
            VERSION + ".bin": schema(),
            "globalgamemanagers": serialized(scenes=3),
            "globalgamemanagers.assets": serialized(externals=["Library/unity default resources"]),
            "resources.assets": serialized("Common"),
            catalog.BUILTINS[0]: serialized("Default"),
            catalog.BUILTINS[1]: serialized("Extra"),
            "sharedassets0.assets": serialized("Late", "Duplicate", externals=["other"]),
            "sharedassets1.assets": serialized("Duplicate", "水"),
            "other": serialized("External", externals=["sharedassets0.assets"]),
        }.items():
            (self.data / name).write_bytes(blob)

    def generate(self):
        if not DUMP.exists():
            self.skipTest("build radical-dump first")
        return catalog.generate(self.data, self.data, DUMP)

    def lookup(self, mode, overlay=None, override=None, data=None):
        if not TEST.exists():
            self.skipTest("build radical_shader_catalog_test first")
        env = {k: v for k, v in os.environ.items() if not k.startswith("RADICAL_")}
        if overlay:
            env["RADICAL_DATA_OVERLAY"] = str(overlay)
        if override is not None:
            env["RADICAL_SHADER_CATALOG"] = override
        data = data or self.data
        result = subprocess.run([TEST, data, mode], env=env, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def test_exact_names_and_late_hit(self):
        blob = self.generate()
        self.assertEqual(blob, self.generate())
        self.assertEqual(struct.unpack_from("<4sII", blob), (b"RSC2", 8, 7))
        self.assertTrue(blob[:-4].endswith("Common\0Default\0Duplicate\0External\0Extra\0Late\0水\0".encode()))
        self.path.write_bytes(blob)
        log = self.lookup("valid")
        self.assertEqual(log.count(b"accepted shader catalog: 7 names in 8 files"), 1)

    def test_copied_pack_and_timestamp_changes(self):
        blob = self.generate()
        self.path.write_bytes(blob)
        with tempfile.TemporaryDirectory() as tmp:
            copy = shutil.copytree(self.data, Path(tmp) / "copy", copy_function=shutil.copyfile)
            for path in copy.rglob("*"):
                if path.is_file():
                    os.utime(path, (1577836800, 1577836800))
            self.lookup("valid", data=copy)
            self.assertEqual(catalog.generate(copy, copy, DUMP), blob)

    def test_disable(self):
        self.path.write_bytes(self.generate())
        for value in ("0", "none"):
            with self.subTest(value=value):
                self.lookup("disabled", override=value)

    def test_extra_asset_before_validation(self):
        self.path.write_bytes(self.generate())
        (self.data / "sharedassets2.assets").write_bytes(serialized("Absent"))
        self.assertIn(b"unlisted asset file", self.lookup("extra"))

    def test_casing_directories_and_empty_names(self):
        (self.data / "level99").mkdir()
        (self.data / "ignored.assets").mkdir()
        (self.data / "資料.txt").write_bytes(b"")
        (self.data / "globalgamemanagers.assets").write_bytes(
            serialized("", externals=["Library/Unity Default Resources"]))
        blob = self.generate()
        self.assertEqual(struct.unpack_from("<II", blob, 4), (8, 7))
        self.path.write_bytes(blob)
        (self.data / "sharedassets1.assets").rename(self.data / "SHAREDASSETS1.ASSETS")
        self.lookup("valid")

    def test_new_shared_file_after_miss(self):
        self.path.write_bytes(self.generate())
        (self.data / "new").write_bytes(serialized("Absent"))
        self.lookup("added")

    def test_new_open_file_and_its_external(self):
        self.path.write_bytes(self.generate())
        (self.data / "bundle-member").write_bytes(serialized("Dynamic", externals=["bundle-dependency"]))
        (self.data / "bundle-dependency").write_bytes(serialized("Absent"))
        self.lookup("dynamic")

    def test_overlay(self):
        self.path.write_bytes(self.generate())
        overlay = self.data / "overlay"
        overlay.mkdir()
        (overlay / "sharedassets0.assets").write_bytes(serialized("Edit"))
        self.lookup("changed", overlay)

    def test_same_size_build_change(self):
        self.path.write_bytes(self.generate())
        path = self.data / "globalgamemanagers"
        # A platform field change leaves a readable file with exactly the same length.
        path.write_bytes(path.read_bytes().replace(VERSION.encode() + b"\0\x05", VERSION.encode() + b"\0\x06"))
        self.assertIn(b"globalgamemanagers build mismatch", self.lookup("fallback"))

    def test_changed_size(self):
        self.path.write_bytes(self.generate())
        (self.data / "sharedassets0.assets").write_bytes(serialized("Edit", "Longer shader name"))
        self.assertIn(b"file size changed", self.lookup("changed"))

    def test_missing_external_or_resized_builtin(self):
        self.path.write_bytes(self.generate())
        (self.data / "other").unlink()
        self.assertIn(b"missing file", self.lookup("fallback"))
        (self.data / "other").write_bytes(serialized("External", externals=["sharedassets0.assets"]))
        (self.data / catalog.BUILTINS[0]).write_bytes(serialized("Default", "New"))
        self.assertIn(b"missing or resized file", self.lookup("fallback"))

    def test_missing_corrupt_or_incomplete(self):
        self.assertNotIn(b"shader catalog ignored", self.lookup("fallback"))
        log = self.lookup("fallback", override=str(self.data / "missing.bin"))
        self.assertEqual(log.count(b"cannot open configured catalog"), 1)
        self.assertIn(b"missing.bin", log)
        blob = self.generate()
        cut = blob[:-4].replace(b"Late\0", b"")
        for bad in (b"", blob[:-5], blob.replace(b"Late", b"Fake"), cut + struct.pack("<I", zlib.crc32(cut))):
            with self.subTest(length=len(bad)):
                self.path.write_bytes(bad)
                self.lookup("fallback")

    def test_missing_external_or_unreadable_shader(self):
        path = self.data / "other"
        path.unlink()
        with self.assertRaises(FileNotFoundError):
            self.generate()
        for bad in (b"broken", serialized("External").replace(b"\x08\0\0\0External", b"\x7f\0\0\0External"),
                    serialized("External").replace(bytes.fromhex("ba9d49c4"), bytes(4))):
            path.write_bytes(bad)
            with self.assertRaises(subprocess.CalledProcessError):
                self.generate()

    def test_incomplete_dump(self):
        with patch("shader_catalog.subprocess.run", return_value=subprocess.CompletedProcess([], 0, b"S 41\n")):
            with self.assertRaisesRegex(ValueError, "incomplete"):
                catalog.scan(DUMP, self.data, self.data, "other")

    def test_change_during_scan(self):
        def scan(*args):
            (self.data / "sharedassets2.assets").write_bytes(serialized("New"))
            return [], []

        with patch.object(catalog, "scan", scan), self.assertRaisesRegex(ValueError, "changed"):
            catalog.generate(self.data, self.data, DUMP)


if __name__ == "__main__":
    if len(sys.argv) == 3:
        DUMP, TEST = map(Path, sys.argv[1:])
        del sys.argv[1:]
    unittest.main()
