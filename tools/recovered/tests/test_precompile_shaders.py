"""Unit tests for tools/recovered/precompile_shaders.py (RCGJ job bundles, RGXC/GXP validation,
psp2cgc backend discovery/invocation, Vita3K fallback, and incremental filtering)."""

import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import precompile_shaders as precomp  # noqa: E402


def make_valid_gxp(param_names=(), varyings=False, primary_instrs=0):
    """Builds a minimal valid GXP binary whose header tables pass gxm::validate_gxp()."""
    body = bytearray()
    header = bytearray(precomp.GXP_HEADER_SIZE)
    header[:4] = b"GXP\x00"
    header[4:6] = b"\x01\x05"

    def append_bytes(data):
        off = precomp.GXP_HEADER_SIZE + len(body)
        body.extend(data)
        return off

    if param_names:
        params_off = precomp.GXP_HEADER_SIZE + len(body)
        struct.pack_into("<I", header, 36, len(param_names))
        struct.pack_into("<I", header, 40, params_off - 40)
        body.extend(b"\x00" * (len(param_names) * 16))
        for i, name in enumerate(param_names):
            name_off = append_bytes(name.encode("utf-8") + b"\x00")
            entry_off = params_off + i * 16
            struct.pack_into("<i", body, entry_off - precomp.GXP_HEADER_SIZE, name_off - entry_off)

    if varyings:
        v_off = append_bytes(b"\x00" * 32)
        struct.pack_into("<I", header, 44, v_off - 44)

    if primary_instrs:
        p_off = append_bytes(b"\x00" * (primary_instrs * 8))
        struct.pack_into("<I", header, 60, primary_instrs)
        struct.pack_into("<I", header, 64, p_off - 64)

    total = precomp.GXP_HEADER_SIZE + len(body)
    struct.pack_into("<I", header, 8, total)
    return bytes(header + body)


def make_valid_rgxc(key, identity=b"vita3k-test", gxp=None):
    if gxp is None:
        gxp = make_valid_gxp()
    return precomp.wrap_rgxc_entry(key, identity, gxp)


