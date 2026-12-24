# The Vita GPU time, estimated on PC

`RADICAL_GPU_COST=1` estimates each frame's PS Vita GPU time during PC D3D11 runs (`runtime/gfx/gpu_cost.{h,cpp}`, `device_d3d11.cpp`) using asynchronous occlusion queries (no flush; zero effect on screenshots or state hashes) so long gate routes flag GPU-heavy moments before console testing. Use it to rank suspects, not as a substitute for real console profiles.

## Environment variables

| Variable | Behavior |
|---|---|
| `RADICAL_GPU_COST=1` | Enables estimation, writes `gpu-cost.tsv` beside `frames.tsv`, and logs p50/p99/max at shutdown. |
| `RADICAL_CG_PROGRAMS=<manifest>` | Port Cg manifest ([vita-shaders.md](vita-shaders.md)); passes without a Vita Cg program are skipped (`mpx_skipped`). |
| `RADICAL_GPU_COST_SHADERS=<shader-cache.bin>` | Precompiled Vita GXP cache (`app0:shader-cache.bin`); weights pixels by fragment GXP instruction/sampler counts (default weight without cache: 4 instructions, 1 sampler). |
| `RADICAL_GPU_COST_TARGET_SCALE=<label>=<w>x<h>\|<f>,...` | Overrides Vita target dimensions (or scale factor) for a camera pass label (default scales proportionally to 960×544). |
| `RADICAL_GPU_COST_DUMP=<first>-<last>` | Dumps per-draw/clear/copy details to `gpu-cost-draws.tsv` for those frames. |

## Output (`gpu-cost.tsv`) & linear model

Columns: `est_ms`, `draws`, `passes`, `kvert`, `mpx`, `mpx_blend`, `mpx_instr`, `mpx_tex`, `mpx_dep`, `mpass`, `mpx_clear`, `mpx_copy`, `mpx_default`, `mpx_skipped`, and `top` (top 3 contributors: `<shader>#<pass>`, pass label, Vita kpx, est ms).

Current fitted model (`runtime/gfx/gpu_cost.cpp`, NNLS against real console `RADICAL_GPU_PROFILE=gpu` profiles):
- **`est_ms ≈ 0.28 × mpx_instr`** (millions of Vita pixels shaded × fragment program primary instructions; all other coefficients `0`).

Refit against matched PC (`RADICAL_GPU_COST=1`) and console (`RADICAL_GPU_PROFILE=gpu` + `RADICAL_GPU_PROFILE_WINDOW`) runs:

```sh
python -I tools/gpu_cost_fit.py fit <pc_run>=<console_run> ... --smooth 30
python -I tools/gpu_cost_fit.py check <pc_run>=<console_run> ...
```

Limitations: does not model port-side Vita material swaps (unless covered by target scales), texture bandwidth/minification, hidden-surface removal, vertex/fragment overlap, or CPU time.

## Gate integration

Local gate runs enable `RADICAL_GPU_COST=1` using the port's `vita.cg_programs` and `gate.gpu_cost.shaders.<game>` (or `<gate cache>/gpu-cost/<game>/shader-cache.bin`). A `games.json` entry can set `"gpu_cost": {"env": {...}, "budget_ms": 14}` or `"gpu_cost": false`. The gate prints an "Estimated Vita GPU time" table and warns (without affecting PASS/DIFF/FAIL) on a new >=10-frame segment over budget or a p99/max increase of both >=10% and >=1 ms.
