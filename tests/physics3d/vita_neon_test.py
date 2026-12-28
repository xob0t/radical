"""Static verification of PhysX 4.1.2 ARM NEON SIMD adaptation for PS Vita.

Executes the real `elseif(VITA)` block of runtime/physics3d/platform.cmake via `cmake -P`
against the fetched PhysX 4.1.2 sources into a temporary directory, then verifies with the
host C++ preprocessor (simulating ARMv7 GCC + NEON defines) that:
  1. Every `px_adapt` pattern in `elseif(VITA)` matches verbatim.
  2. `include_directories(BEFORE ...)` prepends both adapted pxshared and foundation trees.
  3. `PxPreprocessor.h` resolves PX_LINUX=1, PX_ARM=1, PX_NEON=1, PX_ANDROID=0, PX_UNIX_FAMILY=1.
  4. `PsVecMath.h` sets `COMPILE_VECTOR_INTRINSICS` to `1` and selects the NEON AoS headers
     (`PsUnixNeonAoS.h`, `PsUnixTrigConstants.h`, `PsUnixNeonInlineAoS.h`) rather than scalar.
  5. `BSplatElement`, `V4U32SplatElement`, and `V4SplatElement` use literal lane indices 0/1.

    python -I tests/physics3d/vita_neon_test.py <repo> <physx_sdk_src> <cmake> <cxx>
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path


def run(cmd: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise AssertionError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}"
        )
    return proc


def main(argv: list[str]) -> int:
    if len(argv) < 5:
        print(f"usage: {argv[0]} <repo> <physx_sdk_src> <cmake> <cxx>", file=sys.stderr)
        return 2
    repo = Path(argv[1]).resolve()
    physx_src = Path(argv[2]).resolve()
    cmake_bin = argv[3]
    cxx_bin = argv[4]

    platform_cmake = repo / "runtime/physics3d/platform.cmake"
    if not platform_cmake.is_file():
        raise AssertionError(f"missing {platform_cmake}")
    if not (physx_src / "physx/source/foundation/include/PsVecMath.h").is_file():
        raise AssertionError(f"missing PhysX sources at {physx_src}")

    with tempfile.TemporaryDirectory(prefix="radical-vita-neon-") as tmp_str:
        tmp = Path(tmp_str)
        out_dir = tmp / "out"
        out_dir.mkdir()
        driver = tmp / "run_vita_platform.cmake"
        # Mock target/include commands so platform.cmake runs in cmake -P script mode.
        driver.write_text(
            f"""set(MINGW FALSE)
set(VITA TRUE)
set(physx_sdk_SOURCE_DIR "{physx_src.as_posix()}")
set(CMAKE_CURRENT_BINARY_DIR "{out_dir.as_posix()}")
set(_INC_BEFORE "")
set(_ADAPTED_TARGETS "")
function(include_directories)
  list(JOIN ARGV "|" joined)
  message(STATUS "INC:${{joined}}")
endfunction()
function(target_include_directories)
  list(JOIN ARGV "|" joined)
  message(STATUS "TINC:${{joined}}")
endfunction()
function(get_target_property out_var target prop)
  set(${{out_var}} "" PARENT_SCOPE)
endfunction()
function(set_property)
  list(JOIN ARGV "|" joined)
  message(STATUS "PROP:${{joined}}")
