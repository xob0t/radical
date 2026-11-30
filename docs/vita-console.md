# Radical on a PS Vita console

The tools that put a port's staged data on a real console and run Radical's VPKs there: the console's counterparts of green's staging and `tools/recovered/vita_emu.sh` / `tools/vita-engine/emu.sh`. They talk to vitacompanion (FTP on port 1337, commands on 1338) and to a small app of ours, the console agent. Everything is generic: a port stages its own data with its own tool (T2D: t2d-radical `scripts/vita/stage_data.py --console <host>`).

Shared hardware (AGENTS.md): every step runs inside the console's lock, rubinite-vita's `lock.py run vita-device ...` (Radical's console, 192.168.1.139). The tools check that they run inside it (`RUB_LOCKS`), and take the host as an argument with no default.

## What is where

| Path | What |
|---|---|
| `tools/vita-console/agent/agent.cpp` | The console agent (title RDCT00001, a safe eboot): reads `ux0:data/radical-console/request.txt`, answers in `result.txt` and exits. `df <device>`: size and free space. `hash <folder>`: every file under it, its size and SHA-256 (`runtime/core/sha256.cpp`). |
| `tools/vita-console/build.sh` | Builds the agent on green in `vitasdk/vitasdk`; the VPK goes to `work/vita-console/`. |
| `tools/vita-console/device.py` | The console from Python: FTP (get, put, size, listings, renames, removing trees), vitacompanion's commands and installer, and the agent (`df`, `hash`). It installs the agent when the one on the console isn't this build's. Ports load it by path. |
| `tools/vita-console/run.py` | Runs a game VPK (`game`) or the engine probes (`probes`) on the console and fetches what they wrote. |

## Repeat it

```
bash tools/vita-console/build.sh                    # the agent, once
bash tools/vita-engine/build.sh                     # the probe VPK
cd <rubinite-vita>
uv run tools/downgrade/lock.py run vita-device "<you>: df" --wait 1800 -- \
    python -I <radical>/tools/vita-console/device.py --host 192.168.1.139 df ux0:
uv run tools/downgrade/lock.py run vita-device "<you>: probes" --wait 1800 -- \
    python -I <radical>/tools/vita-console/run.py --host 192.168.1.139 probes --vpk <radical>/work/vita-engine/out/radical_vita.vpk \
        --out <radical>/work/vita-console/probes [--keep-cache] [--texture-pack <manifest on the console> --texture-pack-sha256 <hex>]
uv run tools/downgrade/lock.py run vita-device "<you>: game" --wait 1800 -- \
    python -I <radical>/tools/vita-console/run.py --host 192.168.1.139 game --vpk <game vpk> --out <dir> \
        --frames 2400 --seconds 900 --env RADICAL_FIXED_DT=1 --env RADICAL_RENDER_SHOT=1200,2399 [--input <script>] [--keep-cache] [--clear-saves]
```

- **game.** Reads the VPK's title (param.sfo) and data folder (radical-game.txt), and refuses a run when the data isn't on the console. Installs the VPK, empties `ux0:data/radical-game/<title>/` (but its shader cache with `--keep-cache`), writes `run.txt` (frames, env lines, a fresh `RADICAL_RUN_ID`, the input script) and launches the title. If radical-game.txt names a texture pack, it reads the staged manifest over FTP and pins its SHA-256 (`RADICAL_TEXTURE_PACK_SHA256`). While the game runs it logs vitacompanion's `perf` every 10 s to `perf.txt`: clocks, load per core, the system's own frame rate count and the battery. The run ends at the log's `RESULT` line, when the app is gone for three polls without one, or at `--seconds`. Everything in the folder but the shader cache comes back to `<out>/<run>/`, with the saves. It passes on `tools/recovered/vita_result.py`'s rules without Vita3K's: this run's ID in the log, `RESULT exit 0`, and with `--frames` that many frames in the icall report.
- **probes.** The engine probe VPK (RDCL00010). With `--texture-pack`, `ux0:radical-data/texture-pack.request` names the manifest and its SHA-256 (the probe host now accepts `<sha256> <path inside ux0:radical-data/>`, so it checks a port's pack where it is staged), and is removed after the run. Passes on `RESULT PASS`.

## What the console allows

- **Free space.** FTPVita has no command for it (`AVBL` and `SITE` aren't implemented). A safe app can't use `sceIoDevctl(0x3001)` on `ux0:`, but `sceAppMgrGetDevInfo` answers; the agent tries both and says which.
- **No links.** A port publishes a version by renaming folders, inside the lock, which every run takes too.
- **Speeds on .139 (2026-11-30).** FTP uploads at about 2.1 MiB/s, with 64 KiB or 1 MiB blocks alike. The agent hashes at about 4.9 MiB/s (a 64 MiB file in 13.2 s), so hashing a whole staged version on the console takes about half as long as sending it.
