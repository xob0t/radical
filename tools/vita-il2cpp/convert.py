"""Vita gate 1, step 1 of 2 (Windows): tests/vita-il2cpp/VitaTest.cs -> IL2CPP C++ and global-metadata.dat.

    python -I tools/vita-il2cpp/convert.py --unity <Unity 6000.0.60f1 root> [--work work/vita-il2cpp]

--unity is the extracted Unity (the folder holding Editor/); RADICAL_UNITY is the default if it is set.

Steps, without the Unity editor:
1. Roslyn from the Unity extraction (DotNetSdkRoslyn/csc.dll on its NetCoreRuntime) compiles the test against the
   unityaot-linux class libraries.
2. UnityLinker strips it (--rule-set=Minimal, core assemblies linked).
3. il2cpp.exe --convert-to-cpp writes the C++ and the metadata. Platform Android, architecture ARMv7: the converter
   has no Vita target, and the C++ it writes for a 32-bit ARM Linux-like target is what we compile. Android ARMv7
   is the one 32-bit ARM target of this release known to convert (rubinite-vita's Android build used it).

Output under the work dir: managed/, linked/, cpp/ (generated C++), data/Metadata/global-metadata.dat. Nothing is
written outside it. Build the result with tools/vita-il2cpp/build.sh on green.
"""
import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run(cmd, log):
    t = time.time()
    with open(log, 'w', encoding='utf-8') as f:
        code = subprocess.run([str(c) for c in cmd], stdout=f, stderr=subprocess.STDOUT).returncode
    print(f'{Path(str(cmd[0])).name} {Path(str(cmd[1])).name if len(cmd) > 1 else ""}: exit {code} in {time.time() - t:.1f} s (log {log})', flush=True)
    if code:
        print(''.join(open(log, encoding='utf-8', errors='replace').readlines()[-30:]))
        sys.exit(code)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    unity = os.environ.get('RADICAL_UNITY')
    ap.add_argument('--unity', type=Path, default=Path(unity) if unity else None, required=not unity)
    ap.add_argument('--work', type=Path, default=ROOT / 'work' / 'vita-il2cpp')
    ap.add_argument('--steps', default='compile,link,convert')
    ap.add_argument('--define', default='', help='C# preprocessor symbols for the test, ";"-separated')
    args = ap.parse_args()
    data = args.unity / 'Editor' / 'Data'
    deploy = data / 'il2cpp' / 'build' / 'deploy'
    bcl = data / 'MonoBleedingEdge' / 'lib' / 'mono' / 'unityaot-linux'
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    steps = args.steps.split(',')
    managed, linked = work / 'managed', work / 'linked'

    if 'compile' in steps:
        managed.mkdir(exist_ok=True)
        run([data / 'NetCoreRuntime' / 'dotnet.exe', data / 'DotNetSdkRoslyn' / 'csc.dll', '-nologo', '-nostdlib', '-noconfig',
             '-unsafe', '-optimize+', '-debug:portable', '-langversion:9', '-target:library',
             *([f'-define:{args.define}'] if args.define else []),
             f'-out:{managed / "VitaTest.dll"}', f'-r:{bcl / "mscorlib.dll"}', f'-r:{bcl / "System.dll"}',
             f'-r:{bcl / "System.Core.dll"}', f'-r:{bcl / "Facades" / "netstandard.dll"}',
             ROOT / 'tests' / 'vita-il2cpp' / 'VitaTest.cs'], work / 'csc.log')

    if 'link' in steps:
        shutil.rmtree(linked, ignore_errors=True)
        run([deploy / 'UnityLinker.exe', f'--search-directory={managed},{bcl},{bcl / "Facades"}', f'--out={linked}',
             f'--include-unity-root-assembly={managed / "VitaTest.dll"}', '--rule-set=Minimal', '--core-action=link',
             '--dotnetprofile=unityaot-linux', '--dotnetruntime=il2cpp', '--platform=Android', '--architecture=ARMv7',
             f'--descriptor-directory={data / "il2cpp" / "LinkerDescriptors"}', '--strip-security', '--i18n=none'],
            work / 'unitylinker.log')

    if 'convert' in steps:
        for d in ('cpp', 'data'):
            shutil.rmtree(work / d, ignore_errors=True)
        run([deploy / 'il2cpp.exe', '--convert-to-cpp', '--dotnetprofile=unityaot-linux', '--platform=Android',
             '--architecture=ARMv7', '--configuration=Release', '--emit-null-checks', '--enable-array-bounds-check',
             f'--generatedcppdir={work / "cpp"}', f'--data-folder={work / "data"}', f'--directory={linked}',
             f'--cachedirectory={work / "il2cpp-cache"}'], work / 'il2cpp.log')
        cpp = list((work / 'cpp').rglob('*.c*'))
        meta = work / 'data' / 'Metadata' / 'global-metadata.dat'
        print(f'{len(cpp)} C/C++ files, {sum(p.stat().st_size for p in cpp) / 1e6:.1f} MB; '
              f'metadata {meta.stat().st_size / 1e6:.2f} MB')


if __name__ == '__main__':
    main()
