"""CLI tests for radical-dump standalone modes (--check-bindings and --bundle without a positional <data dir>)."""

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

WORK = Path(__file__).resolve().parents[2] / "work" / "tests"


def write_rtts_schema(path: Path, version: str) -> None:
    """Writes a minimal valid RTTS v1 schema with Shader (class 48) so --check-bindings compiles cleanly."""
    strings = ["Shader", "NamedObject", "Base", "string", "m_Name", "Array", "int", "size", "char", "data"]

    def put_str(buf: bytearray, s: str) -> None:
        b = s.encode("utf-8")
        buf += struct.pack("<I", len(b)) + b

    buf = bytearray(b"RTTS")
    buf += struct.pack("<I", 1)
    put_str(buf, version)
    put_str(buf, "synthetic")
    buf += struct.pack("<I", len(strings))
    for s in strings:
        put_str(buf, s)
    buf += struct.pack("<I", 0)  # common strings
    buf += struct.pack("<I", 1)  # 1 class: Shader (48)
    kAlign = 0x4000
    # (level, type_flags, version, type_idx, name_idx, byte_size, meta_flag)
    nodes = [
        (0, 0, 1, 0, 2, -1, 0),       # Shader Base
        (1, 0, 1, 3, 4, -1, 0),       # string m_Name
        (2, 0, 1, 5, 5, -1, kAlign),  # Array Array
        (3, 0, 1, 6, 7, 4, 0),        # int size
        (3, 0, 1, 8, 9, 1, 0),        # char data
    ]
    buf += struct.pack("<iIIIQI", 48, 0, 1, 0, 0, len(nodes))
    for lvl, tf, ver, ti, ni, bsz, mf in nodes:
        buf += struct.pack("<BBhIIiI", lvl, tf, ver, ti, ni, bsz, mf)
    path.write_bytes(bytes(buf))


def write_empty_bundle(path: Path) -> None:
    """Writes a minimal uncompressed UnityFS format-7 bundle with 0 blocks and 0 entries."""
    # Blocks info: 16-byte hash + i32(0 blocks) + i32(0 entries)
    info = b"\x00" * 16 + struct.pack(">ii", 0, 0)
    hdr = bytearray(b"UnityFS\0")
    hdr += struct.pack(">I", 7)
    hdr += b"5.x.x\0"
    hdr += b"6000.0.60f1\0"
    # Placeholder for size (u64), comp_info (u32), uncomp_info (u32), flags (u32)
    meta_pos = len(hdr)
    hdr += struct.pack(">QIII", 0, len(info), len(info), 0)  # flags=0: uncompressed, blocks info inline
    while len(hdr) % 16 != 0:
        hdr.append(0)
    hdr += info
    struct.pack_into(">Q", hdr, meta_pos, len(hdr))
    path.write_bytes(bytes(hdr))


class DumpCliTest(unittest.TestCase):
    def run_cli(self, *args):
        r = subprocess.run([str(EXE), *args], capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout, r.stderr

    def test_usage_documents_standalone_modes(self):
        rc, _, err = self.run_cli("--help")
        self.assertEqual(rc, 0, err)
        self.assertIn("--check-bindings", err)
        self.assertIn("--bundle", err)

    def test_no_args_exits_2(self):
        rc, _, err = self.run_cli()
        self.assertEqual(rc, 2, err)
        self.assertIn("usage:", err)

    def test_check_bindings_standalone(self):
        tmp = tempfile.TemporaryDirectory(prefix="dump-cli-schema-", dir=WORK)
        self.addCleanup(tmp.cleanup)
        schemas = Path(tmp.name)
        ver = "6000.0.99f1"
        write_rtts_schema(schemas / f"{ver}.bin", ver)

        rc, out, err = self.run_cli("--check-bindings", ver, "--schemas", str(schemas))
        self.assertEqual(rc, 0, out + err)
        self.assertIn("Shader", out)
        self.assertIn("ops over", out)

        rc2, _, err2 = self.run_cli("--check-bindings", "9999.0.0f1", "--schemas", str(schemas))
        self.assertEqual(rc2, 1, err2)
        self.assertIn("no schema", err2)

    def test_bundle_standalone(self):
        tmp = tempfile.TemporaryDirectory(prefix="dump-cli-bundle-", dir=WORK)
        self.addCleanup(tmp.cleanup)
        bundle = Path(tmp.name) / "empty.bundle"
        write_empty_bundle(bundle)

        rc, out, err = self.run_cli("--bundle", str(bundle))
        self.assertEqual(rc, 0, out + err)
        self.assertIn("bundle format 7", out)

        rc2, _, err2 = self.run_cli("--bundle", str(Path(tmp.name) / "missing.bundle"))
        self.assertEqual(rc2, 1, err2)
        self.assertIn("cannot open", err2)


if __name__ == "__main__":
    if len(sys.argv) < 2 or not Path(sys.argv[1]).is_file():
        sys.exit("usage: dump_cli_test.py <path to built radical-dump> [unittest options]")
    EXE = Path(sys.argv.pop(1)).resolve()
    WORK.mkdir(parents=True, exist_ok=True)
    unittest.main()
