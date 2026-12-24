# Texture packs for `LoadImage` atlases (frozen)

> **Frozen subsystem:** Bug-fix only (`AGENTS.md`). For serialized `Texture2D` assets, use [texture substitution](texture-subst.md).

A format-8 **texture pack** (`texture_pack: 8` in `tools/api.json`) replaces large runtime `ImageConversion.LoadImage` atlases with small torus-mapped pages (`runtime/render/texture_pack.{h,cpp}`, `texture_pack_manifest.h`, `texture_pack_preload.{h,cpp}`, `texture_pack_file.h`).

## Format 8 manifest & containers

- **Sources:** Identified by encoded byte length + XXH3-128 (`core/xxh3.h`; SHA-256 also stored for tools/draw check), power-of-two decoded dimensions (<= 16384), and `Edge` border mode (`None`, `Clamp`, `Repeat`).
- **Frames:** Source rect, owning page index, and border width (<= 16 texels). Frames are placed in pages at `(x mod page_w, y mod page_h)` with `Repeat` wrap so power-of-two UV scaling is bit-exact.
- **Containers & pages:** Plain sibling files fully partitioned by non-overlapping pages (power-of-two sides <= 4096; `RGBA4444` `U4U4U4U4_ABGR` expanded to RGBA8 on PC or `RGBA8`), uncompressed or single-block `LZ4_decompress_safe`, each verified by SHA-256 of its stored bytes.
- **Pass declarations:** Pin vertex/fragment DXBC SHA-256 and GXM `cg_program_digest` (`radical --probe programs`) as `kSamplesUV0` (single `_MainTex` sample at uv0 with `_MainTex_ST == (1,1,0,0)`) and/or `kZeroIndependent` (output ignores `_MainTex` when named property is 0).
- **Page groups:** Draw groups (flags 0, trigger preload on first page draw) and named groups (`kGroupNamed`, queued via `Radical.TexturePack.Preload(group, priority)`).
- Strict bounds & validation enforced on parse (`tests/core/texture_pack_manifest_test.cpp`).

## CLI & runtime options

```sh
radical.exe --game <game> --frames N --texture-pack <manifest> [--texture-budget <MiB>]
```

- Env vars: `RADICAL_TEXTURE_PACK`, `RADICAL_TEXTURE_BUDGET` (`0` = evict immediately; default unlimited on PC, auto CDRAM minus reserve on Vita), `RADICAL_TEXTURE_PRELOAD` (MiB, default 32; `0` disables worker), `RADICAL_TEXTURE_PACK_TRACE=1`, `RADICAL_TEXTURE_PACK_YIELD=0` (disables worker yield during main-thread reads).
- On Vita, configured via `vita.texture_pack` (`ux0:radical-data/...`, optional `OpenOptions::manifest_sha256`; [vita-game.md](vita-game.md#gc-relocations-audio-and-frozen-subsystems)).

## Runtime rules

- **Stand-ins:** `LoadImage` matching a source creates a pixel-less stand-in referencing its persistent `TextAsset` (verified by XXH3-128). Unsupported uses (GL, Blit, non-`_MainTex` slots, undeclared passes) materialize the source once.
- **Draw rewrite:** Declared `kSamplesUV0` passes whose sampled UV bounds fit inside one frame + border draw a cached UV-scaled mesh copy (keyed by mesh revision) bound to the page; `kZeroIndependent` draws skip page loads when the property is zero.
- **Pinned I/O & integrity:** Containers open once through `PackFolder` (positional reads; no reparse points). Corrupt/mismatched pages become permanently unusable and fall back to materialized sources.
- **Memory & eviction:** OOM is not damage (retries with exponential frame backoff up to 128 frames, using a temporary decoded fallback while drawn). On Vita auto budget, pages allocate `fast_memory_only` (CDRAM), spilling to capped LPDDR (`texture_slow`, default 64 MiB while >= 48 MiB kernel user RAM stays free) and installing `gfx::set_reclaim_handler` so render targets/ordinary textures evict idle pages first. Pages in flight or pinned by the active scene are never evicted.
- **Preloading:** One `platform::NativeThread` (`texture_pack_preload`) decodes and SHA-256-verifies pages for draw groups and `Radical.TexturePack.Preload` (`priority == 0` upper band, non-zero lower band), yielding to foreground main-thread I/O via `ReadGate`.
