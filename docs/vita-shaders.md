# Shaders on the PS Vita

PC runs shipped DXBC; PS Vita runs Cg compiled to GXP by `SceShaccCg` (`ur0:data/libshacccg.suprx` or `ur0:data/external/libshacccg.suprx`). Keep compiled GXP blobs out of git.

A pass selects its Cg program from:
1. **Game programs** (`vita.cg_programs` -> `app0:cg/cg-programs.txt`, [game-pack.md](game-pack.md)), matching shader name, pass index, and the largest subset of the vertex+fragment variant's combined keywords (ties broken by manifest order).
2. **Built-in programs** (`runtime/render/builtin_cg.cpp`), by the same rule.

Missing passes draw nothing on Vita and log `drawn with no Cg program: <shader> pass <n> (keywords: ...)` on both PC and Vita. Editing a `.cg` file only invalidates from the `package` stage onward (`cg_digest` fingerprint).

## Preparing shaders: first launch vs local precompilation

Choose one of `--first-launch-shaders`, `--precompile-shaders`, or `--vita-shader-cache <dir>` (without any, shaders compile on demand on Vita):
- **First-launch preparation (`--first-launch-shaders`, for public/web releases):** Packs `app0:cg-jobs.bin` (`--export-cg-jobs` RCGJ bundle; no build-time Cg compiler needed). On first launch, up to 3 Vita workers (`RADICAL_SHADER_WORKERS=1..3`, 1 MiB stack each) deduplicate identical `(stage, source, referenced defines)` groups, checkpoint to `ux0:data/radical-game/<TITLE_ID>/shader-cache/ready.bin.partial` every 24 compiles, and atomically publish validated `ready.bin` while animating a 30 Hz progress screen. For private-mirror release workflows, build on a trusted self-hosted runner on protected tags, reject precompiled `shader-cache.bin` in public bundles, and instruct players to install `libshacccg.suprx`.
- **Local precompilation (`--precompile-shaders` / `tools/recovered/precompile_shaders.py`):** Runs `radical.exe --export-cg-jobs`, compiles via optional local `psp2cgc` (`RADICAL_PSP2CGC` / `local.json` `psp2cgc` / `PATH`, `--precompile-backend`) or falls back to Vita3K (`vita_emu.sh --probes --cg-jobs`), validates every blob with `gxm::validate_gxp()`, and packs `app0:shader-cache.bin`. Never run bulk shader compilation sweeps on a real console (`AGENTS.md`).

## `cg-programs.txt` manifest format

UTF-8 (CRLF normalized to LF), `#` comments, max 1 MiB / 4096 programs, max 256 KiB per `.cg` file:

```text
radical-cg-programs 1
program<TAB>Unlit/CRTShader<TAB>0<TAB>-<TAB>crt.vert.cg<TAB>crt.frag.cg
program<TAB>Custom/Water<TAB>0<TAB>WAVES_ON FOAM<TAB>water.vert.cg<TAB>water-foam.frag.cg
program<TAB>Custom/Screen<TAB>0<TAB>-<TAB>sprite.vert.cg<TAB>screen.frag.cg<TAB>blend=OneMinusDstColor:One blend_alpha=Zero:One
```

- Fields: `program`, ShaderLab name (<= 256 B), pass (`0..255`), space-separated keywords or `-`, relative vertex & fragment `.cg` paths, and optional 7th field overriding hardware blend (`blend=<src>:<dst>`, optional `blend_alpha=...`, `op=<Add|Subtract|ReverseSubtract|Min|Max>`, `op_alpha=...`) to approximate `GrabPass` blend modes on GXM (`Device::grabs()` is false):
  - Multiply: `lerp(1,c,a)` + `blend=DstColor:Zero` | Darken: `lerp(1,c,a)` + `blend=One:One op=Min`
  - Screen: `c*a` + `blend=OneMinusDstColor:One` | Add: `c*a` + `blend=One:One` | Lighten: `c*a` + `blend=One:One op=Max`
  - Overlay approx: `0.5 + a*(c - 0.5)` + `blend=DstColor:SrcColor`