class PrecompileShadersTest(unittest.TestCase):
    def test_first_launch_exports_without_compiler(self):
        job = dict(key=1, stage=0, source=b"void main() {}", defines=[], label=b"one")
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(precomp, "export_jobs") as export, \
                mock.patch.object(precomp, "resolve_backend", side_effect=AssertionError):
            path = Path(tmp) / "cg-jobs.bin"
            export.return_value = path, None
            for jobs in ([], [job, job], [job]):
                blob = precomp.encode_cg_jobs(jobs)
                path.write_bytes(blob)
                if len(jobs) == 1:
                    self.assertEqual(precomp.first_launch_jobs(tmp, tmp, "cg.txt", sys.executable), (blob, 1))
                else:
                    with self.assertRaises(precomp.PrecompileError):
                        precomp.first_launch_jobs(tmp, tmp, "cg.txt", sys.executable)
                self.assertEqual(export.call_args.kwargs["cg_programs"], "cg.txt")

    def test_compact_first_launch(self):
        header = struct.pack("<4sIIII", b"RCGJ", 2, 2, 1, 3) + b"src"
        def job(key, index, alias):
            return struct.pack("<QBIIIIQ", key, 1, 0, index, 0, 1, alias)
        blob = header + job(1, 0, 2) + job(3, 0, 4)
        jobs = precomp.parse_cg_jobs(blob)
        self.assertEqual([j["aliases"] for j in jobs], [(2,), (4,)])
        self.assertIs(jobs[0]["source"], jobs[1]["source"])
        for tail in (job(3, 1, 4), job(3, 0, 2), job(3, 0, 1), job(3, 0, 4)[:-1]):
            with self.assertRaises(precomp.PrecompileError):
                precomp.parse_cg_jobs(header + job(1, 0, 2) + tail)
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(precomp, "export_jobs") as export:
            path = Path(tmp) / "cg-jobs.bin"
            export.return_value = path, None
            path.write_bytes(blob)
            self.assertEqual(precomp.first_launch_jobs(tmp, tmp, None, sys.executable), (blob, 2))
            self.assertTrue(export.call_args.kwargs["launch"])
            with path.open("wb") as stream:
                stream.truncate(precomp.LAUNCH_FILE_LIMIT)
            with self.assertRaisesRegex(precomp.PrecompileError, "must be below"):
                precomp.first_launch_jobs(tmp, tmp, None, sys.executable)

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

    def test_validate_gxp_full_checks(self):
        # Minimal 156-byte GXP and populated GXP with parameters, varyings, and primary instructions pass.
        self.assertIsNone(precomp.validate_gxp(make_valid_gxp()))
        rich = make_valid_gxp(param_names=("_MainTex", "_Color"), varyings=True, primary_instrs=4)
        self.assertIsNone(precomp.validate_gxp(rich))

        # Short buffer, bad magic, bad header size.
        self.assertIn("shorter", precomp.validate_gxp(b"GXP\x00" + b"\x00" * 100))
        self.assertIn("magic", precomp.validate_gxp(b"NOPE" + rich[4:]))
        bad_sz = bytearray(rich)
        struct.pack_into("<I", bad_sz, 8, len(rich) + 4)
        self.assertIn("header says", precomp.validate_gxp(bytes(bad_sz)))

        # Corrupt parameter name (unterminated NUL / out of bounds) must fail both validate_gxp and verify_rgxc_entry.
        bad_name = bytearray(rich)
        params_off = 40 + struct.unpack_from("<I", bad_name, 40)[0]
        struct.pack_into("<i", bad_name, params_off, len(rich))  # pushes name past end
        self.assertIn("parameter 0's name", precomp.validate_gxp(bytes(bad_name)))
        key = 0x123456789ABCDEF0
        wrapped_bad = precomp.wrap_rgxc_entry(key, "test", bytes(bad_name))
        self.assertIn("parameter 0's name", precomp.verify_rgxc_entry(wrapped_bad, key))

        # Parameter name pointing inside the 156-byte header fails.
        bad_name2 = bytearray(rich)
        struct.pack_into("<i", bad_name2, params_off, -(params_off - 4))
        self.assertIn("parameter 0's name", precomp.validate_gxp(bytes(bad_name2)))

        # Unterminated parameter name fails.
        no_nul = bytearray(make_valid_gxp(param_names=("abc",)))
        no_nul[-1] = ord("x")
        self.assertIn("parameter 0's name", precomp.validate_gxp(bytes(no_nul)))

        # Every internal table out-of-bounds check (varyings, primary, secondary, literals, UBOs, samplers, containers).
        for count_off, field_off, label in (
            (None, 44, "varyings"),
            (60, 64, "primary program"),
            (68, 72, "secondary program"),
            (112, 116, "literals"),
            (120, 124, "uniform buffers"),
            (128, 132, "dependent samplers"),
            (136, 140, "texture-buffer samplers"),
            (144, 148, "parameter containers"),
        ):
            bad_tbl = bytearray(make_valid_gxp())
            if count_off is not None:
                struct.pack_into("<I", bad_tbl, count_off, 1)
            struct.pack_into("<I", bad_tbl, field_off, 156 - field_off)  # points at end -> overflows 156-byte blob
            err = precomp.validate_gxp(bytes(bad_tbl))
            self.assertIsNotNone(err, f"expected failure for {label}")
            self.assertIn(label, err)

    def test_wrap_rgxc_entry_layout(self):
        key = 0xCAFEBABE12345678
        gxp = make_valid_gxp(param_names=("u_mvp",), primary_instrs=2)
        ident = "psp2cgc: test 1.0"
        blob = precomp.wrap_rgxc_entry(key, ident, gxp)
        self.assertIsNone(precomp.verify_rgxc_entry(blob, key))
        self.assertEqual(blob[:4], precomp.RGXC_MAGIC)
        schema, got_key, id_len = struct.unpack_from("<IQI", blob, 4)
        self.assertEqual((schema, got_key, id_len), (precomp.RGXC_SCHEMA, key, len(ident)))
        self.assertEqual(blob[20:20 + id_len], ident.encode("utf-8"))
        # Identity longer than 1024 bytes is truncated to 1024.
        long_blob = precomp.wrap_rgxc_entry(key, "x" * 2000, gxp)
        self.assertIsNone(precomp.verify_rgxc_entry(long_blob, key))
        self.assertEqual(struct.unpack_from("<I", long_blob, 16)[0], 1024)

    def test_psp2cgc_flags_match_shader_cache_header(self):
        """PSP2CGC_BASE_FLAGS must stay 1:1 with SceShaccCgCompileOptions constants in shader_cache.h."""
        repo_root = Path(__file__).resolve().parents[3]
        hdr = (repo_root / "runtime" / "gfx" / "gxm" / "shader_cache.h").read_text(encoding="utf-8")

        def const_int(name):
            m = re.search(rf"constexpr\s+int\s+{name}\s*=\s*(\d+)\s*;", hdr)
            self.assertIsNotNone(m, f"missing {name} in shader_cache.h")
            return int(m.group(1))

        m_entry = re.search(r'constexpr\s+const\s+char\*\s+kCompileEntry\s*=\s*"([^"]+)"\s*;', hdr)
        self.assertIsNotNone(m_entry, "missing kCompileEntry in shader_cache.h")

        flags = list(precomp.PSP2CGC_BASE_FLAGS)
        self.assertIn("-entry", flags)
        self.assertEqual(flags[flags.index("-entry") + 1], m_entry.group(1))
        self.assertIn("-fx" if const_int("kCompileUseFx") else "-nofx", flags)
        self.assertIn(f"-O{const_int('kCompileOptimizationLevel')}", flags)
        if const_int("kCompileFastmath") == 0:
            self.assertIn("-nofastmath", flags)
        else:
            self.assertNotIn("-nofastmath", flags)
        if const_int("kCompileFastprecision") == 0:
            self.assertNotIn("-fastprecision", flags)
            self.assertNotIn("-bestprecision", flags)
        else:
            self.assertIn("-fastprecision", flags)
        if const_int("kCompileFastint") == 0:
            self.assertIn("-nofastint", flags)
        else:
            self.assertNotIn("-nofastint", flags)
        self.assertIn(f"-W{const_int('kCompileWarningLevel')}", flags)
        self.assertIn("-lang", flags)
        self.assertEqual(flags[flags.index("-lang") + 1], "en")

        cmd_vs = precomp.build_psp2cgc_cmd(Path("my_psp2cgc"), 0, [b"FOO", b"BAR=2"], Path("in.cg"), Path("out.gxp"))
        self.assertEqual(cmd_vs[:3], ["my_psp2cgc", "-profile", "sce_vp_psp2"])
        self.assertIn("-DFOO", cmd_vs)
        self.assertIn("-DBAR=2", cmd_vs)
        self.assertEqual(cmd_vs[-3:], ["-o", "out.gxp", "in.cg"])

        cmd_fs = precomp.build_psp2cgc_cmd(Path("my_psp2cgc"), 1, [], Path("in.cg"), Path("out.gxp"))
        self.assertEqual(cmd_fs[:3], ["my_psp2cgc", "-profile", "sce_fp_psp2"])
        with self.assertRaises(precomp.PrecompileError):
            precomp.build_psp2cgc_cmd(Path("my_psp2cgc"), 2, [], Path("in.cg"), Path("out.gxp"))

    def test_find_psp2cgc_and_resolve_backend(self):
        import shutil
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            cli_exe = t / "cli_psp2cgc"
            env_exe = t / "env_psp2cgc"
            cfg_exe = t / "cfg_psp2cgc"
            path_exe = t / "path_psp2cgc"
            for p in (cli_exe, env_exe, cfg_exe, path_exe):
                p.write_bytes(b"fake")
            cfg_file = t / "local.json"
            cfg_file.write_text(json.dumps({"psp2cgc": "%TOOLS%/cfg_psp2cgc"}), encoding="utf-8")

            base_env = {"RADICAL_LOCAL_CONFIG": str(cfg_file), "TOOLS": str(t), "PATH": ""}
            with mock.patch.object(shutil, "which", return_value=str(path_exe)):
                # Priority: --psp2cgc > RADICAL_PSP2CGC > local.json > PATH.
                env_with_var = dict(base_env, RADICAL_PSP2CGC=str(env_exe))
                self.assertEqual(precomp.find_psp2cgc(psp2cgc=str(cli_exe), env=env_with_var), cli_exe)
                self.assertEqual(precomp.find_psp2cgc(env=env_with_var), env_exe)
                self.assertEqual(precomp.find_psp2cgc(env=base_env), cfg_exe)

                empty_cfg = t / "empty.json"
                empty_cfg.write_text("{}", encoding="utf-8")
                env_path_only = {"RADICAL_LOCAL_CONFIG": str(empty_cfg), "PATH": str(t)}
                self.assertEqual(precomp.find_psp2cgc(env=env_path_only), path_exe)

            # When nothing is available: find_psp2cgc returns None, auto falls back to vita3k, psp2cgc errors.
            missing_cfg = t / "no-such-local.json"
            clean_env = {"RADICAL_LOCAL_CONFIG": str(missing_cfg), "PATH": ""}
            with mock.patch.object(shutil, "which", return_value=None):
                self.assertIsNone(precomp.find_psp2cgc(env=clean_env))
                self.assertEqual(precomp.resolve_backend("auto", env=clean_env), ("vita3k", None))
                with self.assertRaisesRegex(precomp.PrecompileError, "psp2cgc not found"):
                    precomp.resolve_backend("psp2cgc", env=clean_env)
                # Explicit bad --psp2cgc / RADICAL_PSP2CGC / local.json fail clearly.
                with self.assertRaisesRegex(precomp.PrecompileError, "--psp2cgc executable not found"):
                    precomp.find_psp2cgc(psp2cgc=str(t / "missing"), env=clean_env)
                with self.assertRaisesRegex(precomp.PrecompileError, "RADICAL_PSP2CGC executable not found"):
                    precomp.find_psp2cgc(env=dict(clean_env, RADICAL_PSP2CGC=str(t / "missing")))
                bad_cfg = t / "bad_psp2cgc.json"
                bad_cfg.write_text(json.dumps({"psp2cgc": str(t / "missing")}), encoding="utf-8")
                with self.assertRaisesRegex(precomp.PrecompileError, "local config psp2cgc executable not found"):
                    precomp.find_psp2cgc(env={"RADICAL_LOCAL_CONFIG": str(bad_cfg), "PATH": ""})

            # backend="vita3k" ignores available psp2cgc; unknown backend raises.
            self.assertEqual(precomp.resolve_backend("vita3k", psp2cgc=str(cli_exe), env=base_env), ("vita3k", None))
            self.assertEqual(precomp.resolve_backend("auto", psp2cgc=str(cli_exe), env=base_env), ("psp2cgc", cli_exe))
            with self.assertRaisesRegex(precomp.PrecompileError, "unknown backend"):
                precomp.resolve_backend("bogus", env=clean_env)

    def test_psp2cgc_cache_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            entry = Path(tmp) / "0000000000000001.gxp"
            jobs = [{"key": 1}]
            for identity in (b"psp2cgc", b"PSP2CGC.EXE: SDK 3.5", rb"Z:\bin\psp2cgc.exe: SDK 3.5"):
                entry.write_bytes(make_valid_rgxc(1, identity))
                self.assertEqual(precomp.select_missing_jobs(jobs, tmp, require_psp2cgc=True), ([1], []))
            entry.write_bytes(make_valid_rgxc(1, b"ur0:data/libshacccg.suprx"))
            self.assertEqual(precomp.select_missing_jobs(jobs, tmp, require_psp2cgc=True), ([], jobs))

    def test_compile_with_psp2cgc_mocked(self):
        jobs = [
            {
                "key": 0x1000000000000001,
                "stage": 0,
                "label": b"Test/Shader pass 0 vs",
                "source": b"void main(float4 p : POSITION, out float4 o : POSITION) { o = p; }",
                "defines": [b"FOG_LINEAR", b"HAS__Color"],
            },
            {
                "key": 0x2000000000000002,
                "stage": 1,
                "label": b"Test/Shader pass 0 fs",
                "source": b"float4 main() : COLOR { return float4(1,0,0,1); }",
                "defines": [],
            },
        ]
        seen_cmds = []
        valid_gxp = make_valid_gxp(param_names=("_Color",), primary_instrs=2)

        def fake_run(cmd, capture_output=True, text=True, timeout=None):
            if cmd[1:] == ["-v"]:
                return subprocess.CompletedProcess(cmd, 0, "psp2cgc: mock-version 1.0\n", "")
            seen_cmds.append(list(cmd))
            out_idx = cmd.index("-o") + 1
            src_path = Path(cmd[-1])
            self.assertTrue(src_path.is_file())
            Path(cmd[out_idx]).write_bytes(valid_gxp)
            return subprocess.CompletedProcess(cmd, 0, "", "")

        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "shader-cache"
            with mock.patch.object(subprocess, "run", side_effect=fake_run):
                precomp.compile_with_psp2cgc(jobs, cache_dir, Path("fake_psp2cgc"), jobs=2)

            self.assertEqual(len(seen_cmds), 2)
            vs_cmd = next(c for c in seen_cmds if "sce_vp_psp2" in c)
            fs_cmd = next(c for c in seen_cmds if "sce_fp_psp2" in c)
            self.assertIn("-DFOG_LINEAR", vs_cmd)
            self.assertIn("-DHAS__Color", vs_cmd)
            self.assertIn("-nofastmath", vs_cmd)
            self.assertIn("-nofastint", vs_cmd)
            self.assertIn("-O3", vs_cmd)
            self.assertIn("-fx", vs_cmd)
            self.assertNotIn("-fastprecision", vs_cmd)
            self.assertIn("-entry", fs_cmd)

            for j in jobs:
                p = cache_dir / f"{j['key']:016x}.gxp"
                self.assertTrue(p.is_file())
                data = p.read_bytes()
                self.assertIsNone(precomp.verify_rgxc_entry(data, j["key"]))
                id_len = struct.unpack_from("<I", data, 16)[0]
                self.assertEqual(data[20:20 + id_len], b"psp2cgc: mock-version 1.0")

            # Non-zero exit from psp2cgc raises PrecompileError with job label and diagnostics.
            def failing_run(cmd, capture_output=True, text=True, timeout=None):
                if cmd[1:] == ["-v"]:
                    return subprocess.CompletedProcess(cmd, 0, "psp2cgc: mock\n", "")
                return subprocess.CompletedProcess(cmd, 1, "", "error C0000: syntax error")

            fail_dir = Path(tmp) / "fail-cache"
            with mock.patch.object(subprocess, "run", side_effect=failing_run):
                with self.assertRaisesRegex(precomp.PrecompileError, "syntax error"):
                    precomp.compile_with_psp2cgc([jobs[0]], fail_dir, Path("fake_psp2cgc"), jobs=1)
            self.assertFalse((fail_dir / f"{jobs[0]['key']:016x}.gxp").exists())

            # Corrupt GXP output fails validate_gxp and leaves no file behind.
            def corrupt_run(cmd, capture_output=True, text=True, timeout=None):
                if cmd[1:] == ["-v"]:
                    return subprocess.CompletedProcess(cmd, 0, "psp2cgc: mock\n", "")
                Path(cmd[cmd.index("-o") + 1]).write_bytes(b"NOT_GXP")
                return subprocess.CompletedProcess(cmd, 0, "", "")

            bad_dir = Path(tmp) / "bad-cache"
            with mock.patch.object(subprocess, "run", side_effect=corrupt_run):
                with self.assertRaisesRegex(precomp.PrecompileError, "GXP validation failed"):
                    precomp.compile_with_psp2cgc([jobs[0]], bad_dir, Path("fake_psp2cgc"), jobs=1)
            self.assertFalse((bad_dir / f"{jobs[0]['key']:016x}.gxp").exists())

    def test_precompile_auto_uses_psp2cgc_and_falls_back_to_vita3k(self):
        job = {"key": 0xAABBCCDDEEFF0011, "stage": 1, "label": b"Sprites/Default pass 0 fs", "source": b"s", "defines": []}
        jobs_blob = precomp.encode_cg_jobs([job])

        def fake_export(exe, game, schemas, out_dir, cg_programs=None, check_freshness=True):
            out = Path(out_dir)
            out.mkdir(parents=True, exist_ok=True)
            bp = out / "cg-jobs.bin"
            bp.write_bytes(jobs_blob)
            return bp, out / "cg-jobs.tsv"

        def fake_psp2cgc(missing, out_cache_dir, exe, jobs=None, timeout=120):
            for j in missing:
                (Path(out_cache_dir) / f"{j['key']:016x}.gxp").write_bytes(make_valid_rgxc(j["key"], b"psp2cgc-mock"))

        def fake_vita3k(missing, out_cache_dir, vpk, instance=42, seconds=600):
            for j in missing:
                (Path(out_cache_dir) / f"{j['key']:016x}.gxp").write_bytes(make_valid_rgxc(j["key"], b"vita3k-mock"))

        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            exe = t / "radical.exe"
            exe.write_bytes(b"exe")
            schemas = t / "schemas"
            schemas.mkdir()
            fake_cgc = t / "psp2cgc"
            fake_cgc.write_bytes(b"cgc")

            # 1. Auto with psp2cgc present -> uses psp2cgc, never touches Vita3K.
            out1 = t / "out-psp2cgc"
            with mock.patch.object(precomp, "export_jobs", side_effect=fake_export), \
                    mock.patch.object(precomp, "find_psp2cgc", return_value=fake_cgc), \
                    mock.patch.object(precomp, "compile_with_psp2cgc", side_effect=fake_psp2cgc) as m_cgc, \
                    mock.patch.object(precomp, "compile_on_vita3k", side_effect=fake_vita3k) as m_v3k, \
                    mock.patch.object(precomp, "ensure_probe_vpk") as m_probe:
                manifest = precomp.precompile(t, schemas, out1, radical_exe=exe, backend="auto", jobs=4)
                self.assertEqual(manifest["backend"], "psp2cgc")
                self.assertEqual(manifest["count"], 1)
                m_cgc.assert_called_once()
                m_v3k.assert_not_called()
                m_probe.assert_not_called()

                # Incremental re-run with cached valid blob invokes neither compiler.
                m_cgc.reset_mock()
                precomp.precompile(t, schemas, out1, radical_exe=exe, backend="auto", jobs=4)
                m_cgc.assert_not_called()
                m_v3k.assert_not_called()

            # 2. Auto without psp2cgc -> falls back cleanly to Vita3K.
            out2 = t / "out-vita3k"
            with mock.patch.object(precomp, "export_jobs", side_effect=fake_export), \
                    mock.patch.object(precomp, "find_psp2cgc", return_value=None), \
                    mock.patch.object(precomp, "compile_with_psp2cgc", side_effect=fake_psp2cgc) as m_cgc, \
                    mock.patch.object(precomp, "ensure_probe_vpk", return_value=t / "probe.vpk") as m_probe, \
                    mock.patch.object(precomp, "compile_on_vita3k", side_effect=fake_vita3k) as m_v3k:
                manifest = precomp.precompile(t, schemas, out2, radical_exe=exe, backend="auto")
                self.assertEqual(manifest["backend"], "vita3k")
                self.assertEqual(manifest["count"], 1)
                m_cgc.assert_not_called()
                m_probe.assert_called_once()
                m_v3k.assert_called_once()

    def test_builtin_glsl_catalog_matches_builtin_cg(self):
        mapping = precomp.builtin_glsl.build_cg_to_glsl_map(precomp.REPO)
        self.assertGreaterEqual(len(mapping), 60)
        for (_, _), shader in mapping.items():
            self.assertTrue(precomp.builtin_glsl.is_glsl_source(shader.source), shader.label)

    def test_vita_shaderc_discovery_and_resolution(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            vsc = t / "vita-shaderc.exe"
            vsc.write_bytes(b"vsc-bin")
            self.assertEqual(precomp.find_vita_shaderc(vita_shaderc=str(vsc), env={}, config={}), vsc)
            self.assertEqual(precomp.find_vita_shaderc(env={"RADICAL_VITA_SHADERC": str(vsc)}, config={}), vsc)
            self.assertEqual(precomp.find_vita_shaderc(env={}, config={"vita_shaderc": str(vsc)}), vsc)
            self.assertEqual(
                precomp.resolve_backend("vita-shaderc", vita_shaderc=str(vsc), env={}, config={}),
                ("vita-shaderc", vsc),
            )
            with self.assertRaisesRegex(precomp.PrecompileError, "vita-shaderc not found"):
                precomp.resolve_backend("vita-shaderc", env={"PATH": ""}, config={})

    def test_compile_with_vita_shaderc_and_hang_gate(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            fake_vsc = t / "vita-shaderc.exe"
            fake_vsc.write_bytes(b"vsc-v1")
            mapping = precomp.builtin_glsl.build_cg_to_glsl_map(precomp.REPO)
            # Pick a real built-in clear vertex Cg source and a raw GLSL fragment source.
            exporter = precomp.builtin_glsl._load_export_builtin_cg(precomp.REPO)
            doc = exporter.extract_builtin_cg(precomp.REPO)
            clear_vs_cg = doc["internal_jobs"]["clear"][0]["source"].encode("utf-8")
            raw_glsl_fs = b"#version 450\nlayout(location=0) out vec4 c;\nvoid main(){c=vec4(1.0);}\n"
            jobs = [
                {"key": 0x1111, "stage": 0, "label": b"<gxm-clear> vertex", "source": clear_vs_cg, "defines": [b"FOO"]},
                {"key": 0x2222, "stage": 1, "label": b"Custom/Glsl fs", "source": raw_glsl_fs, "defines": []},
            ]
            seen_cmds = []

            def ok_run(cmd, capture_output=True, text=True, timeout=None):
                seen_cmds.append(cmd)
                Path(cmd[cmd.index("-o") + 1]).write_bytes(make_valid_gxp(param_names=("position",), primary_instrs=2))
                return subprocess.CompletedProcess(cmd, 0, "", "")

            out_dir = t / "cache"
            with mock.patch.object(subprocess, "run", side_effect=ok_run):
                precomp.compile_with_vita_shaderc(jobs, out_dir, fake_vsc, jobs=1, quick=True, cg_to_glsl=mapping)

            self.assertEqual(len(seen_cmds), 2)
            self.assertIn("--quick", seen_cmds[0])
            self.assertIn("-DFOO", seen_cmds[0])
            ident = precomp.vita_shaderc_identity(fake_vsc, quick=True)
            present, missing = precomp.select_missing_jobs(jobs, out_dir, require_identity=ident)
            self.assertEqual(present, [0x1111, 0x2222])
            self.assertEqual(missing, [])
            # Changing mode (quick -> full) invalidates cached entries.
            present2, missing2 = precomp.select_missing_jobs(
                jobs, out_dir, require_identity=precomp.vita_shaderc_identity(fake_vsc, quick=False)
            )
            self.assertEqual(present2, [])
            self.assertEqual(len(missing2), 2)

            # GPU-hang warning from vita-shaderc must be refused as a hard error.
            def hang_warn_run(cmd, capture_output=True, text=True, timeout=None):
                Path(cmd[cmd.index("-o") + 1]).write_bytes(make_valid_gxp(primary_instrs=2))
                return subprocess.CompletedProcess(
                    cmd, 0, "",
                    "warning: s.frag: a texture is read with automatic level behind a branch, "
                    "in a program that discards pixels or writes the depth; this has stopped the GPU, textureLod is safer\n",
                )

            hang_dir = t / "hang-cache"
            with mock.patch.object(subprocess, "run", side_effect=hang_warn_run):
                with self.assertRaisesRegex(precomp.PrecompileError, "refused GPU-hang warning"):
                    precomp.compile_with_vita_shaderc([jobs[1]], hang_dir, fake_vsc, jobs=1, cg_to_glsl=mapping)
            self.assertFalse((hang_dir / f"{jobs[1]['key']:016x}.gxp").exists())

            # Unmapped custom Cg shader returns a clear error.
            unmapped = [{"key": 0x3333, "stage": 1, "label": b"Custom/Cg", "source": b"float4 main():COLOR{return 1;}", "defines": []}]
            with self.assertRaisesRegex(precomp.PrecompileError, "no GLSL 450 source for Cg shader"):
                precomp.compile_with_vita_shaderc(unmapped, t / "u-cache", fake_vsc, jobs=1, cg_to_glsl=mapping)


if __name__ == "__main__":
    unittest.main()
