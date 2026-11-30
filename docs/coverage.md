# T2D level coverage on PC

Milestone 3 needs all 19 levels of Terminator 2D: NO FATE to run under Radical. This page records how each level is reached, what a scripted run of each one logged, and the memory and CPU figures that feed the Vita budget. It holds numbers and descriptions only. The screenshots stay under `work/`.

Measured on 2026-11-29 with `coverage/levels` (main at 3e5bb98 plus #4, #5, #6 and #7), T2D 6000.0.60f1 from Steam.

## How each level is reached

The game has its own level select: **Select Mode → Level Training** (`Game.initGame(5)`, `LevelSelect`). It lists all 19 levels in story order (`Game.levelIDs` = 11, 13, 12, 0, 4, 1, 2, 3, 5, 6, 7, 8, 9, 14, 15, 10, 16, 17, 18). It only starts a level you've completed on the chosen difficulty (`highestRankThisLevel[difficulty][level] != -1`); any other level plays "access denied". Story mode reaches level 1 directly (the existing `t2d-level1-pause.txt`), but finishing levels by script to unlock the rest wasn't realistic.

So, by the brief's order of preference:

1. **A sandbox save, written by the game's own save code (once).** `tools/coverage/run_levels.py make-save` runs Radical with the TEST-ONLY call harness (`RADICAL_TEST_CALLS`, #7). The harness calls the game's `SaveStats.setHighestRankThisLevel(d, level, 5, false)` for every difficulty and level, then `SaveStats.setCheatsUnlocked(true, false)` (the flag the game's own menu cheat sets: six presses of Left on the CRT option), then `SaveStats.saveStats()`. The result is an ordinary `Terminator_SaveStats.dat` in `work/coverage/save/sandbox`, as if every level had been finished with the lowest rank. That's the harness's only use, and the harness now allows nothing else: those three methods, each by its exact signature, are its whole allowlist. It also refuses to run unless `persistentDataPath`, the PlayerPrefs file and the temp cache resolve inside the run's own `<--work>/sandbox`. Starting a level directly through the harness, the brief's last resort, wasn't needed.
2. **Every level run is a plain run** (no harness), with an input script and a fresh copy of that sandbox. It goes through the game's own menus: title → Options → **Cheat Menu** (the game's, now unlocked): Infinite Health and Infinite Time on → Start → Select Mode → Level Training → No Problemo → Right or Left to the level → its briefing → Start. Then it plays for 14,400 frames (4 minutes of game time).

The cheats keep the scripted player alive and the clock from running out. The game keeps runs with cheats on off its high-score table.

## Running it

```
python -I tools/coverage/run_levels.py make-save                  # once: the unlock save
python -I tools/coverage/run_levels.py run [--levels 0,3,18] [--play-frames 14400] [--keep-wav]
python -I tools/coverage/run_levels.py summary
python -I tools/coverage/save_test.py                             # saves round trip (below)
python -I tools/coverage/nrbf.py <file.dat> [member ...]          # read a BinaryFormatter save
python -I tools/coverage/nrbf.py --self-test                       # its reference resolver (cycles refused)
python -I tools/coverage/harness_cases.py                         # the harness's refusals, end to end
build/radical.exe ... --probe testcalls                           # the harness's allowlist and sandbox check
```

The tools write only inside the repo's `work/` folder (`--out` elsewhere is refused). They delete only folders they created themselves, which carry a `.radical-coverage-output` marker. Every radical.exe they start gets a clean environment: inherited `RADICAL_*` variables are dropped, `RADICAL_WINDOW=hidden` and `RADICAL_AUDIO=null` (or `wav:`) are set explicitly, and only `make-save` gets `RADICAL_TEST_CALLS`. `run_levels.py` and `save_test.py` exit non-zero if any child does.

Every run is deterministic (`RADICAL_FIXED_DT=1`), hidden, and silent: audio goes to a WAV under the run's folder, which is analysed and then deleted. Each level gets its own `--work` folder, `work/coverage/<NN-L<id>-name>/`, holding `run/radical.log`, `run/icall-report.txt`, `render/shot-*.png` (at the level's start plus 60, 600, 1500, 3000, 4500, 6000, 9000 and 12000 frames, and its end), `input.txt` and `result.json`. One level takes about 35 s on this PC.

The play script cycles every 600 frames: hold Right with jumps, then Up + Jump attempts (ledges), fire, Space twice (doors: "OPEN [SPC]"), a short walk left, Up held with jumps (ladders), Right again, and Down + Jump (dropping through platforms). It's blind. It gets each level through its opening and usually stops where a level needs a specific move in a specific place, such as a ladder, a drop or a door. The last column of the table says where.

## Results

