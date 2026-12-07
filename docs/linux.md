# Native Linux Host Plan

Radical runs Unity games on Windows (`hosts/pc`, D3D11) and PS Vita (`hosts/vita`, sceGxm). This document scopes a **native Linux x86-64 host**, headless first, so Radical can run `ctest`, frame checks (`RADICAL_RENDER_SHOT`), and full game routes natively on Linux (Colab VMs, GitHub Actions runners) and later grow into a windowed Linux / Steam Deck target.

## 1. Subsystem Scope and Effort

Most of Radical is already portable C++17 because of the PS Vita port (`runtime/serialize/io.cpp`, `runtime/audio/bank_io.cpp`, `runtime/audio/output.cpp`, `runtime/render/texture_pack_file.cpp`, `runtime/core/log.cpp`, `runtime/core/native_thread.cpp`, `runtime/core/profile.cpp`, `runtime/core/sha256.cpp`, and `runtime/core/trophy_win32.cpp` already have POSIX or portable branches). The remaining work is concentrated in the OS glue, icall ABI thunks, host loader, and graphics backend:

| Area | Current State | Linux Headless Equivalent | Effort |
|---|---|---|---|
| **Build system** (`CMakeLists.txt`, `render.cmake`, `input.cmake`) | `WIN32` / `VITA` branches only; `radical` and `ctest` gated on `WIN32` | Add Linux x86_64 (`CMAKE_SYSTEM_NAME == "Linux"` + `x86_64`) branches, `-ldl`, native `radical` + `ctest` targets, optional `-DRADICAL_DXVK_NATIVE_DIR`; reject unsupported targets at configure time | Small (0.5d) |
| **Platform layer** (`runtime/core/platform.h`) | `platform_win32.cpp` (QPC, WaitableTimer, PSAPI, `CreateDirectoryW`, `EnumDisplaySettingsW`, `GetUserDefaultUILanguage`) | `runtime/core/platform_posix.cpp`: `clock_gettime(CLOCK_MONOTONIC)`, `nanosleep` + short spin `sleep_until`, `/proc/self/statm` & `/proc/self/status` memory stats, `mkdir`, POSIX `LC_ALL`/`LANG` -> `SystemLanguage`, default headless display mode, `target() = "pc"` | Small (0.5d) |
| **Icall thunks & ABI** (`runtime/scripting/`) | `stubs_win64.cpp` (`VirtualAlloc`, Win64 asm, `.seh_*`), `abi::win64_returns_in_memory` | `runtime/scripting/stubs_sysv_x64.cpp` (`mmap`, SysV AMD64 asm saving `rdi,rsi,rdx,rcx,r8,r9,xmm0..7` with `.cfi_*` DWARF unwind, zeroing `rax,rdx,xmm0,xmm1` on stub return) + `abi::sysv_x64_returns_in_memory(size > 16)` | Medium (0.5–1d) |
| **Audio** (`runtime/audio/`) | `output_wasapi.cpp` on Win32; `output.cpp` already implements `NullOutput`, `WavOutput`, and `make_device_output() -> nullptr` on non-Win32/non-Vita | Works out of the box for `RADICAL_AUDIO=null` and `RADICAL_AUDIO=wav:<path>` (Phase 3 later: PipeWire/PulseAudio or SDL audio) | Trivial (already done) |
| **Input** (`runtime/input/`) | `window_win32.cpp` + `xinput_win32.cpp` on Win32; `input.cpp` + `script.cpp` portable | `runtime/input/input_headless.cpp`: null hardware devices + `RADICAL_INPUT_SCRIPT` support (Phase 3 later: SDL2/SDL3 keyboard/mouse/gamepad) | Trivial (0.25d) |
| **Host & loader** (`hosts/common/host_common.cpp`, `hosts/linux/main.cpp`) | `hosts/pc/main.cpp`: `wmain`, `LoadLibraryExW`/`GetProcAddress`, Win32 CNG `BCrypt*` SHA-256, `BCryptGenRandom` IAT patch, Win32 SEH crash handler | Shared OS-neutral desktop host in `hosts/common/host_common.cpp` + thin Linux OS layer in `hosts/linux/main.cpp`: `dlopen(RTLD_NOW \| RTLD_LOCAL)` / `dlsym` / `dl_iterate_phdr`, portable `radical::Sha256`, POSIX paths/env, `sigaltstack` + `sigaction` + `backtrace()` | Medium (1d) |
| **Renderer** (`runtime/gfx/`) | `runtime/gfx/d3d11/device_d3d11.cpp` (D3D11 + DXGI swapchain + `HWND`) | Phase 1: `runtime/gfx/null/device_null.cpp` for non-GPU builds/tests. Phase 2: compile `device_d3d11.cpp` against **DXVK-native** + **Mesa lavapipe** in offscreen headless mode (no swapchain/window) | Medium (1–1.5d) |
| **GameAssembly** (`dn2cpp` Linux `.so`) | `tools/recovered/build.py` and `colab_build.py` already transpile on Linux; `dn2cpp_radical.h` already defines `RADICAL_DN2CPP_EXPORT` (`visibility("default")`) and `Il2CppNativeChar = char` | Compile `dn2cpp`-generated C++ + `dn2cpp_radical.cpp` + `dn2cpp_gc_pc.c` with native `g++ -shared -fPIC` into `GameAssembly.so`; verify POSIX `dlopen`/`dlsym` plugin lookup and GC roots | Medium (0.5–1d) |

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

