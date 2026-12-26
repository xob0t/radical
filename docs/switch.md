# Nintendo Switch homebrew

The experimental target is the original Switch with libnx. It builds a standalone ARM64 NRO for each port. The gameplay code, Radical runtime and Boehm GC link statically. The GPU path reuses the existing D3D11 backend and the PC game's DirectX bytecode through [DXVK-native and Mesa NVK](switch-dxvk.md). A build without a GPU prefix uses the null renderer for diagnostics.

This is a homebrew build from the user's PC game files. No Nintendo keys, firmware or game files are part of the build. Keep generated sources, NROs and data under ignored work directories. Physical hardware, real controllers, audio playback, suspend/resume and performance are unverified.

## Cross-compile a platform test

Run these commands from Radical's root on a Linux Docker host. The first build fetches the pinned engine dependencies.

```sh
mkdir -p work
docker run --rm -v "$PWD:/src" -w /src devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282 \
  bash -ec 'cmake -G Ninja -B work/switch-test -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake"
  cmake --build work/switch-test --target radical_switch_nro -j 6'
```

Launch `work/switch-test/radical_switch.nro` as homebrew. This checks the clock, threads, logging and both ARM64 icall thunk tables. Look for `RESULT platform pass pointer=8` in `sdmc:/radical-platform.log`. This test requires no game. The [GPU smoke check](switch-dxvk.md) tests D3D11 separately.

## Build a game

Use the port's Switch instructions to verify the PC installation, run its managed replacements and build its data tree. Prepare the [pinned dn2cpp checkout](aot-runtime.md#setup-and-updating-the-dn2cpp-pin) with the patch from the same Radical revision. The generic source generation step runs on Windows with the Windows CoreLib.

```powershell
python -I tools/recovered/build.py --arch switch-arm64 --backend dn2cpp --pack <pack> --game <install> --work <port-work> recover repair link il2cpp package
```

Pass any extra options the port requires, including its floating-point mode. The output is `<port-work>/recovered-build/switch-arm64-dn2cpp/`. Copy the package and patched dn2cpp sources to the build host. The native build needs dn2cpp's `runtime/` and `third_party/`. Do not substitute a PC DLL, a Vita package, or the original unpatched checkout.

Build the [DXVK prefix](switch-dxvk.md) first. Then, in the devkitA64 container, set `PACKAGE`, `DN2CPP_ROOT` and `DXVK_PREFIX` to absolute paths in the container. Set `PORT_ID` to the name of the SD directory specified by the port.

```sh
cmake -G Ninja -B work/switch-game -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
  -DRADICAL_SWITCH_GAME="$PACKAGE" -DRADICAL_SWITCH_ID="$PORT_ID" \
  -DDN2CPP_ROOT="$DN2CPP_ROOT" -DRADICAL_SWITCH_DXVK_DIR="$DXVK_PREFIX"
cmake --build work/switch-game --target radical_switch_nro -j 6
```

Add `-DRADICAL_PHYSICS3D=ON -DRADICAL_NAVMESH=ON` at configure time for a port using both subsystems. Use separate build directories per game. The port's staging command takes `work/switch-game/radical_switch.nro` and prepares the following SD layout.

```text
switch/<port-id>/
  radical.nro
  Data/
  schemas/
```

The host uses a fixed 1280x720 display and a Windows player profile for the original game's platform branches. Its controller mapping follows the physical positions of an Xbox pad. Interactive saves go in `save/` beside the executable. Use full application memory and Horizon 4.0.0 or later for game builds. Earlier versions use a libnx path that rejects GPU submissions with more than 512 entries. A busy 3D scene can exceed that limit.

## Bounded diagnostics

For an emulator, place `run.txt` next to `radical.nro` with a single line such as `--frames 180 --shot 30,179`. A homebrew loader can supply the same arguments. The frame limit selects a separate `run/sandbox/`, hidden input, null audio, synchronous logging and a fixed 60 Hz step. Screenshots are optional and require the GPU build. An optional `input.txt` in the game directory supplies a [replay](run-harness.md). Remove the test files before interactive use.

Check `run/radical.log` for `RESULT exit 0`, `run/frames.tsv` for the number of frames and `run/icall-report.txt` for actual calls. A successful launch alone does not test drawing. Inspect `run/render/shot-<frame>-backbuffer.png` and the draw counts, and check the scene reached. Some headless front ends keep running after the guest exits, so set a host timeout as well.
