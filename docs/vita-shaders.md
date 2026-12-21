# Shaders on the PS Vita

For tag builds on a private Windows runner, see [Vita web releases](vita-web-release.md).

On PC, Radical runs a game's own DXBC. Vita releases use the console's `SceShaccCg`
to compile Cg programs to GXP. Games can prepare the full list on first launch or
compile on demand. Cache misses during play compile on the Vita too. Developers can
precompile shaders locally for faster iteration. Keep compiled blobs out of git.

A program is found by the Unity shader's name and pass, plus keywords where needed. It comes from one of two places:
- **Radical's built-in programs**, for Unity's built-in shaders (`runtime/render/builtin_cg.cpp`). Every game that uses those shaders gets these programs.
- **The game's programs**, from the game's port. They are a manifest, `cg-programs.txt`, and the Cg files it names. The game pack names the manifest (`vita.cg_programs`, [game-pack.md](game-pack.md)), the package stage puts it in the VPK as `app0:cg/`, and the game host loads it before any shader loads. Radical holds no game's shaders: T2D's three are in its port (xob0t/t2d-radical, `recovered/cg`).

A shader pass that has no program in either place draws nothing on the Vita and logs one warning. The first draw of each vertex and fragment variant pair with no Cg program logs `drawn with no Cg program: <shader> pass <n> (keywords: ...)`, on PC as on the Vita (on PC the DXBC still draws it), so a PC run of a scene lists what a port's `cg-programs.txt` still needs for it. A DXBC-to-Cg translator for the long tail of a game's own shaders is not written yet ([plan.md](plan.md), "Shaders").

## Compiling on first launch

For an ARMv7 package, pass `--first-launch-shaders` to the port's build wrapper. The PC host needs the game,
a current Radical build and the game's type-tree schemas. The package contains `app0:cg-jobs.bin`, the full
`--export-cg-jobs` list with sources and defines. No build-time Cg compiler is required. Browser builders must
carry that file through to the VPK and protect it like the game's other derived files.

Before the first launch, install `libshacccg.suprx` in `ur0:data/` or `ur0:data/external/`. The host prepares the shaders
before loading the game. The launch screen shows the completed job count, percentage and elapsed time. Reused
entries count toward progress. The CPU targets 30 Hz using an embedded mask of the Radical wordmark
and text, so a slow shader does not stall the animation.

By default the Vita starts up to three compiler workers to use all three application cores. The third runs at lower
priority so the display thread can update while all three workers are busy. Each worker requests a 1 MiB
stack and reuses up to 2 MiB of freed compiler payloads to reduce contention on the game heap.
Set `RADICAL_SHADER_WORKERS` to `1`, `2` or `3` to override the count. Other values use the default.
The host starts at most one worker per group. If a thread cannot start, the others continue. If none start,
the boot thread prepares the shaders and updates the screen between jobs.

Preparation groups variants with the same stage, exact Cg source and ordered defines that occur as
identifiers in that source. A group compiles one unmodified job. Token pasting, includes and complex
defines prevent sharing. Each original key gets its own validated entry in the final pack, so progress
can advance by several jobs at once. The job list and the cache format stay unchanged.

The host saves one representative per completed group to `ready.bin.partial` under
`ux0:data/radical-game/<title ID>/shader-cache/` every 24 new compiles. After an interruption it can
repeat work since the last checkpoint. It also reuses valid entries from an older pack and individual
`.gxp` files. Only a complete, validated pack becomes `ready.bin`. Startup verifies the keys, compiler
identity when available, checksums and GXP layout before skipping preparation. Unexpected variants can
still compile on demand.

The preparation log reports elapsed time, groups reused, cumulative compiler time across workers, and
time spent reading and writing the writable cache. Worker times overlap each other and storage I/O.

For local builds, choose one of `--first-launch-shaders`, `--precompile-shaders` or `--vita-shader-cache DIR`. Without any of them,
compilation stays on demand. A shipped cache or explicit shader cache override takes precedence over first-launch
preparation. Test bulk compilation in Vita3K. Run once with a fresh cache, then with `--keep-cache` to check reuse.

## What is where

