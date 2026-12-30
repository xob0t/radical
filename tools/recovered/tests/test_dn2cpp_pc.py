"""Tests for dn2cpp packaging/manifest/provenance, Mono link without --unity,
and RadicalBackend multi-assembly + Unity message / interface / attribute / --preserve-list rooting.

    python -I -m unittest discover -s tools/recovered/tests -v

Everything is written under work/tests/recovered.
"""

import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
REPO = TOOLS.parents[1]
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(HERE))
import build  # noqa: E402
import pack as packs  # noqa: E402
import vita  # noqa: E402
from helpers import CSC, csc, fresh  # noqa: E402


def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


# A RadicalMethodDesc row: { name, &return type, param types, invoker, param_count, flags, iflags, is_instance,
# direct_kind } (runtime/dn2cpp/dn2cpp_radical.h).
_METHOD_ROW = re.compile(r'\{ "(?:[^"\\]|\\.)*", &\w+, \w+, (nullptr|reinterpret_cast<void\*>\(&(\w+)\)), '
                         r'\d+u, \d+u, \d+u, ([01])u, ([0-3])u \}')


def row_invoker(line):
    """What a RadicalMethodDesc row's invoker points at: a `_rad_inv_` thunk, or, for a zero-arg void/bool/obj
    instance method on a reference type (direct_kind 1..3), the method's own body. None when the line is no such
    row or has no invoker."""
    m = _METHOD_ROW.search(line)
    if not m or m.group(1) == "nullptr":
        return None
    sym, direct = m.group(2), m.group(4) != "0"
    if direct == sym.startswith("_rad_inv_"):
        raise AssertionError(f"direct_kind {m.group(4)} with invoker {sym}: {line.strip()}")
    return sym


