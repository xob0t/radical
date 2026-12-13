"""Unit tests for tools/recovered/precompile_shaders.py (RCGJ job bundles, RGXC verification, incremental filtering)."""

import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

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
        self.assertEqual(precomp.parse_cache_pack_keys(pack), {k_lo, k_hi})
        with self.assertRaises(precomp.PrecompileError):
            precomp.parse_cache_pack_keys(b"NOPE" + pack[4:])
        with self.assertRaises(precomp.PrecompileError):
            precomp.parse_cache_pack_keys(pack[:12])

    def test_shader_sources_digest_and_exe_freshness(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            expected = hashlib.sha256()
            for rel in precomp.SHADER_SOURCE_FILES:
                p = repo / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                content = f"// {rel}\n".encode("utf-8")
                p.write_bytes(content)
                expected.update(f"{rel}\n{hashlib.sha256(content).hexdigest()}\n".encode("utf-8"))
            d1 = precomp.shader_sources_digest(repo)
            self.assertEqual(d1, expected.hexdigest())
            self.assertEqual(d1, precomp.shader_sources_digest(repo))
            (repo / precomp.SHADER_SOURCE_FILES[0]).write_text("// modified\n", encoding="utf-8")
            d2 = precomp.shader_sources_digest(repo)
            self.assertNotEqual(d1, d2)

            exe = repo / "radical.exe"
            exe.write_bytes(b"exe")
            newest = max((repo / rel).stat().st_mtime for rel in precomp.SHADER_SOURCE_FILES)

            # Stamped digest matches -> accepted even if exe mtime is older than sources.
            os.utime(exe, (newest - 100, newest - 100))
            with mock.patch.object(subprocess, "run",
                                   return_value=subprocess.CompletedProcess([str(exe)], 0, d2 + "\n", "")):
                precomp.check_radical_exe_fresh(exe, repo)

            # Stamped digest differs -> refused even if exe mtime is newer than sources.
            os.utime(exe, (newest + 100, newest + 100))
            with mock.patch.object(subprocess, "run",
                                   return_value=subprocess.CompletedProcess([str(exe)], 0, d1 + "\n", "")):
                with self.assertRaisesRegex(precomp.PrecompileError, "different Radical shader sources"):
                    precomp.check_radical_exe_fresh(exe, repo)

            # Older binary without --shader-sources-digest (exit 2) falls back to source mtimes.
            with mock.patch.object(subprocess, "run",
                                   return_value=subprocess.CompletedProcess([str(exe)], 2, "", "usage")):
                os.utime(exe, (newest + 10, newest + 10))
                precomp.check_radical_exe_fresh(exe, repo)
                os.utime(exe, (newest - 10, newest - 10))
                with self.assertRaisesRegex(precomp.PrecompileError, "older than"):
                    precomp.check_radical_exe_fresh(exe, repo)

    def test_verify_keys_cover_game(self):
        j1 = {"key": 0x1111111111111111, "stage": 0, "label": b"Sprites/Default pass 0 vs", "source": b"s1", "defines": []}
        j2 = {"key": 0x2222222222222222, "stage": 1, "label": b"Sprites/Default pass 0 fs", "source": b"s2", "defines": []}
        blob = precomp.encode_cg_jobs([j1, j2])

        def fake_export(exe, game, schemas, out_dir, cg_programs=None, check_freshness=True):
            out = Path(out_dir)
            out.mkdir(parents=True, exist_ok=True)
            bin_p = out / "cg-jobs.bin"
            bin_p.write_bytes(blob)
            return bin_p, out / "cg-jobs.tsv"

        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            exe = t / "radical.exe"
            exe.write_bytes(b"exe")
            schemas = t / "schemas"
            schemas.mkdir()
            with mock.patch.object(precomp, "export_jobs", side_effect=fake_export):
                _, jobs, missing = precomp.verify_keys_cover_game(
                    {j1["key"], j2["key"], 0x3333333333333333}, t, schemas_dir=schemas, radical_exe=exe
                )
                self.assertEqual(len(jobs), 2)
                self.assertEqual(missing, [])
                _, jobs, missing = precomp.verify_keys_cover_game(
                    {j1["key"]}, t, schemas_dir=schemas, radical_exe=exe
                )
                self.assertEqual([j["key"] for j in missing], [j2["key"]])
                msg = precomp.format_missing_keys(missing, len(jobs))
                self.assertIn("missing 1/2", msg)
                self.assertIn("re-run precompile_shaders.py", msg)

    def test_cmake_shader_sources_match_python(self):
        """CMakeLists.txt:_radical_shader_sources must stay in lockstep with SHADER_SOURCE_FILES (#287 follow-up)."""
        import re

        repo_root = Path(__file__).resolve().parents[3]
        cmake_path = repo_root / "CMakeLists.txt"
        cmake_text = cmake_path.read_text(encoding="utf-8")
        m = re.search(r"set\s*\(\s*_radical_shader_sources\b(.*?)\)", cmake_text, re.S)
        self.assertIsNotNone(m, "could not find set(_radical_shader_sources ...) in CMakeLists.txt")
        # Strip CMake comments and extract quoted or bare path tokens in declared order.
        body = "\n".join(ln.split("#", 1)[0] for ln in m.group(1).splitlines())
        cmake_sources = tuple(tok.strip('"') for tok in body.split() if tok.strip('"'))
        self.assertEqual(
            cmake_sources,
            precomp.SHADER_SOURCE_FILES,
            "CMakeLists.txt _radical_shader_sources drifted from precompile_shaders.py SHADER_SOURCE_FILES",
        )
        for rel in cmake_sources:
            self.assertTrue((repo_root / rel).is_file(), f"declared shader source missing: {rel}")

    def test_find_bash_skips_windows_wsl_stub_and_raises_when_missing(self):
        import shutil
        git_bash = r"C:\Program Files\Git\bin\bash.exe"
        env = {
            "WINDIR": r"C:\Windows",
            "ProgramFiles": r"C:\Program Files",
            "PATH": r"C:\Windows\System32",
        }
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(os, "name", "nt"), \
                mock.patch.object(shutil, "which", side_effect=lambda cmd, path=None: r"C:\Windows\System32\bash.exe" if (cmd == "bash" and path is None) else None), \
                mock.patch.object(os.path, "isfile", side_effect=lambda p: p == git_bash):
            self.assertEqual(precomp.find_bash(), git_bash)

        with mock.patch.object(os, "name", "posix"), \
                mock.patch.object(shutil, "which", return_value=None):
            with self.assertRaises(precomp.PrecompileError):
                precomp.find_bash()


if __name__ == "__main__":
    unittest.main()