- **Writing Cg:** Standalone Cg (`main`, no `UnityCG.cginc`), uniforms/samplers matching `--probe programs` (`programs.tsv`), matrices as `float4 m[4]` (`c0*x + c1*y + c2*z + c3`), optional constants guarded by `#ifdef HAS_<name>`. Vertex programs may read fragment-only uniforms (`CrossUniform`, unguarded) and pass them via interpolators to keep fragment shaders fast.
- **Precision:** Use `half`/`half4` for fragment colour math and `(half4)tex2D(...)`; keep UVs, world/pixel coords, `_Time`, and SDF math in `float` (do not rely on compiler `fastprecision`).

## Built-in programs (`runtime/render/builtin_cg.cpp`)

Clean-room implementations matching Unity's documented shader semantics (no TMP Companion License code used):

| Shader | Notes |
|---|---|
| `Sprites/Default`, `Sprites/Mask` | `_Flip`, `PIXELSNAP_ON`, `ETC1_EXTERNAL_ALPHA`, premultiplied output; Mask alpha cutout (`_Cutoff`) |
| `Sprites/Diffuse` | ForwardBase (dir light, SH, `VERTEXLIGHT_ON` 4-pt) & ForwardAdd (`POINT`/`SPOT`/`*COOKIE`/`DIRECTIONAL`) |
| `Legacy Shaders/Diffuse`, `Legacy Shaders/Transparent/Cutout/Diffuse` | Passes 0–3: ForwardBase, ForwardAdd, legacy deferred `PrePassBase` & `PrePassFinal` (`_LightBuffer`, lightmaps) |
| `UI/Default`, `UI/DefaultETC1`, `TextMeshPro/Sprite` | `_ClipRect` softness, `UNITY_UI_ALPHACLIP`, premultiplied (`TextMeshPro/Sprite` straight alpha) |
| `TextMeshPro/Mobile/Distance Field`, `TextMeshPro/Distance Field` (+ `SSD`) | Face/outline/underlay/glow SDF (`BEVEL_ON` omits bevel); Unity 6 TMP mesh UV layout |
| `Legacy Shaders/Particles/*`, `Mobile/Particles/*`, `GUI/Text Shader`, `Unlit/*` | Alpha Blended, Additive, Additive Soft, Premultiply, Unlit Texture/Transparent/Cutout/Color |
| `Hidden/BlitCopy`, `Hidden/Internal-Colored` | Pinned sources (digest referenced by T2D texture pack) |
| `Hidden/PostProcessing/Uber` | `VIGNETTE` + `FINALPASS` + passthrough subset (`allowed_keywords`; excludes bloom/grading/grain/distort/CA) |

Not yet built in: `multi_compile_fog`, `SOFTPARTICLES_ON`, instancing, TMP bevel, linear colour space, `Particles/Standard Unlit`, `TextMeshPro/Bitmap`.

## Key files & verification

- Code: `runtime/render/{program_source,shader,builtin_cg}.cpp`, `runtime/gfx/gxm/shader_cache.{h,cpp}`, `hosts/common/host_common.cpp` (`--cg-programs` / `RADICAL_CG_PROGRAMS`), `tools/recovered/precompile_shaders.py`.
- PC tests: `ctest --test-dir build -R "(cg_programs|gxp_cache)" --output-on-failure`.
- Vita3K full built-in sweep (~280 compiles; run in Vita3K, never on a console): `bash tools/vita-engine/build.sh --full-cg --cg <port>/recovered/cg && bash tools/vita-engine/emu.sh`.
- Console GPU fill benchmark: `tools/vita-engine/build.sh --gpu-bench` + `tools/vita-console/run.py probes`.
