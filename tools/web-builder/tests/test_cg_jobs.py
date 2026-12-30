"""Unit tests for Radical's client-side `cg-jobs.bin` (RCGJ) generator and built-in Cg exporter."""

import hashlib
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools" / "web-builder"))
sys.path.insert(0, str(REPO / "tools" / "recovered"))

import cg_jobs  # noqa: E402
import export_base  # noqa: E402
import export_builtin_cg  # noqa: E402
import pack as pack_mod  # noqa: E402


def _pad4(buf: bytearray) -> None:
    rem = len(buf) & 3
    if rem:
        buf.extend(b"\x00" * (4 - rem))


def _w_str(buf: bytearray, s: str) -> None:
    b = s.encode("utf-8")
    buf.extend(struct.pack("<i", len(b)))
    buf.extend(b)
    _pad4(buf)


def _make_dxbc_stub() -> bytes:
    # Minimal header matching shader.cpp's DXBC presence check (magic + 16-byte hash + version + total_size).
    return b"DXBC" + b"\x00" * 16 + struct.pack("<II", 1, 28)


def _make_program_entry(keywords: list[str], *, inline_params: bool = False, cbs=(), binds=()) -> bytes:
    buf = bytearray()
    buf.extend(struct.pack("<6i", 202012090, 15, 1, 0, 0, 0))
    if inline_params:
        buf.extend(struct.pack("<i", len(keywords)))
        for k in keywords:
            _w_str(buf, k)
        buf.extend(struct.pack("<i", 0))  # local keywords
    else:
        buf.extend(struct.pack("<i", len(keywords)))
        for k in keywords:
            _w_str(buf, k)
    code = b"\x02\x00\x00\x00" + _make_dxbc_stub()
    buf.extend(struct.pack("<i", len(code)))
    buf.extend(code)
    _pad4(buf)
    buf.extend(struct.pack("<ii", 0, 0))  # source_map, channels
    if inline_params:
        buf.extend(_encode_cb_and_binds(cbs, binds))
    return bytes(buf)


def _encode_cb_and_binds(cbs, binds) -> bytes:
    buf = bytearray()
    buf.extend(struct.pack("<i", len(cbs)))
    for cb_name, cb_size, params, structs in cbs:
        _w_str(buf, cb_name)
        buf.extend(struct.pack("<ii", cb_size, len(params)))
        for pname in params:
            _w_str(buf, pname)
            buf.extend(struct.pack("<6i", 0, 4, 1, 0, 0, 0))
        buf.extend(struct.pack("<i", len(structs)))
        for sname, members in structs:
            _w_str(buf, sname)
            buf.extend(struct.pack("<iiii", 0, 0, 16, len(members)))
            for mname in members:
                _w_str(buf, mname)
                buf.extend(struct.pack("<6i", 0, 4, 1, 0, 0, 0))
    buf.extend(struct.pack("<i", len(binds)))
    for bname, btype, a, b in binds:
        _w_str(buf, bname)
        if btype == 0:
            buf.extend(struct.pack("<4i", 0, a, b, 4))
        else:
            buf.extend(struct.pack("<3i", btype, a, b))
    return bytes(buf)


def _make_param_entry(cbs, binds) -> bytes:
    return struct.pack("<i", 202012090) + _encode_cb_and_binds(cbs, binds)


def _lz4_literal_only_block(raw: bytes) -> bytes:
    """Encodes `raw` as a valid uncompressed LZ4 raw block (literals only; no external lz4 dependency)."""
    n = len(raw)
    if n < 15:
        return bytes([n << 4]) + raw
    out = bytearray([15 << 4])
    rem = n - 15
    while rem >= 255:
        out.append(255)
        rem -= 255
    out.append(rem)
    out.extend(raw)
    return bytes(out)


def _pack_blob_segment(entries: list[bytes]) -> tuple[bytes, int]:
    seg = bytearray(struct.pack("<i", len(entries)))
    off = 4 + 12 * len(entries)
    for e in entries:
        seg.extend(struct.pack("<iii", off, len(e), 0))
        off += len(e)
    for e in entries:
        seg.extend(e)
    raw = bytes(seg)
    return _lz4_literal_only_block(raw), len(raw)


