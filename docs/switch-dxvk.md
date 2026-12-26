# Native Switch D3D11

The optional Switch GPU backend reuses Radical's D3D11 renderer and Unity's
shipped DXBC. DXVK-native translates the shader bytecode and maps D3D11 to
Vulkan. Mesa NVK talks directly to Horizon via libnx. The NRO statically
links the stack. This path needs neither Wine nor an installed Vulkan loader.

## Build and check the dependencies

Run these commands at the repository root on a Linux Docker host. The SDK
image pins devkitA64 and libnx. The initial build fetches DXVK and the NVK
archive over HTTPS. Build products stay under the ignored work directory.

```sh
mkdir -p work/switch-dxvk
docker build -t radical-switch-dxvk tools/switch/dxvk
docker run --rm -e JOBS=4 \
  -v "$PWD/tools/switch/dxvk:/scripts:ro" \
  -v "$PWD/work/switch-dxvk:/work" \
  radical-switch-dxvk bash /scripts/build.sh /work
```

The standalone `work/switch-dxvk/smoke.nro` needs no game files. It creates a
1280x720 flip-model swap chain, clears it green, checks a GPU readback and
presents once. It replaces `sdmc:/radical-dxvk.log`. A pass requires
`pixel ff00ff00`, `green 00000000`, `present 00000000` and `done 00000000`.
A zero pixel or missing final record is a failed check.

Mount `work/switch-dxvk/prefix` read-only at `/dxvk` in the engine build
container and configure the Switch build with
`-DRADICAL_SWITCH_DXVK_DIR=/dxvk`. Keep the toolchain's PIC flags.
Omit the prefix for the null device. The window is libnx's default
`NWindow`, presented through `VK_NN_vi_surface`. The host owns the applet
loop. The DXVK WSI exposes one 60 Hz SDR surface and does not switch the
physical display mode.

## Versions and limits

* [DXVK v2.6.1](https://github.com/doitsujin/dxvk/tree/2b1a284f8453baa2bd193709b67e5183074c74ba)
  uses the [zlib license](../tools/switch/dxvk/DXVK-LICENSE). Our
  [patch](../tools/switch/dxvk/switch.patch) changes the dedicated build
  checkout to use static libraries, a single logger, a static Vulkan entry
  point and the [libnx WSI](../tools/switch/dxvk/wsi_nx.cpp). Desktop thread
  scheduling, dynamic DLL lookup, D3D9 annotation forwarding and EDID parsing
  are omitted on this target.
* [Mesa Switch 26.2.4](https://github.com/danfromtico/mesa-switch/tree/0ff52079ca9e9e837ed27eb95a8d239f439a1864)
  uses MIT and component-specific licenses. The build extracts only
  `libvulkan.a` from a SHA-256-pinned public `autorunhq/switch-dev` image
  layer. Review upstream license notices before distributing a linked NRO.
* Tests used a modified [Ryujinx 1.4.0](https://github.com/Ryubing/Ryujinx)
  (`a2b812725bc48c27f7bab7cf45b3c41a127f1019`) with software Vulkan.
  Stock builds failed to reserve NVK's fixed GPU addresses correctly.
  Running complete games also needed fixes for adjacent free ranges,
  NVK buffer spans, indirect vertex uniforms, Maxwell PRMT instructions
  and ARM64 instruction translation. The emulator also needed correct A8
  clears, completion waits for GPU work, and a valid single mip level for
  the 1x1 placeholder texture. A firmware-free profile reporting Horizon
  3.0.0 hit libnx's 512-entry submission limit. With 4.0.0 reported, the
  same 1,245-entry test completed and read back the expected color.
  Use a fresh emulator profile with an empty Mesa shader cache for each
  test. A reused cache caused a compute shader decoding failure. Eden
  failed at the first NVK channel submission.
* The standalone check exercises device creation, clearing, readback and
  presentation. For a game, capture multiple frames with the
  [bounded diagnostic options](switch.md#bounded-diagnostics).
  Check the images and both guest and emulator logs. A clear can pass
  while vertex shader constants are read incorrectly and draws disappear.
  Software emulation cannot establish console performance or compatibility.
