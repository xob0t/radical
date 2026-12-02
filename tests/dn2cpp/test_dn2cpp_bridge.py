"""End-to-end verification of Radical's dn2cpp AOT backend + il2cpp_api.h C ABI bridge.

Compiles tests/dn2cpp/UnityBridgeTest.cs -> transpiles with tools/dn2cpp-radical ->
builds a real Windows GameAssembly.dll with MinGW GCC + upstream MIT bdwgc ->
loads it through Radical's real runtime/scripting/il2cpp_api.cpp in host_test.exe.
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run(cmd, cwd=None, env=None):
    print(">", " ".join(str(c) for c in cmd), flush=True)
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env)
    if r.returncode != 0:
        sys.exit(r.returncode)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dn2cpp", type=Path, required=True, help="Path to takuma-komatsu/dn2cpp checkout")
    ap.add_argument("--dotnet", type=Path, required=True, help="Path to .NET 11 dotnet.exe")
    ap.add_argument("--work", type=Path, default=ROOT / "work" / "dn2cpp-bridge-test")
    ap.add_argument("--runtime-build", type=Path, default=None,
                    help="Optional prebuilt dn2cpp runtime build dir (containing libdn2cpp_runtime.a and libdn2cpp_gc.a)")
    args = ap.parse_args()

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    gen_dir = work / "gen"
    if gen_dir.exists():
        shutil.rmtree(gen_dir)
    gen_dir.mkdir(parents=True)

    clean_env = {k: v for k, v in os.environ.items()
                 if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}

    # 1. Compile UnityBridgeTest.cs with stock Windows csc.exe (mscorlib 4.0)
    csc = Path(r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe")
    test_dll = work / "UnityBridgeTest.dll"
    run([csc, "/nologo", "/target:library", f"/out:{test_dll}", ROOT / "tests" / "dn2cpp" / "UnityBridgeTest.cs"])

    # 2. Build & run tools/dn2cpp-radical/RadicalDn2Cpp.csproj
    proj = ROOT / "tools" / "dn2cpp-radical" / "RadicalDn2Cpp.csproj"
    run([args.dotnet, "build", proj, "-c", "Release", f"-p:Dn2CppRoot={args.dn2cpp.resolve()}"], env=clean_env)
    cli_dll = proj.parent / "bin" / "Release" / "net11.0" / "dn2cpp.dll"
    run([args.dotnet, cli_dll, test_dll, "--auto-ref", "--no-ildiet", "-o", gen_dir], env=clean_env)

    # 3. Ensure dn2cpp_runtime + upstream bdwgc static libraries exist
    rt_build = args.runtime_build.resolve() if args.runtime_build else (work / "rt-build")
    if not (rt_build / "libdn2cpp_runtime.a").exists():
        run([
            "cmake", "-G", "Ninja",
            "-S", args.dn2cpp.resolve() / "runtime",
            "-B", rt_build,
            "-DDN2CPP_GC_BACKEND=upstream",
            "-DDN2CPP_USE_CURL=OFF",
            "-DDN2CPP_USE_ZLIB=OFF",
            "-DDN2CPP_USE_BROTLI=OFF",
            "-DDN2CPP_USE_ZSTD=OFF",
            "-DDN2CPP_USE_HIGHWAY=OFF",
            "-DDN2CPP_PCH=OFF",
            "-DDN2CPP_MAX_STACK_FRAME=",
        ], env=clean_env)
        run(["cmake", "--build", rt_build, "--target", "dn2cpp_runtime", "dn2cpp_gc"], env=clean_env)

    # 4. Compile generated C++17 + runtime/dn2cpp/dn2cpp_radical.cpp into GameAssembly.dll
    gen_srcs = sorted(gen_dir.glob("generated*.cpp"))
    objs = []
    inc_flags = [
        f"-I{ROOT / 'runtime' / 'dn2cpp'}",
        f"-I{args.dn2cpp.resolve() / 'runtime' / 'core'}",
        f"-I{args.dn2cpp.resolve() / 'third_party' / 'bdwgc-upstream' / 'include'}",
        f"-I{gen_dir}",
    ]
    common_flags = [
        "-std=gnu++17", "-O2", "-fexceptions", "-Wno-invalid-offsetof",
        "-fno-strict-overflow", "-fwrapv", "-ffp-contract=off", "-fno-strict-aliasing",
        "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS", "-DRADICAL_DN2CPP_BUILD_DLL",
    ]
    for src in [ROOT / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp", *gen_srcs]:
        obj = work / (src.stem + ".o")
        run(["g++", *common_flags, *inc_flags, "-c", src, "-o", obj])
        objs.append(obj)

    game_dll = work / "GameAssembly.dll"
    run([
        "g++", "-shared", "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
        "-o", game_dll,
        *objs,
        rt_build / "libdn2cpp_runtime.a",
        rt_build / "libdn2cpp_gc.a",
        "-lbcrypt", "-lws2_32", "-ladvapi32", "-luser32", "-lshell32", "-lole32",
    ])

    # 5. Build and run host_test.exe against Radical's real runtime/scripting/il2cpp_api.cpp
    host_exe = work / "host_test.exe"
    run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-static",
        f"-I{ROOT / 'runtime'}",
        ROOT / "tests" / "dn2cpp" / "host_test.cpp",
        ROOT / "runtime" / "scripting" / "il2cpp_api.cpp",
        ROOT / "runtime" / "core" / "log.cpp",
        ROOT / "runtime" / "core" / "native_thread.cpp",
        "-o", host_exe,
    ])
    run([host_exe, game_dll])
    print("ALL DN2CPP BRIDGE CHECKS PASSED!")


if __name__ == "__main__":
    main()
