# Shaders on the PS Vita

PC runs shipped DXBC; PS Vita runs Cg compiled to GXP by `SceShaccCg` (`ur0:data/libshacccg.suprx` or `ur0:data/external/libshacccg.suprx`). Keep compiled GXP blobs out of git.

A pass selects its Cg program from:
1. **Game programs** (`vita.cg_programs` -> `app0:cg/cg-programs.txt`, [game-pack.md](game-pack.md)), matching shader name, pass index, and the largest subset of the vertex+fragment variant's combined keywords (ties broken by manifest order).
2. **Built-in programs** (`runtime/render/builtin_cg.cpp`), by the same rule.

Missing passes draw nothing on Vita and log `drawn with no Cg program: <shader> pass <n> (keywords: ...)` on both PC and Vita. Editing a `.cg` file only invalidates from the `package` stage onward (`cg_digest` fingerprint).

## Preparing shaders: first launch vs local precompilation

Choose one of `--first-launch-shaders`, `--precompile-shaders`, or `--vita-shader-cache <dir>` (without any, shaders compile on demand on Vita):
- **First-launch preparation (`--first-launch-shaders`, for public/web releases):** Packs `app0:cg-jobs.bin` without a build-time Cg compiler. The PC packager uses `--export-launch-jobs` to write RCGJ v2. It stores each source once and maps equivalent shader keys to a single compilation job. The Vita reader also accepts v1 bundles from older builders. Keep the launch bundle, cache and checkpoint each below 32 MiB. On first launch, up to 3 Vita workers (`RADICAL_SHADER_WORKERS=1..3`, 1 MiB stack each) deduplicate identical `(stage, source, referenced defines)` groups, checkpoint to `ux0:data/radical-game/<TITLE_ID>/shader-cache/ready.bin.partial` every 24 compiles, and atomically publish validated `ready.bin` while animating a 30 Hz progress screen. For private-mirror release workflows, build on a trusted self-hosted runner on protected tags, reject precompiled `shader-cache.bin` in public bundles, and instruct players to install `libshacccg.suprx`.
- **Local precompilation (`--precompile-shaders` / `tools/recovered/precompile_shaders.py`):** Runs `radical.exe --export-cg-jobs`, compiles via optional local `psp2cgc` (`RADICAL_PSP2CGC` / `local.json` `psp2cgc` / `PATH`, `--precompile-backend`), opt-in open-source `vita-shaderc` (`--precompile-backend vita-shaderc`, `RADICAL_VITA_SHADERC` / `local.json` `vita_shaderc` / `PATH`), or falls back to Vita3K (`vita_emu.sh --probes --cg-jobs`), validates every blob with `gxm::validate_gxp()`, and packs `app0:shader-cache.bin`. Never run bulk shader compilation sweeps on a real console (`AGENTS.md`).
- **Open-source `vita-shaderc` backend (`--backend vita-shaderc`):** Compiles built-in and internal GXM shaders from their 1:1 GLSL 450 equivalents in `tools/recovered/builtin_glsl.py` (plus any port shaders written in GLSL 450 directly) without any Sony SDK binary or Vita3K instance, while keeping `builtin_cg.cpp` cache keys untouched. Any GPU-hang hazard warning from `vita-shaderc` (such as automatic-LOD texture reads behind divergent branches/discard) is rejected as a hard build error. Use `--vita-shaderc-quick` for faster iteration builds; full search (default) matches `psp2cgc` within <= 1/255 across built-in sprite/UI/TMP/post-process shaders and bit-exact RGB on real `D24S8`/`D32F` `LegacyPrepass` depth/shadow passes (typically ~0–49% slower fill on simple sprite/mask/UI/SDF passes due to F32 varying interpolation and extra primary USSE instructions, and ~5% faster on heavy multi-light `Sprites/Diffuse` ForwardAdd). Port-specific `.cg` shaders in `cg-programs.txt` still require `psp2cgc`, Vita3K, or GLSL 450 translations.

## `cg-programs.txt` manifest format

Use UTF-8 (CRLF normalized to LF) and `#` for comments. The manifest can contain up to 4096 programs in 1 MiB. Each `.cg` file can be up to 256 KiB. Replace `<TAB>` with a tab, as in [T2D's manifest](https://github.com/xob0t/t2d-radical/blob/main/recovered/cg/cg-programs.txt).

```text
radical-cg-programs 1
program<TAB>Custom/Tint<TAB>0<TAB>-<TAB>sprite.vert.cg<TAB>tint.frag.cg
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
| `Hidden/BlitCopy` | Keep the source stable. [Texture packs](texture-pack.md) can pin its Cg digest, as in [T2D's pass declarations](https://github.com/xob0t/t2d-radical/blob/main/docs/atlas-repack.md). |
| `Hidden/Internal-Colored` | Vertex colour multiplied by `_Color` when present. `cg_programs_test` pins both shader source digests. |
| `Hidden/PostProcessing/Uber` | `VIGNETTE` + `FINALPASS` + passthrough subset (`allowed_keywords`; excludes bloom/grading/grain/distort/CA) |

Not yet built in: `multi_compile_fog`, `SOFTPARTICLES_ON`, instancing, TMP bevel, linear colour space, `Particles/Standard Unlit`, `TextMeshPro/Bitmap`.

## Key files & verification

- Code: `runtime/render/{program_source,shader,builtin_cg}.cpp`, `runtime/gfx/gxm/{shader_cache.{h,cpp},gxm_program_reflect.h,gxm_secondary.h}`, `hosts/common/host_common.cpp` (`--cg-programs` / `RADICAL_CG_PROGRAMS`), `tools/recovered/{precompile_shaders,builtin_glsl}.py`.
- PC tests: `ctest --test-dir build -R "(gxm_program_reflect|gxm_uniform_cache|cg_programs|gxp_cache)" --output-on-failure` and `python -I -B -m unittest discover -s tools/recovered/tests -p test_precompile_shaders.py`.
- Vita3K full built-in sweep (~280 compiles; run in Vita3K, never on a console): `bash tools/vita-engine/build.sh --full-cg --cg <port>/recovered/cg && bash tools/vita-engine/emu.sh`.
- Console GPU fill benchmark: `tools/vita-engine/build.sh --gpu-bench` + `tools/vita-console/run.py probes`.