| Path | What |
|---|---|
| `runtime/render/program_source.{h,cpp}` | The registry: `find_cg_program`, `find_cg_pair_program`, `load_cg_programs` and the manifest parser, `cg_defines`, `cg_program_digest`, and `make_program` (on the Vita, Cg to GXP) |
| `runtime/render/shader.{h,cpp}` | `pair_programs`: the device programs and Cg digests a vertex and a fragment variant run together |
| `runtime/render/builtin_cg.cpp` | The built-in programs |
| `hosts/common/host_common.cpp` | `--cg-programs <manifest>` (or `RADICAL_CG_PROGRAMS`): loads a port's programs on PC/Linux so that `--probe programs`, `--export-cg-jobs`, and a texture pack's pass declarations get the digests GXM would run |
| `hosts/vita/game_main.cpp` | `cg_programs` in `radical-game.txt` (`app0:cg/cg-programs.txt`; `RADICAL_CG_PROGRAMS` in `run.txt` wins) |
| `hosts/vita/main.cpp` | The engine probes: `builtin-cg` compiles every built-in program, and the probes load `app0:cg/cg-programs.txt` when `tools/vita-engine/build.sh --cg <folder>` packed a port's programs into the VPK |
| `tools/recovered/pack.py` | `vita.cg_programs` and `cg_program_files`: the manifest checked the way the engine reads it. `cg_digest`: the programs' fingerprint |
| `tools/recovered/build.py` | The armv7 package stage copies the manifest to `cg/cg-programs.txt`, with its files beside it, writes `cg_programs app0:cg/cg-programs.txt`, and records the fingerprint; the vpk stage refuses a package whose fingerprint isn't the pack's files' now |
| `tools/recovered/vita.py`, `hosts/vita/game.cmake` | Send `cg/` to the build host and pack it into the VPK |
| `tools/web-builder/export_base.py` | Checks the package's fingerprint and the VPK's `cg/` against the pack's files, carries `cg/` into the web base, and names it in that base's `radical-game.txt` |
| `runtime/gfx/gxm/shader_cache.{h,cpp}` | Platform-independent RGXC cache format, FNV-1a keys, `validate_gxp`, clear shader sources, and RCGJ job bundle codec |
| `tools/recovered/precompile_shaders.py` | Ahead-of-time shader pre-compilation: runs `radical.exe --export-cg-jobs`, compiles missing jobs via an optional local `psp2cgc` binary (falling back to Vita3K via `vita_emu.sh --probes --cg-jobs`), and verifies RGXC blobs packed into `app0:shader-cache.bin` |
| `tests/render/gxp_cache_test.cpp` | Unit tests for RGXC cache wrap/unwrap, identity checks, `validate_gxp`, and RCGJ job bundles |
| `tests/render/cg_programs_test.cpp` | The manifest's rules, how a program is chosen, the built-ins' shape, and the pinned sources |

## How a program is chosen