class PcDn2CppPackageAndLink(unittest.TestCase):
    """dn2cpp packages, manifests, CLI guards, and Mono link without --unity."""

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

    def test_runtime_provenance_tracks_included_files(self):
        p = mock.Mock(dn2cpp=self.dir / "dn2cpp")
        runtime = self.dir / "runtime"
        inputs = [runtime / name for name in ("dn2cpp/gc/barrier_verify.inc", "core/mutex.h", "core/thread_sema.h")]
        for path in inputs:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"original")
        with mock.patch.object(build, "REPO", self.dir), \
             mock.patch.object(vita, "dn2cpp_digest", return_value="pinned"), \
             mock.patch.object(build, "_pc_cxx_identity", return_value="cc"):
            original = build.toolchain(p, ("dn2cpp_runtime",))
            for path in inputs:
                with self.subTest(path=path):
                    path.write_bytes(b"edited")
                    self.assertNotEqual(build.toolchain(p, ("dn2cpp_runtime",)), original)
                path.write_bytes(b"original")

    def _record_link(self, p, a):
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
        return build.write_record(p, a, "link", after, ["linked/Game.dll", "linked/Second.dll"])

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

            after = self._record_link(p, a)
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
        self.assertIn("linux-x64", str(e.exception))
        self.assertIn("armv7", str(e.exception))

    def test_linux_dn2cpp_refuses_il2cpp_backend(self):
        self.assertEqual(build.default_backend(build.LINUX_ARCH), "dn2cpp")
        with self.assertRaises(SystemExit) as e:
            build.main(["--arch", build.LINUX_ARCH, "--backend", "il2cpp", "--pack", str(self.pack_dir), "package"])
        self.assertIn(build.LINUX_ARCH, str(e.exception))
        self.assertIn("dn2cpp", str(e.exception))

    def test_switch_dn2cpp_source_package(self):
        args = ["--arch", "switch-arm64", "--pack", str(self.pack_dir), "--dn2cpp-float-semantics", "mono"]
        sources = {"cpp/generated.cpp": b'#include "generated.h"\n',
                   "cpp/generated.h": b"#pragma once\n", "cpp/invokers.cpp": b"void invoke() {}\n"}

        def transpile(p, a):
            (p.il2cpp_out / "cpp").mkdir(parents=True)
            for name, data in sources.items():
                (p.il2cpp_out / name).write_bytes(data)
            (p.il2cpp_out / "cpp/extra.cpp").write_bytes(b"unrecorded")
            return sorted(sources), []

        with mock.patch.object(build, "WORK", self.dir / "work"), \
             mock.patch.object(build, "toolchain", lambda p, keys: {k: k for k in keys}), \
             mock.patch.object(build, "dn2cpp_transpile", transpile), \
             mock.patch.object(build, "lower_priority"), mock.patch.dict(os.environ):
            a = build.parser().parse_args(args)
            p = build.Paths(a, self.pack)
            self.assertEqual(p.backend, "dn2cpp")
            self.assertEqual(build.stage_toolchain(p, "il2cpp"), ("dn2cpp_transpiler",))
            self._record_link(p, a)
            with mock.patch.object(build, "stage_recover"), mock.patch.object(build, "stage_repair"), \
                 mock.patch.object(build, "stage_link"), mock.patch.object(build, "stage_vpk") as vpk:
                build.main(args)
                vpk.assert_not_called()
            pkg = p.package
            self.assertEqual(pkg.name, "switch-arm64-dn2cpp")
            files = {f.relative_to(pkg).as_posix() for f in pkg.rglob("*") if f.is_file()}
            self.assertEqual(files, set(sources) | {"build-info.json", "radical-manifest.txt", build.PROVENANCE})
            digest = sha("".join(f"{k}\0{sha(v)}\n" for k, v in sorted(sources.items())).encode())
            info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
            self.assertEqual((info["arch"], info["backend"], info["cpp"]), ("switch-arm64", "dn2cpp", digest))
            self.assertNotIn("vita", info)
            self.assertEqual((pkg / "radical-manifest.txt").read_text(encoding="utf-8"),
                             f"cpp {digest}\nbackend dn2cpp\n")
            rec = json.loads((pkg / build.PROVENANCE).read_text(encoding="utf-8"))
            for rel, data in sources.items():
                self.assertEqual(rec["outputs"][rel], sha(data))
            (p.il2cpp_out / "cpp/generated.h").write_bytes(b"changed")
            with self.assertRaisesRegex(SystemExit, "generated.h"):
                build.stage_package(p, a)

    def test_switch_rejects_il2cpp_and_vpk(self):
        args = ["--arch", "switch-arm64", "--pack", str(self.pack_dir)]
        with self.assertRaisesRegex(SystemExit, "switch-arm64.*dn2cpp"):
            build.main(args + ["--backend", "il2cpp"])
        with self.assertRaisesRegex(SystemExit, "vpk.*armv7"):
            build.main(args + ["vpk"])

    def test_linux_dn2cpp_package_manifest_and_provenance(self):
        work = self.dir / "work-linux"
        tc = {
            "engine": "e", "cecil": "c", "driver": "d", "csc": "k",
            "dn2cpp_transpiler": "t", "dn2cpp_runtime": "rt",
        }
        a = type("A", (), {
            "arch": build.LINUX_ARCH, "config": "Release", "backend": None,
            "recovered": [], "game": None, "unity": None, "preserve_list": [],
        })()
        with mock.patch.object(build, "WORK", work), \
             mock.patch.object(build, "toolchain", lambda p, keys: {k: tc[k] for k in keys}):
            p = build.Paths(a, self.pack)
            self.assertTrue(p.linux)
            self.assertEqual(p.backend, "dn2cpp")
            self.assertEqual(p.ga_name, "GameAssembly.so")
            self.assertEqual(p.package.name, "linux-x64-dn2cpp")
            self.assertEqual(build.stage_toolchain(p, "il2cpp"), ("dn2cpp_transpiler", "dn2cpp_runtime"))

            after = self._record_link(p, a)
            (p.il2cpp_out / "build").mkdir(parents=True)
            so_bytes = b"\x7fELF-dn2cpp-linux-x64-gameassembly"
            (p.il2cpp_out / "build" / "GameAssembly.so").write_bytes(so_bytes)
            build.write_record(p, a, "il2cpp", after, build.dn2cpp_pc_outputs(p))

            build.stage_package(p, a)
            pkg = p.package
            self.assertTrue((pkg / "GameAssembly.so").is_file())
            self.assertFalse((pkg / "GameAssembly.dll").exists())
            self.assertFalse((pkg / "baselib.dll").exists())
            manifest_txt = (pkg / "radical-manifest.txt").read_text(encoding="utf-8")
            self.assertEqual(manifest_txt, f"backend dn2cpp\nGameAssembly.so {sha(so_bytes)}\n")
            info = json.loads((pkg / "build-info.json").read_text(encoding="utf-8"))
            self.assertEqual(info["arch"], build.LINUX_ARCH)
            self.assertEqual(info["backend"], "dn2cpp")
            self.assertEqual(info["GameAssembly.so"], sha(so_bytes))
            self.assertNotIn("GameAssembly.dll", info)
            build.check_chain(p, a, "package")

    def test_linux_dn2cpp_refuses_non_linux_host(self):
        work = self.dir / "work-linux-host"
        a = type("A", (), {
            "arch": build.LINUX_ARCH, "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None, "preserve_list": [], "dn2cpp_opt": None,
        })()
        with mock.patch.object(build, "WORK", work), mock.patch.object(sys, "platform", "win32"):
            p = build.Paths(a, self.pack)
            with self.assertRaises(SystemExit) as e:
                build.dn2cpp_build_pc(p, a, after="abc")
            self.assertIn("requires a Linux host", str(e.exception))

    def test_linux_dn2cpp_compile_and_link_flags(self):
        work = self.dir / "work-linux-flags"
        fake_dn2cpp = self.dir / "fake-dn2cpp-linux"
        (fake_dn2cpp / "runtime" / "core").mkdir(parents=True)
        a = type("A", (), {
            "arch": build.LINUX_ARCH, "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None, "preserve_list": [],
            "dn2cpp": str(fake_dn2cpp), "dotnet": "dotnet", "dn2cpp_opt": "-O1",
        })()
        seen_cmds = []

        def fake_transpile(p, _a):
            cpp_dir = p.il2cpp_out / "cpp"
            cpp_dir.mkdir(parents=True, exist_ok=True)
            (cpp_dir / "generated.cpp").write_text("// gen\n", encoding="utf-8")
            return ["cpp/generated.cpp"], []

        def fake_run(cmd, **kw):
            strs = [str(c) for c in cmd]
            seen_cmds.append(strs)
            if "-c" in strs and "-o" in strs:
                obj = Path(strs[strs.index("-o") + 1])
                obj.parent.mkdir(parents=True, exist_ok=True)
                obj.write_bytes(b"obj")
                if "-MF" in strs:
                    dep = Path(strs[strs.index("-MF") + 1])
                    dep.write_text(f"{obj.as_posix()}: \n", encoding="utf-8")
            elif "-shared" in strs and "-o" in strs:
                out = Path(strs[strs.index("-o") + 1])
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(b"\x7fELF-linked")
            return 0

        import objcache
        import vita
        with mock.patch.object(build, "WORK", work), \
             mock.patch.object(sys, "platform", "linux"), \
             mock.patch.object(build, "dn2cpp_transpile", fake_transpile), \
             mock.patch.object(build, "run", fake_run), \
             mock.patch.object(build, "check_chain", return_value="after"), \
             mock.patch.object(build, "write_record", return_value="rec"), \
             mock.patch.object(build, "_pc_cxx_compiler", return_value=("gcc", "g++", "g++|13")), \
             mock.patch.object(build, "_compiler_target_machine", return_value="x86_64-linux-gnu"), \
             mock.patch.object(vita, "dn2cpp_digest", return_value="dig"), \
             mock.patch.object(objcache, "from_settings", return_value=None), \
             mock.patch.dict(os.environ, {"RADICAL_DN2CPP_PCH": "0"}, clear=False):
            p = build.Paths(a, self.pack)
            p.arch_dir.mkdir(parents=True, exist_ok=True)
            build.dn2cpp_build_pc(p, a, after="after")

        cmake_cfg = next(c for c in seen_cmds if c[0] == "cmake" and "-S" in c)
        self.assertIn("-DCMAKE_POSITION_INDEPENDENT_CODE=ON", cmake_cfg)
        self.assertIn("-DDN2CPP_USE_ZLIB=ON", cmake_cfg)
        self.assertIn("dn2cpp_zlib", next(c for c in seen_cmds if "--build" in c))
        self.assertTrue(any("dn2cpp-rt-linux-x64" in x for x in cmake_cfg))

        cc_cmds = [c for c in seen_cmds if "-c" in c]
        self.assertGreaterEqual(len(cc_cmds), 4)
        self.assertTrue(any("dn2cpp_openssl_aes.cpp" in " ".join(c) for c in cc_cmds))
        for c in cc_cmds:
            self.assertIn("-fPIC", c)
            self.assertIn("-DRADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG", c)
            self.assertNotIn("-Wa,-mbig-obj", c)

        link_cmd = next(c for c in seen_cmds if "-shared" in c)
        self.assertIn("-Wl,-z,defs", link_cmd)
        libraries = [Path(arg).name for arg in link_cmd if arg.endswith(".a")]
        self.assertLess(libraries.index("libdn2cpp_runtime.a"), libraries.index("libdn2cpp_zlib.a"))
        self.assertIn("-Wl,--wrap=_Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFlS2_P12Dn2CppStringS0_iiE", link_cmd)
        self.assertIn("-Wl,--wrap=SystemNative_GetCryptographicallySecureRandomBytes", link_cmd)
        self.assertIn("-ldl", link_cmd)
        self.assertNotIn("-lbcrypt", link_cmd)
        self.assertTrue(link_cmd[link_cmd.index("-o") + 1].endswith("GameAssembly.so"))

    def test_linux_dn2cpp_verifies_x86_64_compiler_before_transpile(self):
        work = self.dir / "work-linux-target"
        a = type("A", (), {
            "arch": build.LINUX_ARCH, "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None, "preserve_list": [], "dn2cpp_opt": None,
        })()

        def fake_dumpmachine(output, rc=0):
            return subprocess.CompletedProcess(["gcc", "-dumpmachine"], rc, stdout=output, stderr="")

        for valid in ("x86_64-linux-gnu\n", "x86_64-pc-linux-gnu\n", "x86_64-redhat-linux\n", "x86_64-linux-musl\n"):
            with mock.patch.object(build.subprocess, "run", return_value=fake_dumpmachine(valid)) as run_mock:
                build._verify_linux_x64_compilers("gcc", "g++")
            self.assertEqual(run_mock.call_args_list[0].args[0], ["gcc", "-dumpmachine"])
            self.assertEqual(run_mock.call_args_list[1].args[0], ["g++", "-dumpmachine"])

        bad_cases = [
            ("aarch64-linux-gnu\n", "aarch64-linux-gnu\n", 0, "CC"),
            ("i686-linux-gnu\n", "i686-linux-gnu\n", 0, "CC"),
            ("x86_64-w64-mingw32\n", "x86_64-w64-mingw32\n", 0, "CC"),
            ("x86_64-linux-gnux32\n", "x86_64-linux-gnux32\n", 0, "CC"),
            ("", "", 1, "CC"),
            ("x86_64-linux-gnu\n", "aarch64-linux-gnu\n", 0, "CXX"),
        ]
        for cc_out, cxx_out, rc, expect_label in bad_cases:
            with self.subTest(cc=cc_out.strip(), cxx=cxx_out.strip(), rc=rc):
                transpile_mock = mock.Mock(side_effect=AssertionError("dn2cpp_transpile must not run"))
                outs = {"my-cc": cc_out, "my-cxx": cxx_out}

                def fake_subproc(cmd, **kw):
                    self.assertEqual(cmd[1], "-dumpmachine")
                    return subprocess.CompletedProcess(cmd, rc, stdout=outs[cmd[0]], stderr="")

                with mock.patch.object(build, "WORK", work), \
                     mock.patch.object(sys, "platform", "linux"), \
                     mock.patch.object(build, "_pc_cxx_compiler", return_value=("my-cc", "my-cxx", "id")), \
                     mock.patch.object(build.subprocess, "run", side_effect=fake_subproc), \
                     mock.patch.object(build, "dn2cpp_transpile", transpile_mock):
                    p = build.Paths(a, self.pack)
                    with self.assertRaises(SystemExit) as e:
                        build.dn2cpp_build_pc(p, a, after="abc")
                transpile_mock.assert_not_called()
                msg = str(e.exception)
                self.assertIn(expect_label, msg)
                self.assertIn("x86_64", msg)

    def test_managed_cmd_posix_uses_mono(self):
        with mock.patch.object(build, "_is_windows", return_value=False), \
             mock.patch.object(build.shutil, "which", return_value="/usr/bin/mono"), \
             mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("RADICAL_MONO", None)
            self.assertEqual(build._managed_cmd(Path("RecoveredRepairs.exe"), "closure"),
                             ["/usr/bin/mono", Path("RecoveredRepairs.exe"), "closure"])
            self.assertEqual(build._csc_debug_flag(Path("/usr/bin/mcs")), "-debug+")
            self.assertEqual(build._csc_debug_flag(Path("/usr/bin/csc")), "-debug:portable")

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

    def test_il2cpp_dn2cpp_link_uses_recovered_assemblies_without_unity(self):
        work = self.dir / "work-il2cpp-no-unity"
        tc = {"rewind": "r", "signatures": "s", "engine": "e", "cecil": "c", "driver": "d", "csc": "k"}
        il2cpp_dir = self.dir / "il2cpp-pack"
        il2cpp_dir.mkdir()
        (il2cpp_dir / "game-pack.json").write_text(json.dumps({
            "format": 1,
            "name": "il2cpp-demo",
            "game": {
                "scripting": "il2cpp",
                "binary": "GameAssembly.dll",
                "metadata": "Demo_Data/il2cpp_data/Metadata/global-metadata.dat",
                "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}],
            },
            "assemblies": [{"name": "Game"}],
        }), encoding="utf-8")
        il2cpp_pack = packs.load(il2cpp_dir)
        a = type("A", (), {
            "arch": "x64", "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None,
        })()
        with mock.patch.object(build, "WORK", work), \
             mock.patch.object(build, "toolchain", lambda p, keys: {k: tc[k] for k in keys}):
            p = build.Paths(a, il2cpp_pack)
            asm_dir = p.rewind_out / "assemblies"
            asm_dir.mkdir(parents=True)
            for fname in ("Game.dll", "UnityEngine.CoreModule.dll", "mscorlib.dll"):
                (asm_dir / fname).write_bytes(fname.encode())
            after = build.write_record(
                p, a, "recover", None, [f"assemblies/{f.name}" for f in sorted(asm_dir.glob("*.dll"))],
                extra={"game": {"build": "v1", "binary": "a" * 64, "metadata": "b" * 64}},
            )
            p.il.mkdir(parents=True)
            (p.il / "Game.dll").write_bytes(b"repaired-Game")
            build.write_record(p, a, "repair", after, ["Game.dll"])
            p.exe.parent.mkdir(parents=True, exist_ok=True)
            p.exe.write_bytes(b"fake-exe")
            seen_pool = []

            def fake_run(cmd, out=None, **kw):
                pool_dir = Path(cmd[2])
                seen_pool.extend(sorted(f.name for f in pool_dir.glob("*.dll")))
                Path(out).write_text("Game\nUnityEngine.CoreModule\nmissing mscorlib\n", encoding="utf-8")
                return 0

            with mock.patch.object(build, "run", fake_run):
                build.stage_link(p, a)
            self.assertEqual(seen_pool, ["Game.dll", "UnityEngine.CoreModule.dll"])
            self.assertEqual((p.linked / "Game.dll").read_bytes(), b"repaired-Game")
            self.assertEqual(sorted(f.name for f in p.linked.glob("*.dll")),
                             ["Game.dll", "UnityEngine.CoreModule.dll"])

    def test_pc_reuses_only_matching_generated_sources(self):
        with mock.patch.object(build, "WORK", self.dir):
            out = self.dir / "out"
            out.mkdir()
            cpp = out / "cpp"
            generated = cpp / "generated.cpp"
            p = SimpleNamespace(source_package=False, dn2cpp_source={"pinned": True}, arch_dir=self.dir,
                                il2cpp_out=out, linked=self.dir / "linked", dn2cpp_cli=self.dir / "bin/gen.dll",
                                persistent_calls={"path": self.dir / "calls"}, engine_classes={"path": self.dir / "ids"})
            fw = self.dir / "fw"
            preserve = [{"path": self.dir / "preserve"}]
            inputs = [p.linked / "game.dll", p.dn2cpp_cli, fw / "core.dll", p.persistent_calls["path"],
                      p.engine_classes["path"], preserve[0]["path"]]
            for path in inputs:
                path.parent.mkdir(exist_ok=True)
                path.write_bytes(b"input")
            cmd = ["dotnet", "gen.dll"]
            env = {}

            def generate(*args, **kwargs):
                self.assertEqual(list(cpp.iterdir()), [])
                generated.write_bytes(b"ok")

            def translate(expected):
                with mock.patch.object(build, "run", side_effect=generate) as run:
                    build._generate_cpp(p, cmd, env, fw, preserve)
                self.assertEqual(run.call_count, expected)
                self.assertEqual(generated.read_bytes(), b"ok")

            translate(1)
            (cpp / "generated.h.gch").touch()
            translate(0)
            self.assertFalse((cpp / "generated.h.gch").exists())
            for path in [*inputs, generated, cpp / "generated-extra.cpp", out / "cpp.sha256"]:
                with self.subTest(path=path.name):
                    path.write_bytes(b"other")
                    translate(1)
                    translate(0)
            generated.unlink()
            translate(1)
            cmd.append("--trim-reflection")
            translate(1)
            env["RADICAL_DN2CPP_INVOKERS_PER_UNIT"] = "1024"
            translate(1)
            env["DN2CPP_TIME"] = "1"
            translate(1)
            translate(1)
            env.clear()
            p.source_package = True
            translate(1)
            translate(1)
            p.source_package = False
            p.dn2cpp_source["pinned"] = False
            translate(1)
            translate(1)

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

    def test_keep_ui_toolkit_pack_cli_and_data_wiring(self):
        # Pack manifest accepts boolean keep_ui_toolkit and rejects non-booleans.
        bad_dir = self.dir / "bad-pack"
        bad_dir.mkdir()
        bad_manifest = json.loads((self.pack_dir / "game-pack.json").read_text(encoding="utf-8"))
        bad_manifest["keep_ui_toolkit"] = "yes"
        (bad_dir / "game-pack.json").write_text(json.dumps(bad_manifest), encoding="utf-8")
        with self.assertRaises(packs.PackError):
            packs.load(bad_dir)

        keep_dir = self.dir / "keep-pack"
        keep_dir.mkdir()
        keep_manifest = json.loads((self.pack_dir / "game-pack.json").read_text(encoding="utf-8"))
        keep_manifest["keep_ui_toolkit"] = True
        (keep_dir / "game-pack.json").write_text(json.dumps(keep_manifest), encoding="utf-8")
        keep_pack = packs.load(keep_dir)
        self.assertTrue(keep_pack.keep_ui_toolkit)

        # Verify build.dn2cpp_transpile passes --keep-ui-toolkit for pack flag, CLI flag, and data MonoScript hit.
        import vita
        pinned = {"base": "b" * 40, "patch": "c" * 64, "tree": "d" * 40, "pinned": True}
        fake_dn2cpp = self.dir / "fake-dn2cpp-ui"
        fake_dn2cpp.mkdir()
        for label, pack_obj, cli_flag, data_hit, expect_flag in (
            ("default-off", self.pack, False, None, False),
            ("pack-true", keep_pack, False, None, True),
            ("cli-true", self.pack, True, None, True),
            ("data-monoscript", self.pack, False, ("UnityEngine.UIElements.UIDocument", "UnityEngine.UIElementsModule"), True),
        ):
            with self.subTest(case=label):
                work = self.dir / f"work-ui-{label}"
                a = type("A", (), {
                    "arch": "x64", "config": "Release", "backend": "dn2cpp",
                    "recovered": [], "game": None, "unity": None,
                    "dn2cpp": str(fake_dn2cpp), "dotnet": "dotnet",
                    "preserve_list": [], "dn2cpp_keep_ui_toolkit": cli_flag,
                })()
                seen_cmds = []
                with mock.patch.object(build, "WORK", work):
                    p = build.Paths(a, pack_obj)
                    p.linked.mkdir(parents=True)
                    (p.linked / "Game.dll").write_bytes(b"game")
                    p.dn2cpp_cli = self.dir / f"cli-ui-{label}" / "RadicalDn2Cpp.dll"
                    p.dn2cpp_cli.parent.mkdir(parents=True, exist_ok=True)
                    p.dn2cpp_cli.write_bytes(b"cli")

                    def fake_run(cmd, **kw):
                        seen_cmds.append([str(x) for x in cmd])
                        if "build" in cmd:
                            return 0
                        (p.il2cpp_out / "cpp").mkdir(parents=True, exist_ok=True)
                        (p.il2cpp_out / "cpp" / "generated.cpp").write_text("// gen\n", encoding="utf-8")
                        return 0

                    with mock.patch.object(build, "run", fake_run), \
                         mock.patch.object(build, "_data_ui_toolkit_hit", return_value=data_hit), \
                         mock.patch.object(vita, "dn2cpp_source", return_value=pinned), \
                         mock.patch.object(build, "dotnet_framework_dir", return_value=Path("11.0.0")):
                        build.dn2cpp_transpile(p, a)
                transpile_cmd = seen_cmds[-1]
                self.assertEqual("--keep-ui-toolkit" in transpile_cmd, expect_flag, transpile_cmd)

    def test_dn2cpp_root_assembly_selection(self):
        def make_pack(specs):
            p = packs.Pack()
            for name, repl_mode in specs:
                repl = None
                if repl_mode == "new":
                    repl = packs.Replacement([], ["mscorlib.dll"], [], new_assembly=True)
                elif repl_mode == "replace":
                    repl = packs.Replacement([], ["mscorlib.dll"], [], new_assembly=False)
                p.assemblies.append(packs.Assembly(name, None, [], [], [], repl))
            return p

        # Prefers Assembly-CSharp over preceding new_assembly / replacement shims, preserving pack casing.
        self.assertEqual(
            build._dn2cpp_root_assembly(make_pack([("CompatShim", "new"), ("Assembly-CSharp", None)])),
            "Assembly-CSharp",
        )
        self.assertEqual(
            build._dn2cpp_root_assembly(make_pack([("CompatShim", "new"), ("StoreStub", "replace"), ("assembly-csharp", None)])),
            "assembly-csharp",
        )
        # Without Assembly-CSharp, picks first non-replacement assembly (skipping new_assembly and replacement shims).
        self.assertEqual(
            build._dn2cpp_root_assembly(make_pack([("CompatShim", "new"), ("StoreStub", "replace"), ("MainGame", None), ("Extra", None)])),
            "MainGame",
        )
        # If every assembly has a replacement, picks first non-new_assembly.
        self.assertEqual(
            build._dn2cpp_root_assembly(make_pack([("CompatShim", "new"), ("ReplacedMain", "replace")])),
            "ReplacedMain",
        )
        # If every assembly is new_assembly, falls back to the first entry.
        self.assertEqual(
            build._dn2cpp_root_assembly(make_pack([("CompatA", "new"), ("CompatB", "new")])),
            "CompatA",
        )

        # Verify dn2cpp_transpile passes Assembly-CSharp as primary input, CompatShim via -r, and all pack
        # assemblies via --root-assembly.
        pack_dir = self.dir / "root-asm-pack"
        pack_dir.mkdir()
        shim_cs = pack_dir / "CompatShim.cs"
        shim_cs.write_text("public static class CompatShim {}\n", encoding="utf-8")
        (pack_dir / "game-pack.json").write_text(json.dumps({
            "format": 1,
            "name": "root-asm-demo",
            "game": {
                "scripting": "mono",
                "managed_dir": "Demo_Data/Managed",
                "builds": [{"name": "v1", "files": {
                    "Demo_Data/Managed/Assembly-CSharp.dll": sha(b"game"),
                }}],
            },
            "assemblies": [
                {
                    "name": "CompatShim",
                    "replacement": {
                        "sources": ["CompatShim.cs"],
                        "references": ["mscorlib.dll"],
                        "new_assembly": True,
                    },
                },
                {"name": "Assembly-CSharp"},
            ],
        }), encoding="utf-8")
        root_pack = packs.load(pack_dir)
        fake_dn2cpp = self.dir / "fake-dn2cpp-root-asm"
        fake_dn2cpp.mkdir()
        work = self.dir / "work-root-asm"
        a = type("A", (), {
            "arch": "x64", "config": "Release", "backend": "dn2cpp",
            "recovered": [], "game": None, "unity": None,
            "dn2cpp": str(fake_dn2cpp), "dotnet": "dotnet",
            "preserve_list": [],
        })()
        seen_cmds = []
        with mock.patch.object(build, "WORK", work):
            p = build.Paths(a, root_pack)
            p.linked.mkdir(parents=True)
            for fname in ("CompatShim.dll", "Assembly-CSharp.dll", "UnityEngine.CoreModule.dll"):
                (p.linked / fname).write_bytes(fname.encode())
            p.dn2cpp_cli = self.dir / "cli-root-asm" / "RadicalDn2Cpp.dll"
            p.dn2cpp_cli.parent.mkdir(parents=True, exist_ok=True)
            p.dn2cpp_cli.write_bytes(b"cli")

            def fake_run(cmd, **kw):
                seen_cmds.append([str(x) for x in cmd])
                if "build" in cmd:
                    return 0
                (p.il2cpp_out / "cpp").mkdir(parents=True, exist_ok=True)
                (p.il2cpp_out / "cpp" / "generated.cpp").write_text("// gen\n", encoding="utf-8")
                return 0

            pinned = {"base": "b" * 40, "patch": "c" * 64, "tree": "d" * 40, "pinned": True}
            with mock.patch.object(build, "run", fake_run), \
                 mock.patch.object(vita, "dn2cpp_source", return_value=pinned), \
                 mock.patch.object(build, "dotnet_framework_dir", return_value=Path("11.0.0")):
                build.dn2cpp_transpile(p, a)
        transpile_cmd = seen_cmds[-1]
        cli_idx = transpile_cmd.index(str(p.dn2cpp_cli))
        self.assertEqual(Path(transpile_cmd[cli_idx + 1]), p.linked / "Assembly-CSharp.dll")
        ref_names = [Path(transpile_cmd[i + 1]).name for i, tok in enumerate(transpile_cmd) if tok == "-r"]
        self.assertEqual(ref_names, ["CompatShim.dll", "UnityEngine.CoreModule.dll"])
        root_asms = [transpile_cmd[i + 1] for i, tok in enumerate(transpile_cmd) if tok == "--root-assembly"]
        self.assertEqual(root_asms, ["CompatShim", "Assembly-CSharp"])


