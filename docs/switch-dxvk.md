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
1280Р“вЂ”720 flip-model swap chain, clears it green, checks a GPU readback and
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
* The smoke check passed on a local build of Ryujinx 1.4.0
  (`a2b812725bc48c27f7bab7cf45b3c41a127f1019`) with a fix to record fixed
  GPU virtual address reservations at the requested offset. The unmodified
  emulator recorded the start of the free range instead, so NVK failed to
  map the first buffer. The NRO includes the default libnx icon and NACP
  metadata for this emulator. Eden failed on the first NVK channel
  submission. This backend is experimental. A successful device check
  does not establish game compatibility or console performance.
