# Radical on a PS Vita console

The tools that put a port's staged data on a real console and run Radical's VPKs there: the console's counterparts of the Vita host's staging and `tools/recovered/vita_emu.sh` / `tools/vita-engine/emu.sh`. They talk to vitacompanion (FTP on port 1337, commands on 1338) and to a small app of ours, the console agent. Everything is generic: a port stages its own data with its own tool (T2D: t2d-radical `scripts/vita/stage_data.py --console <host>`).

Shared hardware (AGENTS.md): every step runs inside the console's own lock, Radical's `tools/vita-console/lock.py run vita-device ...`. It takes the same lock files, in the same format, as the vita-port-kit ports' `lock.py`, so a Radical run and theirs exclude each other: `vita-device` is `VITA_DEVICE_LOCK`, else vita-port-kit's shared `%LOCALAPPDATA%\vita-port-kit\vita-device.lock` (`VITA_PORT_KIT_HOME` overrides the kit folder); `vita3k-<n>` (the Vita host's Vita3K instance n, which `tools/recovered/vita_emu.sh` takes) is in the local config's `vita3k_locks` folder. Its header has the protocol. The tools take the host as an argument with no default, and drive only the consoles the local config lists ([local-config.md](local-config.md), `consoles`), each bound to its own lock file; a console marked `only_while_held` is used only while the other console's lock is held. Start lock.py with `VITA_DEVICE_LOCK` set to the host's file (`device.wrapper_env(host)` does it). Any other address, or any address with no local config, is refused before anything connects.

Before every connection (FTP, the command server, the installer), `device.Console` checks the lock receipt `lock.py run` gives its command:
- `RADICAL_LOCKS` names `vita-device`;
- `VITA_DEVICE_LOCK` (or lock.py's default, vita-port-kit's shared lock file) is this host's lock file;
- that file's `pid` line is `RADICAL_DEVICE_LOCK_PID`, and that lock.py process is still running.

A vita-port-kit port's `lock.py run` gives the same receipt under its own prefix (`RUB_LOCKS`, `RUB_DEVICE_LOCK_PID`), which passes the same checks.

Start lock.py with `VITA_DEVICE_LOCK` set to the host's file (`device.wrapper_env(host)` makes that environment; a port's wrapper uses it), so a lock taken for another console can't cover this one.

## What is where

| Path | What |
|---|---|
| `tools/vita-console/lock.py` | The lock for the shared hardware (`vita-device`, `vita3k-<n>`): `run`, `take`, `release`, `wait`, `status`. Windows only, standard library only. |
| `tools/vita-console/agent/agent.cpp` | The console agent (title RDCT00001, a safe eboot): reads `ux0:data/radical-console/request.txt`, answers in `result.txt` and exits. `df <device>`: size and free space. `hash <folder>`: every file under it, its size and SHA-256 (`runtime/core/sha256.cpp`). |
| `tools/vita-console/build.sh` | Builds the agent on the Vita host in `vitasdk/vitasdk`; the VPK goes to `work/vita-console/`. |
| `tools/vita-console/device.py` | The console from Python: the host's lock check, FTP (get, put, size, listings, renames, removing trees), vitacompanion's commands and installer, and the agent (`df`, `hash`). It installs the agent when the one on the console isn't this build's. It also holds run markers, the publish journal and pruning (below). Ports load it by path. |
| `tools/vita-console/run.py` | Runs a game VPK (`game`) or the engine probes (`probes`) on the console and fetches what they wrote. |
| `tools/tests/test_vita_console.py` | device.py and run.py on a fake console: the host binding from the local config and the lock receipt, the publish journal, run markers, pruning, listing names, saves. |
| `tools/tests/test_vita_lock.py` | lock.py on lock files in a temp folder: take, release, wait, run's receipt, stale and personal holds, the queue. |

## Repeat it