For a variant (shader, pass, the variant's keywords):
1. The game's programs for that shader and pass whose keywords the variant all has. The one with the most keywords wins; if two tie, the first one listed wins.
2. If the game has none, the built-in programs, by the same rule.

A vertex and a fragment variant drawn together run one program's two stages: the one chosen for the keywords of both variants together. Unity strips a keyword from the variants of a stage that doesn't use it, so a fragment-only keyword (`FOAM` above) is in the fragment variant's keywords and not the vertex variant's; each stage's own choice would pair the `FOAM` program's fragment stage with the general program's vertex stage, which needn't pass the same interpolants. Each stage is still compiled with its own variant's keywords and constants. The log says when a pair runs a program other than a stage's own.

So a port can replace a built-in program, or give one variant a program of its own, for example a cheaper one for a shader that is too slow on the Vita's GPU. Every program is compiled with the variant's keywords defined, plus `HAS_<name>` for each constant in the game's reflection data for that stage. Uniforms and samplers are bound by name to the game's reflection data. A uniform the data doesn't have reads 0 (a vertex program's is looked for in the fragment stage's data first: "Constants only the fragment stage has" below), and a sampler it doesn't have reads white; each logs a warning. Vertex inputs are bound by semantic (`POSITION`, `NORMAL`, `COLOR`, `TEXCOORDn`) to the mesh's channels. A channel the mesh doesn't have reads 0, or white for a colour.

Each program's digest (`cg_program_digest`) covers its source, defines, compile options and binding layout. Where the program came from is not part of it. A port that moves a program from Radical into its own manifest, byte for byte, keeps its digest. T2D's did, so its texture pack's pass declarations still match.

The Cg files are not part of the game pack's digest, so editing one doesn't invalidate the recovered IL. The package stage records their fingerprint instead (SHA-256 over each file under `cg/` with its name, `pack.py` `cg_digest`). The vpk stage refuses a package whose fingerprint isn't that of the pack's manifest and files as they are now ("made with other Cg programs ...; run from package on"), and the web exporter refuses a VPK whose package fingerprint or `cg/` isn't. Edit a `.cg` file, then run from the package stage on.

## The manifest

`cg-programs.txt` is UTF-8 text. Lines that are empty or start with `#` are comments. CRLF is read as LF, in the manifest and in the Cg files, so a checkout that converts line ends gives the same programs and digests.

```
# comment
radical-cg-programs 1
program<TAB>Unlit/NormalShader<TAB>0<TAB>-<TAB>textured.vert.cg<TAB>normal.frag.cg
program<TAB>Unlit/CRTShader<TAB>0<TAB>-<TAB>crt.vert.cg<TAB>crt.frag.cg
program<TAB>Custom/Water<TAB>0<TAB>WAVES_ON FOAM<TAB>water.vert.cg<TAB>water-foam.frag.cg
```

- The first line that isn't a comment is `radical-cg-programs 1`.
- Each program line has six tab-separated fields, and an optional seventh:
  - `program`;
  - the shader's ShaderLab name, as `Shader.Find` takes it: not empty, at most 256 bytes, no leading or trailing space;
  - the pass, 0 to 255;
  - the keywords, one space between names (letters, digits and `_`), each once; or `-` for every variant;
  - the vertex file and the fragment file.
- A seventh field, optional, gives the blend the program draws with in place of its pass's
  ("Blend modes without GrabPass", below): `blend=<src>:<dst>`, then optionally `blend_alpha=<src>:<dst>`, `op=<op>` and
  `op_alpha=<op>`, one space between items, each once. Factors are `UnityEngine.Rendering.BlendMode` names (`Zero`,
  `One`, `DstColor`, `SrcColor`, `OneMinusDstColor`, `SrcAlpha`, `OneMinusSrcColor`, `DstAlpha`, `OneMinusDstAlpha`,
  `SrcAlphaSaturate`, `OneMinusSrcAlpha`), ops `Add`, `Subtract`, `ReverseSubtract`, `Min`, `Max`. Without
  `blend_alpha` the alpha factors are the colour's; without `op_alpha` the alpha op is `op`'s.
- File names are relative to the manifest's folder: parts of letters, digits, `_`, `-` and `.`, separated by `/`, with no `.` or `..` part and no drive. A file may serve several programs.
- A file is at most 256 KiB, has no NUL byte, and isn't empty. The manifest is at most 1 MiB and holds at most 4096 programs.
- Two programs for the same shader, pass and set of keywords (in any order) are an error.

Any error stops the load, and nothing changes. On the Vita, a manifest that the configuration names but that doesn't load stops the game host. The PC host exits with code 2. `tools/recovered/pack.py` checks the same rules when it loads the pack, so a bad manifest stops the build before the package stage.

## Blend modes without GrabPass

A shader that grabs the screen (`GrabPass`) and blends the grab with its sprite in the fragment program can't draw on
the Vita: GXM keeps the scene in progress on chip, so Radical has no mid-frame grab there (`Device::grabs()` is false,
and a GrabPass does nothing). Photoshop-style blend-mode packs draw this way (Rubinite's `BlendModes`: its Overlay
lights, Multiply shadows, Screen glows). Many of those modes are what the blend unit does by itself, or close to it,
with the screen as the destination:

| Mode | Program output (colour `c`, alpha `a`) | Blend |
|---|---|---|
| Multiply | `lerp(1, c, a)` | `blend=DstColor:Zero` |
| Darken | `lerp(1, c, a)` | `blend=One:One op=Min` |
| Screen | `c * a` | `blend=OneMinusDstColor:One` |
| Linear dodge (add) | `c * a` | `blend=One:One` |
| Lighten | `c * a` | `blend=One:One op=Max` |
| Overlay, as a doubled multiply | `0.5 + a * (c - 0.5)` | `blend=DstColor:SrcColor`: `2 * screen * output`, Overlay exactly where the screen is darker than mid grey |

So a port's program for such a pass gives its blend in the manifest's seventh field, and the program returns what the
table says. Add `blend_alpha=Zero:One` to keep the target's alpha. The program's blend replaces the pass's factors and
ops at every draw with it (`gfx::draw_blend`); the pass's write mask, depth and stencil state stay. Only Cg programs
carry it: on PC the device runs the game's DXBC with the pass's own blend and real grabs, so a PC run draws as before.
`RADICAL_GPU_PROFILE`'s per-draw dump (`RADICAL_GPU_DUMP_FRAME`) marks such a draw `blend=P`.

Writing a game's program:
- Write standalone Cg with `main` as the entry point, and no `UnityCG.cginc`.
- Name uniforms and samplers as the game's reflection data does. `radical.exe --probe programs` lists each variant's constants and textures in `programs.tsv`, together with the program chosen for it: `built-in`, `game`, or empty for none.
- Declare matrices as `float4 name[4]`, one column each, and transform positions as Unity's FXC output does: `c0 * x + c1 * y + c2 * z + c3`.
- Read an optional constant only under `#ifdef HAS_<name>`.
- `psp2cgc`'s rules for HLSL-style code don't apply here, since the source is Cg to begin with. A vertex program writes `POSITION`, and interpolants are `TEXCOORDn` and `COLOR0`/`COLOR1`.

### Constants only the fragment stage has

A game's vertex shader seldom reads its material's constants, so its reflection data has the matrices and little else,
and its `HAS_` defines name only those. A fragment program that works out the same value from uniforms at every pixel
(a colour's sRGB conversion, an angle's sine and cosine, a reciprocal) spends instructions on what is constant over the
draw: `psp2cgc` moves such expressions into the program's secondary program, which runs once per draw, only while it
has registers to spare, and in a large program it leaves them in every pixel.

So on the Vita, a Cg vertex program may read a constant that only the fragment stage has: a vertex uniform that isn't
in the vertex shader's reflection data is looked up by name in the reflection data of the fragment program it is drawn
with, and read from the fragment stage's constants (`runtime/gfx/gxm/device_gxm.cpp`, `CrossUniform`). Declare it
without a `HAS_` guard, since the vertex stage's defines never name it, work the value out in the vertex program, and
pass it through an interpolator: a value that is the same at every vertex reaches every pixel unchanged, and the
fragment program spends no instruction on it. A name the fragment program doesn't have either reads 0, with a warning.
The vertex program's uniforms are packed again for every draw that has such a constant (the draw's fragment-stage
constants feed them). Rubinite's `Shader Graphs/Fire_BakedNoise` does this: 98 cycles a pixel down to 52.

