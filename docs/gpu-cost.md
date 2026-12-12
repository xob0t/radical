# The Vita GPU time, estimated on PC

Console time is scarce, and a GPU-heavy moment shows only when a console run happens to reach it. Rubinite's Witch
fire phase ran at 8–12 fps on the Vita for weeks: the console benches measured 15-second windows that never got there.
The gate's routes play every fight to the end on PC, so Radical estimates each frame's PS Vita GPU time while it runs
them, and the gate reports the frames a console would spend waiting on its GPU.

The estimate isn't a GPU simulation. It counts what each draw asks of the Vita's GPU (pixels shaded at the Vita's
size, how costly that pixel's program is on the Vita, blending, vertices, scenes) and weighs the counts with a linear
model fitted to console GPU profiles of the same routes. Use it to rank frames and find suspects, not to promise a
frame rate: check what it flags on a console.

## Turning it on

`RADICAL_GPU_COST=1` (off by default). With it, the D3D11 device puts an occlusion query around every draw and reads
the samples that passed back a few frames later, without flushing, so the run doesn't wait on the GPU: the pixels each
draw wrote (a pixel a fragment program discards, or the stencil test rejects, isn't counted). Nothing else in the run
changes: the state hash and the screenshots are the same with it on or off, and its routes replay (gate `--replay`).
Pipeline-statistics queries (pixel-shader invocations) were tried first and made one screenshot of
`witch-first-run-win` differ in a few pixels by a level now and then; reading queries with a flush did too. The fourteen Rubinite win routes ran 5%
slower in all with it (352 s of runs without, 371 s with, in one full gate).

| Variable | What it does |
|---|---|
| `RADICAL_GPU_COST=1` | Estimates every frame and writes `gpu-cost.tsv` beside `frames.tsv`. Logs the run's p50, p99 and max at the end. |
| `RADICAL_CG_PROGRAMS=<manifest>` | The port's Cg programs ([vita-shaders.md](vita-shaders.md)), so the PC knows which Vita program each draw runs. A pass without one draws nothing on the Vita and is left out (`mpx_skipped`). Without the manifest, only the built-in programs are known. |
| `RADICAL_GPU_COST_SHADERS=<shader-cache.bin>` | A Vita build's pre-compiled shader cache (`app0:shader-cache.bin`, [vita-engine.md](vita-engine.md)). Each draw's pixels are weighted by its fragment program's GXP: its instructions, samplers and dependent reads. A program without a GXP there (or every program, without the file) weighs as a plain textured sprite does: 4 instructions, 1 sampler. |
| `RADICAL_GPU_COST_TARGET_SCALE=<label>=<w>x<h>,...` | The pass labelled `<label>` (a camera's GameObject name) draws into a `<w>x<h>` target on the Vita, whatever its size on PC. Use it for a port whose Vita build draws some targets smaller than its PC build (Rubinite's masks at 240x136). `<label>=<f>` scales the screen-scaled size by `<f>` a side instead. |
| `RADICAL_GPU_COST_DUMP=<first>-<last>` | Also writes every draw, clear and copy of those frames to `gpu-cost-draws.tsv`: pass, target, program, GXP key and weights, blend, vertices, PC and Vita pixels, estimated ms. |

Pixels are scaled from the PC's back buffer to the Vita's 960x544: a target the size of the PC screen is the Vita's
screen, and a smaller target (bloom's mip chain, a half-size mask) shrinks in proportion, unless a target scale names
its pass.

## What `gpu-cost.tsv` holds

One row a frame (the renderer's frame number, as `frames.tsv`):

| Column | What |
|---|---|
| `est_ms` | The estimated Vita GPU time of the frame, in ms. |
| `draws`, `passes` | Draws, and runs of operations on one target (a scene on GXM). |
| `kvert` | Vertices drawn (index count), thousands. |
| `mpx` | Millions of Vita pixels shaded. |
| `mpx_blend` | ... by draws that blend. |
| `mpx_instr`, `mpx_tex`, `mpx_dep` | ... each times its program's instructions, samplers, dependent texture reads. |
| `mpass` | Millions of pixels of the passes' targets (what a scene stores). |
| `mpx_clear`, `mpx_copy` | Millions of pixels cleared and copied (GrabPass copies: the Vita has none). |
| `mpx_default` | Pixels weighed by the default weight (their program has no GXP in the shader cache). |
| `mpx_skipped` | Pixels of programs the Vita doesn't draw (no Cg program). |
| `top` | The frame's three largest contributors: program (`<shader>#<pass>`), pass label, Vita kilopixels, estimated ms. |

## The model

ms of Vita GPU time ≈ the sum over the frame's features, each times a coefficient in `runtime/gfx/gpu_cost.cpp`:

| Feature | ms per unit |
|---|---:|
| `mpx_instr`: millions of Vita pixels shaded, each times its fragment program's primary instructions | **0.28** |
| everything else in `gpu-cost.tsv` (pixels, blended pixels, samplers, dependent reads, draws, vertices, passes, target pixels, clears, copies, a constant) | 0 |

So a full-screen sprite pass (960x544, `Sprites/Default`'s 3 instructions) is 0.44 ms, and one full-screen draw of
`Shader Graphs/Fire_BakedNoise` (107 instructions) is 15.6 ms.

Fitted with `tools/gpu_cost_fit.py fit` (non-negative least squares over 10-frame means) on four routes on a console (`radical` `d576fc5`, Rubinite port `2b021bc`, one `--precompile-shaders` VPK and its
`shader-cache.bin`, 2026-12-12): `witch-first-run-win` (frames 1000-6000, the Witch's fire phase included),
`dark-ruby-win` (1000-5400), `plague-root-win` (1000-5800) and `eyes-tree-win` (1000-3300). The gate's routes press
keys and click; a console reads its pad, so for calibration each route's input was turned into a pad script (Return to
Cross, a mouse click to Square, WASD to the left stick, the rest dropped) that PC and console both played, with the
route's own test calls. Every other feature was tried, alone and together, with and without a constant, weighted
by absolute and by relative error: none bought a better fit than this one feature, and the fits that used them missed
the fire phase by an order of magnitude.

How well it predicts:

Per frame, the estimate against the console's hardware GPU time (`gpu_cost_fit.py check`):

| Route (frames) | Console mean ms | Estimate mean ms | Mean \|error\| ms | p90 \|error\| ms | Median relative error |
|---|---:|---:|---:|---:|---:|
| `witch-first-run-win` (5000) | 28.5 | 29.7 | 11.1 | 41.0 | 15% |
| `dark-ruby-win` (4400) | 15.0 | 15.3 | 3.7 | 5.2 | 23% |
| `plague-root-win` (4800) | 12.6 | 14.9 | 3.0 | 4.9 | 23% |
| `eyes-tree-win` (2300) | 11.1 | 11.5 | 1.3 | 2.4 | 10% |

Over 30-frame means of all four, R² is 0.88. The Witch's fire phase is the worst stretch on both: on the console
every frame from f4723 to f5284 took over 50 ms (497 ms at f5246); the estimate is over 50 ms from f4741 and peaks at
417 ms at f5242. Most of the fire phase's error is timing: the phase starts within 20 frames on both, but the PC's
lasts to the end of the window (the pad script's attacks land differently), so later frames compare fire with no
fire. Frames over 14 ms, console against estimate:

| Route | Console over 14 ms | Estimate over 14 ms | Both |
|---|---:|---:|---:|
| `witch-first-run-win` | 575 | 1057 | 574 |
| `dark-ruby-win` | 1756 | 3596 | 1552 |
| `plague-root-win` | 846 | 3831 | 846 |
| `eyes-tree-win` | 90 | 103 | 10 |

It misses few slow frames and flags more than there are: `plague-root-win` reads 2.3 ms high, most likely because
the PC draws the water and platform sprites with AllIn1's distortion, which the port's Vita build strips (its Low
preset's `distort` part), and `dark-ruby-win` sits just over the line on both. Read a flagged segment's peak and its
contributors, not the count of frames over.

To refit, run routes on PC with `RADICAL_GPU_COST=1` and on a console with `RADICAL_GPU_PROFILE=gpu` and
`RADICAL_GPU_PROFILE_WINDOW=<first>-<last>` (hardware scene times, each scene waited for, so the run plays at about
half speed), same input and `RADICAL_FIXED_DT`, then:

```sh
python -I tools/gpu_cost_fit.py fit <pc run>=<console run> ... --smooth 30
python -I tools/gpu_cost_fit.py check <pc run>=<console run> ...   # the estimate the runs carry, against the console
```

Frames are matched by number. The console's play parts from the PC's a little in a fight (the Vita's float mode,
docs/gate.md), so compare phases, not single frames.

What the model doesn't see:
- What a port's Vita build draws differently from its PC build. Rubinite's Vita build swaps or strips some materials
  (its Low preset), keeps the light mask camera to every second frame and draws its masks at 240x136; the PC run draws
  the PC's. Target scales cover the mask sizes; the rest is in the fit's error.
- Texture formats, sizes and minification (bandwidth), hidden-surface removal of opaque pixels, and how the GPU
  overlaps a scene's vertex and fragment work.
- Where a frame waits for the CPU: the estimate is GPU time only. A frame can be over budget on the CPU with a cheap GPU
  frame, and the other way round.

## In the gate

Every local gate run has `RADICAL_GPU_COST=1`, with the port's Cg programs (its game pack's `vita.cg_programs`, copied
into the run folder with the routes) and, when there is one, a Vita shader cache: the local config's
`gate.gpu_cost.shaders.<game>`, else `<gate cache>/gpu-cost/<game>/shader-cache.bin`. Copy a recent Vita build's
`work/recovered-build/armv7-dn2cpp/shader-cache.bin` there; without one, every program weighs the same and the report's
log says so. A game's `games.json` entry may set `"gpu_cost": {"env": {...}, "budget_ms": 14}` (its target scales, a
budget of its own) or `"gpu_cost": false`. What the estimate is given is part of the cached base run's key, and a
cached base run keeps its `gpu-cost.tsv`.

The report gets a second table, "Estimated Vita GPU time", one row per route: p50, p99 and max (with the frame) of
the candidate (base → candidate when they differ), the frames over budget, the segments over budget (at least 10
frames over 14 ms, gaps up to 15 frames bridged; each with its peak), the short spikes, the worst frame's top
contributors, and warnings. A warning is:
- a segment over budget in the candidate with no base segment within 60 frames of it;
- the candidate's p99 or max up by both 10% and 1 ms.

It never changes a row's PASS, DIFF or FAIL: an over-budget frame is a suspect to check on a console, not a failure.
The integration batch runs the full tier through the same code, so its reports carry the table too.

## What it flags

The full tier on `radical` `d576fc5` plus this change (Rubinite port `2b021bc`), estimate per route:

| Route | p50 | p99 | max (frame) | Segments over 14 ms (peak ms) | Worst frame's top contributors |
|---|---:|---:|---:|---|---|
| `rubinite/beast-win` | 8.61 | 10.46 | 13.27 (f2586) | none | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 392kpx 4.72ms; Hidden/Amplify Color/Mask#20 @PostProcess 522kpx 2.78ms |
| `rubinite/witch-win` | 10.83 | 22.37 | 36.4 (f5224) | f4955-5795 (36.4), f5972-5988 (15.12), f6120-6136 (14.6), f6192-6208 (14.59), f6325-6358 (14.19), f6374-6390 (17.93), f6462-6852 (17.79), f6886-7533 (15.68), f7559-8039 (14.66), f8424-9254 (19.62), f9921-9999 (15.72) | Hovl/Particles/Blend_CenterGlow#0 @Main Camera 1157kpx 9.39ms; AllIn1SpriteShader/AllIn1SpriteShader#0 @Main Camera 522kpx 7.90ms |
| `rubinite/plague-root-win` | 16.81 | 22.59 | 23.41 (f4516) | f1969-7999 (23.41) | AllIn1SpriteShader/AllIn1SpriteShader#0 @Main Camera 1454kpx 4.48ms; 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 364kpx 4.38ms |
| `rubinite/queen-win` | 8.05 | 10.6 | 13.39 (f5113) | none | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 544kpx 6.55ms; Hidden/Amplify Color/Mask#2 @PostProcess 522kpx 2.78ms |
| `rubinite/nestling-win` | 7.52 | 155.89 | 168.34 (f4880) | f4677-4983 (168.34), f5637-6157 (158.21); 2 short | Shader Graphs/Fire#0 @Main Camera 3367kpx 148.94ms; Shader Graphs/Fire#0 @LightMaskCamera 209kpx 9.27ms |
| `rubinite/eyes-tree-win` | 11.41 | 19.33 | 19.59 (f4598) | f1918-1930 (15.34), f2020-2029 (15.24), f2294-2305 (15.52), f2545-2559 (15.71), f2651-2660 (15.01), f2755-2768 (15.51), f4458-4616 (19.59); 2 short | AllIn1SpriteShader/AllIn1SpriteShader#0 @MaskCamera 2089kpx 6.43ms; Shader Graphs/ColorGradient#0 @Main Camera 905kpx 3.80ms |
| `rubinite/master-win` | 11.64 | 17.31 | 30.73 (f6441) | f2338-2362 (14.29), f3543-3553 (17.71), f3821-3832 (17.31), f3944-3954 (14.23), f4222-4234 (17.85), f4584-4597 (18.25), f4706-4717 (14.25), f6376-6487 (30.73); 1 short | Hovl/Particles/Blend_CenterGlow#0 @Main Camera 2260kpx 18.35ms; Sprites/Mask#0 @Main Camera 1997kpx 3.35ms |
| `rubinite/ghost-win` | 9.07 | 49.01 | 52.8 (f7505) | f7011-13099 (52.8) | Shader Graphs/Fire#0 @Main Camera 878kpx 38.86ms; 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 233kpx 2.80ms |
| `rubinite/guardian-win` | 8.19 | 14.21 | 20.25 (f6152) | f3321-3331 (17.33), f3479-3488 (18.36); 28 short | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 858kpx 10.33ms; Hidden/Amplify Color/Mask#20 @PostProcess 522kpx 2.78ms |
| `rubinite/plague-win` | 9.46 | 15.3 | 20.2 (f3648) | f3578-3594 (18.27), f3648-3660 (20.2), f3992-4001 (14.9), f4086-4102 (17.24), f4182-4198 (18.2), f4254-4268 (18.38); 11 short | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 517kpx 6.22ms; Sprites/Default#0 @Main Camera 4091kpx 3.44ms |
| `rubinite/cult-win` | 6.63 | 11.73 | 16.21 (f4398) | none; 11 short | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 763kpx 9.19ms; Hidden/Amplify Color/Mask#20 @PostProcess 522kpx 2.78ms |
| `rubinite/guardian2-win` | 7.47 | 11.72 | 16.06 (f3472) | none; 6 short | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 701kpx 8.43ms; Hidden/Amplify Color/Mask#20 @PostProcess 522kpx 2.78ms |
| `rubinite/witch-first-run-win` | 7.28 | 349.99 | 382.68 (f5247) | f4723-5302 (382.68), f5409-7064 (365.07) | Shader Graphs/Fire_BakedNoise#0 @Main Camera 11826kpx 354.30ms; Shader Graphs/Fire_BakedNoise#0 @LightMaskCamera 739kpx 22.14ms |
| `rubinite/dark-ruby-win` | 16.25 | 20.68 | 24.64 (f4778) | f928-2355 (22.5), f3081-7119 (24.64) | 2DxFX_Extra_Shaders/Distortion#0 @Main Camera 644kpx 7.76ms; AllIn1SpriteShader/AllIn1SpriteShader#0 @Main Camera 535kpx 5.84ms |
| `t2d/level1` | 0.65 | 0.7 | 0.7 (f2911) | none | Hidden/BlitCopy#0 @PostProcess 522kpx 0.58ms; Unlit/ColorTransformShader#0 @RenderCamera 54kpx 0.06ms |

What to take from it (suspects for a console, not findings):
- **`witch-first-run-win` f4723-5302**, the Witch's fire phase: `Fire_BakedNoise` covers 22 screens of pixels in a
  frame (11.8 million), each at 107 instructions. The console run of the same phase started at f4723 too.
- **`nestling-win` f4677-4983 and f5637-6157**: `Shader Graphs/Fire` at 3.4 million pixels, about 150 ms. The
  scoreboard's Nestling runs differ by 6 fps from run to run; this phase would explain it.
- **`ghost-win` f7011 to the end**: `Shader Graphs/Fire`, about 40 ms.
- **`master-win` f6376-6487** and **`witch-win` f4955-5795**: `Hovl/Particles/Blend_CenterGlow` over 1-2 screens,
  18 and 9 ms of the frame.
- **`dark-ruby-win` and `plague-root-win`**, the whole fight, 16-25 ms: DarkRuby is GPU-bound on the console too
  (15 ms mean in the calibration run); PlagueRoot reads 2.3 ms high (above).
- **`eyes-tree-win` f4458-4616**: AllIn1 into `MaskCamera` at 2 screens of pixels.
- Short segments in `plague-win` (`Distortion` and big sprites, 15-20 ms) and `guardian-win` (`Distortion`, 17-18 ms).
