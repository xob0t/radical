"""Verify PS Vita codegen flags in CMakeLists.txt and runtime/dn2cpp/dn2cpp_vita.cmake."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
FORBIDDEN_UNSAFE_MATH = (
    "-ffast-math",
    "-funsafe-math-optimizations",
    "-ffinite-math-only",
    "-fassociative-math",
    "-freciprocal-math",
)


def _extract_top_level_vita_block(cmake_text: str) -> str:
    """Return the first top-level `if(VITA) ... endif()` block from CMakeLists.txt."""
    lines = cmake_text.splitlines()
    start = None
    depth = 0
    block: list[str] = []
    for i, line in enumerate(lines):
        stripped = line.strip()
        if start is None:
            if stripped == "if(VITA)":
                start = i
                depth = 1
                block.append(line)
            continue
        block.append(line)
        if re.match(r"^if\s*\(", stripped):
            depth += 1
        elif re.match(r"^endif\s*\(", stripped):
            depth -= 1
            if depth == 0:
                return "\n".join(block) + "\n"
    raise AssertionError("top-level if(VITA) block not found in CMakeLists.txt")


class VitaCodegenFlagsTest(unittest.TestCase):
    def _configure_vita_block(self, tmp: Path, extra_args: list[str] | None = None) -> str:
        if not shutil.which("cmake"):
            self.skipTest("no cmake on PATH")
        vita_block = _extract_top_level_vita_block((REPO / "CMakeLists.txt").read_text(encoding="utf-8"))
        # Skip enable_language(ASM) so this test configures cleanly with any host compiler.
        vita_block = re.sub(r"enable_language\s*\(\s*ASM\s*\)", "# enable_language(ASM) skipped in host test", vita_block)
        src = tmp / "src"
        src.mkdir(parents=True, exist_ok=True)
        (src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(vita_flags_test NONE)\n"
            "set(VITA TRUE)\n"
            "set(RADICAL_VITA_LTO OFF CACHE BOOL \"\" FORCE)\n"
            f"{vita_block}\n"
            "get_directory_property(_dir_opts COMPILE_OPTIONS)\n"
            "string(JOIN \"|\" _opts_joined ${_dir_opts})\n"
            "message(STATUS \"DIR_OPTS=${_opts_joined}\")\n"
            "message(STATUS \"ISA=${_VITA_ISA_MODE}\")\n"
            "message(STATUS \"TUNE=${_VITA_TUNE_MODE}\")\n"
            "message(STATUS \"FPU=${_VITA_FPU_MODE}\")\n",
            encoding="utf-8",
        )
        cmd = ["cmake", "-S", str(src), "-B", str(tmp / "build"), "-G", "Ninja", *(extra_args or [])]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def test_cmake_vita_defaults_and_overrides(self):
        with tempfile.TemporaryDirectory(prefix="radical-vita-flags-") as td:
            root = Path(td)
            out = self._configure_vita_block(root / "default")
            opts_line = next(l for l in out.splitlines() if "DIR_OPTS=" in l)
            for flag in (
                "-mthumb",
                "-mtune=cortex-a9",
                "-mfpu=neon",
                "-fno-math-errno",
                "-fno-trapping-math",
                "-ffunction-sections",
                "-fdata-sections",
            ):
                self.assertIn(f"$<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:{flag}>", opts_line)
            # Never emit -mcpu=cortex-a9 without matching link flags (triggers lto1 -mcpu/-march conflict).
            self.assertNotIn("-mcpu=", opts_line)
            for bad in FORBIDDEN_UNSAFE_MATH:
                self.assertNotIn(bad, opts_line)
            self.assertIn("ISA=thumb", out)
            self.assertIn("TUNE=cortex-a9", out)
            self.assertIn("FPU=neon", out)

            # Explicit -marm, -mcpu=, and -mfpu= overrides in CMAKE_CXX_FLAGS are honored.
            out_override = self._configure_vita_block(
                root / "override",
                ["-DCMAKE_CXX_FLAGS=-marm -mcpu=cortex-a7 -mfpu=vfpv3-d16"],
            )
            override_opts = next(l for l in out_override.splitlines() if "DIR_OPTS=" in l)
            self.assertNotIn("-mthumb", override_opts)
            self.assertNotIn("-mtune=cortex-a9", override_opts)
            self.assertNotIn("-mfpu=neon", override_opts)
            self.assertIn("-fno-math-errno", override_opts)
            self.assertIn("-fno-trapping-math", override_opts)
            self.assertIn("ISA=arm", out_override)
            self.assertIn("TUNE=custom", out_override)
            self.assertIn("FPU=custom", out_override)

    def test_dn2cpp_vita_math_flags_and_abi_fingerprint(self):
        if not shutil.which("cmake"):
            self.skipTest("no cmake on PATH")
        dn2cpp_cmake = (REPO / "runtime" / "dn2cpp" / "dn2cpp_vita.cmake").as_posix()
        with tempfile.TemporaryDirectory(prefix="radical-dn2cpp-flags-") as td:
            d = Path(td)
            dn = d / "dn2cpp"
            (dn / "runtime" / "core").mkdir(parents=True)
            (dn / "runtime" / "core" / "dn2cpp.cpp").write_text("int x;\n", encoding="utf-8")
            (dn / "runtime" / "core" / "dn2cpp.h").write_text("// stub\n", encoding="utf-8")
            (dn / "third_party" / "bdwgc-upstream" / "include").mkdir(parents=True)
            (dn / "third_party" / "bdwgc-upstream" / "include" / "gc.h").write_text("// stub\n", encoding="utf-8")
            (dn / "third_party" / "zlib").mkdir(parents=True)
            (dn / "third_party" / "zlib" / "inflate.c").write_text("int z;\n", encoding="utf-8")
            gen = d / "gen"
            gen.mkdir()
            (gen / "generated_0.cpp").write_text("int g;\n", encoding="utf-8")

            (d / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "set(CMAKE_C_COMPILER_WORKS 1)\n"
                "set(CMAKE_CXX_COMPILER_WORKS 1)\n"
                "project(dn2cpp_flags_test C CXX)\n"
                f'include("{dn2cpp_cmake}")\n'
                f'radical_dn2cpp_generated(test_game_code "{gen.as_posix()}")\n'
                'radical_dn2cpp_game_code_abi_fingerprint(_fp_base)\n'
                'list(APPEND RADICAL_DN2CPP_GAME_CODE_OPTIONS -fmath-errno)\n'
                'radical_dn2cpp_game_code_abi_fingerprint(_fp_changed_opt)\n'
                'list(REMOVE_ITEM RADICAL_DN2CPP_GAME_CODE_OPTIONS -fmath-errno)\n'
                'add_compile_options(-fno-trapping-math)\n'
                'radical_dn2cpp_game_code_abi_fingerprint(_fp_changed_dir)\n'
                'foreach(tgt dn2cpp_vita_gc dn2cpp_vita_runtime test_game_code)\n'
                '  get_target_property(_opts ${tgt} COMPILE_OPTIONS)\n'
                '  string(JOIN " " _s ${_opts})\n'
                '  message(STATUS "TGT_${tgt}=${_s}")\n'
                'endforeach()\n'
                'message(STATUS "FP_BASE=${_fp_base}")\n'
                'message(STATUS "FP_CHANGED_OPT=${_fp_changed_opt}")\n'
                'message(STATUS "FP_CHANGED_DIR=${_fp_changed_dir}")\n',
                encoding="utf-8",
            )
            r = subprocess.run(
                ["cmake", "-S", str(d), "-B", str(d / "b"), "-G", "Ninja", f"-DDN2CPP_ROOT={dn.as_posix()}"],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            for tgt in ("dn2cpp_vita_gc", "dn2cpp_vita_runtime", "test_game_code"):
                line = next(l for l in r.stdout.splitlines() if f"TGT_{tgt}=" in l)
                for flag in ("-fno-math-errno", "-fno-trapping-math", "-ffp-contract=off",
                             "-ffunction-sections", "-fdata-sections"):
                    self.assertIn(flag, line, f"{tgt} missing {flag}")
                for bad in FORBIDDEN_UNSAFE_MATH:
                    self.assertNotIn(bad, line, f"{tgt} unexpectedly has {bad}")
            fp_base = next(l.split("FP_BASE=", 1)[1] for l in r.stdout.splitlines() if "FP_BASE=" in l)
            fp_opt = next(l.split("FP_CHANGED_OPT=", 1)[1] for l in r.stdout.splitlines() if "FP_CHANGED_OPT=" in l)
            fp_dir = next(l.split("FP_CHANGED_DIR=", 1)[1] for l in r.stdout.splitlines() if "FP_CHANGED_DIR=" in l)
            self.assertNotEqual(fp_base, fp_opt, "ABI fingerprint must capture RADICAL_DN2CPP_GAME_CODE_OPTIONS")
            self.assertNotEqual(fp_base, fp_dir, "ABI fingerprint must capture directory COMPILE_OPTIONS")

    def test_vita_clang_toolchain_uses_target2_rel(self):
        """VitaSDK libstdc++ expects PC-relative R_ARM_TARGET2 in .ARM.extab, not lld's default got-rel."""
        if not shutil.which("cmake"):
            self.skipTest("no cmake on PATH")
        tc = (REPO / "hosts" / "vita" / "vita.clang.toolchain.cmake").as_posix()
        with tempfile.TemporaryDirectory(prefix="radical-vita-clang-tc-") as td:
            d = Path(td)
            sdk = d / "vitasdk"
            (sdk / "arm-vita-eabi" / "include" / "c++" / "15.2.0").mkdir(parents=True)
            (sdk / "lib" / "gcc" / "arm-vita-eabi" / "15.2.0").mkdir(parents=True)
            (sdk / "lib" / "gcc" / "arm-vita-eabi" / "15.2.0" / "crtbegin.o").write_bytes(b"")
            script = d / "check.cmake"
            script.write_text(
                f'set(VITASDK "{sdk.as_posix()}")\n'
                'set(CMAKE_C_COMPILER "clang")\n'
                'set(CMAKE_CXX_COMPILER "clang++")\n'
                'set(CMAKE_AR "llvm-ar")\n'
                'set(CMAKE_RANLIB "llvm-ranlib")\n'
                'set(CMAKE_LINKER "ld.lld")\n'
                f'include("{tc}")\n'
                'message(STATUS "EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS_INIT}")\n',
                encoding="utf-8",
            )
            r = subprocess.run(["cmake", "-P", str(script)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            line = next(l for l in r.stdout.splitlines() if "EXE_LINKER_FLAGS=" in l)
            self.assertIn("-Wl,--target2=rel", line)
            self.assertNotIn("target2=got-rel", line)


if __name__ == "__main__":
    unittest.main()
