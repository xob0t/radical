"""Unit tests for tools/recovered/precompile_shaders.py (RCGJ job bundles, RGXC verification, incremental filtering)."""

import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import precompile_shaders as precomp  # noqa: E402


def make_valid_rgxc(key, identity=b"vita3k-test"):
    gxp = bytearray(156)
    gxp[:4] = b"GXP\x00"
    struct.pack_into("<I", gxp, 8, len(gxp))
    gxp = bytes(gxp)
    checksum = precomp._fnv1a(gxp)
    out = bytearray(precomp.RGXC_MAGIC)
    out += struct.pack("<IQI", precomp.RGXC_SCHEMA, key, len(identity))
    out += identity
    out += struct.pack("<IQ", len(gxp), checksum)
    out += gxp
    return bytes(out)


class PrecompileShadersTest(unittest.TestCase):
    def test_rcgj_roundtrip_and_errors(self):
        jobs = [
            {
                "key": 0x0123456789ABCDEF,
                "stage": 0,
                "label": b"Sprites/Default pass 0 vs",
                "source": b"void main() {}",
                "defines": [b"PIXELSNAP_ON", b"HAS__Color"],
            },
            {
                "key": 0xFEDCBA9876543210,
                "stage": 1,
                "label": b"<gxm-clear> fragment",
                "source": b"float4 main() : COLOR { return 0; }",
                "defines": [],
            },
        ]
        blob = precomp.encode_cg_jobs(jobs)
        self.assertEqual(precomp.parse_cg_jobs(blob), jobs)
        with self.assertRaises(precomp.PrecompileError):
            precomp.parse_cg_jobs(b"BAD!" + blob[4:])
        with self.assertRaises(precomp.PrecompileError):
            precomp.parse_cg_jobs(blob[:-1])
        with self.assertRaises(precomp.PrecompileError):
            precomp.parse_cg_jobs(blob + b"\x00")

    def test_verify_rgxc_entry(self):
        key = 0x1122334455667788
        good = make_valid_rgxc(key)
        self.assertIsNone(precomp.verify_rgxc_entry(good, key))
        self.assertIsNotNone(precomp.verify_rgxc_entry(good, key ^ 1))
        bad_crc = bytearray(good)
        bad_crc[-1] ^= 0xFF
        self.assertIsNotNone(precomp.verify_rgxc_entry(bytes(bad_crc), key))
        self.assertIsNotNone(precomp.verify_rgxc_entry(b"NOTRGXC", key))

    def test_select_missing_jobs_incremental(self):
        j1 = {"key": 0x1111111111111111, "stage": 0, "label": b"a", "source": b"s1", "defines": []}
        j2 = {"key": 0x2222222222222222, "stage": 1, "label": b"b", "source": b"s2", "defines": []}
        j3 = {"key": 0x3333333333333333, "stage": 1, "label": b"c", "source": b"s3", "defines": []}
        with tempfile.TemporaryDirectory() as tmp:
            cache = Path(tmp)
            (cache / f"{j1['key']:016x}.gxp").write_bytes(make_valid_rgxc(j1["key"]))
            # Corrupt entry for j2 must be treated as missing and recompiled.
            (cache / f"{j2['key']:016x}.gxp").write_bytes(b"corrupt")
            present, missing = precomp.select_missing_jobs([j1, j2, j3], cache)
            self.assertEqual(present, [j1["key"]])
            self.assertEqual([j["key"] for j in missing], [j2["key"], j3["key"]])

    def test_encode_cache_pack(self):
        k_hi = 0x2222222222222222
        k_lo = 0x1111111111111111
        e_hi = make_valid_rgxc(k_hi)
        e_lo = make_valid_rgxc(k_lo)
        pack = precomp.encode_cache_pack([(k_hi, e_hi), (k_lo, e_lo)])
        self.assertEqual(pack[:4], precomp.RGXP_MAGIC)
        ver, count = struct.unpack_from("<II", pack, 4)
        self.assertEqual((ver, count), (1, 2))
        k0, off0, sz0 = struct.unpack_from("<QII", pack, 12)
        k1, off1, sz1 = struct.unpack_from("<QII", pack, 28)
        self.assertEqual((k0, k1), (k_lo, k_hi))
        self.assertEqual(pack[off0:off0 + sz0], e_lo)
        self.assertEqual(pack[off1:off1 + sz1], e_hi)

    def test_shader_sources_digest_and_exe_freshness(self):
        import os
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            for rel in precomp.SHADER_SOURCE_FILES:
                p = repo / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(f"// {rel}\n", encoding="utf-8")
            d1 = precomp.shader_sources_digest(repo)
            self.assertEqual(d1, precomp.shader_sources_digest(repo))
            (repo / precomp.SHADER_SOURCE_FILES[0]).write_text("// modified\n", encoding="utf-8")
            self.assertNotEqual(d1, precomp.shader_sources_digest(repo))

            exe = repo / "radical.exe"
            exe.write_bytes(b"exe")
            # Set exe newer than sources -> passes.
            newest = max((repo / rel).stat().st_mtime for rel in precomp.SHADER_SOURCE_FILES)
            os.utime(exe, (newest + 10, newest + 10))
            precomp.check_radical_exe_fresh(exe, repo)
            # Set exe older than sources -> refused.
            os.utime(exe, (newest - 10, newest - 10))
            with self.assertRaisesRegex(precomp.PrecompileError, "older than"):
                precomp.check_radical_exe_fresh(exe, repo)


if __name__ == "__main__":
    unittest.main()
