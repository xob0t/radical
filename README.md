<img src="assets/icon.svg" width="64" height="64" alt="">

# Radical

Radical is an open runtime for Unity games, for the PS Vita and for PC. It loads a game's shipped Unity data files directly, runs the game's own compiled code, and implements the engine itself: loading, rendering, audio, input, timing and saves. Today a Vita port of a PC Unity game means downgrading it to Unity 2018.2, the last version with a Vita module, and building it with Unity's closed Vita engine and Sony's SDK. Radical replaces that engine with one we can read and change.

The first game is Terminator 2D: NO FATE (Unity 6000.0.60f1, IL2CPP). Its port, everything about it that applies to it alone, is [xob0t/t2d-radical](https://github.com/xob0t/t2d-radical). Radical itself stays generic: a port fills in its hooks, such as the recovered-IL pipeline's game pack ([docs/game-pack.md](docs/game-pack.md)). [docs/plan.md](docs/plan.md) has the architecture, the measured facts behind it, and the milestones.

There are no game files in this repository. You bring your own copy, and Radical only reads it.

## Where it stands

- **PC:** Radical runs T2D's own shipped `GameAssembly.dll` under its own player.
  - All 19 levels load and run, with input, audio, frame pacing and saves (t2d-radical's `docs/coverage.md`).
  - Frame CPU is about 0.3 ms (t2d-radical's `docs/performance.md`; how it is measured: [docs/performance.md](docs/performance.md)).
  - A game's recovered code can be built into our own `GameAssembly.dll` and compared with the shipped one, call by call ([docs/recovered.md](docs/recovered.md)). T2D's recovered build plays all 19 levels (t2d-radical's `docs/recovered.md`).
- **PS Vita:**
  - Unity 6's IL2CPP runtime and Boehm GC build with the open vitasdk and pass their tests in the Vita3K emulator ([docs/vita-il2cpp.md](docs/vita-il2cpp.md)).
  - The engine's GXM port is in progress.
  - Texture substitution: a game port can ship small pages that replace the big textures a game decodes, from a manifest, with no change to the game's code ([docs/texture-pack.md](docs/texture-pack.md)). T2D's repack is in its port, [t2d-radical](https://github.com/xob0t/t2d-radical).
  - Nothing has run on a real console yet.
- **Store APIs:** Radical is store-agnostic: it does not require, check or emulate Steam or any other store. Store APIs (such as Steamworks) are each game port's work. A platform pass in the game's pack stubs them in the recovered build's repair stage, and the pipeline can verify that the written IL names no forbidden store assembly or P/Invoke ([docs/recovered.md](docs/recovered.md), "Build identity"; [docs/game-pack.md](docs/game-pack.md), "Forbidden assemblies"). Running an un-stubbed Steam binary on PC can pass `--steam-appid <id>` if its `steam_api64.dll` needs `steam_appid.txt`.

## Building on Windows

You need MinGW-w64 GCC 15, CMake, Ninja, Python 3, and your own copy of the game.

```sh
cmake -G Ninja -B build && cmake --build build
python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1   # type-tree schemas, into work/typetrees
```

The schemas come from UnityPy's type-tree package, whose source data has no licence, so they are generated on your machine and never committed.

## Running

```sh
build/radical.exe --game "<path to game folder>"
# e.g. an un-stubbed Steam install:
# build/radical.exe --game "C:\Program Files (x86)\Steam\steamapps\common\<Game>" --steam-appid <id>
```

Logs and the icall report go to `work/run/`, and saves go to a sandbox in `work/sandbox/`, never your real save folder. `radical.exe --help` lists the options and exit codes. For automated runs, use `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null` and an explicit `--frames N`; [AGENTS.md](AGENTS.md) covers the other `RADICAL_*` variables tests use.

## Working on it

[AGENTS.md](AGENTS.md) holds the rules every contributor and coding agent follows: no game files, store-agnostic engine (store APIs belong in each port), hidden and silent test runs, one topic per pull request.

## Licence

MIT ([LICENSE](LICENSE)). The libraries fetched at build time are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES). Unity's libil2cpp, Baselib and IL2CPP tools are read from your own Unity installation when building for the Vita, and are never part of this repository.