## The built-in programs

Where their semantics come from (`builtin_cg.cpp` says so for each):
- Sprites, UI, particles, GUI text, Unlit, BlitCopy and Internal-Colored: written again from the behaviour of Unity's shader of the same name in Unity's built-in shader source (the "builtin_shaders" download, MIT). No line is copied.
- The TextMeshPro SDF shaders: Radical's own, written from the documented behaviour of TMP's atlas (a signed distance field in alpha, 0.5 on the edge, `_GradientScale` texels per unit), its meshes and its material properties (what each face, outline, underlay and glow property does visually). The TMP package's shaders are under the Unity Companion License, not MIT; none of their code is used, and they were not consulted for these programs. The glow's falloff and how a sub-pixel outline fades are Radical's choices, so these programs may differ from Unity's pixels.

The constant names were checked against Rubinite's (Unity 6000.3) reflection data with `--probe programs`.

| Shader | What it does |
|---|---|
| `Sprites/Default` | Vertex colour times `_Color` and `_RendererColor`, position flipped by `_Flip`, `PIXELSNAP_ON`, `ETC1_EXTERNAL_ALPHA` (`_AlphaTex`, `_EnableExternalAlpha`); output premultiplied |
| `Sprites/Diffuse` | Lit sprite: ForwardBase (pass 0: main directional light, gamma-space spherical harmonics `unity_SH*`, optional `VERTEXLIGHT_ON` 4-point vertex lights) and ForwardAdd (pass 1: `POINT`, `SPOT`, `POINT_COOKIE`, `DIRECTIONAL_COOKIE`, `DIRECTIONAL`), with `_Flip`, `PIXELSNAP_ON`, `ETC1_EXTERNAL_ALPHA` and premultiplied albedo |
| `Legacy Shaders/Diffuse` | Lit diffuse mesh: ForwardBase (pass 0) and ForwardAdd (pass 1) using mesh normals, `_MainTex_ST`, `_Color` and the same Unity forward lighting uniforms; legacy deferred PrePassBase (pass 2, world normals and shininess) and PrePassFinal (pass 3, `_LightBuffer` HDR/LDR decode, `LIGHTMAP_ON` / `DIRLIGHTMAP_COMBINED` or SH/ambient indirect light, modulated by albedo) |
| `Legacy Shaders/Transparent/Cutout/Diffuse` | Alpha-tested lit diffuse mesh: passes 0–3 (ForwardBase, ForwardAdd, PrePassBase, PrePassFinal) matching `Legacy Shaders/Diffuse` with alpha discarded below `_Cutoff` |
| `Sprites/Mask` | The sprite's texture alpha discarded below `_Cutoff`, then `_Color` |
| `UI/Default`, `UI/DefaultETC1` | Vertex colour times `_Color`, alpha rounded to 1/255 steps, texture plus `_TextureSampleAdd`, `_MainTex_ST`, `UNITY_UI_CLIP_RECT` (`_ClipRect` with `_UIMaskSoftnessX/Y`), `UNITY_UI_ALPHACLIP`; output premultiplied (the pass blends `One OneMinusSrcAlpha`). ETC1: alpha from `_AlphaTex` |
| `TextMeshPro/Sprite` | As `UI/Default`, with straight alpha: its pass blends `SrcAlpha OneMinusSrcAlpha` |
| `TextMeshPro/Mobile/Distance Field` | Screen pixels per distance unit per vertex (the pixel size through `_ScaleX/Y`, the glyph's scale, `_GradientScale`, `_Sharpness`, `_PerspectiveFilter`); the edge moved by `_FaceDilate` and `_WeightNormal/Bold` (`_ScaleRatioA`); `_FaceColor` times the vertex colour; `OUTLINE_ON` (`_OutlineColor`, `_OutlineWidth`, `_OutlineSoftness`); `UNDERLAY_ON`/`UNDERLAY_INNER` (`_UnderlayColor`, offset over `_TextureWidth/Height`, dilate, softness, `_ScaleRatioC`); clip rect with `_MaskSoftnessX/Y` and `_UIMaskSoftnessX/Y`; alpha clip; output premultiplied |
| `TextMeshPro/Distance Field` | The same, with the outline always drawn, `_FaceTex` and `_OutlineTex` (through their `_ST`, scrolled by their UV speeds over `_Time`), and `GLOW_ON` (`_GlowColor`, `_GlowOffset`, `_GlowInner`, `_GlowOuter`, `_GlowPower`, `_ScaleRatioB`). `BEVEL_ON` draws without the bevel |
| `... SSD` variants of both | The same, with the pixels per distance unit computed per pixel from screen-space derivatives: `_GradientScale * (1 + _Sharpness)` over `(abs(ddx(v)) + abs(ddy(v))) * _TextureHeight`, the atlas texels one pixel spans |
| `Legacy Shaders/Particles/Alpha Blended`, `Additive`, `Additive (Soft)`, `Alpha Blended Premultiply` (and their `Particles/` names) | `2 * colour * _TintColor * texture`, alpha clamped (Alpha Blended, Additive); `colour * texture` premultiplied by its alpha (Additive Soft); `colour * texture * colour.a` (Premultiply) |
| `Mobile/Particles/Additive`, `Alpha Blended` | Texture times vertex colour |
| `GUI/Text Shader` | Vertex colour times `_Color`, alpha times the font texture's |
| `Unlit/Texture`, `Unlit/Transparent`, `Unlit/Transparent ZWrite`, `Unlit/Transparent Cutout`, `Unlit/Color` | The texture through `_MainTex_ST`; cutout below `_Cutoff`; `_Color` |
| `Hidden/BlitCopy` | Texture times `_Color` when the program has it. Its source is pinned: T2D's texture pack declares its digest |
| `Hidden/Internal-Colored` | Vertex colour times `_Color` |
| `Hidden/PostProcessing/Uber` | Lightweight PPv2 subset restricted via `allowed_keywords` to `VIGNETTE` (classic and masked, Gamma-space `m^(1/2.2)` approximation) and `FINALPASS` (dithering skipped) plus passthrough; excludes expensive variants (`BLOOM`, `COLOR_GRADING_*`, `GRAIN`, `DISTORT`, `CHROMATIC_ABERRATION*`). Any variant mixing `VIGNETTE` with an excluded keyword (such as `BLOOM` or `COLOR_GRADING_*`) has no Cg program, so its draw is dropped and the target shows black (`BlitFullscreenTriangle` already cleared it) |

### Precision

A fragment program's colour arithmetic is half precision: texture results (`(half4)tex2D(...)`), vertex colours (`half4 color : COLOR0`) and what is computed from them, as Unity's own shader sources write it (`fixed4`/`half4`, which Unity's PS Vita compiler made half). Texture coordinates, anything in pixels or world units, `_Time` and the SDF math stay `float`. Uniforms stay `float` and are converted where they're used. A port's own programs should follow the same rule.

What it buys, on a console at 222 MHz (`tools/vita-engine/build.sh --gpu-bench`, below): a 960x544 pass of Sprites/Default's shape costs 0.79 ms with `float4` texture results and 0.63 ms with `half4`; with two textures it's 1.25 ms against 0.81. Cutting precision any other way doesn't work:
- The compiler's `fastprecision` option gives the same speed, but it also lowers UV, uniform and world-coordinate math: readbacks differ from the full-precision program by up to 255 levels (`frac(uv.x * 512)`, `sin(_Time * 3000)`, world positions).
- A `float4` result cast through `half4` (`(float4)(half4)tex2D(...)`) changes nothing: the compiler drops the cast.

The program has to do its arithmetic in half.

Blending, depth, cull and colour mask come from the pass's render state in the game's own shader data. A program writes the colour that state expects: premultiplied for `Sprites/Default`, `UI/Default` and the TMP SDF shaders, straight for `TextMeshPro/Sprite`.

Not done:
- fog (`multi_compile_fog`);
- soft particles (`SOFTPARTICLES_ON` needs a depth texture);
- instancing;
- TMP's bevel lighting;
- a linear colour space (Radical draws in gamma, so `_UIVertexColorAlwaysGammaSpace` changes nothing);
- `Particles/Standard Unlit`, `TextMeshPro/Bitmap` and the other built-ins Rubinite's census lists but isn't drawn with yet.

TMP's programs assume Unity 6's TMP meshes: `TEXCOORD0` is (u, v, 0, scale), negative scale for bold, and `TEXCOORD1` is the face texture's UV. Their vertex stage passes the same interpolants under every keyword, so any vertex variant pairs with any fragment variant.

## Verifying

- `tools/vita-engine/build.sh --gpu-bench` builds the GXM fill benchmark (`hosts/vita/gpu_bench.cpp`) in place of the probes, and `tools/vita-console/run.py probes` runs it on a console. It measures what a 960x544 pass costs the GPU by shader shape (constant, Sprites/Default, two textures, dependent read, alpha cut, arithmetic, Amplify Color's LUT), by precision (as written, `fastprecision`, half), by source (size, BC3, with and without a mip chain, linear, render target, point vs bilinear), by how far a source is minified (RGBA8, BC3 and BC1 at 0.9:1 to 7.5:1, with and without a chain, and with the read made dependent), by target (depth/stencil in CDRAM or LPDDR, none, R8, the back buffer), and what a scene costs on its own. It also reads back the precision probes, and the mip probes: a chain whose levels are each one colour, drawn at 1:1 to 8:1, must read the level that size picks. Only a console's times mean anything; Vita3K checks that it draws.

- `ctest --test-dir build -R cg_programs` checks:
  - the manifest's rules;
  - how a program is chosen, and the one program a vertex and a fragment variant run together;
  - that every built-in program has a `main` and balanced `#if` blocks;
  - that no game's shader is built in;
  - that the sources of `Hidden/BlitCopy` and `Hidden/Internal-Colored` are unchanged.
- On the Vita, the engine probes' `builtin-cg` check compiles built-in programs with the console's compiler (Vita3K runs the real module), in both stages. By default it compiles a representative few (`Hidden/BlitCopy`, `Sprites/Default`, `UI/Default`, `TextMeshPro/Distance Field`) without keywords, with and without their `HAS_` constants. The full sweep, `tools/vita-engine/build.sh --full-cg`, compiles every built-in program under:
  - no keywords;
  - each keyword the program reads, alone;
  - all of them together, with `UNDERLAY_ON` and `UNDERLAY_INNER` in separate sets;
  - each of those with and without every `HAS_` constant the source reads.

  That is some 280 compiles, minutes of the console's compiler, so it is opt-in: run it in Vita3K, not on a shared console. Every result must pass the GXP check and register with the device: `bash tools/vita-engine/build.sh --full-cg --cg <port>/recovered/cg && bash tools/vita-engine/emu.sh`. The probes that draw need a game's staged data, named at build time: `build.sh --data ux0:radical-data/<name>/Data`, then `emu.sh --data <name>`.
