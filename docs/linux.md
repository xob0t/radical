# Native Linux x86-64 Host

Radical builds natively on Linux x86-64 (`hosts/linux/main.cpp` + shared `hosts/common/host_common.cpp`) for headless testing, `ctest`, offscreen D3D11 rendering via DXVK-native + Vulkan (including CPU-only Mesa lavapipe), and `dn2cpp` `GameAssembly.so` builds. A windowed desktop / Steam Deck host is planned.

## Build and test

```bash
# Null renderer (no GPU dependencies):
cmake -G Ninja -B build-linux && cmake --build build-linux
ctest --test-dir build-linux --output-on-failure

# Offscreen D3D11 via DXVK-native + Mesa lavapipe:
cmake -G Ninja -B build-linux -DRADICAL_DXVK_NATIVE_DIR=/opt/dxvk-native
cmake --build build-linux
VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
  xvfb-run -a ctest --test-dir build-linux --output-on-failure
```

## Architecture

- **Platform & ABI:** `runtime/core/platform_posix.cpp` (`CLOCK_MONOTONIC`, `nanosleep`, `/proc/self/statm`, POSIX locale), `runtime/scripting/stubs_sysv_x64.cpp` (`mmap` thunks, SysV AMD64 ABI with `abi::sysv_x64_returns_in_memory(size > 16)`), `runtime/input/input_headless.cpp` (`RADICAL_INPUT_SCRIPT`), and `runtime/audio/output.cpp` (`null` / `wav:`).
- **Host:** `dlopen`/`dlsym`/`dl_iterate_phdr`, portable `Sha256`, and `sigaltstack`/`sigaction`/`backtrace()` crash handling.
- **Renderer:** Falls back to `runtime/gfx/null/device_null.cpp` when DXVK-native is absent. When discovered via `-DRADICAL_DXVK_NATIVE_DIR=<prefix>` or `pkg-config` (`dxvk-d3d11`, `dxvk-dxgi`), compiles `runtime/gfx/d3d11/device_d3d11.cpp` with `DT_RPATH` (`$ORIGIN` and `<dxvk_lib_dir>`) so `libdxvk_d3d11.so*` and `libdxvk_dxgi.so*` work beside `radical` without `LD_LIBRARY_PATH`.

## DXVK-native setup and headless rendering

Build DXVK-native (zlib license, verified with `v2.6.1`) with only D3D11 and DXGI enabled:

```bash
sudo apt-get install -y meson ninja-build cmake g++ pkg-config \
  mesa-vulkan-drivers libvulkan-dev glslang-tools libsdl2-dev xvfb
git clone --depth 1 --branch v2.6.1 --recurse-submodules --shallow-submodules \
  https://github.com/doitsujin/dxvk.git /tmp/dxvk-src
meson setup /tmp/dxvk-build /tmp/dxvk-src --buildtype=release --prefix=/opt/dxvk-native \
  -Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false -Denable_d3d11=true -Denable_dxgi=true
ninja -C /tmp/dxvk-build install
```

With `RADICAL_WINDOW=hidden` (default on Linux), `device_d3d11.cpp` dynamically `dlopen`s `libSDL2-2.0.so.0` (`DXVK_WSI_DRIVER=SDL2`, zero build-time SDL2 dep), creates an offscreen RGBA8 backbuffer + depth texture, and presents a 16×16 hidden `IDXGIVkSwapChainFactory` swap chain so DXVK recycles descriptor sets instead of hitting `vm.max_map_count` on lavapipe. Wrap display-less runs in `xvfb-run -a`. `RADICAL_RENDER_SHOT` and `GrabPass` use the standard D3D11 staging readback path.

## `GameAssembly.so` (`--arch linux-x64`)

Linux executes `dn2cpp`-compiled ELF shared libraries (`--backend il2cpp` is refused):

```bash
python3 -I tools/recovered/build.py --pack <game-pack> --work <work> --arch linux-x64 \
  --game "<game folder>" [--dn2cpp <dn2cpp>] [--dotnet <dotnet11>]

VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
  RADICAL_WINDOW=hidden RADICAL_AUDIO=null \
  xvfb-run -a ./build-linux/radical --game "<game folder>" \
  --game-assembly "<work>/recovered-build/linux-x64-dn2cpp/GameAssembly.so" --frames 300
```

- `repair`/`link` invoke Mono `csc`/`mcs` + `mono` (`RADICAL_CSC`/`RADICAL_MONO` override).
- `il2cpp` transpiles against Linux `.NET 11` `System.Private.CoreLib.dll` (POSIX `SystemNative_*`), compiles `dn2cpp` + `dn2cpp_radical.cpp` + self-contained FIPS 197 `runtime/dn2cpp/dn2cpp_openssl_aes.cpp` (no `libcrypto` dep) with `-fPIC`, and links `GameAssembly.so` with `-Wl,-z,defs` and `-Wl,--wrap=SystemNative_GetCryptographicallySecureRandomBytes` (feeding the same deterministic xorshift64 stream under `RADICAL_FIXED_DT` as Windows' `BCryptGenRandom` IAT hook).
- `package` writes `<work>/recovered-build/linux-x64-dn2cpp/{GameAssembly.so,build-info.json,radical-manifest.txt}`.

## Notes

- **Case sensitivity:** Linux filesystems are case-sensitive; verify asset, `StreamingAssets`, and save path casing in ports.
- **Native plugins:** Windows `.dll` plugins must be stubbed in managed compat or supplied as Linux `.so` equivalents.
- **Pixel parity:** Lavapipe and Windows GPU D3D11 drivers can differ slightly in rasterization/half-float rounding; compare Linux runs against Linux baselines.