### Headless Offscreen Path (No Window / No Swapchain)
When `RADICAL_WINDOW=hidden` on Linux (the default for headless builds; `normal`/`noactivate` logs a one-time warning and renders offscreen):
- Default `DXVK_WSI_DRIVER` to `SDL2` if unset and dynamically `dlopen("libSDL2-2.0.so.0")` to call `SDL_Init(SDL_INIT_VIDEO)` before `D3D11CreateDevice`. DXVK-native's SDL2 WSI queries Vulkan instance extensions via SDL2, which requires an X11 or Wayland display server (SDL2's `dummy` and `offscreen` drivers do not expose Vulkan extensions). On display-less servers, containers, or CI/Colab VMs, wrap runs in `xvfb-run -a`:
  ```bash
  VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
    RADICAL_WINDOW=hidden RADICAL_AUDIO=null \
    xvfb-run -a ./build/radical --game ... --frames 300
  ```
  Radical keeps zero build-time SDL2 dependency. If no GPU device can be created, Radical logs an error and exits non-zero when `RADICAL_RENDER_SHOT` is set.
- Call `D3D11CreateDevice` directly with no `IDXGISwapChain` and no Radical-owned window.
- Allocate the backbuffer (`bb_tex_`) as a regular offscreen `ID3D11Texture2D` (`DXGI_FORMAT_R8G8B8A8_UNORM`, `D3D11_USAGE_DEFAULT`, `D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE`) paired with an offscreen depth-stencil texture; creation failures log the `HRESULT` and fail device init.
- `present()` calls `ctx_->Flush()`.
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
- `runtime/dn2cpp/dn2cpp_radical.h` already sets `RADICAL_DN2CPP_EXPORT` to `__attribute__((visibility("default")))` and `Il2CppNativeChar` to `char` on non-Windows targets, and `dn2cpp_radical.cpp` already has the `#else ::dlsym(...)` P/Invoke path.
- **C ABI difference:** System V AMD64 returns trivial structs up to 16 bytes in registers (`rax+rdx` / `xmm0+xmm1`) and larger structs (`> 16` bytes) via a hidden return pointer in `rdi`, whereas Win64 uses a hidden pointer in `rcx` for any size not in `{1, 2, 4, 8}`. `stubs_sysv_x64.cpp` and `abi::sysv_x64_returns_in_memory` handle this cleanly.

## 5. Risks and Mitigations

| Risk | Mitigation |
|---|---|
| **Lavapipe CPU rendering speed** | Keep default headless test routes short and reuse cached DXVK pipeline/shader state on the VM; use hardware Vulkan where available. |
| **Pixel differences vs Windows D3D11** | Software Vulkan (lavapipe) and GPU D3D11 drivers can differ slightly in rasterization tie-breaking, filtering, or half-float rounding. Verify run-to-run determinism on Linux (target: 0.0 MAD) and measure MAD vs Windows D3D11 baselines; use Linux for Linux-vs-Linux A/B checks. |
| **Deterministic RNG seeding** | Windows host patches `bcrypt!BCryptGenRandom` in `GameAssembly.dll`'s IAT for `RADICAL_FIXED_DT` runs; Linux ELF `.so` does not use `bcrypt.dll`. Add a portable deterministic RNG seed hook (or `dn2cpp` runtime env/callback) in the renderer/GameAssembly phase if non-determinism appears. |
| **Native P/Invoke plugins** | Windows games ship `.dll` plugins (`Plugins/x86_64`); ports that rely on them must either stub them at the managed level (already done for Steam/FMOD in Rubinite and T2D) or provide Linux `.so` equivalents. |
| **Case-sensitive filesystems** | Windows NTFS is case-insensitive while Linux filesystems (ext4, tmpfs) are case-sensitive. Game data, `StreamingAssets`, save paths, or pack/manifest entries whose letter case differs from what managed code or manifests request will fail to open on Linux; verify path casing in ports and tests, and keep game-specific filename normalization in the port or add a generic case-insensitive asset lookup fallback only if multiple games require it. |
| **DXVK-native Meson build time** | Build DXVK-native once per VM/CI cache with only `d3d11` + `dxgi` enabled and link against the cached prefix. |

## 6. Phased Delivery

1. **PR 1 (Engine + Headless Host + Non-GPU `ctest`):** `docs/linux.md`, Linux CMake configuration, `platform_posix.cpp`, `stubs_sysv_x64.cpp` + SysV ABI rules, `input_headless.cpp`, `device_null.cpp`, `hosts/linux/main.cpp`, non-GPU `ctest` passing on Linux.
2. **PR 2 (DXVK-Native Headless Renderer + T2D Verification):** DXVK-native + lavapipe offscreen path in `device_d3d11.cpp`, GPU `ctest` on Linux, headless T2D frame capture, run-to-run determinism check, and pixel comparison against Windows D3D11. (First-class Linux `GameAssembly.so` build pipeline integration will land separately in `tools/recovered/build.py`.)
3. **Phase 3 (Later):** Windowed SDL2/SDL3 host, real keyboard/mouse/gamepad input, desktop audio output, and Steam Deck validation.