endfunction()
include("{platform_cmake.as_posix()}")
""",
            encoding="utf-8",
        )
        res = run([cmake_bin, "-P", str(driver)])

        inc_lines = [
            line.split("INC:", 1)[1].strip()
            for line in res.stdout.splitlines()
            if "INC:" in line
        ]
        expected_pxshared = f"BEFORE|{(out_dir / 'pxshared/include').as_posix()}"
        expected_foundation = f"BEFORE|{(out_dir / 'physx/source/foundation/include').as_posix()}"
        assert expected_pxshared in inc_lines, f"missing pxshared BEFORE include: {inc_lines}"
        assert expected_foundation in inc_lines, f"missing foundation BEFORE include: {inc_lines}"

        # Verify adapted headers and copied relative-include siblings exist.
        foundation_out = out_dir / "physx/source/foundation/include"
        required_files = [
            out_dir / "pxshared/include/foundation/PxPreprocessor.h",
            foundation_out / "PsVecMath.h",
            foundation_out / "PsAoS.h",
            foundation_out / "PsInlineAoS.h",
            foundation_out / "PsVecQuat.h",
            foundation_out / "unix/PsUnixAoS.h",
            foundation_out / "unix/PsUnixInlineAoS.h",
            foundation_out / "unix/PsUnixTrigConstants.h",
            foundation_out / "unix/neon/PsUnixNeonAoS.h",
            foundation_out / "unix/neon/PsUnixNeonInlineAoS.h",
            out_dir / "physx/source/foundation/src/unix/PsUnixFPU.cpp",
            out_dir / "physx/source/foundation/src/unix/PsUnixMutex.cpp",
            out_dir / "physx/source/foundation/src/unix/PsUnixThread.cpp",
        ]
        for path in required_files:
            assert path.is_file(), f"missing adapted/copied file: {path}"

        # Verify SplatElement templates no longer pass variable `index` into 2-lane vdupq_lane_*.
        neon_inline = (foundation_out / "unix/neon/PsUnixNeonInlineAoS.h").read_text(encoding="utf-8")
        assert "vdupq_lane_u32(vget_low_u32(a), index)" not in neon_inline, (
            "BSplatElement/V4U32SplatElement still pass non-literal `index` into vdupq_lane_u32"
        )
        assert "vdupq_lane_f32(vget_low_f32(a), index)" not in neon_inline, (
            "V4SplatElement still passes non-literal `index` into vdupq_lane_f32"
        )
        assert neon_inline.count("vdupq_lane_u32(vget_low_u32(a), 0)") >= 2
        assert neon_inline.count("vdupq_lane_u32(vget_low_u32(a), 1)") >= 2
        assert neon_inline.count("vdupq_lane_f32(vget_low_f32(a), 0)") >= 2
        assert neon_inline.count("vdupq_lane_f32(vget_low_f32(a), 1)") >= 2

        # Verify PsUnixThread.cpp yields via sceKernelDelayThread(1) instead of sched_yield() on Vita.
        unix_thread = (out_dir / "physx/source/foundation/src/unix/PsUnixThread.cpp").read_text(encoding="utf-8")
        assert "#include <psp2/kernel/threadmgr.h>" in unix_thread, "PsUnixThread.cpp missing threadmgr.h include"
        assert "sceKernelDelayThread(1);" in unix_thread, "PsUnixThread.cpp missing sceKernelDelayThread(1) yield"
        assert "sched_yield();" not in unix_thread, "PsUnixThread.cpp still calls sched_yield()"

        # Verify PsUnixMutex.cpp adapts to platform::RecursiveMutex on Vita.
        unix_mutex = (out_dir / "physx/source/foundation/src/unix/PsUnixMutex.cpp").read_text(encoding="utf-8")
        assert '#include "core/mutex.h"' in unix_mutex, "PsUnixMutex.cpp missing core/mutex.h include"
        assert "::radical::platform::RecursiveMutex lock;" in unix_mutex, "PsUnixMutex.cpp missing RecursiveMutex"
        assert "pthread_mutex_lock(" not in unix_mutex, "PsUnixMutex.cpp still calls pthread_mutex_lock"

        # Run the host C++ preprocessor with ARMv7 GCC + NEON macros against the adapted headers.
        stubs = tmp / "stubs"
        stubs.mkdir()
        (stubs / "stddef.h").write_text("typedef unsigned int size_t;\n", encoding="utf-8")
        (stubs / "stdint.h").write_text(
            "typedef signed char int8_t; typedef unsigned char uint8_t;\n"
            "typedef short int16_t; typedef unsigned short uint16_t;\n"
            "typedef int int32_t; typedef unsigned int uint32_t;\n"
            "typedef long long int64_t; typedef unsigned long long uint64_t;\n",
            encoding="utf-8",
        )
        (stubs / "inttypes.h").write_text('#include <stdint.h>\n', encoding="utf-8")
        (stubs / "ciso646").write_text("", encoding="utf-8")
        (stubs / "cmath").write_text("namespace std { bool isfinite(double); }\n", encoding="utf-8")
        (stubs / "math.h").write_text("", encoding="utf-8")
        (stubs / "float.h").write_text("#define FLT_MAX 3.402823466e+38F\n", encoding="utf-8")
        (stubs / "string.h").write_text("", encoding="utf-8")
        (stubs / "stdlib.h").write_text("", encoding="utf-8")
        (stubs / "arm_neon.h").write_text("#define RADICAL_STUB_ARM_NEON_INCLUDED 1\n", encoding="utf-8")

        probe = tmp / "probe.cpp"
        probe.write_text(
            """#include "PsVecMath.h"
