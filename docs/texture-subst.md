# Texture substitution

Whole-texture substitution (`texture_subst: 3` in `tools/api.json`) lets a port replace serialized `Texture2D` assets offline with device-native texels (`runtime/render/texture_subst.{h,cpp}`, `texture_subst_manifest.h`, `tools/texture-subst/subst.py`) without modifying game code or draw-time logic. (Unlike the frozen [LoadImage texture pack](texture-pack.md), this covers serialized `Texture2D` assets 1-to-1.)

## Portable codecs

For builds without native texture extensions, stage `tools/texture-subst/texture_fallback.py` alongside `subst.py`. The module provides NumPy BC1 and BC3 encoders and a first-mip Unity Crunch decoder for DXT1, DXT5 and DXT5A. Both encoders accept RGBA buffers, including strided views. A port can pass its browser encoder as `dxt=` and register the adapters its asset loader imports. Importing the shared module leaves native extensions alone.

## Pack format & layouts

A pack folder holds `manifest.bin` and tightly partitioned sibling container files opened once via `PackFolder` (`render/texture_pack_file.h`). Records key by `(asset file name, path ID)` and store:
- **Asset check fields:** `m_Name`, logical width/height, `TextureFormat`, mip count, complete image size, `kApprovedReadable` flag, stream/inline location (with `archive:/.../<base>` bundle stream paths normalized to `<base>` matching `AssetDatabase::external_name()`), and original texel SHA-256.
- **Stored texels:** Formats `DXT1`, `DXT1A`, `DXT5`, `RGBA4444`, `RGBA8`, `A8`, `R8`, `P4_ABGR` (`8`), `P8_ABGR` (`9`), sides `1..4096` (POT >= 4 for DXT; NPOT & paletted have 1 mip), optional single-block LZ4 codec, layout (`kLayoutLinear = 0` or opt-in `kLayoutGxmSwizzled = 1`), container offset/length, and stored-byte SHA-256.
- **Pre-swizzled DXT (`kLayoutGxmSwizzled = 1`):** `Writer(..., preswizzle_dxt=True)` / `subst.py repack --preswizzle-dxt` Morton-swizzles 4×4 DXT blocks per mip within GXM's mip limit (`gxm::chain_levels`) before LZ4-HC compression, preserving trailing PC levels verbatim. Vita copies straight into device memory without CPU swizzling; PC unswizzles (`gxm::unswizzled_chain`) on load.
- **Paletted (`kP4_ABGR`, `kP8_ABGR`):** Uncompressed layout is `[RGBA8 palette (64B or 1024B) | bottom-first row-major indices]` (`P4`: low nibble even `x`, high nibble odd `x`). GXM binds via `sceGxmTextureSetPalette` with forced `Point` filter (POT `P8 >= 8×8` swizzled + `Repeat`; NPOT `P8` and all `P4` linear-strided 8B aligned + `Clamp`). D3D11 expands to `RGBA8` at load.

## Runtime behavior

- **Opening:** `--texture-subst <manifest>` on PC, `texture_subst <file>` in Vita `radical-game.txt`, `RADICAL_TEXTURE_SUBST`, or auto-opened `<data>/radical-textures/manifest.bin` (`none` disables). Missing/corrupt requested or required packs fail startup.
- **Binding to data:**
  - **Slimmed data (bound):** Staging writes `<data>/radical-textures.required` (65-byte LF-terminated manifest SHA-256). Startup requires that exact manifest; per-texture stored-byte SHA-256 checks are skipped by default (`RADICAL_TEXTURE_SUBST_VERIFY=1` forces them), validated non-readable texture headers are reused across uploads by default (`RADICAL_TEXTURE_SUBST_REUSE_HEADER=0` disables), and inline textures stripped to 0 bytes are accepted.
  - **Full install (unbound):** First load verifies each asset's original texel SHA-256 (mismatches fall back to original asset data) and checks stored-byte SHA-256 (`RADICAL_TEXTURE_SUBST_VERIFY=0` skips).
- **Sizes & readable assets:** `Texture.width/height` and UVs stay logical; shaders get stored size in `_TexelSize`. `m_IsReadable` assets are refused unless marked `kApprovedReadable` (`approved_readable=True`), which makes the substituted texture non-readable (`GetPixels` throws `UnityException`).
- **Staging ahead of first use:** Listed textures >= 256 KiB ([run-harness.md](run-harness.md#first-use-lists)) are decoded and pre-swizzled into uncached GXM `DeviceImage` blocks on the read-ahead thread (DMA-copied at first upload; cap `RADICAL_TEXTURE_STAGE_MIB`, default 24 MiB, keeping >= 32 MiB C heap and >= 48 MiB user RAM free; `RADICAL_TEXTURE_STAGE=0` disables). Scene prewarm sorts pack uploads by `(container, offset)` for sequential reads.

## CLI & Python library (`tools/texture-subst/subst.py`)

```sh
python -I -B tools/texture-subst/subst.py <manifest> summary|verify|sha256
python -I -B tools/texture-subst/subst.py inventory <Game_Data> [--json out.json] [--include-bundles] [--bundles PATH_OR_GLOB ...] [--bundles-only]
python -I -B tools/texture-subst/subst.py pack <Game_Data> <dst_dir> [--build <name>] [--format <fmt>] [--max-side <n>] [--preswizzle-dxt] [--no-lz4] [--no-mips] [--include-bundles] [--bundles PATH_OR_GLOB ...] [--bundles-only] [--write-required <data_dir>]
python -I -B tools/texture-subst/subst.py repack <src_manifest> <dst_dir> [--preswizzle-dxt] [--no-lz4] [--write-required <data_dir>]
python -I -B tools/texture-subst/subst.py merge <dst_dir> <manifest>... [--build <name>] [--write-required <data_dir>]
```

Library helpers for ports: `Writer` (`add`, `add_stored`, `write(file_order=...)`), `merge_packs`, `repack`, `pack_textures`, `verify_pack`, `read_manifest`, `manifest_sha256`, `write_required`, `normalize_stream_path`, `bundle_files`, `inventory`, `iter_textures`, `texture_source_bytes`, `skippable_streams`, `encode`, `encode_paletted`, `decode_paletted`, `mip_chain`, `swizzle_dxt_chain`, `unswizzle_dxt_chain`, `read_linear_payload`, `payload_to_linear`, `payload_from_linear`.
