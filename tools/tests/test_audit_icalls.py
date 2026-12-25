"""Unit tests for tools/audit_icalls.py.

    python -I -m unittest discover -s tools/tests -p test_audit_icalls.py
"""

import contextlib
import importlib.util
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location("audit_icalls", Path(__file__).resolve().parents[1] / "audit_icalls.py")
audit = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(audit)


DIRECT_H_SNIPPET = """\
#pragma once
#include "scripting/icalls.h"
#include "scripting/managed.h"

#define RADICAL_DIRECT_CALL0(icall, ret, fn, target) \\
    RADICAL_ICALL(icall, ret, fn, (Il2CppObject* self)) { return target(0); }
#define RADICAL_DIRECT_VOID1(icall, fn, target, T1) \\
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, T1 a1)) { target(0, a1); }
#define RADICAL_DIRECT_GET(icall, ret, fn, target) RADICAL_DIRECT_CALL0(icall, ret, fn, target)
#define RADICAL_DIRECT_SET(icall, fn, target, T1) RADICAL_DIRECT_VOID1(icall, fn, target, T1)
#define RADICAL_DIRECT_PROP(cls, prop, type, cs_type, get_target, set_target) \\
    RADICAL_DIRECT_GET(cls "::get_" #prop "()", type, get_target##_direct, get_target) \\
    RADICAL_DIRECT_SET(cls "::set_" #prop "(" cs_type ")", set_target##_direct, set_target, type)
"""