class BuiltinCgExportTests(unittest.TestCase):
    def test_extract_builtin_cg_from_repo(self):
        doc = export_builtin_cg.extract_builtin_cg(REPO)
        self.assertEqual(doc["format"], 1)
        self.assertEqual(doc["cache_schema"], 2)
        self.assertEqual(doc["compile_options"], cg_jobs.DEFAULT_COMPILE_OPTIONS)
        self.assertEqual(len(doc["internal_jobs"]["clear"]), 2)
        self.assertEqual(len(doc["internal_jobs"]["sprite_grid"]), 3)
        self.assertEqual(len(doc["internal_jobs"]["legacy_prepass"]), 8)

        cat = cg_jobs.load_builtin_cg(doc)
        self.assertEqual(len(cat.programs), 38)
        self.assertEqual(
            len(cat.clear_jobs) + len(cat.sprite_grid_jobs) + len(cat.legacy_prepass_jobs),
            13,
        )
        by_key = {(p.shader, p.pass_index): p for p in cat.programs}

        self.assertTrue(by_key[("Sprites/Default", 0)].zero_alpha_sprite_cull)
        self.assertTrue(by_key[("Sprites/Diffuse", 0)].allows_lit_sprite_batch)
        self.assertTrue(by_key[("Sprites/Diffuse", 0)].sprite_spot_scissor)
        self.assertTrue(by_key[("Sprites/Diffuse", 1)].has_spot_cookie_variant)
        self.assertTrue(by_key[("Sprites/Diffuse", 1)].cross_stage_light_defines)
        self.assertTrue(by_key[("Sprites/Diffuse", 1)].sprite_spot_scissor)
        self.assertTrue(by_key[("UI/Default", 0)].match_pass_alpha_mode)
        self.assertTrue(by_key[("UI/DefaultETC1", 0)].match_pass_alpha_mode)
        self.assertFalse(by_key[("TextMeshPro/Sprite", 0)].match_pass_alpha_mode)
        self.assertEqual(by_key[("Hidden/PostProcessing/Uber", 0)].allowed_keywords, ["VIGNETTE", "FINALPASS"])
        self.assertIn("#define RADICAL_TMP_SSD 1", by_key[("TextMeshPro/Distance Field SSD", 0)].vertex)
        self.assertIn("#define RADICAL_TMP_TEXTURED 1", by_key[("TextMeshPro/Distance Field SSD", 0)].fragment)
        for p in range(4):
            self.assertIn(("Legacy Shaders/Diffuse", p), by_key)
            self.assertIn(("Legacy Shaders/Transparent/Cutout/Diffuse", p), by_key)

        # Verify extracted internal job keys match Radical's C++ gxm::cache_key outputs.
        depth_job = next(j for j in cat.legacy_prepass_jobs if j.label == "<legacy-shadow-depth> fragment")
        self.assertEqual(
            f"{cg_jobs.cache_key(depth_job.stage, depth_job.source, depth_job.defines):016x}",
            "0f9ff99bd0830c26",
        )
        alpha_job = next(j for j in cat.sprite_grid_jobs if j.label == "<sprite-alpha> fragment")
        self.assertEqual(
            f"{cg_jobs.cache_key(alpha_job.stage, alpha_job.source, alpha_job.defines):016x}",
            "36551f9c67554d63",
        )
        # Verify shadow caster macro concatenation worked.
        caster_job = next(j for j in cat.legacy_prepass_jobs if j.label == "<legacy-shadow-caster> vertex")
        self.assertIn("float4 casterPos(", caster_job.source)
        self.assertIn("o_pos = casterPos(position, normal);", caster_job.source)

    def test_cli_exports_valid_json(self):
        with tempfile.TemporaryDirectory(prefix="radical-bcg-test-") as td:
            out = Path(td) / "builtin-cg.json"
            r = subprocess.run(
                [sys.executable, "-I", str(REPO / "tools" / "web-builder" / "export_builtin_cg.py"), "-o", str(out)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            cat = cg_jobs.load_builtin_cg(out)
            self.assertEqual(len(cat.programs), 38)

    def test_commented_out_declarations_do_not_overwrite_live_constants(self):
        src = (
            'const char* const kLive = R"(// keep comment inside raw\n/* keep block */\nvoid main(){})";\n'
            '// const char* const kLive = R"(overwritten by line comment)";\n'
            '/* const char* const kLive = R"(overwritten by block comment)"; */\n'
            '/*\n'
            'const std::string kLive = "still commented";\n'
            '*/\n'
        )
        consts = export_builtin_cg._extract_named_string_consts(src)
        self.assertEqual(consts["kLive"], "// keep comment inside raw\n/* keep block */\nvoid main(){}")

    def test_adjacent_string_literals_in_consts_and_job_funcs(self):
        src = (
            '#define PART_A R"(half4 helper() { return 1; }\n)"\n'
            'const char* const kCombined = PART_A R"(void a(){})" " // tail\\n";\n'
            'const CgCompileJob& sample_job() {\n'
            '    static const CgCompileJob job = [] {\n'
            '        CgCompileJob j;\n'
            '        j.stage = Stage::Fragment;\n'
            '        j.label = "<sample>" " fragment";\n'
            '        j.source = R"(part1;)" " part2;" R"( part3;)";\n'
            '        j.key = cache_key(j.stage, j.source, j.defines);\n'
            '        return j;\n'
            '    }();\n'
            '    return job;\n'
            '}\n'
            'const CgCompileJob& macro_job() {\n'
            '    static const CgCompileJob job = [] {\n'
            '        CgCompileJob j;\n'
            '        j.stage = Stage::Vertex;\n'
            '        j.label = "<macro> vertex";\n'
            '        j.source = PART_A R"(void main(){})";\n'
            '        j.key = cache_key(j.stage, j.source, j.defines);\n'
            '        return j;\n'
            '    }();\n'
            '    return job;\n'
            '}\n'
        )
        consts, macros = export_builtin_cg._extract_consts_and_macros(src)
        self.assertEqual(consts["kCombined"], "half4 helper() { return 1; }\nvoid a(){} // tail\n")
        j1 = export_builtin_cg._extract_job_func(src, "sample_job", consts, macros)
        self.assertEqual(j1["stage"], 1)
        self.assertEqual(j1["label"], "<sample> fragment")
        self.assertEqual(j1["source"], "part1; part2; part3;")
        self.assertEqual(j1["defines"], [])
        j2 = export_builtin_cg._extract_job_func(src, "macro_job", consts, macros)
        self.assertEqual(j2["stage"], 0)
        self.assertEqual(j2["source"], "half4 helper() { return 1; }\nvoid main(){}")

    def test_extract_job_func_defines_and_rejects_unsupported_mutations(self):
        with_defines = (
            'const CgCompileJob& def_job() {\n'
            '    static const CgCompileJob job = [] {\n'
            '        CgCompileJob j;\n'
            '        j.stage = Stage::Fragment;\n'
            '        // j.label = "ignored comment";\n'
            '        j.label = "<def> fragment";\n'
            '        j.source = R"(float4 main():COLOR{return 1;})";\n'
            '        j.defines = {"FOO", "BAR"};\n'
            '        j.defines.push_back("BAZ");\n'
            '        j.defines.emplace_back("QUX");\n'
            '        j.key = cache_key(j.stage, j.source, j.defines);\n'
            '        return j;\n'
            '    }();\n'
            '    return job;\n'
            '}\n'
        )
        j = export_builtin_cg._extract_job_func(with_defines, "def_job", {})
        self.assertEqual(j["label"], "<def> fragment")
        self.assertEqual(j["defines"], ["FOO", "BAR", "BAZ", "QUX"])

        for bad_stmt in (
            'j.source += "extra";',
            'j.defines.insert(j.defines.begin(), "X");',
            'j.other = 42;',
            'if (true) { j.defines.push_back("X"); }',
        ):
            bad_src = (
                'const CgCompileJob& bad_job() {\n'
                '    static const CgCompileJob job = [] {\n'
                '        CgCompileJob j;\n'
                '        j.stage = Stage::Vertex;\n'
                '        j.label = "<bad> vertex";\n'
                '        j.source = R"(void main(){})";\n'
                f'        {bad_stmt}\n'
                '        j.key = cache_key(j.stage, j.source, j.defines);\n'
                '        return j;\n'
                '    }();\n'
                '    return job;\n'
                '}\n'
            )
            with self.subTest(bad_stmt=bad_stmt), self.assertRaises(export_builtin_cg.ExportBuiltinCgError):
                export_builtin_cg._extract_job_func(bad_src, "bad_job", {})


class CgJobsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.builtin = cg_jobs.load_builtin_cg(export_builtin_cg.extract_builtin_cg(REPO))

    def test_rcgj_roundtrip_and_validation(self):
        jobs = [
            cg_jobs.CgCompileJob(key=1, stage=0, label="a vs", source="void main(){}", defines=["FOO", "HAS__Color"]),
            cg_jobs.CgCompileJob(key=2, stage=1, label="a fs", source="float4 main():COLOR{return 1;}", defines=[]),
        ]
        blob = cg_jobs.encode_cg_jobs(jobs)
        self.assertTrue(blob.startswith(b"RCGJ"))
        self.assertEqual(cg_jobs.decode_cg_jobs(blob), jobs)

        tsv = cg_jobs.format_cg_jobs_tsv(jobs)
        self.assertIn("0000000000000001\tvs\ta vs\tFOO HAS__Color\n", tsv)
        self.assertIn("0000000000000002\tfs\ta fs\t\n", tsv)

        with self.assertRaises(cg_jobs.CgJobsError):
            cg_jobs.decode_cg_jobs(b"BAD!")
        with self.assertRaises(cg_jobs.CgJobsError):
            cg_jobs.decode_cg_jobs(blob + b"\x00")
        with self.assertRaises(cg_jobs.CgJobsError):
            cg_jobs.decode_cg_jobs(blob[:-3])

    def test_parse_cg_programs_manifest_and_errors(self):
        files = {
            "a.vert.cg": b"void main() {}\r\n",
            "a.frag.cg": b"float4 main() : COLOR { return 1; }\r\n",
        }
        manifest = (
            "# comment\r\n"
            "radical-cg-programs 1\r\n"
            "program\tGame/Test\t0\t-\ta.vert.cg\ta.frag.cg\r\n"
            "program\tGame/Test\t0\tPOINT SPOT\ta.vert.cg\ta.frag.cg\tblend=Zero:One op=Add\r\n"
        )
        progs = cg_jobs.parse_cg_programs(manifest, lambda name: files.get(name))
        self.assertEqual(len(progs), 2)
        self.assertEqual(progs[0].vertex, "void main() {}\n")  # CRLF normalized to LF
        self.assertEqual(progs[1].keywords, ["POINT", "SPOT"])
        self.assertTrue(progs[0].game)

        # Reject duplicate shader+pass+keywords (order-insensitive)
        dup = (
            "radical-cg-programs 1\n"
            "program\tGame/A\t0\tA B\ta.vert.cg\ta.frag.cg\n"
            "program\tGame/A\t0\tB A\ta.vert.cg\ta.frag.cg\n"
        )
        with self.assertRaisesRegex(cg_jobs.CgJobsError, "second program"):
            cg_jobs.parse_cg_programs(dup, lambda name: files.get(name))

        # Reject path traversal and NUL bytes
        bad_path = "radical-cg-programs 1\nprogram\tGame/A\t0\t-\t../a.vert.cg\ta.frag.cg\n"
        with self.assertRaisesRegex(cg_jobs.CgJobsError, "plain relative"):
            cg_jobs.parse_cg_programs(bad_path, lambda name: files.get(name))

        with self.assertRaisesRegex(cg_jobs.CgJobsError, "NUL"):
            cg_jobs.parse_cg_programs(
                "radical-cg-programs 1\nprogram\tGame/A\t0\t-\ta.vert.cg\ta.frag.cg\n",
                lambda name: b"void main()\x00{}",
            )

    def test_compact_jobs_share_sources_and_keep_distinct_compiler_inputs(self):
        from precompile_shaders import parse_cg_jobs

        src = "#ifdef USE_LIGHT\nfloat4 main() {}\n#endif\n"
        jobs = [cg_jobs.CgCompileJob(i, stage, str(i), src, defs) for i, stage, defs in [
            (4, 1, []), (3, 0, ["USE_LIGHT"]), (2, 0, ["UNUSED"]), (1, 0, [])]]
        blob = cg_jobs.encode_launch_jobs(jobs)
        self.assertEqual(blob.count(src.encode()), 1)
        self.assertEqual(blob, cg_jobs.encode_launch_jobs(jobs[::-1]))
        groups = parse_cg_jobs(blob)
        self.assertEqual([(j["key"], j["aliases"]) for j in groups], [(1, (2,)), (3, ()), (4, ())])
        for unsafe in ("#include <source>", "FOO ## BAR", "??=define"):
            pair = [cg_jobs.CgCompileJob(i, 0, "", unsafe, [f"FLAG{i}"]) for i in (1, 2)]
            self.assertEqual(len(parse_cg_jobs(cg_jobs.encode_launch_jobs(pair))), 2)
        for bad in ([], jobs + jobs):
            with self.assertRaises(cg_jobs.CgJobsError):
                cg_jobs.encode_launch_jobs(bad)

    def test_rigid_variant_and_cross_stage_selection(self):
        programs = cg_jobs.parse_cg_programs(
            "radical-cg-programs 1\n"
            "program\tTest/Lit\t0\t-\tbase.cg\tfrag.cg\n"
            "program\tTest/Lit\t0\tPOINT\tpoint.cg\tfrag.cg\n",
            lambda name: "#ifdef RADICAL_RIGID_VS\n#endif\n" if name == "point.cg" else name)
        shader = cg_jobs.ShaderSpec(name="Test/Lit", subshaders=[[cg_jobs.PassSpec(
            pass_index=0,
            vs_variants=[cg_jobs.VariantSpec(keywords=[k]) for k in ("A", "B")],
            ps_variants=[cg_jobs.VariantSpec(keywords=["POINT", k]) for k in ("X", "Y")])]])
        jobs = cg_jobs.generate_cg_jobs([shader], game_programs=programs, builtin_cg=self.builtin)
        rigid = [j for j in jobs if "RADICAL_RIGID_VS" in j.defines]
        self.assertEqual({tuple(j.defines) for j in rigid}, {("A", "RADICAL_RIGID_VS"), ("B", "RADICAL_RIGID_VS")})
        self.assertTrue(all(j.stage == cg_jobs.STAGE_VERTEX for j in rigid))
        self.assertEqual({tuple(j.defines) for j in jobs if j.source == "frag.cg"}, {("POINT", "X"), ("POINT", "Y")})

    def test_generate_jobs_features_and_overrides(self):
        # 1. UI/Default with straight alpha (Unity 5.3) vs premultiplied alpha (Unity 6)
        ui_straight = cg_jobs.ShaderSpec(
            name="UI/Default",
            subshaders=[[
                cg_jobs.PassSpec(
                    pass_index=0,
                    pass_straight_alpha=True,
                    vs_variants=[cg_jobs.VariantSpec(keywords=[], constants=["_Color", "glstate_matrix_mvp"])],
                    ps_variants=[cg_jobs.VariantSpec(keywords=["UNITY_UI_CLIP_RECT"], constants=["_ClipRect"])],
                )
            ]],
        )
        jobs = cg_jobs.generate_cg_jobs([ui_straight], builtin_cg=self.builtin)
        # Keys must be strictly ascending.
        self.assertEqual([j.key for j in jobs], sorted(j.key for j in jobs))
        labels = {j.label: j for j in jobs}
        self.assertIn("<gxm-clear> vertex", labels)
        self.assertIn("<gxm-clear> fragment", labels)
        self.assertIn("UI/Default pass 0 fs [UNITY_UI_CLIP_RECT RADICAL_UI_STRAIGHT]", labels)
        self.assertIn(
            "RADICAL_UI_STRAIGHT",
            labels["UI/Default pass 0 fs [UNITY_UI_CLIP_RECT RADICAL_UI_STRAIGHT]"].defines,
        )
        # No legacy prepass jobs when no PrePass pass exists.
        self.assertFalse(any(j.label.startswith("<legacy-") for j in jobs))

        # 2. Hidden/PostProcessing/Uber skips disallowed keywords like BLOOM
        uber = cg_jobs.ShaderSpec(
            name="Hidden/PostProcessing/Uber",
            subshaders=[[
                cg_jobs.PassSpec(
                    pass_index=0,
                    vs_variants=[
                        cg_jobs.VariantSpec(keywords=[]),
                        cg_jobs.VariantSpec(keywords=["BLOOM"]),
                    ],
                    ps_variants=[
                        cg_jobs.VariantSpec(keywords=["VIGNETTE"]),
                        cg_jobs.VariantSpec(keywords=["VIGNETTE", "BLOOM"]),
                    ],
                )
            ]],
        )
        uber_jobs = cg_jobs.generate_cg_jobs([uber], builtin_cg=self.builtin)
        self.assertFalse(any("BLOOM" in j.defines for j in uber_jobs))
        self.assertTrue(any("VIGNETTE" in j.defines for j in uber_jobs))

        # 3. Sprites/Diffuse pass 0 (sprite_spot_scissor) + pass 1 (cross_stage_light_defines + spot cookie)
        sprites_diff = cg_jobs.ShaderSpec(
            name="Sprites/Diffuse",
            subshaders=[[
                cg_jobs.PassSpec(
                    pass_index=0,
                    vs_variants=[cg_jobs.VariantSpec(keywords=["DIRECTIONAL"], constants=["_Color"])],
                    ps_variants=[cg_jobs.VariantSpec(keywords=["DIRECTIONAL"], constants=["_LightColor0"])],
                ),
                cg_jobs.PassSpec(
                    pass_index=1,
                    vs_variants=[cg_jobs.VariantSpec(keywords=[], constants=["unity_ObjectToWorld"])],
                    ps_variants=[cg_jobs.VariantSpec(keywords=["SPOT"], constants=["_LightMatrix0", "_LightColor0"])],
                ),
            ]],
        )
        sd_jobs = cg_jobs.generate_cg_jobs([sprites_diff], builtin_cg=self.builtin)
        sd_labels = {j.label: j for j in sd_jobs}
        self.assertIn("<sprite-grid> fragment", sd_labels)
        self.assertIn("<sprite-grid-base> fragment", sd_labels)
        self.assertIn("<sprite-alpha> fragment", sd_labels)
        self.assertIn("Sprites/Diffuse pass 0 vs [DIRECTIONAL RADICAL_SPRITE_GRID]", sd_labels)
        self.assertIn("Sprites/Diffuse pass 1 fs [SPOT RADICAL_SPOT_COOKIE]", sd_labels)
        # Cross-stage light defines mirrored SPOT and HAS__LightMatrix0 onto paired VS.
        self.assertIn("Sprites/Diffuse pass 1 vs [SPOT HAS__LightMatrix0]", sd_labels)
        self.assertIn("HAS__LightMatrix0", sd_labels["Sprites/Diffuse pass 1 vs [SPOT HAS__LightMatrix0]"].defines)

        # 4. Game cross-variant pair selection (VS has [], PS has [POINT], game has specific POINT program)
        game_progs = cg_jobs.parse_cg_programs(
            "radical-cg-programs 1\n"
            "program\tGame/Lit\t1\t-\tbase.vert.cg\tbase.frag.cg\n"
            "program\tGame/Lit\t1\tPOINT\tpoint.vert.cg\tbase.frag.cg\n",
            lambda name: {
                "base.vert.cg": "void main() { /* base */ }\n",
                "point.vert.cg": "void main() { /* point */ }\n",
                "base.frag.cg": "float4 main() : COLOR { return 1; }\n",
            }.get(name),
        )
        lit_shader = cg_jobs.ShaderSpec(
            name="Game/Lit",
            subshaders=[[
                cg_jobs.PassSpec(
                    pass_index=1,
                    vs_variants=[cg_jobs.VariantSpec(keywords=[], constants=["_A.b"])],
                    ps_variants=[cg_jobs.VariantSpec(keywords=["POINT"], constants=[])],
                )
            ]],
        )
        lit_jobs = cg_jobs.generate_cg_jobs([lit_shader], game_programs=game_progs, builtin_cg=self.builtin)
        lit_sources = {j.source for j in lit_jobs if j.label.startswith("Game/Lit")}
        self.assertIn("void main() { /* base */ }\n", lit_sources)
        self.assertIn("void main() { /* point */ }\n", lit_sources)
        # Constant name sanitization: _A.b -> HAS__A_b
        vs_lit = [j for j in lit_jobs if j.label == "Game/Lit pass 1 vs"]
        self.assertTrue(all("HAS__A_b" in j.defines for j in vs_lit))

        # 5. Legacy Deferred PrePassFinal triggers internal prepass jobs + synthetic light uniform injection
        prepass_game = cg_jobs.parse_cg_programs(
            "radical-cg-programs 1\n"
            "program\tGame/PrePass\t3\t-\tpp.vert.cg\tpp.frag.cg\n",
            lambda name: {
                "pp.vert.cg": "void main() {}\n",
                "pp.frag.cg": "uniform float4 _WorldSpaceLightPos0; uniform float4 _LightColor0; float4 main():COLOR{return 1;}\n",
            }.get(name),
        )
        pp_shader = cg_jobs.ShaderSpec(
            name="Game/PrePass",
            subshaders=[[
                cg_jobs.PassSpec(
                    pass_index=3,
                    tags={"LIGHTMODE": "PrePassFinal"},
                    vs_variants=[cg_jobs.VariantSpec(keywords=[])],
                    ps_variants=[cg_jobs.VariantSpec(keywords=[], constants=["_MainTex_ST"])],
                )
            ]],
        )
        pp_jobs = cg_jobs.generate_cg_jobs([pp_shader], game_programs=prepass_game, builtin_cg=self.builtin)
        pp_labels = {j.label: j for j in pp_jobs}
        self.assertIn("<legacy-prepass> vertex", pp_labels)
        self.assertIn("<legacy-shadow-cutout> fragment", pp_labels)
        self.assertIn("HAS__WorldSpaceLightPos0", pp_labels["Game/PrePass pass 3 fs"].defines)
        self.assertIn("HAS__LightColor0", pp_labels["Game/PrePass pass 3 fs"].defines)

    def test_parse_shader_object_unity6_and_unity2020_and_pure_lz4(self):
        # Unity 6 layout: bound CB + unbound CB + struct member + common params
        vs_prog = _make_program_entry(["PIXELSNAP_ON"])
        vs_param = _make_param_entry(
            cbs=[
                ("$Globals", 64, ["_Color"], [("Light", ["pos"])]),
                ("$Unused", 16, ["_Ignored"], []),
            ],
            binds=[("$Globals", 1, 0, 0), ("_MainTex", 0, 0, 0)],
        )
        ps_prog = _make_program_entry(["PIXELSNAP_ON"])
        ps_param = _make_param_entry(cbs=[], binds=[])
        comp, dlen = _pack_blob_segment([vs_prog, vs_param, ps_prog, ps_param])

        shader_dict = {
            "m_ParsedForm": {
                "m_Name": "Sprites/Default",
                "m_KeywordNames": ["PIXELSNAP_ON", "ETC1_EXTERNAL_ALPHA"],
                "m_SubShaders": [{
                    "m_Passes": [{
                        "m_Type": 0,
                        "m_NameIndices": [("$Common", 1), ("_CommonVec", 2)],
                        "m_State": {
                            "m_Tags": {"tags": [("RenderType", "Transparent")]},
                            "rtBlend0": {"srcBlend": {"val": 1.0, "name": "<noninit>"}},
                        },
                        "progVertex": {
                            "m_PlayerSubPrograms": [[{
                                "m_BlobIndex": 0,
                                "m_KeywordIndices": [0],
                                "m_GpuProgramType": 15,
                            }]],
                            "m_ParameterBlobIndices": [[1]],
                            "m_CommonParameters": {
                                "m_ConstantBuffers": [{
                                    "m_NameIndex": 1,
                                    "m_MatrixParams": [],
                                    "m_VectorParams": [{"m_NameIndex": 2}],
                                }],
                                "m_ConstantBufferBindings": [{"m_NameIndex": 1, "m_Index": 1}],
                            },
                        },
                        "progFragment": {
                            "m_PlayerSubPrograms": [[{
                                "m_BlobIndex": 2,
                                "m_KeywordIndices": [0],
                                "m_GpuProgramType": 17,
                            }]],
                            "m_ParameterBlobIndices": [[3]],
                            "m_CommonParameters": {},
                        },
                    }],
                }],
            },
            "platforms": [4],
            "offsets": [[0]],
            "compressedLengths": [[len(comp)]],
            "decompressedLengths": [[dlen]],
            "compressedBlob": list(comp),  # UnityPy list[int] representation
        }

        # Skipped when not in cg_shader_names
        self.assertIsNone(cg_jobs.parse_shader_object(shader_dict, cg_shader_names={"Other/Shader"}))

        spec = cg_jobs.parse_shader_object(shader_dict, cg_shader_names={"Sprites/Default"})
        self.assertIsNotNone(spec)
        jobs = cg_jobs.generate_cg_jobs([spec], builtin_cg=self.builtin)
        vs_job = next(j for j in jobs if j.label == "Sprites/Default pass 0 vs [PIXELSNAP_ON]")
        self.assertEqual(vs_job.defines, ["PIXELSNAP_ON", "HAS__Color", "HAS_Light_pos", "HAS__CommonVec"])
        self.assertNotIn("HAS__Ignored", vs_job.defines)

        # Verify pure-Python LZ4 block decompressor directly (matches literal + back-reference matches).
        sample = b"ABCD" * 32 + b"xyz123" + b"ABCD" * 10
        try:
            import lz4.block
            compressed = lz4.block.compress(sample, store_size=False)
            self.assertEqual(cg_jobs._lz4_block_decompress_pure(compressed, len(sample)), sample)
        except ImportError:
            self.assertEqual(cg_jobs._lz4_block_decompress_pure(_lz4_literal_only_block(sample), len(sample)), sample)

        # Unity 2020 inline_params layout
        vs20 = _make_program_entry(
            ["PIXELSNAP_ON"],
            inline_params=True,
            cbs=[("$Globals", 32, ["_Flip"], [])],
            binds=[("$Globals", 1, 0, 0)],
        )
        ps20 = _make_program_entry([], inline_params=True)
        comp20, dlen20 = _pack_blob_segment([vs20, ps20])
        shader20 = {
            "m_ParsedForm": {
                "m_Name": "Sprites/Default",
                "m_SubShaders": [{
                    "m_Passes": [{
                        "m_Type": 0,
                        "m_NameIndices": [("PIXELSNAP_ON", 7)],
                        "m_State": {
                            "m_Tags": {"tags": []},
                            "rtBlend0": {"srcBlend": {"val": 1.0, "name": "<noninit>"}},
                        },
                        "progVertex": {
                            "m_SubPrograms": [{
                                "m_BlobIndex": 0,
                                "m_GlobalKeywordIndices": [7],
                                "m_LocalKeywordIndices": [],
                                "m_GpuProgramType": 15,
                            }],
                            "m_CommonParameters": {},
                        },
                        "progFragment": {
                            "m_SubPrograms": [{
                                "m_BlobIndex": 1,
                                "m_GlobalKeywordIndices": [],
                                "m_LocalKeywordIndices": [],
                                "m_GpuProgramType": 17,
                            }],
                            "m_CommonParameters": {},
                        },
                    }],
                }],
            },
            "platforms": [4],
            "offsets": [0],
            "compressedLengths": [len(comp20)],
            "decompressedLengths": [dlen20],
            "compressedBlob": comp20,
        }
        spec20 = cg_jobs.parse_shader_object(shader20)
        jobs20 = cg_jobs.generate_cg_jobs([spec20], builtin_cg=self.builtin)
        vs20_job = next(j for j in jobs20 if j.label == "Sprites/Default pass 0 vs [PIXELSNAP_ON]")
        self.assertEqual(vs20_job.defines, ["PIXELSNAP_ON", "HAS__Flip"])

    def test_prepass_final_respects_unbound_light_params(self):
        # Match runtime/render/shader.cpp:686-701: _LightColor0 in an UNBOUND CB suppresses synthetic
        # injection of _LightColor0, while missing _WorldSpaceLightPos0 is still injected.
        frag_src = "uniform float4 _WorldSpaceLightPos0; uniform float4 _LightColor0; float4 main():COLOR{return 1;}\n"
        prepass_game = cg_jobs.parse_cg_programs(
            "radical-cg-programs 1\n"
            "program\tGame/PrePassUnbound\t3\t-\tpp.vert.cg\tpp.frag.cg\n",
            lambda name: {
                "pp.vert.cg": "void main() {}\n",
                "pp.frag.cg": frag_src,
            }.get(name),
        )
        vs_prog = _make_program_entry([])
        vs_param = _make_param_entry(cbs=[], binds=[])
        ps_prog = _make_program_entry([])
        ps_param = _make_param_entry(
            cbs=[
                ("$Globals", 16, ["_MainTex_ST"], []),
                ("$Unused", 16, ["_LightColor0"], []),  # NOT in binds -> slot == -1
            ],
            binds=[("$Globals", 1, 0, 0)],
        )
        comp, dlen = _pack_blob_segment([vs_prog, vs_param, ps_prog, ps_param])
        shader_dict = {
            "m_ParsedForm": {
                "m_Name": "Game/PrePassUnbound",
                "m_KeywordNames": [],
                "m_SubShaders": [{
                    "m_Passes": [
                        {"m_Type": 0, "m_State": {}},
                        {"m_Type": 0, "m_State": {}},
                        {"m_Type": 0, "m_State": {}},
                        {
                            "m_Type": 0,
                            "m_NameIndices": [],
                            "m_State": {
                                "m_Tags": {"tags": [("LIGHTMODE", "PrePassFinal")]},
                                "rtBlend0": {"srcBlend": {"val": 1.0, "name": "<noninit>"}},
                            },
                            "progVertex": {
                                "m_PlayerSubPrograms": [[{"m_BlobIndex": 0, "m_KeywordIndices": [], "m_GpuProgramType": 15}]],
                                "m_ParameterBlobIndices": [[1]],
                                "m_CommonParameters": {},
                            },
                            "progFragment": {
                                "m_PlayerSubPrograms": [[{"m_BlobIndex": 2, "m_KeywordIndices": [], "m_GpuProgramType": 17}]],
                                "m_ParameterBlobIndices": [[3]],
                                "m_CommonParameters": {},
                            },
                        },
                    ],
                }],
            },
            "platforms": [4],
            "offsets": [[0]],
            "compressedLengths": [[len(comp)]],
            "decompressedLengths": [[dlen]],
            "compressedBlob": comp,
        }
        spec = cg_jobs.parse_shader_object(shader_dict)
        jobs = cg_jobs.generate_cg_jobs([spec], game_programs=prepass_game, builtin_cg=self.builtin)
        fs_job = next(j for j in jobs if j.label == "Game/PrePassUnbound pass 3 fs")
        self.assertEqual(fs_job.defines, ["HAS__MainTex_ST", "HAS__WorldSpaceLightPos0"])
        self.assertNotIn("HAS__LightColor0", fs_job.defines)
        expected_key = cg_jobs.cache_key(
            cg_jobs.STAGE_FRAGMENT, frag_src, ["HAS__MainTex_ST", "HAS__WorldSpaceLightPos0"]
        )
        buggy_key = cg_jobs.cache_key(
            cg_jobs.STAGE_FRAGMENT, frag_src, ["HAS__MainTex_ST", "HAS__WorldSpaceLightPos0", "HAS__LightColor0"]
        )
        self.assertEqual(fs_job.key, expected_key)
        self.assertNotEqual(fs_job.key, buggy_key)

    def test_failed_deferred_variant_stays_skipped_on_repeated_generation(self):
        # Build a valid VS/PS entry and a broken VS entry with no DXBC magic.
        good_vs = _make_program_entry([])
        bad_vs_buf = bytearray(struct.pack("<6i", 202012090, 15, 1, 0, 0, 0))
        bad_vs_buf.extend(struct.pack("<i", 0))  # 0 keywords
        bad_code = b"NO_SHADER_MAGIC_BYTES_AT_ALL_0000"
        bad_vs_buf.extend(struct.pack("<i", len(bad_code)))
        bad_vs_buf.extend(bad_code)
        _pad4(bad_vs_buf)
        bad_vs = bytes(bad_vs_buf)
        good_ps = _make_program_entry([])
        empty_param = _make_param_entry(cbs=[], binds=[])
        comp, dlen = _pack_blob_segment([good_vs, bad_vs, good_ps, empty_param])

        shader_dict = {
            "m_ParsedForm": {
                "m_Name": "Sprites/Default",
                "m_KeywordNames": ["PIXELSNAP_ON"],
                "m_SubShaders": [{
                    "m_Passes": [{
                        "m_Type": 0,
                        "m_NameIndices": [],
                        "m_State": {
                            "m_Tags": {"tags": []},
                            "rtBlend0": {"srcBlend": {"val": 1.0, "name": "<noninit>"}},
                        },
                        "progVertex": {
                            "m_PlayerSubPrograms": [[
                                {"m_BlobIndex": 0, "m_KeywordIndices": [], "m_GpuProgramType": 15},
                                {"m_BlobIndex": 1, "m_KeywordIndices": [0], "m_GpuProgramType": 15},
                            ]],
                            "m_ParameterBlobIndices": [[3, 3]],
                            "m_CommonParameters": {},
                        },
                        "progFragment": {
                            "m_PlayerSubPrograms": [[{"m_BlobIndex": 2, "m_KeywordIndices": [], "m_GpuProgramType": 17}]],
                            "m_ParameterBlobIndices": [[3]],
                            "m_CommonParameters": {},
                        },
                    }],
                }],
            },
            "platforms": [4],
            "offsets": [[0]],
            "compressedLengths": [[len(comp)]],
            "decompressedLengths": [[dlen]],
            "compressedBlob": comp,
        }
        spec = cg_jobs.parse_shader_object(shader_dict)
        jobs1 = cg_jobs.generate_cg_jobs([spec], builtin_cg=self.builtin)
        jobs2 = cg_jobs.generate_cg_jobs([spec], builtin_cg=self.builtin)
        self.assertEqual(len(jobs1), len(jobs2))
        self.assertEqual(jobs1, jobs2)
        self.assertFalse(any("PIXELSNAP_ON" in j.defines for j in jobs2))

    def test_lz4_bounds_and_length_verification_both_paths(self):
        decompressors = [("pure", cg_jobs._lz4_block_decompress_pure)]
        try:
            import lz4.block  # noqa: F401
            decompressors.append(("native", cg_jobs._lz4_block_decompress_native))
        except ImportError:
            pass

        malformed_cases = [
            ("negative_size", b"", -1),
            ("zero_size_garbage_lit", b"\x10a", 0),
            ("zero_size_trailing_byte", b"\x00\x01", 0),
            ("truncated_lit_ext", b"\xf0", 20),
            ("truncated_literals", b"\x20a", 2),
            ("truncated_offset", b"\x20ab\x01", 6),
            ("zero_offset", b"\x20ab\x00\x00", 6),
            ("zero_offset_with_trailing_literals", b"\x18a\x00\x00\x50bcdef", 18),
            ("oob_offset", b"\x20ab\x05\x00", 6),
            ("oob_offset_with_trailing_literals", b"\x18a\x02\x00\x50bcdef", 18),
            ("truncated_match_ext", b"\x2fab\x01\x00", 25),
            ("lit_output_overflow", b"\x40abcd", 2),
            ("match_output_overflow", b"\x20ab\x01\x00", 4),
            ("short_output", b"\x20ab", 10),
            ("trailing_garbage_after_lit", b"\x20ab\x00\x00", 2),
            ("trailing_garbage_after_match", b"\x20ab\x01\x00\x99", 6),
        ]
        for impl_name, fn in decompressors:
            self.assertEqual(fn(b"", 0), b"")
            self.assertEqual(fn(b"\x00", 0), b"")
            self.assertEqual(fn(b"\x20ab", 2), b"ab")
            for case_name, raw, size in malformed_cases:
                with self.subTest(impl=impl_name, case=case_name):
                    with self.assertRaises(cg_jobs.CgJobsError):
                        fn(raw, size)

    def test_utf8_byte_shader_name_limit_and_constant_sanitization(self):
        files = {
            "a.vert.cg": b"void main() {}\n",
            "a.frag.cg": b"float4 main() : COLOR { return 1; }\n",
        }
        # 128 two-byte UTF-8 chars == 256 bytes (allowed)
        name_256b = "é" * 128
        self.assertEqual(len(name_256b.encode("utf-8")), 256)
        ok_manifest = f"radical-cg-programs 1\nprogram\t{name_256b}\t0\t-\ta.vert.cg\ta.frag.cg\n"
        progs = cg_jobs.parse_cg_programs(ok_manifest, lambda n: files.get(n))
        self.assertEqual(progs[0].shader, name_256b)

        # 129 chars (257 UTF-8 bytes) and 200 chars (400 UTF-8 bytes) must be rejected
        for bad_name in ("é" * 128 + "a", "é" * 200):
            self.assertLess(len(bad_name), 256)
            self.assertGreater(len(bad_name.encode("utf-8")), 256)
            bad_manifest = f"radical-cg-programs 1\nprogram\t{bad_name}\t0\t-\ta.vert.cg\ta.frag.cg\n"
            with self.assertRaisesRegex(cg_jobs.CgJobsError, "bad shader name"):
                cg_jobs.parse_cg_programs(bad_manifest, lambda n: files.get(n))

        # Byte-wise constant sanitization matching runtime/render/program_source.cpp:378-382:
        # 2-byte 'é' -> "__", 3-byte '日' -> "___", 4-byte '😀' -> "____"
        prog = cg_jobs.CgProgram(shader="Test", vertex="void main(){}", fragment="float4 main():COLOR{return 1;}")
        defs = cg_jobs.cg_defines(prog, cg_jobs.STAGE_VERTEX, [], ["_é", "_日", "_😀", "_A.b"])
        self.assertEqual(defs, ["HAS____", "HAS_____", "HAS______", "HAS__A_b"])

    def test_load_cg_programs_containment_and_regular_file_checks(self):
        with tempfile.TemporaryDirectory(prefix="radical-cg-contain-") as td:
            root = Path(td)
            cg_dir = root / "cg"
            cg_dir.mkdir()
            outside_dir = root / "outside"
            outside_dir.mkdir()
            outside_cg = outside_dir / "secret.cg"
            outside_cg.write_bytes(b"void main() {}\n")
            (cg_dir / "ok.vert.cg").write_bytes(b"void main() {}\n")
            (cg_dir / "ok.frag.cg").write_bytes(b"float4 main() : COLOR { return 1; }\n")

            # Valid manifest loads cleanly
            manifest = cg_dir / "cg-programs.txt"
            manifest.write_text(
                "radical-cg-programs 1\nprogram\tGame/Ok\t0\t-\tok.vert.cg\tok.frag.cg\n",
                encoding="utf-8",
            )
            loaded = cg_jobs.load_cg_programs(manifest)
            self.assertEqual(len(loaded), 1)

            # Directory instead of regular manifest file -> rejected
            with self.assertRaises(cg_jobs.CgJobsError):
                cg_jobs.load_cg_programs(cg_dir)

            # Directory named like a .cg file -> rejected
            (cg_dir / "dir.cg").mkdir()
            manifest.write_text(
                "radical-cg-programs 1\nprogram\tGame/Dir\t0\t-\tdir.cg\tok.frag.cg\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(cg_jobs.CgJobsError, "not a file inside"):
                cg_jobs.load_cg_programs(manifest)

            # Path traversal -> rejected
            manifest.write_text(
                "radical-cg-programs 1\nprogram\tGame/Trav\t0\t-\t../outside/secret.cg\tok.frag.cg\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(cg_jobs.CgJobsError, "plain relative"):
                cg_jobs.load_cg_programs(manifest)

            # Symlink / directory junction escaping manifest folder -> rejected
            link_sub = cg_dir / "escape_dir"
            created_link = False
            if sys.platform == "win32":
                r = subprocess.run(
                    ["cmd", "/c", "mklink", "/J", str(link_sub), str(outside_dir)],
                    capture_output=True, text=True, check=False,
                )
                created_link = r.returncode == 0
            else:
                link_sub.symlink_to(outside_dir, target_is_directory=True)
                created_link = True
            self.assertTrue(created_link, "failed to create test symlink/junction")
            try:
                manifest.write_text(
                    "radical-cg-programs 1\nprogram\tGame/Esc\t0\t-\tescape_dir/secret.cg\tok.frag.cg\n",
                    encoding="utf-8",
                )
                with self.assertRaisesRegex(cg_jobs.CgJobsError, "not a file inside"):
                    cg_jobs.load_cg_programs(manifest)
            finally:
                if link_sub.exists() or link_sub.is_symlink():
                    link_sub.rmdir() if link_sub.is_dir() and not link_sub.is_symlink() else link_sub.unlink()

    def test_collect_shaders_discovery_order_and_failure_propagation(self):
        from UnityPy.files.BundleFile import BundleFile
        from UnityPy.files.SerializedFile import SerializedFile

        class FakeType:
            def __init__(self, value: int):
                self.value = value

        class FakeObj:
            def __init__(self, path_id: int, class_id: int, data=None, error=None):
                self.path_id = path_id
                self.type = FakeType(class_id)
                self._data = data
                self._error = error

            def read_typetree(self):
                if self._error is not None:
                    raise self._error
                return self._data

        class FakeExternal:
            def __init__(self, path: str):
                self.path = path

        class FakeSerializedFile(SerializedFile):
            def __init__(self, objects, externals=()):
                self.objects = {o.path_id: o for o in objects}
                self.externals = [FakeExternal(p) for p in externals]
                self.reader = types.SimpleNamespace(dispose=lambda: None)

        class FakeBundleFile(BundleFile):
            def __init__(self, members):
                self.files = members
                self.reader = types.SimpleNamespace(dispose=lambda: None)

        def make_shader_tt(name: str) -> dict:
            return {"m_ParsedForm": {"m_Name": name, "m_SubShaders": []}}

        with tempfile.TemporaryDirectory(prefix="radical-discover-") as td:
            root = Path(td)
            (root / "Resources").mkdir()
            (root / "sub").mkdir()
            for rel in (
                "globalgamemanagers",
                "level0",
                "sharedassets0.assets",
                "Resources/unity default resources",
                "Resources/unity_builtin_extra",
                "sub/deep.assets",
                "unreferenced.assets",
                "sharedassets0.assets.resS",
                "readme.txt",
            ):
                (root / rel).write_bytes(b"placeholder")

            fake_files = {
                (root / "globalgamemanagers").resolve(): FakeSerializedFile(
                    objects=[FakeObj(1, 141, {"scenes": ["Assets/Scene0.unity"]})],
                    externals=["Library/unity default resources", "Resources/unity_builtin_extra"],
                ),
                (root / "level0").resolve(): FakeSerializedFile(
                    objects=[FakeObj(2, 48, make_shader_tt("Shader/FromLevel0"))],
                    externals=["sharedassets0.assets", "sharedassets0.assets.resS"],
                ),
                (root / "Resources/unity default resources").resolve(): FakeSerializedFile(
                    objects=[FakeObj(3, 48, make_shader_tt("Shader/FromDefaultResources"))],
                ),
                (root / "Resources/unity_builtin_extra").resolve(): FakeSerializedFile(
                    objects=[FakeObj(4, 48, make_shader_tt("Shader/FromBuiltinExtra"))],
                ),
                (root / "sharedassets0.assets").resolve(): FakeSerializedFile(
                    objects=[FakeObj(5, 48, make_shader_tt("Shader/FromShared0"))],
                    externals=["sub\\deep.assets"],
                ),
                (root / "sub/deep.assets").resolve(): FakeSerializedFile(
                    objects=[FakeObj(6, 48, make_shader_tt("Shader/FromDeep"))],
                ),
                (root / "unreferenced.assets").resolve(): FakeSerializedFile(
                    objects=[FakeObj(7, 48, make_shader_tt("Shader/Unreferenced"))],
                ),
            }
            load_order: list[str] = []

            def fake_load(path_str: str):
                p = Path(path_str).resolve()
                load_order.append(p.relative_to(root.resolve()).as_posix())
                return types.SimpleNamespace(files={path_str: fake_files[p]})

            with mock.patch("UnityPy.load", side_effect=fake_load):
                specs = cg_jobs.collect_shaders_from_data_dir(root)

            # Exact AssetDatabase::discover() order: ggm -> level0 -> ggm externals -> level0 externals -> transitive
            self.assertEqual(load_order, [
                "globalgamemanagers",
                "level0",
                "Resources/unity default resources",
                "Resources/unity_builtin_extra",
                "sharedassets0.assets",
                "sub/deep.assets",
            ])
            self.assertEqual([s.name for s in specs], [
                "Shader/FromLevel0",
                "Shader/FromDefaultResources",
                "Shader/FromBuiltinExtra",
                "Shader/FromShared0",
                "Shader/FromDeep",
            ])

            # 1. Corrupt serialized file where UnityPy.load raises -> CgJobsError (not swallowed)
            def load_raises(path_str: str):
                if Path(path_str).name == "sharedassets0.assets":
                    raise RuntimeError("corrupt serialized header")
                return fake_load(path_str)

            with mock.patch("UnityPy.load", side_effect=load_raises):
                with self.assertRaisesRegex(cg_jobs.CgJobsError, "sharedassets0.assets"):
                    cg_jobs.collect_shaders_from_data_dir(root)

            # 2. Corrupt serialized file where UnityPy.load falls back to non-SerializedFile reader -> CgJobsError
            def load_non_sf(path_str: str):
                if Path(path_str).name == "sharedassets0.assets":
                    return types.SimpleNamespace(files={path_str: types.SimpleNamespace(dispose=lambda: None)})
                return fake_load(path_str)

            with mock.patch("UnityPy.load", side_effect=load_non_sf):
                with self.assertRaisesRegex(cg_jobs.CgJobsError, "not a valid Unity serialized file"):
                    cg_jobs.collect_shaders_from_data_dir(root)

            # 3. Failed Shader read_typetree() -> CgJobsError (not swallowed)
            fake_files[(root / "sub/deep.assets").resolve()] = FakeSerializedFile(
                objects=[FakeObj(99, 48, error=ValueError("broken shader typetree"))]
            )
            with mock.patch("UnityPy.load", side_effect=fake_load):
                with self.assertRaisesRegex(cg_jobs.CgJobsError, "failed to read Shader object 99"):
                    cg_jobs.collect_shaders_from_data_dir(root)

            # 4. data.unity3d bundle discovery fallback works cleanly
            bundle_dir = root / "bundle_game"
            bundle_dir.mkdir()
            (bundle_dir / "data.unity3d").write_bytes(b"UnityFS")
            bundle_obj = FakeBundleFile({
                "globalgamemanagers": FakeSerializedFile(
                    objects=[FakeObj(1, 141, {"scenes": ["s0"]})],
                    externals=["Resources/unity_builtin_extra"],
                ),
                "level0": FakeSerializedFile(
                    objects=[FakeObj(2, 48, make_shader_tt("Shader/InBundle"))],
                ),
                "Resources/unity_builtin_extra": FakeSerializedFile(
                    objects=[FakeObj(3, 48, make_shader_tt("Shader/BundleExtra"))],
                ),
            })
            with mock.patch(
                "UnityPy.load",
                return_value=types.SimpleNamespace(files={"data.unity3d": bundle_obj}),
            ):
                bspecs = cg_jobs.collect_shaders_from_data_dir(bundle_dir)
            self.assertEqual([s.name for s in bspecs], ["Shader/InBundle", "Shader/BundleExtra"])

            # 5. Missing globalgamemanagers and mainData -> CgJobsError
            empty_dir = root / "empty"
            empty_dir.mkdir()
            with self.assertRaisesRegex(cg_jobs.CgJobsError, "no globalgamemanagers"):
                cg_jobs.collect_shaders_from_data_dir(empty_dir)


class ExportBaseClientCgJobsTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="radical-cg-export-"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _make_vpk_fixture(self, extra_members: dict[str, bytes]):
        keys = b"TITLE_ID\x00\x00\x00\x00"
        val = b"TEST00001\x00\x00\x00"
        sfo = (
            struct.pack("<4sIIII", b"\x00PSF", 0x00000101, 36, 36 + len(keys), 1)
            + struct.pack("<HHIII", 0, 0x0204, 10, 12, 0)
            + keys
            + val
        )
        pack_dir = self.tmp / "pack"
        pack_dir.mkdir(exist_ok=True)
        gp = {
            "format": 1,
            "name": "synth",
            "game": {
                "binary": "GameAssembly.dll",
                "metadata": "Synth_Data/il2cpp_data/Metadata/global-metadata.dat",
                "builds": [{"name": "Build 1", "binary": "a" * 64, "metadata": "b" * 64}],
            },
            "vita": {
                "title_id": "TEST00001",
                "title": "Synthetic Game",
                "data": "ux0:radical-data/synth/Data",
                "platform": "WindowsPlayer",
            },
            "assemblies": [{"name": "Assembly-CSharp"}],
        }
        (pack_dir / "game-pack.json").write_text(json.dumps(gp), encoding="utf-8")
        loaded = pack_mod.load(str(pack_dir))

        pkg_dir = self.tmp / "work" / "recovered-build" / "armv7-dn2cpp"
        vpk_dir = pkg_dir / "vpk"
        vpk_dir.mkdir(parents=True, exist_ok=True)
        bi = {
            "pack": loaded.name,
            "pack_digest": loaded.digest,
            "game_build": "Build 1",
            "arch": "armv7",
            "config": "Release",
            "backend": "dn2cpp",
            "vita": {"title_id": "TEST00001", "title": "Synthetic Game", "platform": "WindowsPlayer"},
            "provenance": {"recover": "c" * 64},
        }
        bi_bytes = json.dumps(bi).encode("utf-8")
        (pkg_dir / "build-info.json").write_bytes(bi_bytes)
        pkg_rec = {
            "format": 1,
            "stage": "package",
            "arch": "armv7",
            "config": "Release",
            "backend": "dn2cpp",
            "pack": {"name": loaded.name, "digest": loaded.digest},
            "outputs": {"build-info.json": hashlib.sha256(bi_bytes).hexdigest()},
            "cg_programs": None,
        }
        pkg_rec_bytes = json.dumps(pkg_rec).encode("utf-8")
        (pkg_dir / "provenance.json").write_bytes(pkg_rec_bytes)

        vpk_path = vpk_dir / "radical_vita_game.vpk"
        with zipfile.ZipFile(vpk_path, "w") as zf:
            zf.writestr("eboot.bin", b"ELF-EBOOT")
            zf.writestr("sce_sys/param.sfo", sfo)
            for name, payload in extra_members.items():
                zf.writestr(name, payload)
        vpk_rec = {
            "format": 1,
            "stage": "vpk",
            "arch": "armv7",
            "config": "Release",
            "backend": "dn2cpp",
            "pack": {"name": loaded.name, "digest": loaded.digest},
            "after": hashlib.sha256(pkg_rec_bytes).hexdigest(),
            "toolchain": {"radical_sources": "d" * 64},
            "outputs": {"radical_vita_game.vpk": hashlib.sha256(vpk_path.read_bytes()).hexdigest()},
            "vita_build": {"title_id": "TEST00001"},
        }
        (vpk_dir / "provenance.json").write_text(json.dumps(vpk_rec), encoding="utf-8")

        schemas_dir = self.tmp / "schemas"
        schemas_dir.mkdir(exist_ok=True)
        (schemas_dir / "6000.3.23f1.bin").write_bytes(b"SCHEMA")
        return pack_dir, vpk_path, schemas_dir

    def test_export_web_base_client_cg_jobs_emits_builtin_cg_and_omits_cg_jobs_bin(self):
        pack_dir, vpk_path, schemas_dir = self._make_vpk_fixture(
            {"cg-jobs.bin": b"RCGJ\x01\x00\x00\x00\x00\x00\x00\x00"}
        )
        out_base = self.tmp / "out" / "base"
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, "Build 1", schemas_dir, ("6000.3.23f1",),
            out_base, radical_root=REPO, require_current_radical=False, client_cg_jobs=True,
        )
        paths = [e["path"] for e in manifest["files"]]
        self.assertIn("builtin-cg.json", paths)
        self.assertNotIn("cg-jobs.bin", paths)
        self.assertFalse((out_base / "cg-jobs.bin").exists())
        cfg = (out_base / "radical-game.txt").read_text(encoding="utf-8")
        self.assertNotIn("shader_cache", cfg)
        cat = cg_jobs.load_builtin_cg(out_base / "builtin-cg.json")
        self.assertEqual(len(cat.programs), 38)

    def test_export_web_base_client_cg_jobs_refuses_both_precompiled_cache_layouts(self):
        for label, members in (
            ("shader-cache.bin", {"shader-cache.bin": b"RGXP"}),
            ("shader-cache dir file", {"shader-cache/0123456789abcdef.gxp": b"RGXC"}),
            ("shader-cache empty dir", {"shader-cache/": b""}),
        ):
            with self.subTest(layout=label):
                pack_dir, vpk_path, schemas_dir = self._make_vpk_fixture(members)
                out_base = self.tmp / f"out-{label.replace(' ', '-')}" / "base"
                with self.assertRaisesRegex(export_base.ExportError, "pre-compiled GXP shader cache"):
                    export_base.export_web_base(
                        pack_dir, vpk_path, "Build 1", schemas_dir, ("6000.3.23f1",),
                        out_base, radical_root=REPO, require_current_radical=False, client_cg_jobs=True,
                    )
                self.assertFalse(out_base.exists())

    def test_collect_shaders_streams_loose_files_one_at_a_time(self):
        from unittest import mock
        from types import SimpleNamespace
        from UnityPy.files.SerializedFile import SerializedFile

        data_dir = self.tmp / "Game_Data"
        data_dir.mkdir()
        for name in ("globalgamemanagers", "level0", "sharedassets0.assets"):
            (data_dir / name).write_bytes(b"fake")

        open_now = set()
        peak_open = 0
        visit_order = []

        class FakeSF(SerializedFile):
            def __init__(self, fname, objs, exts):
                self.name = fname
                self.objects = objs
                self.externals = [SimpleNamespace(path=e) for e in exts]

                def _dispose():
                    open_now.discard(fname)

                self.reader = SimpleNamespace(dispose=_dispose)

        def _fake_obj(pid, class_id, tt):
            return SimpleNamespace(path_id=pid, type=SimpleNamespace(value=class_id), read_typetree=lambda: tt)

        table = {
            "globalgamemanagers": (
                {1: _fake_obj(1, 141, {"scenes": ["s0"]})},
                ["sharedassets0.assets"],
            ),
            "level0": ({}, []),
            "sharedassets0.assets": ({}, []),
        }

        def fake_load(path_str):
            nonlocal peak_open
            fname = Path(path_str).name
            visit_order.append(fname)
            open_now.add(fname)
            peak_open = max(peak_open, len(open_now))
            objs, exts = table[fname]
            sf = FakeSF(fname, objs, exts)
            return SimpleNamespace(files={fname: sf})

        with mock.patch("UnityPy.load", side_effect=fake_load):
            shaders = cg_jobs.collect_shaders_from_data_dir(data_dir)

        self.assertEqual(shaders, [])
        self.assertEqual(visit_order, ["globalgamemanagers", "level0", "sharedassets0.assets"])
        self.assertEqual(peak_open, 1)
        self.assertEqual(open_now, set())

    def test_collect_shaders_bundle_uses_max_build_settings_scene_count(self):
        from unittest import mock
        from types import SimpleNamespace
        from UnityPy.files.BundleFile import BundleFile
        from UnityPy.files.SerializedFile import SerializedFile

        data_dir = self.tmp / "Bundle_Data"
        data_dir.mkdir()
        (data_dir / "data.unity3d").write_bytes(b"fake")

        visited = []

        class FakeSF(SerializedFile):
            def __init__(self, fname, objs):
                self.name = fname
                self.objects = objs
                self.externals = []

        class FakeBundle(BundleFile):
            def __init__(self, members):
                self.files = members
                self.reader = SimpleNamespace(dispose=lambda: None)

        def _fake_obj(pid, class_id, tt):
            return SimpleNamespace(path_id=pid, type=SimpleNamespace(value=class_id), read_typetree=lambda: tt)

        class TrackingObjects(dict):
            def __init__(self, fname, *args, **kwargs):
                super().__init__(*args, **kwargs)
                self._fname = fname

            def values(self):
                visited.append(self._fname)
                return super().values()

        members = {
            "globalgamemanagers": FakeSF("globalgamemanagers", {
                1: _fake_obj(1, 141, {"scenes": ["s0", "s1"]}),
                2: _fake_obj(2, 141, {"scenes": ["s0"]}),
            }),
            "level0": FakeSF("level0", TrackingObjects("level0")),
            "level1": FakeSF("level1", TrackingObjects("level1")),
        }

        def fake_load(path_str):
            self.assertEqual(Path(path_str).name, "data.unity3d")
            return SimpleNamespace(files={"data.unity3d": FakeBundle(members)})

        with mock.patch("UnityPy.load", side_effect=fake_load):
            shaders = cg_jobs.collect_shaders_from_data_dir(data_dir)

        self.assertEqual(shaders, [])
        self.assertEqual(visited, ["level0", "level1"])


if __name__ == "__main__":
    unittest.main()