One run per level, 14,400 frames of play each. Columns:

- **Exc.**: managed exceptions;
- **Stubs**: icall stubs first reached in the level;
- **W/E**: warning and error lines in the log, apart from the 38 start-up "implementation matches no metadata method" lines (our icalls for methods this game's metadata doesn't have);
- **Work**: the frame's own CPU time in ms during play, as p50 / p99 / max. p50 is the median of the 300-frame windows' p50s, and p99 is the worst window's p99. Screenshot frames don't count (#5);
- **Draws**: `Graphics.DrawMesh` calls per frame over the whole run;
- **GC used**: the IL2CPP heap's peak used size, from a 32.5 MiB heap;
- **Private / WS**: peak process private bytes and working set;
- **Audio**: the mix's median loudness over the level (RMS, dBFS, 1 s windows) and its peak sample, where 1.0 is full scale.

| # | Level (id) | Frames | Exc. | Stubs | W/E | Work p50 / p99 / max (ms) | Draws | GC used (MiB) | Private (MiB) | WS (MiB) | Audio RMS (dB) / peak | How far the script got |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0 | Desert Town (11) | 14400 | 0 | 0 | 0 | 1.62 / 4.03 / 4.95 | 50 | 22.3 | 1273 | 472 | -14.5 / 1.24 | Past the saloon ledge (Up + Jump) onto the rooftops; stops at the roof's "Jump down" prompt |
| 1 | Cyberdyne Research (13) | 14400 | 0 | 0 | 0 | 1.67 / 11.34 / 31.31 | 47 | 22.5 | 1273 | 472 | -14.0 / 1.38 | Through the first floors of the building site; stops at a wall below a ladder |
| 2 | Cyberdyne Factory (12) | 14400 | 0 | 0 | 0 | 1.64 / 3.73 / 5.24 | 45 | 22.9 | 1271 | 470 | -13.8 / 1.60 | Opening cutscene, first hall and stairs; stops beside a ladder |
| 3 | Future War 1 (0) | 14400 | 0 | 0 | 0 | 1.57 / 6.4 / 7.32 | 45 | 22.6 | 1273 | 472 | -14.8 / 1.84 | Ruined street, first endoskeletons and turret, down into the ditch under the bridge; stuck there behind a foreground pillar |
| 4 | Future War 2 (4) | 14400 | 0 | 0 | 0 | 1.69 / 4.12 / 15.54 | 42 | 22.6 | 1207 | 407 | -14.8 / 1.49 | Through the first door ("OPEN", Space) into the bunker; stops in the second room |
| 5 | Biker Bar (1) | 14400 | 0 | 0 | 0 | 1.53 / 4.16 / 17.96 | 37 | 22.0 | 1272 | 469 | -14.1 / 1.16 | Walks to the bar, fights the bikers outside; stops at the Corral's door ("ENTER" prompt) |
| 6 | Truck Chase (2) | 14400 | 0 | 0 | 0 | 1.56 / 4.02 / 22.29 | 39 | 22.0 | 1271 | 469 | -12.2 / 1.73 | The bike chase, the T-800's Harley section and the truck fire, then the next stretch: the furthest of all |
| 7 | Hospital (3) | 14400 | 0 | 0 | 0 | 1.75 / 6.6 / 19.56 | 148 | 22.4 | 1272 | 470 | -16.0 / 1.10 | The ward corridor with the guards' torches; stops at the "Jump down" prompt |
| 8 | Cyberdyne HQ (level 5) (5) | 14400 | 0 | 0 | 0 | 1.6 / 4.16 / 14.17 | 46 | 22.4 | 1272 | 470 | -13.6 / 1.60 | Lobby and first corridor; stops at a wall |
| 9 | Cyberdyne HQ (level 6) (6) | 14400 | 0 | 0 | 0 | 1.63 / 4.79 / 18.64 | 44 | 22.4 | 1271 | 470 | -14.3 / 1.55 | Lobby and first corridor; stops at a wall |
| 10 | Cyberdyne HQ (level 7) (7) | 14400 | 0 | 0 | 0 | 2.56 / 5.36 / 8.26 | 180 | 21.9 | 1211 | 411 | -13.6 / 2.05 | Into the lab with the hologram display and the electric arcs |
| 11 | Freeway Chase (8) | 14400 | 0 | 0 | 0 | 1.64 / 3.31 / 9.22 | 59 | 22.2 | 1271 | 469 | -13.4 / 1.49 | The van against the police helicopter ("Take cover", "Shoot") |
| 12 | Steel Mill (9) | 14400 | 0 | 0 | 0 | 1.55 / 3.43 / 6.24 | 37 | 22.0 | 1270 | 469 | -14.9 / 1.61 | Opening dialogue, the first furnace hall; stops at a wall |
| 13 | Police Station (14) | 14400 | 0 | 0 | 0 | 1.67 / 4.44 / 24.34 | 42 | 22.3 | 1208 | 408 | -13.8 / 1.22 | The cell block, through the first door; stops in the corridor |
| 14 | Future War 4 (15) | 14400 | 0 | 0 | 0 | 1.64 / 7.2 / 9.62 | 43 | 22.7 | 1209 | 410 | -14.0 / 1.59 | As Future War 1: down into the ditch under the bridge |
| 15 | Future War 3 (10) | 14400 | 0 | 0 | 0 | 1.73 / 8.28 / 18.88 | 109 | 23.4 | 1271 | 471 | -11.9 / 2.28 | Through the ruins, the laser fence, the HK tank and into the laser room |
| 16 | Future War 1 (story) (16) | 14400 | 0 | 0 | 0 | 1.59 / 9.68 / 30.44 | 44 | 22.6 | 1273 | 472 | -14.1 / 1.44 | As Future War 1 |
| 17 | Future War 2 (story) (17) | 14400 | 0 | 0 | 0 | 1.53 / 3.87 / 5.52 | 41 | 22.5 | 1271 | 470 | -14.3 / 1.37 | As Future War 2 |
| 18 | Future War 3 (story) (18) | 14400 | 0 | 0 | 0 | 1.73 / 4.36 / 37.79 | 103 | 23.5 | 1273 | 471 | -11.6 / 2.27 | As Future War 3: the laser fence, the HK tank, the laser room |

**All 19 levels load and run clean.** In the final pass every level got through its 14,400 frames with exit code 0. None had a managed exception, a native exception, an icall stub or a warning. The screenshots show nothing that looks wrong in the drawing, but there is no Unity reference to compare against pixel for pixel. The Vita port's console shots of Future War 1, the Biker Bar and the Hospital show the same scenes.

What the passes found and fixed:

- **`Quaternion.AngleAxis_Injected` was a stub** reached in 16 of the 19 levels, all but the Biker Bar, the Hospital and the Police Station, at 600 to 3,500 calls a level. `BitmapData.unityDraw` builds every rotated sprite's matrix from it, so angled projectiles and debris were drawn flat. Fixed in #6, which also adds `Quaternion.Euler`. With it, the final pass reaches no stubs at all.
- **The worst frames in every level were our own screenshots.** Reading back and PNG-encoding the 1920×1080 back buffer took 150 to 230 ms. The stats now leave that time out (#5), so the maxima above are game frames.

Things looked at and not counted as engine faults:

- In Future War 1, Future War 4 and the story version of Future War 1, the player ends up out of sight in the ditch under the bridge. Shots taken every 60 frames show him walk down into it, then stand behind the bridge pillar. The pillar is foreground art, and the tip of his gun shows at its edge.
- In the Biker Bar the T-800's attack roots him to the spot, so a script that fires all the time never walks. The script now walks before it fires.
- Black areas in the Hospital and the Cyberdyne levels are unlit rooms. The Vita port's console shots have them too.

## Memory and CPU, the inputs for the Vita budget

These are from the same runs: x64, D3D11, deterministic and hidden. They're the same in every level, because T2D loads everything at start.

| | Value |
|---|---|
| Live native objects | 4 GameObjects, 2 MonoBehaviours, 32 AudioSources, 930 AudioClips, 4 Shaders, 4 Materials, 13 Texture2Ds, 4 RenderTextures and **about 154,000 Meshes** (154,058 to 154,126) |
| Meshes | The game makes them all at start: `BitmapData.CreateMultiMesh` builds four quads, one per flip, for every frame of every image. 22.3 MiB of CPU vertex and index data, and almost none ever gets device buffers (0.06 MiB). Our native `render::Mesh` is 648 bytes on x64 before its heap allocations (fourteen channel vectors and a submesh vector), so these objects alone cost an estimated 100 to 150 MiB of private memory. **On the Vita the Mesh object needs a compact form**, for example a small header with lazily allocated channels, or a quad fast path. At the current size it would take most of the console's memory. Measured since: 138.8 MiB, now 35.4 MiB with shared mesh data (`docs/performance.md`) |
| Textures | 13 Texture2Ds, 769.4 MiB on the device: the twelve 4096² RGBA32 atlases and one more. The CPU copies are freed after upload. RenderTextures: 4, 16.2 MiB |
| GC heap | 31.1 MiB at the title, 32.5 MiB in every level. Used peaks at 21.9 to 23.5 MiB per level; the Vita port measured 20 to 23 MB of managed heap on the console |
| Process | 1,207 to 1,275 MiB private, 407 to 473 MiB working set. Private bytes include the D3D11 driver's allocations behind the 770 MiB of textures |
| Audio | 930 clips, all streamed from the resource file: 0 MiB of decoded audio held. 8 to 25 voices at once at the peak (Future War 3 has the most) |
| Start-up | Frame 0 (`UnityMain.Start` and the game's `Main.init`) takes about 750 ms. Frames 49 to 60 take 160 to 275 ms each while the game makes its 930 `Sound`s and the GC collects seven times (used goes 19.5 → 29.8 → 20.9 MiB). After that, no frame in any level exceeds 50 ms |
| Frame CPU in play | p50 1.5 to 1.9 ms (2.6 in Cyberdyne HQ level 7), p99 3.3 to 11.3 ms, worst 4.9 to 37.8 ms. Whole-run figures for Desert Town, menus included: p50 1.61, p90 2.08, p99 3.21 ms |
| Draw calls | `Graphics.DrawMesh` averages 37 to 59 per frame over a run in most levels, 103 to 109 in Future War 3, 148 in the Hospital and 180 in Cyberdyne HQ level 7. Each comes with a `Matrix4x4.TRS` and up to three MaterialPropertyBlock calls |

## Audio

No level has a silent second. The mix's median loudness is −16 to −11.6 dBFS. Every level's peaks pass full scale: 1.1 to 1.6 in most, 2.0 to 2.3 in Cyberdyne HQ level 7 and Future War 3. That comes from several loud effects at once, summed at unity gain, and our mixer has no limiter, like FMOD's default. On PC the float output clips in the device. **The Vita's 16-bit `sceAudioOut` path must clamp**, or add a limiter. The overall level hasn't been compared with Unity's own output.

## Saves

`tools/coverage/save_test.py` does two plain runs (no harness) on a fresh sandbox under `work/coverage/saves`:

- **Run A**, through the game's own menus: Options → Audio → Music five steps down → Back → Back. Then Start → Story Mode → **Hasta La Vista** → the opening → Desert Town.
  - The game writes `Terminator_SaveSettings.dat` when the options close, and `Terminator_SaveStats.dat` when the level starts (`Game.start`).
  - Read back with `nrbf.py` (our own read-only MS-NRBF reader): `SettingsBlob.musicVolume` is 0.9 and `StatsBlob.storyDifficulty` is 2.
- **Run B**, on a copy of A's sandbox: Options → Audio.
  - The game loads both files and leaves them byte for byte unchanged. `musicVolume` is still 0.9.
  - The Music slider's knob is drawn in the same column as at the end of run A (x 300 of 398). A fresh save draws it further right.

Result: **PASS**. The level runs also show the load side every time: the unlock save written by `make-save` gives rank "E" on every Level Training entry and an unlocked Cheat Menu.

Since 2026-11-30 run A also rebinds a key first: Options → Controls → Melee, from V to K, → Back. After a binding the game listens again while the action has fewer than 4 bindings, and a menu key ends that with the error sound instead of moving the cursor (`PlayerActions`' `OnBindingAdded` and `OnBindingFound`), so the script presses Down once to end it before it goes to Back. The settings then must hold `controllerKeyboard` in InControl's own format (`PlayerActionSet.Save`: base64 of "BIND", version 2, each action's bindings), with Melee (InControl's action "Item") bound to K alone. Run B opens Options → Controls first, and its key glyphs must be run A's after the rebinding. `--game-assembly ... --il2cpp-data ...` runs the recovered build instead. Its options list Achievements, so the script presses Down once more there. The recovered build passes this test (`docs/recovered.md`, "Runs on this PC"). The shipped build hasn't been run with this version, because it needs Steam's client connection.

PlayerPrefs: T2D on PC saves through BinaryFormatter only (`SaveData.saveMethod()` returns `SAVE_MODE_UNITY_BINARY`). Its PlayerPrefs code paths (`PlayerPrefsX`) are for other platforms, so no PlayerPrefs file appears in the sandbox. That's the game's behaviour.

Not covered yet: story progress past a level's end (`storyLevelNumber > 0` and the Story Mode "continue"). The script doesn't finish a level.

## What's left

- **Finishing levels by script.** The blind pattern gets each level through its opening and then stalls at a ladder, a drop or a door. Per-level routes, or a probe that reads the player's position and the level's state, would take runs to the end of each level, its boss and its results screen. Story progress across levels could then be checked too.
- Modes not tried yet: Arcade, Infinite, Boss Rush, Mother of the Future, and the attract demos.
- The Mesh memory above, before the Vita: about 154,000 objects with a 648-byte native header each.
- Audio peaks above full scale, and a comparison of the overall level against Unity's.