def make_synthetic_radical(root: Path) -> None:
    """Creates a minimal synthetic Radical runtime/ tree exercising all registration patterns."""
    (root / "runtime" / "bindings").mkdir(parents=True)
    (root / "runtime" / "navigation").mkdir(parents=True)
    (root / "runtime" / "player").mkdir(parents=True)
    (root / "runtime" / "scripting").mkdir(parents=True)

    (root / "runtime" / "bindings" / "direct.h").write_text(DIRECT_H_SNIPPET, encoding="utf-8")

    # Should be ignored by discover_binding_files.
    (root / "runtime" / "scripting" / "icalls.cpp").write_text(
        'Registration::Registration("NotAnIcall::Ignore()") {}\n',
        encoding="utf-8",
    )

    # Core bindings: direct RADICAL_ICALL, multi-line, short-name, #ifndef __vita__, missing Vita header include.
    (root / "runtime" / "bindings" / "core.cpp").write_text(
        """\
#include <cstdio>
#ifdef __vita__
#include <psp2/io/fcntl.h>
#endif
#include "bindings/direct.h"
#include "scripting/icalls.h"

// Commented out: RADICAL_ICALL("UnityEngine.Fake::Commented()", void, fake_c, ()) {}
/* Block comment: RADICAL_ICALL("UnityEngine.Fake::Block()", void, fake_b, ()) {} */

RADICAL_ICALL("UnityEngine.Screen::get_width()", int32_t, screen_get_width, ()) { return 960; }

RADICAL_ICALL(
    "UnityEngine.Camera::Render_Injected(System.IntPtr)",
    void,
    camera_render,
    (intptr_t self)
) {}

RADICAL_ICALL("UnityEngine.ShortName::MatchAny", void, short_name_match, ()) {}

#ifndef __vita__
RADICAL_DIRECT_PROP("UnityEngine.Light", intensity, float, "System.Single", light_get_intensity, light_set_intensity)
#endif

#if defined(__vita__)
RADICAL_ICALL("UnityEngine.Platform::VitaOnly()", void, platform_vita_only, ()) {}
#else
RADICAL_ICALL("UnityEngine.Platform::PcOnly()", void, platform_pc_only, ()) {}
#endif

#if 0
RADICAL_ICALL("UnityEngine.Disabled::Never()", void, disabled_never, ()) {}
#endif
""",
        encoding="utf-8",
    )

    # Animation bindings: nested template AnimatorRegistration + local macros without #undef.
    (root / "runtime" / "bindings" / "animation.cpp").write_text(
        """\
#include "scripting/icalls.h"

template <auto Call> struct AnimatorRegistration : icalls::Registration {
    explicit AnimatorRegistration(const char* name) : icalls::Registration(name, nullptr) {}
};

#define DIRECT(signature, fn) AnimatorRegistration<&DirectAnimator<fn>::call> fn##_direct("UnityEngine.Animator::" signature)
#define NAMED(signature, fn) AnimatorRegistration<&NamedAnimator<fn>::call> fn##_direct("UnityEngine.Animator::" signature)

DIRECT("Play(System.Int32,System.Int32,System.Single)", animator_play);
NAMED("GetFloatString(System.String)", animator_get_float);
""",
        encoding="utf-8",
    )

    # Verify macros defined in animation.cpp do not leak into subsequent files.
    (root / "runtime" / "bindings" / "other.cpp").write_text(
        """\
#include "scripting/icalls.h"
#define PREFIX "UnityEngine.AudioSource::"
#define AUDIO_PROP(name, type, cs) \\
    RADICAL_ICALL(PREFIX "get_" #name "_Injected(System.IntPtr)", type, audio_get_##name, (intptr_t self)) {} \\
    RADICAL_ICALL(PREFIX "set_" #name "_Injected(System.IntPtr," cs ")", void, audio_set_##name, (intptr_t self, type v)) {}

AUDIO_PROP(volume, float, "System.Single")
""",
        encoding="utf-8",
    )

    # BoxCollider: always compiled, has #ifndef RADICAL_PHYSICS3D / #ifdef RADICAL_PHYSICS3D branches.
    (root / "runtime" / "bindings" / "box_collider.cpp").write_text(
        """\
#include "scripting/icalls.h"
#ifndef RADICAL_PHYSICS3D
RADICAL_ICALL("UnityEngine.Collider::get_enabled_Injected(System.IntPtr)", bool, col_en_box, (intptr_t self)) { return true; }
#endif
RADICAL_ICALL("UnityEngine.BoxCollider::get_size_Injected(System.IntPtr,UnityEngine.Vector3&)", void, box_size, (intptr_t self, void* out)) {}
""",
        encoding="utf-8",
    )

    # Physics3D file: only compiled when RADICAL_PHYSICS3D is ON.
    (root / "runtime" / "bindings" / "physics3d.cpp").write_text(
        """\
#include <PxPhysicsAPI.h>
#include "scripting/icalls.h"
RADICAL_ICALL("UnityEngine.Collider::get_enabled_Injected(System.IntPtr)", bool, col_en_p3d, (intptr_t self)) { return true; }
RADICAL_ICALL("UnityEngine.Physics::Raycast_Injected(UnityEngine.Ray&,System.Single)", bool, p3d_raycast, ()) { return false; }
""",
        encoding="utf-8",
    )

    # NavMesh files: PC always compiles them (without RADICAL_NAVMESH when navmesh=OFF);
    # Vita compiles them only when RADICAL_NAVMESH is ON.
    (root / "runtime" / "navigation" / "bindings.cpp").write_text(
        """\
#include "scripting/icalls.h"
RADICAL_ICALL("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()", intptr_t, nav_init_path, ()) { return 0; }
""",
        encoding="utf-8",
    )
    (root / "runtime" / "bindings" / "navmesh_agent.cpp").write_text(
        """\
#include "bindings/direct.h"
#include "scripting/icalls.h"
RADICAL_ICALL("UnityEngine.AI.NavMeshAgent::get_speed()", float, nav_get_speed, (Il2CppObject* s)) { return 0; }
#ifdef RADICAL_NAVMESH
RADICAL_ICALL("UnityEngine.AI.NavMeshAgent::Warp_Injected(System.IntPtr,UnityEngine.Vector3&)", bool, nav_warp, (intptr_t s, void* v)) { return true; }
#endif
""",
        encoding="utf-8",
    )

    # PlayerLoop: outside runtime/bindings/!
    (root / "runtime" / "player" / "player_loop.cpp").write_text(
        """\
#include "scripting/icalls.h"
RADICAL_ICALL("UnityEngine.LowLevel.PlayerLoop::GetDefaultPlayerLoopInternal()", void*, pl_default, ()) { return nullptr; }
""",
        encoding="utf-8",
    )