#if !PX_LINUX || !PX_ARM || !PX_NEON || PX_ANDROID || !PX_UNIX_FAMILY || PX_INTEL_FAMILY || PX_SSE2
#error "Unexpected PhysX Vita platform/arch/SIMD macro state"
#endif
#if !COMPILE_VECTOR_INTRINSICS
#error "COMPILE_VECTOR_INTRINSICS must be 1 on Vita"
#endif
#ifndef PSFOUNDATION_PSUNIXNEONAOS_H
#error "PsUnixNeonAoS.h was not included"
#endif
#ifndef PSFOUNDATION_PSUNIXNEONINLINEAOS_H
#error "PsUnixNeonInlineAoS.h was not included"
#endif
#ifndef PSFOUNDATION_PSUNIXTRIGCONSTANTS_H
#error "PsUnixTrigConstants.h was not included"
#endif
#ifndef RADICAL_STUB_ARM_NEON_INCLUDED
#error "<arm_neon.h> was not included"
#endif
#ifdef PSFOUNDATION_PSVECMATHAOSSCALAR_H
#error "Scalar AoS header must not be included on Vita"
#endif
#if !(defined(PX_SIMD_DISABLED) || PX_ANDROID || (PX_LINUX && (PX_ARM || PX_A64)) || (PX_UWP && (PX_ARM || PX_A64)))
#error "GuSIMDHelpers.h PxMat33Padded ARM/NEON store guard did not match"
#endif
#if PX_INTEL_FAMILY && !defined(PX_SIMD_DISABLED)
#error "PhysX BVH34 Intel SIMD guard must be false on Vita ARM"
#endif
#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) && \
    !defined(__vita__) && !defined(PX_SIMD_DISABLED)
#error "supports_fast_midphase() guard must be false on Vita ARM"
#endif
int ok = COMPILE_VECTOR_INTRINSICS;
""",
            encoding="utf-8",
        )

        # Preprocess only (-E) with -nostdinc -nostdinc++ -undef so host x64/MinGW macros cannot leak.
        run(
            [
                cxx_bin,
                "-E",
                "-P",
                "-x",
                "c++",
                "-std=gnu++11",
                "-undef",
                "-nostdinc",
                "-nostdinc++",
                "-D__cplusplus=201103L",
                "-D__GNUC__=10",
                "-D__GNUC_MINOR__=3",
                "-D__arm__=1",
                "-D__vita__=1",
                "-D__ARM_NEON=1",
                "-D__ARM_NEON__=1",
                "-DNDEBUG=1",
                "-DPX_PHYSX_STATIC_LIB=1",
                "-DDISABLE_CUDA_PHYSX=1",
                "-DPX_SUPPORT_PVD=0",
                "-I",
                str(out_dir / "pxshared/include"),
                "-I",
                str(foundation_out),
                "-I",
                str(physx_src / "physx/include"),
                "-I",
                str(physx_src / "pxshared/include"),
                "-I",
                str(stubs),
                str(probe),
            ]
        )

    print("physics3d_vita_neon: platform.cmake Vita NEON adaptation and preprocessor checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