class RadicalBackendRooting(unittest.TestCase):
    """End-to-end transpiler test for RadicalBackend multi-assembly rooting, Unity messages,
    UnityEngine.UI MonoBehaviours, ISerializationCallbackReceiver, StateMachineBehaviour,
    PlayableBehaviour/PlayableAsset, [RuntimeInitializeOnLoadMethod], and --preserve-list."""

    _staged_dn2cpp = None

    @staticmethod
    def _rmtree(path):
        def _clear_ro(func, p, _exc):
            os.chmod(p, stat.S_IWRITE)
            func(p)

        if sys.version_info >= (3, 12):
            shutil.rmtree(path, onexc=_clear_ro)
        else:
            shutil.rmtree(path, onerror=_clear_ro)

    @classmethod
    def tearDownClass(cls):
        if cls._staged_dn2cpp is not None:
            cls._rmtree(cls._staged_dn2cpp)
            cls._staged_dn2cpp = None
        super().tearDownClass()

    def _find_dn2cpp_and_dotnet(self):
        a = type("A", (), {"arch": "x64", "config": "Release", "backend": "dn2cpp", "dn2cpp": None, "dotnet": None})()
        p = build.Paths(a, None)
        dn2cpp_root = p.dn2cpp
        if not dn2cpp_root or not p.dotnet:
            return dn2cpp_root, p.dotnet, p.dn2cpp_project, p.dn2cpp_cli
        if os.environ.get("RADICAL_DN2CPP_UNPINNED") != "1":
            try:
                vita.dn2cpp_source(dn2cpp_root, allow_unpinned=False)
            except vita.Failed:
                # work/dn2cpp is stale or unpatched relative to this branch's dn2cpp-radical.patch.
                # Stage a clean temporary checkout at DN2CPP_BASE + DN2CPP_PATCH so the tests always
                # exercise the current branch's patch without mutating the shared checkout.
                if self.__class__._staged_dn2cpp is None:
                    has_base = subprocess.run(
                        ["git", "-C", str(dn2cpp_root), "cat-file", "-e", f"{vita.DN2CPP_BASE}^{{commit}}"],
                        capture_output=True, text=True, timeout=30,
                    )
                    if has_base.returncode != 0:
                        self.skipTest(
                            f"local dn2cpp checkout ({dn2cpp_root}) does not contain pinned base {vita.DN2CPP_BASE}"
                        )
                    tmp = Path(tempfile.mkdtemp(prefix="radical-dn2cpp-test-"))
                    try:
                        subprocess.run(
                            ["git", "clone", "--quiet", "--no-checkout", str(dn2cpp_root), str(tmp)],
                            check=True, capture_output=True, text=True, timeout=60,
                        )
                        subprocess.run(
                            ["git", "-C", str(tmp), "checkout", "--quiet", vita.DN2CPP_BASE],
                            check=True, capture_output=True, text=True, timeout=60,
                        )
                        subprocess.run(
                            ["git", "-C", str(tmp), "apply", str(vita.DN2CPP_PATCH)],
                            check=True, capture_output=True, text=True, timeout=60,
                        )
                    except (OSError, subprocess.CalledProcessError):
                        self._rmtree(tmp)
                        raise
                    self.__class__._staged_dn2cpp = tmp
                dn2cpp_root = self.__class__._staged_dn2cpp
        return dn2cpp_root, p.dotnet, p.dn2cpp_project, p.dn2cpp_cli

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
    public class Object { public IntPtr m_CachedPtr; }
    public class MetadataLeaf : MetadataParent {}
    public class MetadataParent : Object {}
    public class OpaqueWrapper : Object {}
    public class OpaqueLeaf : OpaqueWrapper {}
    public class TrimmedBase : Object {}
    public class TrimmedMiddle : PlayerLoop.KeptParent {}
    namespace PlayerLoop {
        public class DirectLeaf : TrimmedBase {}
        public class IndirectLeaf : TrimmedMiddle {}
        public class KeptParent : Object {}
    }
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
        void OnParticleCollision(UnityEngine.Object other) { Hits += 512; }
        void OnParticleTrigger() { Hits += 1024; }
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
    public class ProbeException : System.Exception {
        public System.Action<System.Runtime.Serialization.SerializationInfo,
                             System.Runtime.Serialization.StreamingContext> Capture() {
            return base.GetObjectData;
        }
    }
    public class Entry : MonoBehaviour {
        public System.Delegate Callback;
        public System.Type WrapperType;
        void Awake() { WrapperType = typeof(OpaqueWrapper); Callback = new ProbeException().Capture(); }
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
        # Unreferenced wrappers need the parent chain and storage for inherited fields.
        parent = re.search(r'Dn2CppTypeInfo (_rad_sti_\w+) = \{ "UnityEngine.MetadataParent", &ti_UnityEngine_Object \};', gen_text)
        self.assertIsNotNone(parent)
        self.assertIn(f'{{ "UnityEngine.MetadataLeaf", &{parent.group(1)} }};', gen_text)
        self.assertRegex(gen_text, r'"MetadataLeaf", "UnityEngine.MetadataLeaf", [^\n]*\n[^\n]*\n'
                                   r'\s*static_cast<int32_t>\(sizeof\(t_UnityEngine_Object\)\)')
        self.assertIn('&ti_UnityEngine_OpaqueWrapper', gen_text)
        for name in ("OpaqueWrapper", "OpaqueLeaf"):
            self.assertRegex(gen_text, rf'"{name}", "UnityEngine\.{name}", [^\n]*\n[^\n]*\n'
                                       r'\s*static_cast<int32_t>\(sizeof\(t_UnityEngine_Object\)\)')
        # The method's receiver can be more specific than its type as a regular argument.
        receiver = re.search(r"\bException_GetObjectData_m\d+\(reinterpret_cast<([^>]+)>\(_self\)", gen_text)
        self.assertIsNotNone(receiver, "no invoker for the receiver probe")
        self.assertEqual(receiver.group(1), "t_System_Exception*")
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
            '"OnParticleCollision"',
            '"OnParticleTrigger"',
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
                # Verify the method row has an invoker (a thunk, or the body itself for direct_void0), not nullptr
                matched_lines = [ln for ln in gen_text.splitlines() if must_emit in ln and row_invoker(ln)]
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
        dead_inv = [ln for ln in gen_text.splitlines() if '"UnpreservedDead"' in ln and row_invoker(ln)]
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
        # Trimmed bases must be skipped in both the type info and class descriptor.
        for name in ("TrimmedBase", "TrimmedMiddle"):
            self.assertNotIn(f'"UnityEngine.{name}"', gen_text2)
        def check_parent(name, parent):
            full = f"UnityEngine.PlayerLoop.{name}"
            stub = re.search(r'Dn2CppTypeInfo (_rad_sti_\w+) = \{ "' + re.escape(full)
                             + r'", &' + parent + r' \};', gen_text2)
            self.assertIsNotNone(stub, full)
            self.assertRegex(gen_text2, rf'"{name}", "{re.escape(full)}", [^\n]*\n\s*&{parent},')
            return stub

        check_parent("DirectLeaf", "ti_UnityEngine_Object")
        kept = check_parent("KeptParent", "ti_UnityEngine_Object")
        child = check_parent("IndirectLeaf", kept.group(1))
        self.assertLess(kept.start(), child.start())
        dead_inv2 = [ln for ln in gen_text2.splitlines() if '"UnpreservedDead"' in ln and row_invoker(ln)]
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
        # Bodies are inline in generated.h; the method table names each kept overload's body or its invoker's.
        self.assertEqual(len(set(re.findall(r"(?<![A-Za-z0-9_])Selectable_Select_m[0-9]+\b", gen_text2))), 2,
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
                    invokable = any(row_invoker(ln) for ln in rows)
                    self.assertEqual(invokable, want, f"Box<{arg}>..ctor row has an invoker: {invokable}")

    def test_trim_unused_engine_roots_and_state_machines(self):
        """Tests UI Toolkit auto-strip / opt-out / unreadable-DLL fallback, HasRuntimeDispatchInterface filtering,
        persistent-call arg_types CachedInvokableCall<T> rooting, and struct/state-machine method trimming."""
        if not CSC.is_file():
            self.skipTest("csc.exe not available")
        dn2cpp_root, dotnet_exe, proj, cli_dll = self._find_dn2cpp_and_dotnet()
        if not dn2cpp_root or not dotnet_exe:
            self.skipTest("dn2cpp checkout or .NET 11 dotnet not available")

        d = fresh("radical-backend-trim-roots")
        ue_core_cs = d / "UnityEngine.CoreModule.cs"
        ue_core_cs.write_text(
            """using System;
namespace UnityEngine {
    public class Object {}
    public class Component : Object {}
    public class Behaviour : Component {}
    public class MonoBehaviour : Behaviour {}
    public class ScriptableObject : Object {}
    public interface ISerializationCallbackReceiver {
        void OnBeforeSerialize();
        void OnAfterDeserialize();
    }
    public interface ICanvasRaycastFilter { bool IsRaycastLocationValid(int x); }
    public sealed class CanvasGroup : Behaviour, ICanvasRaycastFilter {
        public bool IsRaycastLocationValid(int x) { return x > 0; }
    }
    public sealed class NonDispatchAsset : ScriptableObject, ISerializationCallbackReceiver, IDisposable {
        public void OnBeforeSerialize() {}
        public void OnAfterDeserialize() {}
        public void Dispose() {}
    }
    public sealed class DisposableOnlyAsset : ScriptableObject, IDisposable {
        public void Dispose() {}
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
    public class PlayableAsset : UnityEngine.ScriptableObject {}
}
""",
            encoding="utf-8",
        )
        ue_core_dll = csc(d / "UnityEngine.CoreModule.dll", ue_core_cs)

        # Engine module outside s_unityEngineCoreClasses/s_engineLookupClasses with an Object-arg setter.
        ue_dir_cs = d / "UnityEngine.DirectorModule.cs"
        ue_dir_cs.write_text(
            """namespace UnityEngine.Playables {
    public class PlayableDirector : UnityEngine.Behaviour {
        public PlayableAsset Current;
        public void set_playableAsset(PlayableAsset asset) { Current = asset; }
    }
}
""",
            encoding="utf-8",
        )
        ue_dir_dll = csc(d / "UnityEngine.DirectorModule.dll", ue_dir_cs, f"-r:{ue_core_dll}")

        ue_uie_cs = d / "UnityEngine.UIElementsModule.cs"
        ue_uie_cs.write_text(
            """namespace UnityEngine.UIElements {
    public class VisualElement {}
    public class UIDocument : UnityEngine.MonoBehaviour {
        public VisualElement Root;
        void OnEnable() { Root = new VisualElement(); }
    }
}
""",
            encoding="utf-8",
        )
        ue_uie_dll = csc(d / "UnityEngine.UIElementsModule.dll", ue_uie_cs, f"-r:{ue_core_dll}")

        ue_ui_cs = d / "UnityEngine.UI.cs"
        ue_ui_cs.write_text(
            """namespace UnityEngine.UIElements {
    public class UIToolkitInteroperabilityBridge : UnityEngine.MonoBehaviour {
        public VisualElement Elem;
        void Awake() { Elem = new VisualElement(); }
    }
}
namespace UnityEngine.UI {
    public class Graphic : UnityEngine.MonoBehaviour {
        void Awake() {}
    }
}
""",
            encoding="utf-8",
        )
        ue_ui_dll = csc(d / "UnityEngine.UI.dll", ue_ui_cs, f"-r:{ue_core_dll}", f"-r:{ue_uie_dll}")

        game_no_ui_cs = d / "GameNoUi.cs"
        game_no_ui_cs.write_text(
            """using System;
using System.Collections;
using UnityEngine;
namespace Game {
    public struct CoroutineStruct : IEnumerator {
        int _step;
        public bool MoveNext() { _step++; return _step < 2; }
        public object Current { get { return _step; } }
        public void Reset() { _step = 0; }
        public int HelperMethod() { return _step + 9; }
    }
    public class FallbackProbeAsset : UnityEngine.Object {}
    public class Runner : MonoBehaviour {
        public static ICanvasRaycastFilter Filter;
        public static int Value;
        public void TakeProbe(FallbackProbeAsset asset) {}
        public IEnumerator Routine() {
            int captured = 5;
            Func<int> fn = () => captured + 1;
            Value = fn();
            yield return null;
            Value += 2;
        }
        void Update() {
            var s = new CoroutineStruct();
            if (s.MoveNext()) Value += s.HelperMethod();
            var e = Routine();
            if (e.MoveNext()) Value += 1;
            if (Filter != null && Filter.IsRaycastLocationValid(1)) Value += 1;
        }
    }
}
""",
            encoding="utf-8",
        )
        game_no_ui_dll = csc(d / "GameNoUi.dll", game_no_ui_cs, f"-r:{ue_core_dll}", f"-r:{ue_ui_dll}")

        game_with_ui_cs = d / "GameWithUi.cs"
        game_with_ui_cs.write_text(
            """using UnityEngine;
using UnityEngine.UIElements;
namespace Game {
    public class UiUser : MonoBehaviour {
        public UIDocument Doc;
        void Awake() { Doc = null; }
    }
}
""",
            encoding="utf-8",
        )
        game_with_ui_dll = csc(d / "GameWithUi.dll", game_with_ui_cs, f"-r:{ue_core_dll}", f"-r:{ue_uie_dll}", f"-r:{ue_ui_dll}")

        bad_dll = d / "CorruptPlugin.dll"
        bad_dll.write_bytes(b"not a valid PE file")

        pc_tsv = d / "persistent-calls.tsv"
        pc_tsv.write_text(
            "# assembly\ttype\tmethod\tmodes\targ_types\n"
            "UnityEngine.DirectorModule\tUnityEngine.Playables.PlayableDirector\tset_playableAsset\tObject\tUnityEngine.Playables.PlayableAsset, UnityEngine.CoreModule\n",
            encoding="utf-8",
        )
        empty_pc_tsv = d / "empty-persistent-calls.tsv"
        empty_pc_tsv.write_text("# assembly\ttype\tmethod\tmodes\targ_types\n", encoding="utf-8")
        legacy_4col_tsv = d / "legacy-4col-persistent-calls.tsv"
        legacy_4col_tsv.write_text(
            "# assembly\ttype\tmethod\tmodes\n"
            "UnityEngine.DirectorModule\tUnityEngine.Playables.PlayableDirector\tset_playableAsset\tObject\n",
            encoding="utf-8",
        )

        clean_env = {k: v for k, v in os.environ.items()
                     if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
        r_build = subprocess.run(
            [str(dotnet_exe), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp_root}"],
            env=clean_env, capture_output=True, text=True, timeout=180,
        )
        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)
        fw_dir = build.dotnet_framework_dir(dotnet_exe, target_major=build._dn2cpp_target_major(proj))

        def run_transpile(name, main_dll, extra_args):
            out = d / name
            out.mkdir()
            cmd = [
                str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll), str(main_dll),
                "-r", str(ue_core_dll), "-r", str(ue_dir_dll), "-r", str(ue_uie_dll), "-r", str(ue_ui_dll),
                "--auto-ref", "--no-ildiet", "--trim-reflection", "-o", str(out),
            ] + extra_args
            r = subprocess.run(cmd, env=clean_env, capture_output=True, text=True, timeout=180)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore") for f in sorted(out.glob("generated*.cpp")))
            return r, gen, out

        # 1. No UIElements ref -> UI Toolkit stripped & logged; HasRuntimeDispatchInterface skips NonDispatchAsset;
        #    persistent-calls arg_types roots CachedInvokableCall<PlayableAsset>; struct & iterator methods trimmed.
        r1, gen1, out1 = run_transpile("cpp-strip", game_no_ui_dll, ["--persistent-calls", str(pc_tsv)])
        self.assertIn("ui toolkit: stripping unused UnityEngine.UIElements interop", r1.stderr)
        self.assertNotIn("UIToolkitInteroperabilityBridge", gen1)
        self.assertRegex(gen1, r"CanvasGroup_IsRaycastLocationValid_m[0-9]+")
        self.assertNotIn("NonDispatchAsset_Dispose_m", gen1)
        self.assertNotIn("ti_UnityEngine_DisposableOnlyAsset", gen1)
        # CachedInvokableCall<PlayableAsset> instantiated from persistent-calls column 5, while fallback
        # ParameterScan is suppressed when the TSV is populated (FallbackProbeAsset not instantiated).
        self.assertIn("ti_UnityEngine_Events_CachedInvokableCall_UnityEngine_Playables_PlayableAsset", gen1)
        self.assertNotIn("ti_UnityEngine_Events_CachedInvokableCall_Game_FallbackProbeAsset", gen1)
        self.assertIn('<type fullname="UnityEngine.Playables.PlayableAsset" preserve="nothing" />',
                      (out1 / "persistent-calls.link.xml").read_text(encoding="utf-8"))

        # Struct implementing IEnumerator keeps MoveNext and get_Current in _rad_methods_*, trims HelperMethod/Reset.
        m_struct = re.search(r"RadicalClassDesc _rad_cls_([0-9a-f]+(?:_\d+)?) = \{\s*&ti_Game_CoroutineStruct,", gen1)
        self.assertIsNotNone(m_struct, "CoroutineStruct missing from RadicalClassDesc")
        m_struct_tbl = re.search(rf"static const RadicalMethodDesc _rad_methods_{m_struct.group(1)}\[\] = \{{(.*?)\n\}};", gen1, re.S)
        self.assertIsNotNone(m_struct_tbl, "CoroutineStruct has no _rad_methods_ table")
        self.assertIn('"MoveNext"', m_struct_tbl.group(1))
        self.assertIn('"get_Current"', m_struct_tbl.group(1))
        self.assertNotIn('"HelperMethod"', m_struct_tbl.group(1))
        self.assertNotIn('"Reset"', m_struct_tbl.group(1))

        # Compiler-generated iterator class (<Routine>d__*) keeps MoveNext/get_Current, trims Reset/Dispose.
        m_iter = re.search(r"RadicalClassDesc _rad_cls_([0-9a-f]+(?:_\d+)?) = \{\s*&ti_Game_Runner__Routine_d__\d+,", gen1)
        self.assertIsNotNone(m_iter, "Iterator state machine missing from RadicalClassDesc")
        m_iter_tbl = re.search(rf"static const RadicalMethodDesc _rad_methods_{m_iter.group(1)}\[\] = \{{(.*?)\n\}};", gen1, re.S)
        self.assertIsNotNone(m_iter_tbl, "Iterator state machine has no _rad_methods_ table")
        self.assertIn('"MoveNext"', m_iter_tbl.group(1))
        self.assertIn('get_Current"', m_iter_tbl.group(1))
        self.assertNotIn('Reset"', m_iter_tbl.group(1))

        # 2. Explicit --keep-ui-toolkit keeps UI Toolkit and does not print the strip line.
        r2, gen2, _ = run_transpile("cpp-keep-flag", game_no_ui_dll, ["--keep-ui-toolkit"])
        self.assertNotIn("ui toolkit: stripping", r2.stderr)
        self.assertIn("UIToolkitInteroperabilityBridge", gen2)

        # 3. Game assembly referencing UnityEngine.UIElementsModule keeps UI Toolkit automatically.
        r3, gen3, _ = run_transpile("cpp-game-uses-ui", game_with_ui_dll, [])
        self.assertNotIn("ui toolkit: stripping", r3.stderr)
        self.assertIn("UIToolkitInteroperabilityBridge", gen3)

        # 4. Unreadable reference assembly logs a warning and keeps UI Toolkit (does not silently strip).
        out4 = d / "cpp-bad-ref"
        out4.mkdir()
        r4 = subprocess.run([
            str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll), str(game_no_ui_dll),
            "-r", str(ue_core_dll), "-r", str(ue_dir_dll), "-r", str(ue_uie_dll), "-r", str(ue_ui_dll),
            "-r", str(bad_dll), "--auto-ref", "--no-ildiet", "--trim-reflection", "-o", str(out4),
        ], env=clean_env, capture_output=True, text=True, timeout=180)
        self.assertIn("could not inspect", r4.stderr)
        self.assertIn("keeping UI Toolkit", r4.stderr)
        self.assertNotIn("ui toolkit: stripping", r4.stderr)

        # 5. Empty --persistent-calls TSV (header only, 0 rows) must NOT suppress fallback ParameterScan.
        _r5, gen5, out5 = run_transpile("cpp-empty-tsv", game_no_ui_dll, ["--persistent-calls", str(empty_pc_tsv)])
        self.assertFalse((out5 / "persistent-calls.link.xml").exists())
        self.assertIn("ti_UnityEngine_Events_CachedInvokableCall_Game_FallbackProbeAsset", gen5)

        # 6. Legacy 4-column TSV with an Object-mode row (no column 5) also falls back to ParameterScan.
        _r6, gen6, _out6 = run_transpile("cpp-legacy-4col-tsv", game_no_ui_dll, ["--persistent-calls", str(legacy_4col_tsv)])
        self.assertIn("ti_UnityEngine_Events_CachedInvokableCall_Game_FallbackProbeAsset", gen6)

    def test_trim_reflection_metadata_and_chunked_md_ptr_pool(self):
        """Under --trim-reflection:
        - a UnityEngine.Object-derived class in a non-app assembly keeps reflection metadata (for GetMethod),
          a non-UnityEngine.Object class in a non-app assembly matched by --preserve-list also keeps reflection
          metadata, while an unpreserved plain non-UnityEngine.Object class in that same assembly is stripped;
        - int[]'s synthetic generic interfaces (IList<int>, IEnumerable<int>, ...) are marked
          DN2CPP_TF_METADATA_STRIPPED so GetMethods() throws PlatformNotSupportedException rather than returning empty;
        - metadata blocks share per-chunk md_ptr_<N> pointer pools instead of emitting one pool per block;
        - per-interface itfmethods_ tables are omitted."""
        if not CSC.is_file():
            self.skipTest("csc.exe not available")
        dn2cpp_root, dotnet_exe, proj, cli_dll = self._find_dn2cpp_and_dotnet()
        if not dn2cpp_root or not dotnet_exe:
            self.skipTest("dn2cpp checkout or .NET 11 dotnet not available")

        d = fresh("radical-backend-trim-refl")
        ue_core_cs = d / "UnityEngine.CoreModule.cs"
        ue_core_cs.write_text(
            """namespace UnityEngine {
    public class Object {}
    public class Component : Object {}
    public class Behaviour : Component {}
    public class MonoBehaviour : Behaviour {}
}
""",
            encoding="utf-8",
        )
        ue_core_dll = csc(d / "UnityEngine.CoreModule.dll", ue_core_cs)

        plugin_cs = d / "PluginAsm.cs"
        plugin_cs.write_text(
            """using System;
using UnityEngine;
namespace PluginAsm {
    // Plain [Serializable] class referenced only as a serialized field (not typeof/new'd):
    // must be DN2CPP_TF_METADATA_STRIPPED under --trim-reflection.
    [Serializable]
    public class PlainData {
        public int Value;
    }
    // Non-UnityEngine.Object class in a non-app assembly explicitly matched by --preserve-list:
    // KeepReflectionMetadata must retain its reflection tables under --trim-reflection.
    [Serializable]
    public class PreservedData {
        public int Value;
        public int Ping(int x) { return x + 2; }
    }
    // UnityEngine.Object subclass in a non-app assembly, never typeof'd or new'd in IL
    // (created by the scene loader at run time): KeepReflectionMetadata must retain its
    // reflection tables so runtime GetMethod("Ping") succeeds.
    public class ExtraBehaviour : MonoBehaviour {
        public PlainData Data;
        public PreservedData Preserved;
        public static int Sink;
        void Awake() { Sink = Ping(1); }
        public int Ping(int x) { return x + 1; }
    }
}
""",
            encoding="utf-8",
        )
        plugin_dll = csc(d / "PluginAsm.dll", plugin_cs, f"-r:{ue_core_dll}")

        app_cs = d / "AppMain.cs"
        app_cs.write_text(
            """using System;
using UnityEngine;
namespace AppMain {
    public class Driver : MonoBehaviour {
        public static int Sink;
        public static Type[] ArrItfs;
        public static object Target;
        void Awake() {
            int[] arr = new int[] { 1, 2, 3 };
            ArrItfs = typeof(int[]).GetInterfaces();
            Sink = arr.Length + (Target != null && Target.GetType().GetMethod("Ping") != null ? 1 : 0);
        }
    }
}
""",
            encoding="utf-8",
        )
        app_dll = csc(d / "AppMain.dll", app_cs, f"-r:{ue_core_dll}", f"-r:{plugin_dll}")

        preserve_file = d / "preserve.txt"
        preserve_file.write_text(
            "[PluginAsm] PluginAsm.PreservedData\n"
            "[OtherAsm] PluginAsm.PlainData\n",
            encoding="utf-8",
        )

        clean_env = {k: v for k, v in os.environ.items()
                     if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
        r_build = subprocess.run(
            [str(dotnet_exe), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp_root}"],
            env=clean_env, capture_output=True, text=True, timeout=180,
        )
        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)
        fw_dir = build.dotnet_framework_dir(dotnet_exe, target_major=build._dn2cpp_target_major(proj))

        out = d / "cpp"
        out.mkdir()
        cmd = [
            str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll), str(app_dll),
            "-r", str(ue_core_dll), "-r", str(plugin_dll),
            "--auto-ref", "--no-ildiet", "--trim-reflection",
            "--preserve-list", str(preserve_file),
            "-o", str(out),
        ]
        r = subprocess.run(cmd, env=clean_env, capture_output=True, text=True, timeout=180)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore") for f in sorted(out.glob("generated*.cpp")))

        def ti_line(cpp_name):
            rows = [ln for ln in gen.splitlines() if ln.startswith(f"const Dn2CppTypeInfo ti_{cpp_name} = ")]
            self.assertEqual(len(rows), 1, f"expected 1 TypeInfo for {cpp_name}, got {len(rows)}")
            return rows[0]

        # 1. Non-app UnityEngine.Object subclass and --preserve-list matched non-Object class keep reflection
        #    metadata; unpreserved plain class (including with a non-matching assembly filter) stays stripped.
        extra_ti = ti_line("PluginAsm_ExtraBehaviour")
        self.assertNotIn("DN2CPP_TF_METADATA_STRIPPED", extra_ti)
        self.assertIn("methtab_PluginAsm_ExtraBehaviour", gen)
        preserved_ti = ti_line("PluginAsm_PreservedData")
        self.assertNotIn("DN2CPP_TF_METADATA_STRIPPED", preserved_ti)
        self.assertIn("methtab_PluginAsm_PreservedData", gen)
        self.assertIn("DN2CPP_TF_METADATA_STRIPPED", ti_line("PluginAsm_PlainData"))

        # 2. Synthetic generic interface on int[] carries DN2CPP_TF_METADATA_STRIPPED (GetMethods throws PNSE).
        ilist_ti = ti_line("System_Collections_Generic_IList_Int32")
        self.assertIn("DN2CPP_TF_METADATA_STRIPPED", ilist_ti)

        # 3. Per-chunk md_ptr_<N> pool: multiple metadata blocks share the same md_ptr_<N> symbol.
        blocks_m = re.search(r"dn2cpp_metadata_blocks\[\] = \{(.*?)\n\};", gen, re.S)
        self.assertIsNotNone(blocks_m, "dn2cpp_metadata_blocks[] not found")
        ptr_syms = re.findall(r"\bmd_ptr_\d+\b", blocks_m.group(1))
        self.assertGreater(len(ptr_syms), len(set(ptr_syms)),
                           f"expected per-chunk md_ptr sharing, got {len(ptr_syms)} refs to {len(set(ptr_syms))} pools")

        # 4. Per-interface itfmethods_ tables omitted under --trim-reflection.
        self.assertNotIn("itfmethods_", gen)

        # 5. Upstream binary-searches for the start of the array tail in each index.
        info_m = re.search(
            r"const Dn2CppTypeRegistryInfo dn2cpp_type_registry_info = \{ (\d+), \d+, [^,]+, [^,]+, [^,]+, "
            r"[^,]+, (\d+) \};",
            gen,
        )
        self.assertIsNotNone(info_m, "dn2cpp_type_registry_info not found")
        reg_count, id_count = map(int, info_m.groups())
        reg_m = re.search(r"const Dn2CppTypeRegEntry dn2cpp_type_registry\[\] = \{ (.*?) \};", gen)
        self.assertIsNotNone(reg_m, "dn2cpp_type_registry[] not found")
        handles = re.findall(r"\{ [^{},]+, \d+u, (&[A-Za-z0-9_]+) \}", reg_m.group(1))
        self.assertEqual(len(handles), reg_count)
        id_handles = []
        if id_count > 0:
            id_m = re.search(r"static const Dn2CppTypeInfo\* const dn2cpp_type_identity_index\[\] = \{ (.*?) \};", gen)
            self.assertIsNotNone(id_m, "dn2cpp_type_identity_index[] not found")
            id_handles = re.findall(r"&[A-Za-z0-9_]+", id_m.group(1))
            self.assertEqual(len(id_handles), id_count)
        arrays = ("&ti_arr_", "&ti_md_")
        self.assertTrue(any(h.startswith(arrays) for h in handles + id_handles))
        self.assertTrue(any(not h.startswith(arrays) for h in handles))
        for label, rows in (("registry", handles), ("identity index", id_handles)):
            is_array = [h.startswith(arrays) for h in rows]
            self.assertEqual(is_array, sorted(is_array), f"non-array after array in {label}")

    def test_persistent_calls_icall_reflection_invokers(self):
        """A backend-lowered Unity icall or Mathf intrinsic preserved by --persistent-calls
        (e.g. UnityEngine.GameObject.SetActive(bool), inherited Behaviour.set_enabled(bool),
        virtual icalls, struct/out-param icalls) gets a synthesized callable body and a non-null
        reflection fnPtr + invoker under --trim-reflection, while unpreserved icalls do not."""
        if not CSC.is_file():
            self.skipTest("csc.exe not available")
        dn2cpp_root, dotnet_exe, proj, cli_dll = self._find_dn2cpp_and_dotnet()
        if not dn2cpp_root or not dotnet_exe:
            self.skipTest("dn2cpp checkout or .NET 11 dotnet not available")

        d = fresh("radical-backend-icall-refl")
        ue_core_cs = d / "UnityEngine.CoreModule.cs"
        ue_core_cs.write_text(
            """using System.Runtime.CompilerServices;
namespace UnityEngine {
    public struct Vector3 { public float x, y, z; }
    public class Object {}
    public class GameObject : Object {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void SetActive(bool value);
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void SetVec(Vector3 v);
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void GetVec_Injected(out Vector3 v);
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void DirectOnlyIcall();
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void DeadIcall();
    }
    public class GenericBox<T> : Object {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void BoxIcall();
    }
    public class Component : Object {}
    public class Behaviour : Component {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void set_enabled(bool value);
        [MethodImpl(MethodImplOptions.InternalCall)]
        public virtual extern void VirtualIcall(int x);
    }
    public class Light : Behaviour {}
    public class MonoBehaviour : Behaviour {}
    public struct Mathf {
        // Distinct unclamped IL body so we can verify EmitMathfLerp (clamped [0, 1]) is emitted instead.
        public static float Lerp(float a, float b, float t) { return a + (b - a) * (t + 1234.5f); }
    }
}
""",
            encoding="utf-8",
        )
        ue_core_dll = csc(d / "UnityEngine.CoreModule.dll", ue_core_cs)

        app_cs = d / "AppMain.cs"
        app_cs.write_text(
            """using UnityEngine;
namespace AppMain {
    public class Driver : MonoBehaviour {
        public GameObject Go;
        public Light L;
        void Awake() {
            if (Go != null) Go.DirectOnlyIcall();
        }
    }
}
""",
            encoding="utf-8",
        )
        app_dll = csc(d / "AppMain.dll", app_cs, f"-r:{ue_core_dll}")

        pc_tsv = d / "persistent-calls.tsv"
        pc_tsv.write_text(
            "# assembly\ttype\tmethod\tmodes\n"
            "UnityEngine.CoreModule\tUnityEngine.GameObject\tSetActive\tBool\n"
            "UnityEngine.CoreModule\tUnityEngine.GameObject\tSetVec\tVoid\n"
            "UnityEngine.CoreModule\tUnityEngine.GameObject\tGetVec_Injected\tVoid\n"
            "UnityEngine.CoreModule\tUnityEngine.GenericBox`1\tBoxIcall\tVoid\n"
            "UnityEngine.CoreModule\tUnityEngine.Light\tset_enabled\tBool\n"
            "UnityEngine.CoreModule\tUnityEngine.Behaviour\tVirtualIcall\tInt\n"
            "UnityEngine.CoreModule\tUnityEngine.Mathf\tLerp\tFloat\n",
            encoding="utf-8",
        )

        clean_env = {k: v for k, v in os.environ.items()
                     if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
        r_build = subprocess.run(
            [str(dotnet_exe), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp_root}"],
            env=clean_env, capture_output=True, text=True, timeout=180,
        )
        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)
        fw_dir = build.dotnet_framework_dir(dotnet_exe, target_major=build._dn2cpp_target_major(proj))

        out = d / "cpp"
        out.mkdir()
        cmd = [
            str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll), str(app_dll),
            "-r", str(ue_core_dll),
            "--auto-ref", "--no-ildiet", "--trim-reflection",
            "--persistent-calls", str(pc_tsv),
            "-o", str(out),
        ]
        r = subprocess.run(cmd, env=clean_env, capture_output=True, text=True, timeout=180)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore")
                        for f in sorted(out.glob("generated*.cpp")) + [out / "generated.h"])

        # Decode packed Dn2CppMethodInfo rows from md_record_methtab_<Owner> using dn2cpp_metadata_blocks,
        # md_ptr_<N>, and md_name_pool/md_name_offsets (columns: 0=Name, 7=FnPtr, 8=Invoker).
        def read_uleb(buf, pos):
            val, shift = 0, 0
            while True:
                b = buf[pos]
                pos += 1
                val |= (b & 0x7F) << shift
                if (b & 0x80) == 0:
                    return val, pos
                shift += 7

        pool_m = re.search(r"const char md_name_pool\[\]\s*=\s*(.*?);", gen, re.S)
        offs_m = re.search(r"const uint32_t md_name_offsets\[\]\s*=\s*\{(.*?)\};", gen, re.S)
        self.assertIsNotNone(pool_m, "md_name_pool not found")
        self.assertIsNotNone(offs_m, "md_name_offsets not found")
        name_pool_raw = "".join(
            s.encode("latin-1").decode("unicode_escape")
            for s in re.findall(r'"((?:[^"\\]|\\.)*)"', pool_m.group(1))
        )
        name_offs = [int(x.strip().rstrip("u")) for x in offs_m.group(1).split(",") if x.strip()]

        def md_name(idx):
            s = name_offs[idx]
            e = name_pool_raw.find("\0", s)
            return name_pool_raw[s:e] if e >= 0 else name_pool_raw[s:]

        ptr_pools = {}
        for pm in re.finditer(r"const void\* const (md_ptr_\d+)\[\]\s*=\s*\{(.*?)\};", gen, re.S):
            ptr_pools[pm.group(1)] = [e.strip() for e in pm.group(2).split(",") if e.strip()]

        blocks_m = re.search(r"dn2cpp_metadata_blocks\[\]\s*=\s*\{(.*?)\};", gen, re.S)
        self.assertIsNotNone(blocks_m, "dn2cpp_metadata_blocks not found")
        block_ptrs = [
            ptr_pools.get(tok.strip(), [])
            for tok in blocks_m.group(1).split(",")
            if tok.strip()
        ]

        def decode_methtab(owner_cpp):
            rm = re.search(rf"const uint8_t md_record_methtab_{owner_cpp}\[\] = \{{ (.*?) \}};", gen, re.S)
            self.assertIsNotNone(rm, f"md_record_methtab_{owner_cpp} not found")
            data = bytes(int(x.strip()) for x in rm.group(1).split(",") if x.strip())
            rows = {}
            pos = 0
            while pos < len(data):
                start = pos
                block_id, pos = read_uleb(data, pos)
                total_len, pos = read_uleb(data, pos)
                presence, pos = read_uleb(data, pos)
                cols = {}
                for col in range(64):
                    if (presence >> col) & 1:
                        cols[col], pos = read_uleb(data, pos)
                pos = start + total_len
                if 0 not in cols:
                    continue
                mname = md_name(cols[0] - 1)
                ptrs = block_ptrs[block_id]
                fn_entry = ptrs[cols[7] - 1] if 7 in cols else None
                inv_entry = ptrs[cols[8] - 1] if 8 in cols else None
                rows.setdefault(mname, []).append((fn_entry, inv_entry))
            return rows

        methtabs = {
            "UnityEngine_GameObject": decode_methtab("UnityEngine_GameObject"),
            "UnityEngine_Behaviour": decode_methtab("UnityEngine_Behaviour"),
            "UnityEngine_Mathf": decode_methtab("UnityEngine_Mathf"),
        }

        # Each preserved non-generic icall / Mathf intrinsic must have:
        #   1) a synthesized C++ wrapper body (calling the exact icall / clamped Mathf lowering),
        #   2) its own Dn2CppMethodInfo row wiring fnPtr == &sym AND invoker == &inv_sym, AND
        #   3) its _rad_icall_* BSS slot defined in the epilogue (for icalls).
        for owner_cpp, method_name, sym_prefix, inv_sym, expect_icall_name in (
            ("UnityEngine_GameObject", "SetActive", "GameObject_SetActive_m", "inv_i_int32_t__r_v",
             "UnityEngine.GameObject::SetActive(System.Boolean)"),
            ("UnityEngine_GameObject", "SetVec", "GameObject_SetVec_m", "inv_i_t_UnityEngine_Vector3__r_v",
             "UnityEngine.GameObject::SetVec(UnityEngine.Vector3)"),
            ("UnityEngine_GameObject", "GetVec_Injected", "GameObject_GetVec_Injected_m", "inv_i_P__r_v",
             "UnityEngine.GameObject::GetVec_Injected(UnityEngine.Vector3&)"),
            ("UnityEngine_Behaviour", "set_enabled", "Behaviour_set_enabled_m", "inv_i_int32_t__r_v",
             "UnityEngine.Behaviour::set_enabled(System.Boolean)"),
            ("UnityEngine_Behaviour", "VirtualIcall", "Behaviour_VirtualIcall_m", "inv_i_int32_t__r_v",
             "UnityEngine.Behaviour::VirtualIcall(System.Int32)"),
            ("UnityEngine_Mathf", "Lerp", "Mathf_Lerp_m", "inv_s_float_float_float__r_float", None),
        ):
            with self.subTest(target=sym_prefix):
                body_m = re.search(
                    rf"// [^\n]*\(synthesized engine-call body\)\n[^\n]*\b({sym_prefix}[0-9]+)\([^\n]*\)\n\{{(.*?)\n\}}",
                    gen, re.S,
                )
                self.assertIsNotNone(body_m, f"no synthesized engine-call body for {sym_prefix}")
                sym, body = body_m.group(1), body_m.group(2)

                # Verify this specific method's own Dn2CppMethodInfo row wires BOTH fnPtr and invoker.
                row_list = methtabs[owner_cpp].get(method_name, [])
                self.assertTrue(
                    any(fn and f"&{sym}" in fn and inv and f"&{inv_sym}" in inv for fn, inv in row_list),
                    f"{owner_cpp}.{method_name} row missing fnPtr=&{sym} + invoker=&{inv_sym}; rows={row_list}",
                )

                if expect_icall_name is not None:
                    self.assertIn(f'"{expect_icall_name}"', body, f"icall resolve missing inside {sym}")
                    slot_m = re.search(r"\b(_rad_icall_[0-9a-f]+)\b", body)
                    self.assertIsNotNone(slot_m, f"no _rad_icall slot inside {sym}")
                    self.assertRegex(
                        gen, rf"std::atomic<void\*>\s+{slot_m.group(1)}\{{nullptr\}};",
                        f"BSS slot definition missing for {slot_m.group(1)}",
                    )
                else:
                    # Mathf.Lerp must be lowered by EmitMathfLerp (clamping t to [0, 1]), NOT the unclamped IL body.
                    self.assertNotIn("1234.5", body, "Mathf.Lerp compiled unclamped C# IL instead of intrinsic")
                    self.assertIn("1.0f", body, "Mathf.Lerp synthesized wrapper missing [0, 1] clamp")

        # Virtual icall must be wired into Behaviour's vtable, and Light must inherit it & keep metadata.
        virt_sym = re.search(r"\b(Behaviour_VirtualIcall_m[0-9]+)\b", gen).group(1)
        vt_m = re.search(r"vt_UnityEngine_Behaviour\[\]\s*=\s*\{(.*?)\};", gen, re.S)
        self.assertIsNotNone(vt_m, "vt_UnityEngine_Behaviour not found")
        self.assertIn(f"&{virt_sym}", vt_m.group(1), f"{virt_sym} missing from vt_UnityEngine_Behaviour")
        light_ti = [ln for ln in gen.splitlines() if ln.startswith("const Dn2CppTypeInfo ti_UnityEngine_Light = ")]
        self.assertEqual(len(light_ti), 1)
        self.assertIn("vt_UnityEngine_Behaviour", light_ti[0])
        self.assertNotIn("DN2CPP_TF_METADATA_STRIPPED", light_ti[0])

        # DirectOnlyIcall must be emitted inline inside Driver.Awake (proving Driver.Awake ran) without a synthesized body.
        awake_m = re.search(r"void Driver_Awake_m[0-9]+\([^\n]*\)\n\{(.*?)\n\}", gen, re.S)
        self.assertIsNotNone(awake_m, "Driver.Awake not emitted")
        self.assertIn('"UnityEngine.GameObject::DirectOnlyIcall()"', awake_m.group(1))
        self.assertNotRegex(gen, r"\bGameObject_DirectOnlyIcall_m[0-9]+\b")
        self.assertNotRegex(gen, r"\bGameObject_DeadIcall_m[0-9]+\b")
        self.assertNotRegex(gen, r"\bGenericBox_BoxIcall_m[0-9]+\b")

    def test_open_generic_shells_not_rooted_or_emitted(self):
        """Deferred-substitution open generic shells (e.g. TweenerCore<!!0, !!1> minted by an empty-context
        overload/preservation decode into Compilation.Classes with TypeArgs.Length == GenericArity containing
        GenericVar) must be treated as open generics by RadicalBackend, never rooted by ExternallyAllocatedClasses
        or AdditionalRootMethods and never emitted into RadicalClassDesc, while closed instantiations still work."""
        if not CSC.is_file():
            self.skipTest("csc.exe not available")
        dn2cpp_root, dotnet_exe, proj, cli_dll = self._find_dn2cpp_and_dotnet()
        if not dn2cpp_root or not dotnet_exe:
            self.skipTest("dn2cpp checkout or .NET 11 dotnet not available")

        d = fresh("radical-backend-open-shells")
        ue_core_cs = d / "UnityEngine.CoreModule.cs"
        ue_core_cs.write_text(
            """using System;
using System.Runtime.CompilerServices;
namespace UnityEngine {
    public class Object {}
    public class GameObject : Object {
        [UnityEngine.Scripting.Preserve]
        [MethodImpl(MethodImplOptions.InternalCall)]
        public extern void SetActive(bool value);
    }
    public class Component : Object {}
    public class Behaviour : Component {}
    public class MonoBehaviour : Behaviour {}
}
namespace UnityEngine.Scripting {
    [AttributeUsage(AttributeTargets.All)]
    public class PreserveAttribute : Attribute {}
}
""",
            encoding="utf-8",
        )
        ue_core_dll = csc(d / "UnityEngine.CoreModule.dll", ue_core_cs)

        tween_cs = d / "TweenLib.cs"
        tween_cs.write_text(
            """using UnityEngine.Scripting;
namespace TweenLib {
    public delegate T Getter<T>();
    [Preserve]
    public abstract class Tweener {
        public static bool DoStartup<T1, T2>(TweenerCore<T1, T2> t) {
            T1 val = t.getter();
            return val != null;
        }
        public static TweenerCore<T1, T2> Make<T1, T2>(Getter<T1> g) {
            var c = new TweenerCore<T1, T2>();
            c.getter = g;
            return c;
        }
    }
    public class TweenerCore<T1, T2> : Tweener {
        public Getter<T1> getter;
        public bool RunStartup() {
            return DoStartup<T1, T2>(this);
        }
    }
}
""",
            encoding="utf-8",
        )
        tween_dll = csc(d / "TweenLib.dll", tween_cs, f"-r:{ue_core_dll}")

        app_cs = d / "AppMain.cs"
        app_cs.write_text(
            """using UnityEngine;
using UnityEngine.Scripting;
using TweenLib;
namespace AppMain {
    public enum Mode { A, B }
    [Preserve]
    public class Driver : MonoBehaviour {
        public static bool Ok;
        public static string S;
        [Preserve]
        public void Awake() {
            S = Mode.A.ToString();
            var tc = Tweener.Make<string, int>(() => "ok");
            Ok = Tweener.DoStartup<string, int>(tc) && tc.RunStartup();
        }
    }
}
""",
            encoding="utf-8",
        )
        app_dll = csc(d / "AppMain.dll", app_cs, f"-r:{ue_core_dll}", f"-r:{tween_dll}")

        clean_env = {k: v for k, v in os.environ.items()
                     if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
        r_build = subprocess.run(
            [str(dotnet_exe), "build", str(proj), "-c", "Release", f"-p:Dn2CppRoot={dn2cpp_root}"],
            env=clean_env, capture_output=True, text=True, timeout=180,
        )
        self.assertEqual(r_build.returncode, 0, r_build.stdout + r_build.stderr)
        fw_dir = build.dotnet_framework_dir(dotnet_exe, target_major=build._dn2cpp_target_major(proj))

        out = d / "cpp"
        out.mkdir()
        cmd = [
            str(dotnet_exe), "--fx-version", fw_dir.name, str(cli_dll), str(app_dll),
            "-r", str(ue_core_dll), "-r", str(tween_dll),
            "--auto-ref", "--no-ildiet", "--trim-reflection",
            "--root-assembly", "AppMain",
            "--root-assembly", "TweenLib",
            "-o", str(out),
        ]
        r = subprocess.run(cmd, env=clean_env, capture_output=True, text=True, timeout=180)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        gen = "\n".join(f.read_text(encoding="utf-8", errors="ignore")
                        for f in sorted(out.glob("generated*.cpp")) + [out / "generated.h"])
        # Closed instantiation must be emitted cleanly; no open GenericVar shell may be rooted or emitted
        # as a C++ type, TypeInfo, or RadicalClassDesc (dn2cpp's own md_name_pool metadata string is fine).
        self.assertIn("TweenLib_TweenerCore_String_Int32", gen)
        self.assertNotIn("ti_TweenLib_TweenerCore_GvarM", gen)
        self.assertNotIn("t_TweenLib_TweenerCore_GvarM", gen)
        self.assertNotIn("TweenerCore_GvarM", gen)


if __name__ == "__main__":
    unittest.main()