```
bash tools/vita-console/build.sh                    # the agent, once
bash tools/vita-engine/build.sh                     # the probe VPK
export VITA_DEVICE_LOCK="<the console's lock file from the local config>"  # device.wrapper_env(host) sets this
python -I tools/vita-console/lock.py run vita-device "<you>: df" --wait 1800 -- \
    python -I tools/vita-console/device.py --host <console> df ux0:
python -I tools/vita-console/lock.py run vita-device "<you>: probes" --wait 1800 -- \
    python -I tools/vita-console/run.py --host <console> probes --vpk work/vita-engine/out/radical_vita.vpk \
        --out work/vita-console/probes [--keep-cache] [--texture-pack <manifest on the console> --texture-pack-sha256 <hex>]
python -I tools/vita-console/lock.py run vita-device "<you>: game" --wait 1800 -- \
    python -I tools/vita-console/run.py --host <console> game --vpk <game vpk> --out <dir> \
        --frames 2400 --seconds 900 --env RADICAL_FIXED_DT=1 --env RADICAL_RENDER_SHOT=1200,2399 [--input <script>] [--keep-cache] [--clear-saves]
```

- **Both.** First the run settles what earlier runs and stagings left (`device.settle_runs`, `device.reconcile`, below). It writes the title's run marker before it launches it, and in a `finally` quits every app, confirms with `perf` and only then removes the marker, also when the run failed or the connection broke (it tries again over new connections). If it can't confirm the quit, the marker stays, and publishing waits for it.
- **game.** Reads the VPK's title (param.sfo) and data folder (radical-game.txt), and refuses a run when the data isn't on the console. Installs the VPK, empties `ux0:data/radical-game/<title>/` (but its shader cache with `--keep-cache`), writes `run.txt` (frames, env lines, a fresh `RADICAL_RUN_ID`, the input script, and `clear_saves 1` with `--clear-saves`) and launches the title. If radical-game.txt names a texture pack, it reads the staged manifest over FTP and pins its SHA-256 (`RADICAL_TEXTURE_PACK_SHA256`). While the game runs it logs vitacompanion's `perf` every 10 s to `perf.txt`: clocks, load per core, the system's own frame rate count and the battery. The run ends at the log's `RESULT` line, when the app is gone for three polls without one, or at `--seconds`. Everything in the folder but the shader cache comes back to `<out>/<run>/`, with the game's saves. That includes `stall.txt` when the stall watchdog fired ([vita-game.md](vita-game.md), the host). `--env` values may hold letters, digits and `_.,:/=+@-`: `@` gives `RADICAL_TEST_CALLS_ALLOW` a file (`@ux0:data/...`); in a VPK built with `--vita-test-controls` (any other ignores the TEST-ONLY controls), a run with `RADICAL_TEST_CALLS` saves into the run folder's `sandbox/`, not `ux0:data/radical`. It passes on `tools/recovered/vita_result.py`'s rules without Vita3K's: this run's ID in the log, `RESULT exit 0`, and with `--frames` that many frames in the icall report.
- **Saves.** `ux0:data/radical` holds every Radical game's saves, one folder per game (`<product>`, resolved by the game host from the game's settings). `--clear-saves` doesn't touch that root: the host empties only the folder it resolves, before the game starts, and logs `saves cleared: <folder>`; a run with `--clear-saves` and no such line fails (a VPK from before `clear_saves`). The saves fetched are that folder only, the `persistentDataPath` radical.log names.
- **probes.** The engine probe VPK (RDCL00010). With `--texture-pack`, `ux0:radical-data/texture-pack.request` names the manifest and its SHA-256 (the probe host now accepts `<sha256> <path inside ux0:radical-data/>`, so it checks a port's pack where it is staged), and is removed after the run. Passes on `RESULT PASS`.

## Publishing data a run reads

A port's stager publishes a verified folder with `device.publish(c, dest, tmp, digest, record, owner, keep)`. T2D's `stage_data.py --console` does. A console has no links, so a publish is two renames: the folder in place goes aside as `<dest>.v-<its digest>`, then the new one takes its name.
- **Nothing runs.** First the run markers are settled: every app is quit and that confirmed, or nothing is published. Then `perf` must show no app; an app shown refuses the publish. Then every app is quit anyway, since `perf` shows a paused app (the display's timeout) and one still starting as `none`. Whether vitacompanion's `quit all` also ends an app suspended in the LiveArea isn't tested: `perf` can't show one, so neither the publish nor a run marker can confirm it is gone.
- **The journal.** Before the first rename, the intent (destination, new folder, the name the old one goes to, the new version's digest) is written to `ux0:data/radical-console/publish/`. A rename whose FTP reply is lost is followed by a new connection and a look at what is where. The publish is then finished if the new folder is still whole (its version record is the digest), or the old folder is put back. An intent left by a tool that was killed between the renames is settled the same way by `device.reconcile`. Every run and every staging calls it, under the lock, before anything else. `device.py --host <ip> settle` does it by hand.
- **Pruning.** After a publish, all but the newest `keep` versions go, but only versions this stager wrote and verified: a `<dest>.v-<16 hex>` folder with the stager's marker (`.radical-stager`: the owner and the digest), whose name and version record match that digest. Its own interrupted uploads go too (`.tmp-` folders with its marker). Anything else beside the destination is kept and named: another tool's, one from before markers, or an unverified one.
- **Deletes.** `device.remove_tree` starts only at a folder of Radical's (inside `ux0:radical-data/`, or one level below Radical's own roots under `ux0:data/`: `radical`, `radical-game`, `radical-engine`, `radical-console`). It checks every name the FTP listing gives before it removes anything: a slash, a backslash, a control character, surrounding spaces, `.` or `..` stop it. run.py checks listings the same way before it empties or fetches a folder.

## The agent's writes

The agent checks every write: a short write is continued, and a failed one is reported. A failed progress write goes into the answer (`error progress ...`, which device.py prints as a warning). If the answer itself can't be written, or the final rename fails, the agent writes `error.txt` (the request's id and what failed), prints it to the system log and exits 1. device.py raises that at once instead of waiting out its timeout.

## What the console allows

- **Free space.** FTPVita has no command for it (`AVBL` and `SITE` aren't implemented). A safe app can't use `sceIoDevctl(0x3001)` on `ux0:`, but `sceAppMgrGetDevInfo` answers; the agent tries both and says which.
- **No links.** A port publishes a version by renaming folders, inside the lock, which every run takes too.
- **Speeds on a console (2026-11-30).** FTP uploads at about 2.1 MiB/s, with 64 KiB or 1 MiB blocks alike. The agent hashes at about 4.9 MiB/s (a 64 MiB file in 13.2 s), so hashing a whole staged version on the console takes about half as long as sending it.

## First runs (2026-11-30)

A game's data, schemas and texture pack staged with these tools (t2d-radical `scripts/vita/stage_data.py --console`: 1.2 GiB, every file hashed on the console), then the engine probes and a game. The game's figures are in its port (T2D: t2d-radical `docs/vita.md`, "On a PS Vita console").
- **Engine probes, first launch** (`work/vita-console/probes/20261130-155908-console`): 145 checks passed, 17 failed, all in the texture pack's draw check (below). The game's shaders compiled in 1.86 s (7 programs; CRTShader's fragment program 832 ms). The asset database opened in 318 ms, the GXM device came up in 1.17 s, and 600 frames ran at 59.9 fps with CPU work p50 6.48 ms (the probe host leaves the clocks at the system's 333 MHz).
- **Engine probes, cached shaders, no pack check** (`20261130-161104-console`): PASS. 8 programs from the cache, 2-4 ms each; shaders and materials in 282 ms.
- **The texture pack's draw check fails on the console.** In each of its 16 variants, 1 draw of source 0 didn't go to a page. The check opens the pack with no budget, and its first frame needs page 834: 4096x4096, 32 MiB as RGBA 4444, so a CDRAM block of its own. GXM couldn't get one (`out of CDRAM memory for 32768 KiB`) while the check's targets held CDRAM. The console gives the app 74 MiB of kernel CDRAM plus a 16 MiB heap block once GXM is up; Vita3K gives 90 plus 16. The draws then fall back to the source, whose 64 MiB RGBA8 decode doesn't fit either. A game isn't affected: it never decodes a source, its auto budget stays inside CDRAM (64 MiB on the console, 80 on Vita3K), and T2D's runs had no failed allocation. To fix in the check: its reference in LPDDR, or the check under a budget.
- **Clocks.** vitacompanion's `perf` showed CPU 333 MHz and GPU 111 MHz while the game ran: an app gets the system's defaults unless it asks. The game host now sets maximum standard clocks at startup ([vita-game.md](vita-game.md), "The host").
