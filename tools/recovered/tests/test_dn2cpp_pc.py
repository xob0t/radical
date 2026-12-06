"""Tests for PC dn2cpp --arch x64 packaging/manifest/provenance, Mono link without --unity,
and RadicalBackend multi-assembly + Unity message / interface / attribute / --preserve-list rooting.

    python -I -m unittest discover -s tools/recovered/tests -v

Everything is written under work/tests/recovered.
"""

import hashlib
import json
import os
import re
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
REPO = TOOLS.parents[1]
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(HERE))
import build  # noqa: E402
import pack as packs  # noqa: E402
from helpers import CSC, csc, fresh  # noqa: E402


def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


class PcDn2CppPackageAndLink(unittest.TestCase):
    """PC --arch x64 --backend dn2cpp packaging, manifest, CLI guards, and Mono link without --unity."""

    def setUp(self):
        self.dir = fresh(f"dn2cpp-pc-{self.id().rsplit('.', 1)[-1]}")
        self.pack_dir = self.dir / "pack"
        self.pack_dir.mkdir()
        manifest = {
            "format": 1,
            "name": "mono-pc-demo",
            "game": {
                "scripting": "mono",
                "managed_dir": "Demo_Data/Managed",
                "builds": [{"name": "v1", "files": {
                    "Demo_Data/Managed/Game.dll": sha(b"game"),
                    "Demo_Data/Managed/Second.dll": sha(b"second"),
                }}],
            },
            "assemblies": [{"name": "Game"}, {"name": "Second"}],
        }
        (self.pack_dir / "game-pack.json").write_text(json.dumps(manifest), encoding="utf-8")
        self.pack = packs.load(self.pack_dir)

    def test_pc_dn2cpp_package_manifest_and_provenance(self):
        work = self.dir / "work"
        tc = {
            "engine": "e", "cecil": "c", "driver": "d", "csc": "k",
            "dn2cpp_transpiler": "t", "dn2cpp_runtime": "rt",
        }
        a = type("A", (), {
            "arch": "x64", "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None, "preserve_list": [],
        })()
        with mock.patch.object(build, "WORK", work), \
             mock.patch.object(build, "toolchain", lambda p, keys: {k: tc[k] for k in keys}):
            p = build.Paths(a, self.pack)
            self.assertEqual(p.package.name, "x64-dn2cpp")
            self.assertEqual(build.stage_toolchain(p, "recover"), ())
            self.assertEqual(build.stage_toolchain(p, "link"), ())
            self.assertEqual(build.stage_toolchain(p, "il2cpp"), ("dn2cpp_transpiler", "dn2cpp_runtime"))
            self.assertEqual(build.stage_toolchain(p, "package"), ())

            (p.rewind_out / "assemblies").mkdir(parents=True)
            (p.rewind_out / "assemblies" / "Game.dll").write_bytes(b"game")
            (p.rewind_out / "assemblies" / "Second.dll").write_bytes(b"second")
            after = build.write_record(
                p, a, "recover", None, ["assemblies/Game.dll", "assemblies/Second.dll"],
                extra={"game": {"build": "v1", "files": {
                    "Demo_Data/Managed/Game.dll": sha(b"game"),
                    "Demo_Data/Managed/Second.dll": sha(b"second"),
                }}, "scripting": "mono"},
            )
            p.il.mkdir(parents=True)
            (p.il / "Game.dll").write_bytes(b"game")
            (p.il / "Second.dll").write_bytes(b"second")
            after = build.write_record(p, a, "repair", after, ["Game.dll", "Second.dll"])
            p.linked.mkdir(parents=True)
            (p.linked / "Game.dll").write_bytes(b"game")
            (p.linked / "Second.dll").write_bytes(b"second")
            after = build.write_record(p, a, "link", after, ["linked/Game.dll", "linked/Second.dll"])
            (p.il2cpp_out / "build").mkdir(parents=True)
            dll_bytes = b"MZ-dn2cpp-x64-gameassembly"
            (p.il2cpp_out / "build" / "GameAssembly.dll").write_bytes(dll_bytes)
            build.write_record(p, a, "il2cpp", after, build.DN2CPP_PC_OUTPUTS)

            build.stage_package(p, a)
            pkg = p.package
            self.assertTrue((pkg / "GameAssembly.dll").is_file())
            self.assertFalse((pkg / "baselib.dll").exists())
            self.assertFalse((pkg / "Data").exists())
            manifest_txt = (pkg / "radical-manifest.txt").read_text(encoding="utf-8")
            self.assertEqual(manifest_txt, f"backend dn2cpp\nGameAssembly.dll {sha(dll_bytes)}\n")
            info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
            self.assertEqual(info["backend"], "dn2cpp")
            self.assertEqual(info["GameAssembly.dll"], sha(dll_bytes))
            self.assertNotIn("global-metadata.dat", info)
            rec = json.loads((pkg / build.PROVENANCE).read_text(encoding="utf-8"))
            self.assertEqual(rec["backend"], "dn2cpp")
            self.assertEqual(rec["stage"], "package")
            build.check_chain(p, a, "package")

    def test_dn2cpp_arch_guard_refuses_x86(self):
        with self.assertRaises(SystemExit) as e:
            build.main(["--arch", "x86", "--backend", "dn2cpp", "--pack", str(self.pack_dir), "package"])
        self.assertIn("x64", str(e.exception))
        self.assertIn("armv7", str(e.exception))

    def test_mono_dn2cpp_link_uses_recovered_managed_without_unity(self):
        work = self.dir / "work"
        tc = {"engine": "e", "cecil": "c", "driver": "d", "csc": "k"}
        a = type("A", (), {
            "arch": "x64", "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None,
        })()
        with mock.patch.object(build, "WORK", work), \
             mock.patch.object(build, "toolchain", lambda p, keys: {k: tc[k] for k in keys}):
            p = build.Paths(a, self.pack)
            asm_dir = p.rewind_out / "assemblies"
            asm_dir.mkdir(parents=True)
            for fname in ("Game.dll", "Second.dll", "ThirdParty.dll", "Mono.Cecil.dll", "UnityEngine.UI.dll",
                          "mscorlib.dll", "System.Core.dll", "Mono.Security.dll"):
                (asm_dir / fname).write_bytes(fname.encode())
            pinned = {f"Demo_Data/Managed/{fn}": sha(fn.encode())
                      for fn in ("Game.dll", "Second.dll", "ThirdParty.dll", "Mono.Cecil.dll", "UnityEngine.UI.dll",
                                 "mscorlib.dll", "System.Core.dll", "Mono.Security.dll")}
            after = build.write_record(
                p, a, "recover", None, [f"assemblies/{f.name}" for f in sorted(asm_dir.glob("*.dll"))],
                extra={"game": {"build": "v1", "files": pinned}, "scripting": "mono"},
            )
            p.pack.builds = {tuple(sorted(pinned.items())): "v1"}
            p.il.mkdir(parents=True)
            (p.il / "Game.dll").write_bytes(b"Game.dll")
            (p.il / "Second.dll").write_bytes(b"Second.dll")
            build.write_record(p, a, "repair", after, ["Game.dll", "Second.dll"])
            p.exe.parent.mkdir(parents=True, exist_ok=True)
            p.exe.write_bytes(b"fake-exe")

            seen_pool = []

            def fake_run(cmd, out=None, **kw):
                pool_dir = Path(cmd[2])
                seen_pool.extend(sorted(f.name for f in pool_dir.glob("*.dll")))
                Path(out).write_text("Game\nSecond\nThirdParty\nMono.Cecil\nUnityEngine.UI\nmissing mscorlib\nmissing Mono.Security\n", encoding="utf-8")
                return 0

            with mock.patch.object(build, "run", fake_run):
                build.stage_link(p, a)
            # BCL DLLs (mscorlib, System.Core, Mono.Security) excluded; non-BCL Mono.* (Mono.Cecil) kept.
            self.assertEqual(seen_pool, ["Game.dll", "Mono.Cecil.dll", "Second.dll", "ThirdParty.dll", "UnityEngine.UI.dll"])
            # Missing Mono.Cecil must fail closure check (not swallowed as BCL).
            with self.assertRaises(build.Refused):
                build.check_dn2cpp_closure_missing("Game\nmissing Mono.Cecil\n")
            # Changing CC changes _pc_cxx_identity() used in dn2cpp_runtime provenance.
            with mock.patch.dict(os.environ, {"CC": "cc-alpha", "CXX": "cxx-same"}, clear=False):
                id_a = build._pc_cxx_identity()
            with mock.patch.dict(os.environ, {"CC": "cc-beta", "CXX": "cxx-same"}, clear=False):
                id_b = build._pc_cxx_identity()
            self.assertNotEqual(id_a, id_b)
            self.assertEqual(sorted(f.name for f in p.linked.glob("*.dll")),
                             ["Game.dll", "Mono.Cecil.dll", "Second.dll", "ThirdParty.dll", "UnityEngine.UI.dll"])

    def test_repeatable_preserve_list_provenance_keeps_duplicate_basenames(self):
        work = self.dir / "work-preserve"
        d1 = self.dir / "pl_a"
        d2 = self.dir / "pl_b"
        d1.mkdir()
        d2.mkdir()
        p1 = d1 / "preserve.txt"
        p2 = d2 / "preserve.txt"
        p1.write_bytes(b"NS.A::Foo\n")
        p2.write_bytes(b"NS.B::Bar\n")

        fake_dn2cpp = self.dir / "fake-dn2cpp"
        fake_dn2cpp.mkdir()
        a = type("A", (), {
            "arch": "x64", "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None,
            "dn2cpp": str(fake_dn2cpp), "dotnet": "dotnet",
            "preserve_list": [str(p1), str(p2)],
        })()
        with mock.patch.object(build, "WORK", work):
            p = build.Paths(a, self.pack)
            p.linked.mkdir(parents=True)
            (p.linked / "Game.dll").write_bytes(b"game")
            p.dn2cpp_cli = self.dir / "fake-cli" / "RadicalDn2Cpp.dll"
            p.dn2cpp_cli.parent.mkdir(parents=True, exist_ok=True)
            p.dn2cpp_cli.write_bytes(b"cli")

            def fake_run(cmd, **kw):
                if "build" in cmd:
                    return 0
                (p.il2cpp_out / "cpp").mkdir(parents=True, exist_ok=True)
                (p.il2cpp_out / "cpp" / "generated.cpp").write_text("// gen\n", encoding="utf-8")
                return 0

            import vita
            pinned = {"base": "b" * 40, "patch": "c" * 64, "tree": "d" * 40, "pinned": True}
            with mock.patch.object(build, "run", fake_run), \
                 mock.patch.object(vita, "dn2cpp_source", return_value=pinned), \
                 mock.patch.object(build, "dotnet_framework_dir", return_value=Path("11.0.0")):
                _, entries = build.dn2cpp_transpile(p, a)
            self.assertEqual(entries, [
                {"path": p1.resolve().as_posix(), "sha256": sha(b"NS.A::Foo\n")},
                {"path": p2.resolve().as_posix(), "sha256": sha(b"NS.B::Bar\n")},
            ])


