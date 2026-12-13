# Native Linux x86-64 Host

Radical runs Unity games on Windows (`hosts/pc`, D3D11), PS Vita (`hosts/vita`, `sceGxm`), and **native Linux x86-64** (`hosts/linux`, headless). Phases 1 (#301) and 2 (#315) have landed on `main`, enabling native Linux builds, `ctest`, and headless offscreen D3D11 rendering via DXVK-native + Vulkan (including CPU-only hosts via Mesa lavapipe). The `dn2cpp` `GameAssembly.so` build pipeline (`tools/recovered/build.py --arch linux-x64`, #350) has landed too ([section 4](#4-gameassembly-on-linux-dn2cpp-so)). A windowed desktop / Steam Deck host is planned.

## Building and testing on Linux

```bash
# Headless build without GPU (null renderer, runs non-GPU ctest):
cmake -G Ninja -B build-linux
cmake --build build-linux
ctest --test-dir build-linux --output-on-failure

# Headless GPU build with DXVK-native (runs GPU ctest and RADICAL_RENDER_SHOT):
cmake -G Ninja -B build-linux -DRADICAL_DXVK_NATIVE_DIR=/opt/dxvk-native
cmake --build build-linux
VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
  xvfb-run -a ctest --test-dir build-linux --output-on-failure
```

## 1. Subsystem Implementation Status

Most of Radical is portable C++17 shared with Windows and PS Vita. The Linux x86-64 host layers are:

| Area | Status | Implementation |
|---|---|---|
| **Build system** (`CMakeLists.txt`, `render.cmake`, `input.cmake`) | Landed (#301, #315) | Linux x86-64 target detection (`RADICAL_LINUX_X64`), `-ldl`, native `radical` + `ctest` targets, `-DRADICAL_DXVK_NATIVE_DIR` / `pkg-config` DXVK-native discovery, `RADICAL_HAS_GPU` test gating; rejects unsupported targets at configure time |
| **Platform layer** (`runtime/core/platform_posix.cpp`) | Landed (#301) | `clock_gettime(CLOCK_MONOTONIC)`, `nanosleep` + short spin `sleep_until`, `/proc/self/statm` & `/proc/self/status` memory stats, `mkdir`, POSIX `LC_ALL`/`LANG` -> `SystemLanguage`, default headless display mode, `target() = "pc"` |
| **Icall thunks & ABI** (`runtime/scripting/stubs_sysv_x64.cpp`, `abi.cpp`) | Landed (#301) | `mmap` executable thunks, SysV AMD64 asm saving `rdi,rsi,rdx,rcx,r8,r9,xmm0..7` with `.cfi_*` DWARF unwind, zeroing `rax,rdx,xmm0,xmm1` on stub return, and `abi::sysv_x64_returns_in_memory(size > 16)` |
| **Audio** (`runtime/audio/output.cpp`) | Landed | `RADICAL_AUDIO=null` and `RADICAL_AUDIO=wav:<path>` work out of the box (Phase 3 planned: PipeWire/PulseAudio or SDL desktop audio) |
| **Input** (`runtime/input/input_headless.cpp`) | Landed (#301) | Null hardware devices with full `RADICAL_INPUT_SCRIPT` support (Phase 3 planned: desktop keyboard/mouse/gamepad) |
| **Host & loader** (`hosts/common/host_common.cpp`, `hosts/linux/main.cpp`) | Landed (#301) | Shared OS-neutral desktop host in `hosts/common/host_common.cpp` + thin Linux OS layer in `hosts/linux/main.cpp`: `dlopen(RTLD_NOW \| RTLD_LOCAL)` / `dlsym` / `dl_iterate_phdr`, portable `radical::Sha256`, POSIX paths/env, `sigaltstack` + `sigaction` + `backtrace()` |
| **Renderer** (`runtime/gfx/`) | Landed (#301, #315) | `runtime/gfx/null/device_null.cpp` when DXVK-native is absent; `runtime/gfx/d3d11/device_d3d11.cpp` compiled against **DXVK-native** + Vulkan / **Mesa lavapipe** in offscreen headless mode (offscreen back buffer; a tiny hidden swap chain only ends DXVK's frames) when present |
| **GameAssembly** (`dn2cpp` Linux `.so`) | Landed (#350) | `tools/recovered/build.py --arch linux-x64` transpiles with `dn2cpp`, links `GameAssembly.so` and packages it under `<work>/recovered-build/linux-x64-dn2cpp/` ([section 4](#4-gameassembly-on-linux-dn2cpp-so)); `dn2cpp_radical.h` sets `RADICAL_DN2CPP_EXPORT` (`visibility("default")`) and `Il2CppNativeChar = char`, and `dn2cpp_radical.cpp` has the `dlsym` P/Invoke path |

## 2. Renderer Design: DXVK-Native + Mesa Lavapipe

### Why DXVK-Native
- **Single D3D11 backend:** Keeps `runtime/gfx/d3d11/device_d3d11.cpp` as the shared PC backend across Windows and Linux.
- **Native DXBC shader support:** Unity PC game data ships compiled DXBC shaders; DXVK translates DXBC to SPIR-V directly, avoiding a separate shader cross-compiler (`dxbc -> SPIR-V`) and duplicate pipeline state/binding code.
- **Hardware & headless CPU support:** Targets standard Vulkan 1.3, so it runs on real Linux/Steam Deck GPUs (RADV, ANV, NVIDIA) and headlessly on CPU-only servers/CI/Colab VMs via **Mesa lavapipe** (`VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` or `lvp_icd.x86_64.json`, `mesa-vulkan-drivers`).

### Dependency, License, and Integration
- **Upstream repository:** `doitsujin/dxvk` (DXVK-native is integrated in upstream DXVK; verified with `v2.6.1`).
- **License:** **zlib License** (permissive; compatible with Radical's MIT code).
- **Reproducible DXVK-native build & install (Ubuntu 24.04 x86-64):**
  ```bash
  sudo apt-get install -y meson ninja-build cmake g++ pkg-config \
    mesa-vulkan-drivers libvulkan-dev glslang-tools libsdl2-dev xvfb

  git clone --depth 1 --branch v2.6.1 --recurse-submodules --shallow-submodules \
    https://github.com/doitsujin/dxvk.git /tmp/dxvk-src
  meson setup /tmp/dxvk-build /tmp/dxvk-src \
    --buildtype=release \
    --prefix=/opt/dxvk-native \
    -Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false \
    -Denable_d3d11=true -Denable_dxgi=true
  ninja -C /tmp/dxvk-build install
  ```
  `meson install` writes `libdxvk_d3d11.so*` and `libdxvk_dxgi.so*` under `<prefix>/lib` (or `<prefix>/lib/x86_64-linux-gnu`) and headers (`directx/d3d11.h`, `windows/...`) under `<prefix>/include/dxvk/` (manual copies of `include/native/` are also supported).
- **CMake discovery & shipping:** Because DXVK is a Meson project rather than CMake, Radical does not vendor it or pull it implicitly with `FetchContent`; instead CMake discovers an installed DXVK-native prefix via `-DRADICAL_DXVK_NATIVE_DIR=<prefix>` (failing at configure time if `libdxvk_d3d11`/`libdxvk_dxgi` or `d3d11.h` is missing) or `pkg-config` (`dxvk-d3d11`, `dxvk-dxgi`), falling back to `device_null.cpp` when absent so non-GPU builds stay fast and dependency-free.
  `runtime/render/render.cmake` sets `DT_RPATH` (`-Wl,--disable-new-dtags -Wl,-rpath,$ORIGIN -Wl,-rpath,<dxvk_lib_dir>`) so transitive `libdxvk_d3d11 -> libdxvk_dxgi` works both in the build tree and when shipping `libdxvk_d3d11.so*` and `libdxvk_dxgi.so*` directly beside `radical` (no `LD_LIBRARY_PATH` needed).

### Headless Offscreen Path (No Visible Window)
When `RADICAL_WINDOW=hidden` on Linux (the default for headless builds; `normal`/`noactivate` logs a one-time warning and renders offscreen):
- Default `DXVK_WSI_DRIVER` to `SDL2` if unset and dynamically `dlopen("libSDL2-2.0.so.0")` to call `SDL_Init(SDL_INIT_VIDEO)` before `D3D11CreateDevice`. DXVK-native's SDL2 WSI queries Vulkan instance extensions via SDL2, which requires an X11 or Wayland display server (SDL2's `dummy` and `offscreen` drivers do not expose Vulkan extensions). On display-less servers, containers, or CI/Colab VMs, wrap runs in `xvfb-run -a`:
  ```bash
  VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
    RADICAL_WINDOW=hidden RADICAL_AUDIO=null \
    xvfb-run -a ./build-linux/radical --game "<game folder>" \
      --game-assembly "<work>/recovered-build/linux-x64-dn2cpp/GameAssembly.so" --frames 300
  ```
  Radical keeps zero build-time SDL2 dependency. If no GPU device can be created, Radical logs an error and exits non-zero when `RADICAL_RENDER_SHOT` is set.
- Call `D3D11CreateDevice` directly with no `IDXGISwapChain`; the game renders into an offscreen back buffer (next item), not into a window.
- Allocate the backbuffer (`bb_tex_`) as a regular offscreen `ID3D11Texture2D` (`DXGI_FORMAT_R8G8B8A8_UNORM`, `D3D11_USAGE_DEFAULT`, `D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE`) paired with an offscreen depth-stencil texture; creation failures log the `HRESULT` and fail device init.
- `present()` presents a 16x16 swap chain on a hidden SDL2 window, made through DXVK's own presenter interface
  (`IDXGIVkSwapChainFactory`, not DXGI) and never drawn into. DXVK ends a frame only in a swap chain's Present: without
  one, a context recycles none of its descriptor sets (up to ~98,000 of them) and the CPU can run any number of frames
  ahead of the GPU. On lavapipe every descriptor set is its own memory mapping, so long runs hit `vm.max_map_count`
  (65530) and crashed in `vkAllocateDescriptorSets`. With the frame swap chain the CPU stays within DXVK's frame latency
  of the GPU, as with a window on Windows, so a lavapipe run takes the time lavapipe needs to render every frame.
  DXGI's own swap chain isn't used because its Present divides by the display's refresh rate, which is 0 Hz on Xvfb. If
  the window or swap chain can't be made (no SDL2 WSI), `present()` falls back to `ctx_->Flush()` and logs a warning.
- `read_pixels()` and `copy_backbuffer()` use the existing `D3D11_USAGE_STAGING` copy + `Map` path unchanged, so `RADICAL_RENDER_SHOT` and GrabPass work identically to Windows.
- `resize()` recreates the offscreen color and depth textures.

### Fallback Alternative
If DXVK-native proves impractical (e.g., header/COM ABI friction or lavapipe driver issues), the fallback is a dedicated Vulkan `gfx::Device` paired with a DXBC-to-SPIR-V translator (such as `dxvk`'s standalone `dxbc` library or `spirv-cross`/custom translator). That duplicates ~1,600 lines of state caching, resource management, and shader reflection, so DXVK-native is strongly preferred unless blocked.

## 3. Window, Input, and Audio

- **Headless first:**
  - `RADICAL_WINDOW=hidden` creates no window (and is the default on headless Linux builds).
  - `runtime/input/input_headless.cpp` provides null hardware input while keeping `RADICAL_INPUT_SCRIPT` fully functional for deterministic replay routes.
  - `RADICAL_AUDIO=null` and `RADICAL_AUDIO=wav:<path>` already work via `runtime/audio/output.cpp`.
- **Windowed phase (later):** Add an optional SDL2/SDL3 window + input + audio backend for desktop Linux and Steam Deck, passing the SDL surface/window to DXVK-native's WSI swapchain when `RADICAL_WINDOW=normal`.

## 4. GameAssembly on Linux (`dn2cpp` `.so`)

- Linux cannot load Windows PE `GameAssembly.dll` binaries directly; games run from their `dn2cpp` recovered/direct-Mono builds compiled natively as Linux ELF shared libraries (`GameAssembly.so`).
- `tools/recovered/build.py --arch linux-x64` is the first-class Linux `GameAssembly.so` target (`dn2cpp` only and default):
  ```bash
  python3 -I tools/recovered/build.py --pack <game-pack> --work <work> --arch linux-x64 \
    --game "<game folder>" [--dn2cpp <dn2cpp>] [--dotnet <dotnet11>]
  ```
  - On Linux, `repair`/`link` compile and run `RecoveredRepairs.exe` via Mono (`csc`/`mcs` + `mono`, overridable with `RADICAL_CSC`/`RADICAL_MONO`).
  - `il2cpp` transpiles against the host's Linux `.NET 11` `System.Private.CoreLib.dll` (so BCL I/O/OS calls lower directly to `dn2cpp`'s POSIX `SystemNative_*` runtime), compiles `dn2cpp_runtime` + `dn2cpp_gc` (`dn2cpp_gc_pc.c`) with `-DCMAKE_POSITION_INDEPENDENT_CODE=ON` under `<work>/recovered/dn2cpp-rt-linux-x64`, compiles the bridge (`dn2cpp_radical.cpp`, `dn2cpp_openssl_aes.cpp`) and generated units with `-fPIC`, and links `GameAssembly.so` with `-Wl,-z,defs`, LP64 `--wrap` P/Invoke hooks, and `-lpthread -ldl -lm`.
  - `runtime/dn2cpp/dn2cpp_openssl_aes.cpp` supplies a self-contained FIPS 197 AES-128/192/256 (ECB/CBC/CFB8/CFB128 + PKCS7) implementation of the `.NET` Linux `System.Security.Cryptography.Native.OpenSsl` symmetric cipher PAL exports (`CryptoNative_EvpAes*` / `CryptoNative_EvpCipher*`), avoiding a runtime `libcrypto` dependency while `-Wl,-z,defs` catches any unresolved native symbols at link time.
  - `package` writes `<work>/recovered-build/linux-x64-dn2cpp/` containing `GameAssembly.so`, `build-info.json`, and `radical-manifest.txt` (`backend dn2cpp` + `GameAssembly.so <sha256>`).
  - The stages need a Linux host: the `il2cpp` stage refuses any other (`dn2cpp_build_pc`) and checks that `CC`/`CXX` target `x86_64-*-linux*`. `--backend il2cpp` is refused for `linux-x64`.
- Run the packaged build with the Linux `radical`. The host reads `radical-manifest.txt` beside the library, checks its SHA-256, and takes no `--il2cpp-data` for a `dn2cpp` build:
  ```bash
  RADICAL_WINDOW=hidden RADICAL_AUDIO=null ./build-linux/radical --game "<game folder>" \
    --game-assembly "<work>/recovered-build/linux-x64-dn2cpp/GameAssembly.so" --frames 300
  ```
  Add `VK_ICD_FILENAMES=...` and `xvfb-run -a` as in [section 2](#headless-offscreen-path-no-visible-window) for a DXVK-native build.
- `runtime/dn2cpp/dn2cpp_radical.h` already sets `RADICAL_DN2CPP_EXPORT` to `__attribute__((visibility("default")))` and `Il2CppNativeChar` to `char` on non-Windows targets, and `dn2cpp_radical.cpp` handles LP64 `dn2cpp_pinvoke_set_resolver` wrapping, POSIX `dlsym`, and deterministic RNG wrapping (`RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG`).
- **C ABI difference:** System V AMD64 returns trivial structs up to 16 bytes in registers (`rax+rdx` / `xmm0+xmm1`) and larger structs (`> 16` bytes) via a hidden return pointer in `rdi`, whereas Win64 uses a hidden pointer in `rcx` for any size not in `{1, 2, 4, 8}`. `stubs_sysv_x64.cpp` and `abi::sysv_x64_returns_in_memory` handle this cleanly.

## 5. Risks and Mitigations

| Risk | Mitigation |
|---|---|
| **Lavapipe CPU rendering speed** | Keep default headless test routes short and reuse cached DXVK pipeline/shader state on the VM; use hardware Vulkan where available. |
| **Pixel differences vs Windows D3D11** | Software Vulkan (lavapipe) and GPU D3D11 drivers can differ slightly in rasterization tie-breaking, filtering, or half-float rounding. Verify run-to-run determinism on Linux (target: 0.0 MAD) and measure MAD vs Windows D3D11 baselines; use Linux for Linux-vs-Linux A/B checks. |
| **Deterministic RNG seeding** | Windows host patches `bcrypt!BCryptGenRandom` in `GameAssembly.dll`'s IAT for `RADICAL_FIXED_DT` runs; Linux ELF `GameAssembly.so` links `-Wl,--wrap=SystemNative_GetCryptographicallySecureRandomBytes` (`RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG`), feeding the same locked xorshift64 stream (`0x9E3779B97F4A7C15`) whenever `RADICAL_FIXED_DT` is active (`Interop.GetRandomBytes` is already deterministic in `dn2cpp`). |
| **Native P/Invoke plugins** | Windows games ship `.dll` plugins (`Plugins/x86_64`); ports that rely on them must either stub them at the managed level (already done for Steam/FMOD in Rubinite and T2D) or provide Linux `.so` equivalents. |
| **Case-sensitive filesystems** | Windows NTFS is case-insensitive while Linux filesystems (ext4, tmpfs) are case-sensitive. Game data, `StreamingAssets`, save paths, or pack/manifest entries whose letter case differs from what managed code or manifests request will fail to open on Linux; verify path casing in ports and tests, and keep game-specific filename normalization in the port or add a generic case-insensitive asset lookup fallback only if multiple games require it. |
| **DXVK-native Meson build time** | Build DXVK-native once per VM/CI cache with only `d3d11` + `dxgi` enabled and link against the cached prefix. |

## 6. Phased Delivery

1. **Phase 1 — Landed (#301):** `docs/linux.md`, Linux CMake configuration, `platform_posix.cpp`, `stubs_sysv_x64.cpp` + SysV ABI rules, `input_headless.cpp`, `device_null.cpp`, shared `hosts/common/host_common.cpp` + `hosts/linux/main.cpp`, and non-GPU `ctest` passing on Linux.
2. **Phase 2 — Landed (#315):** DXVK-native discovery (`-DRADICAL_DXVK_NATIVE_DIR` / `pkg-config`) and headless offscreen D3D11 rendering in `device_d3d11.cpp` with `RADICAL_HAS_GPU`-gated GPU `ctest`.
3. **Linux `GameAssembly.so` pipeline — Landed (#350):** `--arch linux-x64` in `tools/recovered/build.py`, LP64 P/Invoke + deterministic `SystemNative_GetCryptographicallySecureRandomBytes` wrappers in `dn2cpp_radical.cpp`, self-contained `dn2cpp_openssl_aes.cpp` + `-Wl,-z,defs`, end-to-end Linux builds for T2D and Rubinite, and headless Rubinite verification against Windows D3D11.
4. **Phase 3 (planned):** Windowed SDL2/SDL3 host, real keyboard/mouse/gamepad input, desktop audio output, and Steam Deck validation.