class ExtractInputsTest(unittest.TestCase):
    def test_extract_cpp_icalls_fast_scan_and_counts(self):
        with tempfile.TemporaryDirectory() as d:
            cpp = Path(d) / "cpp"
            (cpp / "sub").mkdir(parents=True)
            (cpp / "generated.h").write_text(
                'inline void inline_icall() { dn2cpp_radical_resolve_icall("UnityEngine.Light::get_color_Injected(UnityEngine.Color&)"); }\n',
                encoding="utf-8",
            )
            (cpp / "generated_b1.cpp").write_text(
                'void f() { dn2cpp_radical_resolve_icall("UnityEngine.Screen::get_width()"); '
                'dn2cpp_radical_resolve_icall("UnityEngine.Screen::get_width()"); }\n'
                'void g() { dn2cpp_radical_resolve_icall("UnityEngine.Light::get_intensity()"); }\n',
                encoding="utf-8",
            )
            (cpp / "sub" / "generated_b2.cpp").write_text(
                'void h() { dn2cpp_radical_resolve_icall("UnityEngine.Screen::get_width()"); }\n',
                encoding="utf-8",
            )
            refs, nfiles = audit.extract_cpp_icalls(cpp)
            self.assertEqual(nfiles, 3)
            self.assertEqual(
                refs["UnityEngine.Light::get_color_Injected(UnityEngine.Color&)"],
                {"occurrences": 1, "files": ["generated.h"]},
            )
            self.assertEqual(
                refs["UnityEngine.Screen::get_width()"],
                {"occurrences": 3, "files": ["generated_b1.cpp", "sub/generated_b2.cpp"]},
            )
            self.assertEqual(
                refs["UnityEngine.Light::get_intensity()"],
                {"occurrences": 1, "files": ["generated_b1.cpp"]},
            )

    def test_extract_cpp_icalls_shared_slot_form(self):
        with tempfile.TemporaryDirectory() as d:
            cpp = Path(d) / "cpp"
            cpp.mkdir()
            (cpp / "generated.h").write_text(
                'inline void inl() { extern std::atomic<void*> _rad_icall_0123456789abcdef; '
                'void* _rad_p = _rad_icall_0123456789abcdef.load(std::memory_order_relaxed); '
                'if (!_rad_p) _rad_p = dn2cpp_radical_resolve_icall_slot(&_rad_icall_0123456789abcdef, '
                '"UnityEngine.Light::get_color_Injected(UnityEngine.Color&)"); }\n',
                encoding="utf-8",
            )
            (cpp / "generated_b1.cpp").write_text(
                'void f() { dn2cpp_radical_resolve_icall_slot(&_rad_icall_aaaaaaaaaaaaaaaa, "UnityEngine.Screen::get_width()"); '
                'dn2cpp_radical_resolve_icall_slot(&_rad_icall_aaaaaaaaaaaaaaaa, "UnityEngine.Screen::get_width()"); }\n'
                'void helper(std::atomic<void*>* s, const char* name) { dn2cpp_radical_resolve_icall_slot(s, name); }\n',
                encoding="utf-8",
            )
            refs, nfiles = audit.extract_cpp_icalls(cpp)
            self.assertEqual(nfiles, 2)
            self.assertEqual(
                refs,
                {
                    "UnityEngine.Light::get_color_Injected(UnityEngine.Color&)": {
                        "occurrences": 1,
                        "files": ["generated.h"],
                    },
                    "UnityEngine.Screen::get_width()": {
                        "occurrences": 2,
                        "files": ["generated_b1.cpp"],
                    },
                },
            )

    def test_extract_cpp_icalls_errors(self):
        with tempfile.TemporaryDirectory() as d:
            missing = Path(d) / "nope"
            with self.assertRaisesRegex(ValueError, "not a directory"):
                audit.extract_cpp_icalls(missing)
            empty = Path(d) / "empty"
            empty.mkdir()
            with self.assertRaisesRegex(ValueError, "no .cpp/.h/.hpp files"):
                audit.extract_cpp_icalls(empty)

    def test_extract_list_icalls_comments_and_duplicates(self):
        with tempfile.TemporaryDirectory() as d:
            lst = Path(d) / "icalls.txt"
            lst.write_text(
                "# Header comment\n"
                "\n"
                "  UnityEngine.Screen::get_width()  # inline comment\n"
                "UnityEngine.Light::get_intensity()\n"
                "UnityEngine.Screen::get_width()\n",
                encoding="utf-8",
            )
            refs, nfiles = audit.extract_list_icalls(lst)
            self.assertEqual(nfiles, 1)
            self.assertEqual(refs["UnityEngine.Screen::get_width()"]["occurrences"], 2)
            self.assertEqual(refs["UnityEngine.Light::get_intensity()"]["occurrences"], 1)