class RadicalBackendRooting(unittest.TestCase):
    """End-to-end transpiler test for RadicalBackend multi-assembly rooting, Unity messages,
    UnityEngine.UI MonoBehaviours, ISerializationCallbackReceiver, StateMachineBehaviour,
    PlayableBehaviour/PlayableAsset, [RuntimeInitializeOnLoadMethod], and --preserve-list."""

    def _find_dn2cpp_and_dotnet(self):
        a = type("A", (), {"arch": "x64", "config": "Release", "backend": "dn2cpp", "dn2cpp": None, "dotnet": None})()
        p = build.Paths(a, None)
        return p.dn2cpp, p.dotnet, p.dn2cpp_project, p.dn2cpp_cli

    def test_multi_assembly_and_unity_callback_rooting(self):
        if not CSC.is_file():
            self.skipTest("csc.exe not available")
        dn2cpp_root, dotnet_exe, proj, cli_dll = self._find_dn2cpp_and_dotnet()
        if not dn2cpp_root or not dotnet_exe:
            self.skipTest("dn2cpp checkout or .NET 11 dotnet not available")

        d = fresh("radical-backend-rooting")
        # 1. Minimal UnityEngine.CoreModule stub
        ue_core_cs = d / "UnityEngine.CoreModule.cs"
        ue_core_cs.write_text(
            """using System;
namespace UnityEngine {
    public class Object {}
    public class Component : Object {}
    public class Behaviour : Component {}
    public class MonoBehaviour : Behaviour {}
    public class ScriptableObject : Object {}
    public class StateMachineBehaviour : ScriptableObject {
        public virtual void OnStateEnter() {}
        public virtual void OnStateExit() {}
    }
    public interface ISerializationCallbackReceiver {
        void OnBeforeSerialize();
        void OnAfterDeserialize();
    }
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class RuntimeInitializeOnLoadMethodAttribute : Attribute {}
    public sealed class UnitySynchronizationContext {
        static int Calls;
        static void InitializeSynchronizationContext() { Calls += 1; }
        static void ExecuteTasks() { Calls += 2; }
    }
    public interface ICanvasRaycastFilter { bool IsRaycastLocationValid(int x); }
    public sealed class CanvasGroup : Behaviour, ICanvasRaycastFilter {
        public bool IsRaycastLocationValid(int x) { return x > 7; }
    }
}
namespace UnityEngine.Events {
    public abstract class BaseInvokableCall {}
    public class InvokableCall<T1> : BaseInvokableCall {
        public InvokableCall(UnityEngine.Object target, System.Reflection.MethodInfo theFunction) {}
        public virtual void Invoke(T1 arg0) {}
    }
    public class CachedInvokableCall<T> : InvokableCall<T> {
        readonly T m_Arg1;
        public CachedInvokableCall(UnityEngine.Object target, System.Reflection.MethodInfo theFunction, T argument)
            : base(target, theFunction) { m_Arg1 = argument; }
        public override void Invoke(T arg0) { base.Invoke(m_Arg1); }
    }
}
namespace UnityEngine.Playables {
    public class PlayableBehaviour {
        public virtual void ProcessFrame() {}
    }
    public abstract class PlayableAsset : UnityEngine.ScriptableObject {
        public abstract int CreatePlayable();
    }
}
""",
            encoding="utf-8",
        )
        ue_core_dll = csc(d / "UnityEngine.CoreModule.dll", ue_core_cs)

        # 2. UnityEngine.UI assembly (must NOT be skipped like UnityEngine.*Module!)
        ue_ui_cs = d / "UnityEngine.UI.cs"
        ue_ui_cs.write_text(
            """namespace UnityEngine.UI {
    public class Graphic : UnityEngine.MonoBehaviour {
        public static int UiCallbackHits;
        protected void OnRectTransformDimensionsChange() { UiCallbackHits += 1; }
        protected void OnCanvasGroupChanged() { UiCallbackHits += 2; }
    }
    // A persistent call's target type (Button) with the method on its base, in an assembly no root names.
    public class Selectable : UnityEngine.MonoBehaviour {
        public static int Selected;
        public void Select() { Selected += 1; }
        public void Select(int times) { Selected += times; }
    }
    public class Button : Selectable {}
}
""",
            encoding="utf-8",
        )
        ue_ui_dll = csc(d / "UnityEngine.UI.dll", ue_ui_cs, f"-r:{ue_core_dll}")

        # 3. Secondary game assembly (not AppModule!)
        second_cs = d / "SecondaryGame.cs"
        second_cs.write_text(
            """using UnityEngine;
using UnityEngine.Playables;

namespace SecondGame {
    public class Physics2DBehaviour : MonoBehaviour {
        public static int Hits;
        void OnTriggerEnter2D() { Hits += 1; }
        void OnCollisionExit2D() { Hits += 2; }
        void OnBecameVisible() { Hits += 4; }
        void OnAnimatorMove() { Hits += 8; }
        void OnTransformParentChanged() { Hits += 16; }
        void OnDidApplyAnimationProperties() { Hits += 32; }
        void OnWillRenderObject() { Hits += 64; }
        void OnParticleSystemStopped() { Hits += 128; }
        void CustomSendMessageTarget() { Hits += 256; }
    }

    public class MySerializer : ISerializationCallbackReceiver {
        public int Value;
        public void OnBeforeSerialize() { Value = 11; }
        public void OnAfterDeserialize() { Value = 22; }
    }

    public class MyStateBehaviour : StateMachineBehaviour {
        public static int StateHits;
        public override void OnStateEnter() { StateHits += 1; }
        public override void OnStateExit() { StateHits += 2; }
    }

    public class MyPlayable : PlayableBehaviour {
        public static int PlayableHits;
        public override void ProcessFrame() { PlayableHits += 1; }
    }

    public class MyPlayableAsset : PlayableAsset {
        public override int CreatePlayable() { return 42; }
    }

    public static class Bootstrapper {
        public static int BootCount;
        [RuntimeInitializeOnLoadMethod]
        static void InitBeforeScene() { BootCount = 7; }
    }

    public class ReflectionOnlyTarget {
        public int Ping(int x) { return x + 100; }
        public int UnpreservedDead(int x) { return x - 1; }
    }

    // A targetless persistent call's static method, on a class nothing else names.
    public static class StaticCallTarget {
        public static int Fired;
        static void Fire(string why) { Fired += why.Length; }
    }

    // Persistent UnityEvent listener shapes: each UnityEngine.Object parameter type gets a
    // CachedInvokableCall<T>; nothing else does.
    public class ListenerArg : MonoBehaviour {}
    public class StaticListenerArg : ScriptableObject {}
    public class Outer { public class NestedListenerArg : MonoBehaviour {} }
    public class GenericListenerArg<T> : MonoBehaviour {}
    public class PlainListenerArg {}
    public class Listener : MonoBehaviour {
        public static UnityEngine.ICanvasRaycastFilter Filter;
        public static bool Valid;
        void Update() { Valid = Filter.IsRaycastLocationValid(9); }
        public void OnArg(ListenerArg a) {}
        static void OnStatic(StaticListenerArg a) {}
        void OnNested(Outer.NestedListenerArg a) {}
        void OnGeneric(GenericListenerArg<int> a) {}
        void OnWidget(Shared.Widget a) {}
        void OnPlain(PlainListenerArg a) {}
        void OnList(System.Collections.Generic.List<PlainListenerArg> a) {}
    }
}
namespace Shared {
    public class Widget : UnityEngine.MonoBehaviour {}
}
""",
            encoding="utf-8",
        )
        second_dll = csc(d / "SecondaryGame.dll", second_cs, f"-r:{ue_core_dll}")

        # 4. Primary AppModule
        main_cs = d / "MainGame.cs"
        main_cs.write_text(
            """using UnityEngine;
namespace MainGame {
    public class Entry : MonoBehaviour {
        void Awake() {}
        void OnWidget(Shared.Widget a) {}  // this assembly's Shared.Widget, not SecondaryGame's
    }
}
namespace Shared {
    public class Widget : UnityEngine.MonoBehaviour {}
}
""",
            encoding="utf-8",
        )
        main_dll = csc(d / "MainGame.dll", main_cs, f"-r:{ue_core_dll}", f"-r:{second_dll}", f"-r:{ue_ui_dll}")

        preserve_file = d / "preserve.txt"
        preserve_file.write_text(
            "# Reflection targets from port scan\n"
            "SecondGame.ReflectionOnlyTarget::Ping\n"
            "::CustomSendMessageTarget\n",
            encoding="utf-8",
        )

        clean_env = {k: v for k, v in os.environ.items()
                     if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
        r_build = subprocess.run(
            [str(dotnet_exe), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp_root}"],
            env=clean_env, capture_output=True, text=True, timeout=180,
        )
        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)

        out_dir = d / "cpp"
        out_dir.mkdir()
        fw_dir = build.dotnet_framework_dir(dotnet_exe, target_major=build._dn2cpp_target_major(proj))
        cmd = [
            str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll),
            str(main_dll),
            "-r", str(ue_core_dll),
            "-r", str(ue_ui_dll),
            "-r", str(second_dll),
            "--auto-ref", "--no-ildiet", "--no-root-all",
            "--preserve-list", str(preserve_file),
            "-o", str(out_dir),
        ]
        r_run = subprocess.run(cmd, env=clean_env, capture_output=True, text=True, timeout=180)
        self.assertEqual(r_run.returncode, 0, r_run.stdout + r_run.stderr)

        gen_text = "\n".join(f.read_text(encoding="utf-8", errors="ignore") for f in sorted(out_dir.glob("generated*.cpp")))
        # Every Unity callback, UI callback, interface callback, SMB, Playable, RuntimeInit, and preserve-list method
        # must have an emitted typed invoker (non-nullptr fnPtr) in generated C++ even with --no-root-all!
        for must_emit in (
            '"OnTriggerEnter2D"',
            '"OnCollisionExit2D"',
            '"OnBecameVisible"',
            '"OnAnimatorMove"',
            '"OnTransformParentChanged"',
            '"OnDidApplyAnimationProperties"',
            '"OnWillRenderObject"',
            '"OnParticleSystemStopped"',
            '"CustomSendMessageTarget"',
            '"OnRectTransformDimensionsChange"',
            '"OnCanvasGroupChanged"',
            '"OnBeforeSerialize"',
            '"OnAfterDeserialize"',
            '"OnStateEnter"',
            '"OnStateExit"',
            '"ProcessFrame"',
            '"CreatePlayable"',
            '"InitBeforeScene"',
            '"Ping"',
            '"InitializeSynchronizationContext"',
            '"ExecuteTasks"',
        ):
            with self.subTest(method=must_emit):
                self.assertIn(must_emit, gen_text)
                # Verify the method row has an actual invoker thunk (not nullptr, nullptr)
                matched_lines = [ln for ln in gen_text.splitlines() if must_emit in ln and "_rad_inv_" in ln]
                self.assertTrue(matched_lines, f"{must_emit} had no emitted body/invoker in generated C++")

        # Engine objects' interface slots: CanvasGroup is never constructed in IL (the player makes it), yet
        # ICanvasRaycastFilter dispatch reaches it.
        self.assertRegex(gen_text, r"CanvasGroup_IsRaycastLocationValid_m[0-9]+", "CanvasGroup's interface body was not emitted")

        # CachedInvokableCall<T> for every UnityEngine.Object listener parameter type, resolved by identity
        # (two Shared.Widget types in two assemblies are two instantiations); none for other types.
        calls = sorted(set(re.findall(r"CachedInvokableCall_(?!1_)[A-Za-z0-9_]+?(?=_f_m_Arg1)", gen_text)))
        print("CachedInvokableCall instantiations:", calls)
        for arg in ("UnityEngine_Object", "ListenerArg", "StaticListenerArg", "NestedListenerArg",
                    "GenericListenerArg"):
            with self.subTest(listener_arg=arg):
                self.assertTrue(any(arg in c for c in calls), f"no CachedInvokableCall<{arg}>")
        self.assertEqual(sum("Widget" in c for c in calls), 2, "Shared.Widget of each assembly")
        self.assertFalse(any("PlainListenerArg" in c or "Collections" in c for c in calls),
                         "a non-UnityEngine.Object parameter got a CachedInvokableCall")

        # Verify UnpreservedDead was NOT given an invoker when --no-root-all is active.
        dead_inv = [ln for ln in gen_text.splitlines() if '"UnpreservedDead"' in ln and "_rad_inv_" in ln]
        self.assertEqual(dead_inv, [], "UnpreservedDead should remain unrooted under --no-root-all")

        # Now run with --root-assembly SecondaryGame (rootAll=true default): UnpreservedDead MUST be rooted!
        out_dir2 = d / "cpp-root-asm"
        out_dir2.mkdir()
        # The targets tools/recovered/persistent_calls.py would list from the game's data.
        persistent_calls = d / "persistent-calls.tsv"
        persistent_calls.write_text(
            "# assembly\ttype\tmethod\tmodes\n"
            "SecondaryGame\tSecondGame.Listener\tOnArg\tObject\n"
            "UnityEngine.UI\tUnityEngine.UI.Button\tSelect\tVoid\n"
            "SecondaryGame\tSecondGame.StaticCallTarget\tFire\tString\n"
            "GoneAssembly\tGone.Type\tNothing\tVoid\n",
            encoding="utf-8",
        )
        cmd2 = [
            str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll),
            str(main_dll),
            "-r", str(ue_core_dll),
            "-r", str(ue_ui_dll),
            "-r", str(second_dll),
            "--auto-ref", "--no-ildiet", "--trim-reflection",
            "--root-assembly", "SecondaryGame",
            "--persistent-calls", str(persistent_calls),
            "-o", str(out_dir2),
        ]
        r_run2 = subprocess.run(cmd2, env=clean_env, capture_output=True, text=True, timeout=180)
        self.assertEqual(r_run2.returncode, 0, r_run2.stdout + r_run2.stderr)
        gen_text2 = "\n".join(f.read_text(encoding="utf-8", errors="ignore") for f in sorted(out_dir2.glob("generated*.cpp")))
        dead_inv2 = [ln for ln in gen_text2.splitlines() if '"UnpreservedDead"' in ln and "_rad_inv_" in ln]
        self.assertTrue(dead_inv2, "UnpreservedDead should be rooted when --root-assembly SecondaryGame is passed")

        # --persistent-calls under --trim-reflection: each target type keeps its reflection metadata (SecondaryGame
        # isn't the first root assembly, so dn2cpp's own rule keeps none of its classes), and the method is kept on
        # the class that declares it, every overload: Button's Select is Selectable's, in an assembly no root names.
        # A target missing from the build is no error. A class no call targets stays stripped.
        link_xml = (out_dir2 / "persistent-calls.link.xml").read_text(encoding="utf-8")
        self.assertIn('<type fullname="UnityEngine.UI.Button" preserve="nothing" />', link_xml)
        self.assertIn('<type fullname="UnityEngine.UI.Selectable">', link_xml)
        self.assertIn("no type Gone.Type", r_run2.stderr)

        def stripped(cpp_name):
            rows = [ln for ln in gen_text2.splitlines() if ln.startswith(f"const Dn2CppTypeInfo ti_{cpp_name} = ")]
            self.assertEqual(len(rows), 1, f"no type info for {cpp_name}")
            return "DN2CPP_TF_METADATA_STRIPPED" in rows[0]
        for kept in ("SecondGame_Listener", "UnityEngine_UI_Button", "UnityEngine_UI_Selectable",
                     "SecondGame_StaticCallTarget", "UnityEngine_MonoBehaviour"):
            with self.subTest(kept=kept):
                self.assertFalse(stripped(kept), f"{kept} lost its reflection metadata under --trim-reflection")
        self.assertTrue(stripped("SecondGame_PlainListenerArg"), "a class no call targets kept its reflection metadata")
        self.assertEqual(len(set(re.findall(r"(?<![A-Za-z0-9_])Selectable_Select_m[0-9]+\(", gen_text2))), 2,
                         "Selectable.Select (both overloads) was not kept")
        self.assertRegex(gen_text2, r"(?<![A-Za-z0-9_])StaticCallTarget_Fire_m[0-9]+\(", "the static target was not kept")


    def test_serialized_field_constructors(self):
        """The parameterless constructor of a [Serializable] class Unity's deserializer creates (reached only
        through a field Unity serializes) gets an invoker, also under --trim-reflection and for a closed generic
        over reference types (which runs its shared owner's body); a field Unity doesn't serialize ([NonSerialized],
        private without [SerializeField], readonly) roots nothing."""
        if not CSC.is_file():
            self.skipTest("csc.exe not available")
        dn2cpp_root, dotnet_exe, proj, cli_dll = self._find_dn2cpp_and_dotnet()
        if not dn2cpp_root or not dotnet_exe:
            self.skipTest("dn2cpp checkout or .NET 11 dotnet not available")

        d = fresh("radical-backend-serialized-ctors")
        ue_core_cs = d / "UnityEngine.CoreModule.cs"
        ue_core_cs.write_text(
            """using System;
namespace UnityEngine {
    public class Object {}
    public class Component : Object {}
    public class Behaviour : Component {}
    public class MonoBehaviour : Behaviour {}
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class SerializeField : Attribute {}
}
""",
            encoding="utf-8",
        )
        ue_core_dll = csc(d / "UnityEngine.CoreModule.dll", ue_core_cs)
        game_cs = d / "Game.cs"
        game_cs.write_text(
            """using System;
using UnityEngine;
namespace Game {
    public class Node {}
    // Only Unity's deserializer creates these: no IL calls their constructors.
    [Serializable] public class Box<T> { public int made; public Box() { made = 7; } }
    public class Holder : MonoBehaviour {
        public Box<Node> shared;             // closed over a reference type: runs Box<__Canon>'s body
        public Box<int> byValue;             // serialized: public
        [SerializeField] Box<short> kept;    // serialized: [SerializeField]
        [NonSerialized] public Box<long> skippedNonSerialized;
        Box<byte> skippedPrivate;            // private, no [SerializeField]
        public readonly Box<double> skippedReadonly = null;
        public int Touch() { return (kept == null ? 0 : 1) + (skippedPrivate == null ? 0 : 2); }
    }
}
""",
            encoding="utf-8",
        )
        game_dll = csc(d / "Game.dll", game_cs, f"-r:{ue_core_dll}")

        clean_env = {k: v for k, v in os.environ.items()
                     if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
        r_build = subprocess.run(
            [str(dotnet_exe), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp_root}"],
            env=clean_env, capture_output=True, text=True, timeout=180,
        )
        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)
        fw_dir = build.dotnet_framework_dir(dotnet_exe, target_major=build._dn2cpp_target_major(proj))

        for trim in (False, True):
            with self.subTest(trim_reflection=trim):
                out_dir = d / ("cpp-trim" if trim else "cpp")
                out_dir.mkdir()
                cmd = [
                    str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll), str(game_dll),
                    "-r", str(ue_core_dll), "--auto-ref", "--no-ildiet", "--no-root-all", "-o", str(out_dir),
                ] + (["--trim-reflection"] if trim else [])
                r_run = subprocess.run(cmd, env=clean_env, capture_output=True, text=True, timeout=180)
                self.assertEqual(r_run.returncode, 0, r_run.stdout + r_run.stderr)
                gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore")
                                 for f in sorted(out_dir.glob("generated*.cpp")))
                # Each Box<T> instantiation's constructor row, and whether it points at a body (an invoker).
                for arg, want in (("Game_Node", True), ("Int32", True), ("Int16", True),
                                  ("Int64", False), ("Byte", False), ("Double", False)):
                    m_cls = re.search(rf"RadicalClassDesc _rad_cls_([0-9a-f]+(?:_\d+)?) = \{{\s*&ti_Game_Box_{arg},", gen)
                    m_tbl = re.search(rf"static const RadicalMethodDesc _rad_methods_{m_cls.group(1)}\[\] = \{{(.*?)\n\}};", gen, re.S) if m_cls else None
                    rows = [ln for ln in m_tbl.group(1).splitlines() if '{ ".ctor",' in ln] if m_tbl else []
                    invokable = any("_rad_inv_" in ln for ln in rows)
                    self.assertEqual(invokable, want, f"Box<{arg}>..ctor row has an invoker: {invokable}")


if __name__ == "__main__":
    unittest.main()