class AllowlistTest(unittest.TestCase):
    def test_glob_prefix_and_exact_matching(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "allow.txt"
            p.write_text(
                "# Per-port benign stubs\n"
                "UnityEngine.Analytics.*\n"
                "UnityEngine.VR.  # namespace prefix\n"
                "UnityEngine.Social::\n"
                "UnityEngine.Screen::get_dpi()  # exact full\n"
                "UnityEngine.QualitySettings::get_vSyncCount\n"
                "UnityEngine.NoPrefix\n",
                encoding="utf-8",
            )
            pats = audit.load_allowlist(p)
            self.assertTrue(audit.matches_allowlist("UnityEngine.Analytics.Analytics::CustomEvent()", pats))
            self.assertTrue(audit.matches_allowlist("UnityEngine.VR.VRSettings::get_enabled()", pats))
            self.assertTrue(audit.matches_allowlist("UnityEngine.Social::ReportProgress()", pats))
            self.assertTrue(audit.matches_allowlist("UnityEngine.Screen::get_dpi()", pats))
            self.assertTrue(audit.matches_allowlist("UnityEngine.QualitySettings::get_vSyncCount()", pats))
            # Exact entry without trailing '.' or glob must NOT prefix-match another class.
            self.assertFalse(audit.matches_allowlist("UnityEngine.NoPrefixOther::Foo()", pats))
            self.assertFalse(audit.matches_allowlist("UnityEngine.Physics::Raycast()", pats))


class PreprocessorExtractionTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        make_synthetic_radical(self.root)

    def _assert_expected_sets(self, backend: str):
        # 1. Default 3D config (physics3d=True, navmesh=True)
        pc, vita, _ = audit.extract_registered_icalls(self.root, physics3d=True, navmesh=True, backend=backend)

        # Always-present icalls
        for ic in (
            "UnityEngine.Screen::get_width()",
            "UnityEngine.Camera::Render_Injected(System.IntPtr)",
            "UnityEngine.ShortName::MatchAny",
            "UnityEngine.Animator::Play(System.Int32,System.Int32,System.Single)",
            "UnityEngine.Animator::GetFloatString(System.String)",
            "UnityEngine.AudioSource::get_volume_Injected(System.IntPtr)",
            "UnityEngine.AudioSource::set_volume_Injected(System.IntPtr,System.Single)",
            "UnityEngine.Physics::Raycast_Injected(UnityEngine.Ray&,System.Single)",
            "UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()",
            "UnityEngine.AI.NavMeshAgent::Warp_Injected(System.IntPtr,UnityEngine.Vector3&)",
            "UnityEngine.LowLevel.PlayerLoop::GetDefaultPlayerLoopInternal()",
        ):
            self.assertIn(ic, pc, f"{backend}: missing in PC: {ic}")
            self.assertIn(ic, vita, f"{backend}: missing in Vita: {ic}")

        # Commented / #if 0 / icalls.cpp ignored
        for bad in (
            "UnityEngine.Fake::Commented()",
            "UnityEngine.Fake::Block()",
            "UnityEngine.Disabled::Never()",
            "NotAnIcall::Ignore()",
        ):
            self.assertNotIn(bad, pc)
            self.assertNotIn(bad, vita)

        # #ifndef __vita__ / #if defined(__vita__) parity differences
        self.assertIn("UnityEngine.Light::get_intensity()", pc)
        self.assertIn("UnityEngine.Light::set_intensity(System.Single)", pc)
        self.assertNotIn("UnityEngine.Light::get_intensity()", vita)
        self.assertNotIn("UnityEngine.Light::set_intensity(System.Single)", vita)

        self.assertIn("UnityEngine.Platform::PcOnly()", pc)
        self.assertNotIn("UnityEngine.Platform::PcOnly()", vita)
        self.assertNotIn("UnityEngine.Platform::VitaOnly()", pc)
        self.assertIn("UnityEngine.Platform::VitaOnly()", vita)

        # Source file tracking
        self.assertEqual(pc["UnityEngine.Light::get_intensity()"], "runtime/bindings/core.cpp")
        self.assertEqual(pc["UnityEngine.Physics::Raycast_Injected(UnityEngine.Ray&,System.Single)"], "runtime/bindings/physics3d.cpp")

        # 2. 2D config (--no-physics3d --no-navmesh)
        pc2d, vita2d, _ = audit.extract_registered_icalls(self.root, physics3d=False, navmesh=False, backend=backend)
        self.assertNotIn("UnityEngine.Physics::Raycast_Injected(UnityEngine.Ray&,System.Single)", pc2d)
        self.assertNotIn("UnityEngine.Physics::Raycast_Injected(UnityEngine.Ray&,System.Single)", vita2d)
        # box_collider.cpp #ifndef RADICAL_PHYSICS3D fallback takes over Collider::get_enabled_Injected
        self.assertEqual(
            pc2d["UnityEngine.Collider::get_enabled_Injected(System.IntPtr)"],
            "runtime/bindings/box_collider.cpp",
        )
        # NavMesh without RADICAL_NAVMESH: PC compiles navigation.cmake (non-RADICAL_NAVMESH icalls), Vita omits it!
        self.assertIn("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()", pc2d)
        self.assertNotIn("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()", vita2d)
        self.assertNotIn("UnityEngine.AI.NavMeshAgent::Warp_Injected(System.IntPtr,UnityEngine.Vector3&)", pc2d)
        self.assertNotIn("UnityEngine.AI.NavMeshAgent::Warp_Injected(System.IntPtr,UnityEngine.Vector3&)", vita2d)

    def test_python_backend(self):
        self._assert_expected_sets("python")

    def test_cpp_backend_and_python_parity(self):
        if not audit.find_cpp_preprocessor():
            self.skipTest("no C++ preprocessor (g++/clang++/cpp) on PATH")
        self._assert_expected_sets("cpp")
        for p3d, nav in ((True, True), (False, False), (True, False), (False, True)):
            pc_cpp, vita_cpp, _ = audit.extract_registered_icalls(self.root, physics3d=p3d, navmesh=nav, backend="cpp")
            pc_py, vita_py, _ = audit.extract_registered_icalls(self.root, physics3d=p3d, navmesh=nav, backend="python")
            self.assertEqual(pc_cpp, pc_py, f"PC mismatch for physics3d={p3d}, navmesh={nav}")
            self.assertEqual(vita_cpp, vita_py, f"Vita mismatch for physics3d={p3d}, navmesh={nav}")


class ClassificationAndCliTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name) / "radical"
        make_synthetic_radical(self.root)
        self.list_path = Path(self.tmp.name) / "refs.txt"
        self.allow_path = Path(self.tmp.name) / "allow.txt"
        self.json_path = Path(self.tmp.name) / "report.json"

    def _run_cli(self, *extra_args: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = audit.main(["--radical-root", str(self.root), "--backend", "python", *extra_args])
        return rc, out.getvalue(), err.getvalue()

    def test_three_classes_and_json_report(self):
        self.list_path.write_text(
            "\n".join([
                # Implemented (both PC & Vita)
                "UnityEngine.Screen::get_width()",
                "UnityEngine.ShortName::MatchAny(System.Int32)",  # short-name match
                "UnityEngine.Animator::Play(System.Int32,System.Int32,System.Single)",
                # Class 1: Vita-only parity gap (#ifndef __vita__)
                "UnityEngine.Light::get_intensity()",
                # Class 2: HAS_RELATED (Unity 2020 direct vs Unity 6 _Injected)
                "UnityEngine.Camera::Render()",
                "UnityEngine.AudioSource::get_volume()",
                # Class 3: Unimplemented stubs
                "UnityEngine.Analytics.Analytics::Flush()",
                "UnityEngine.Unknown::MissingMethod()",
            ]) + "\n",
            encoding="utf-8",
        )
        self.allow_path.write_text("UnityEngine.Analytics.*\nUnityEngine.AudioSource::get_volume\n", encoding="utf-8")

        rc, stdout, stderr = self._run_cli(
            "--icall-list", str(self.list_path),
            "--allowlist", str(self.allow_path),
            "--json", str(self.json_path),
        )
        self.assertEqual(stderr, "")
        # Default --fail-on-vita-parity is ON -> exits 1 because Class 1 > 0.
        self.assertEqual(rc, 1)
        self.assertIn("[VITA-GAP] UnityEngine.Light::get_intensity()", stdout)
        self.assertIn("[HAS_RELATED] UnityEngine.Camera::Render()", stdout)
        self.assertIn("UnityEngine.Camera::Render_Injected(System.IntPtr)", stdout)
        self.assertIn("[STUB] UnityEngine.Unknown::MissingMethod()", stdout)
        # Allowlisted entries hidden by default
        self.assertNotIn("UnityEngine.Analytics.Analytics::Flush()", stdout)

        data = json.loads(self.json_path.read_text(encoding="utf-8"))
        self.assertEqual(data["schema_version"], 1)
        s = data["summary"]
        self.assertEqual(s["referenced_total"], 8)
        self.assertEqual(s["implemented_both"], 3)
        self.assertEqual(s["class1_vita_parity"], 1)
        self.assertEqual(s["class2_signature_mismatch"], 2)
        self.assertEqual(s["class2_unallowlisted"], 1)
        self.assertEqual(s["class2_allowlisted"], 1)
        self.assertEqual(s["class3_unimplemented"], 2)
        self.assertEqual(s["class3_unallowlisted"], 1)
        self.assertEqual(s["class3_allowlisted"], 1)

        # With --no-fail-on-vita-parity (and without --strict), exits 0.
        rc2, _, _ = self._run_cli(
            "--icall-list", str(self.list_path),
            "--allowlist", str(self.allow_path),
            "--no-fail-on-vita-parity",
        )
        self.assertEqual(rc2, 0)

        # With --strict AND --no-fail-on-vita-parity, still exits 1 because Class 1 and unallowlisted stubs exist.
        rc3, _, _ = self._run_cli(
            "--icall-list", str(self.list_path),
            "--allowlist", str(self.allow_path),
            "--no-fail-on-vita-parity",
            "--strict",
        )
        self.assertEqual(rc3, 1)

    def test_strict_passes_when_clean_or_all_stubs_allowlisted(self):
        self.list_path.write_text(
            "UnityEngine.Screen::get_width()\n"
            "UnityEngine.Analytics.Analytics::Flush()\n"
            "UnityEngine.Camera::Render()\n",
            encoding="utf-8",
        )
        self.allow_path.write_text(
            "UnityEngine.Analytics.*\n"
            "UnityEngine.Camera::Render()\n",
            encoding="utf-8",
        )
        # Without allowlist, --strict fails on unallowlisted stubs.
        rc_fail, _, _ = self._run_cli("--icall-list", str(self.list_path), "--strict")
        self.assertEqual(rc_fail, 1)

        # With allowlist covering Class 2 & Class 3 stubs and 0 Class 1 gaps, --strict exits 0.
        rc_ok, _, _ = self._run_cli(
            "--icall-list", str(self.list_path),
            "--allowlist", str(self.allow_path),
            "--strict",
        )
        self.assertEqual(rc_ok, 0)

    def test_navmesh_off_detects_vita_parity_gap(self):
        self.list_path.write_text("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()\n", encoding="utf-8")
        # With --navmesh (default), both PC and Vita implement it -> exits 0.
        rc_on, _, _ = self._run_cli("--icall-list", str(self.list_path), "--navmesh")
        self.assertEqual(rc_on, 0)
        # With --no-navmesh, PC still compiles navigation.cmake while Vita omits it -> Class 1 gap -> exits 1.
        rc_off, stdout, _ = self._run_cli("--icall-list", str(self.list_path), "--no-navmesh")
        self.assertEqual(rc_off, 1)
        self.assertIn("[VITA-GAP] UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()", stdout)

    def test_cli_cpp_dir_end_to_end(self):
        cpp_dir = Path(self.tmp.name) / "cpp"
        cpp_dir.mkdir()
        (cpp_dir / "generated_b1.cpp").write_text(
            'void a() { dn2cpp_radical_resolve_icall("UnityEngine.Screen::get_width()"); }\n'
            'void b() { dn2cpp_radical_resolve_icall("UnityEngine.Light::get_intensity()"); }\n'
            'void c() { dn2cpp_radical_resolve_icall(""); }\n',
            encoding="utf-8",
        )
        rc, stdout, stderr = self._run_cli("--cpp-dir", str(cpp_dir), "--json", str(self.json_path))
        self.assertEqual(stderr, "")
        self.assertEqual(rc, 1)
        self.assertIn("[VITA-GAP] UnityEngine.Light::get_intensity()", stdout)
        data = json.loads(self.json_path.read_text(encoding="utf-8"))
        self.assertEqual(data["config"]["source_kind"], "cpp_dir")
        self.assertEqual(data["summary"]["referenced_total"], 2)
        self.assertEqual(data["summary"]["implemented_both"], 1)
        self.assertEqual(data["summary"]["class1_vita_parity"], 1)

    def test_cli_bad_input_exits_2(self):
        rc, _, stderr = self._run_cli("--icall-list", str(self.root / "nonexistent.txt"))
        self.assertEqual(rc, 2)
        self.assertIn("audit_icalls: error:", stderr)
        self.assertNotIn("Traceback", stderr)


if __name__ == "__main__":
    unittest.main()
