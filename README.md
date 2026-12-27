<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/assets/logos/dark/raster-horizontal-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/brand/assets/logos/light/raster-horizontal-light.svg">
    <img src="docs/brand/assets/logos/light/raster-horizontal-light.svg" alt="Radical" width="340">
  </picture>
</p>

Radical plays Unity games on the PS Vita and PC without Unity. It takes the files a game already ships with (its levels, art, sound and compiled code) and runs them on its own open-source engine.

There is no editor or GUI — Radical is just the C++ runtime and build tooling. 2D games are in a good state (multiple full games running at ~60 fps on PS Vita); 3D is still early, and bringing over a new game usually means filling in some missing Unity APIs.

**Nintendo Switch support is experimental.** The [homebrew target](docs/switch.md) cross-compiles game packs to ARM64 with devkitPro and libnx. Switch testing so far is limited to Rubinite and SUPERHOT in a patched version of Ryujinx.

## Why not just use Unity?

- **Unity can't build for the Vita any more.** The last version that can is Unity 2018.2. Games made with newer Unity, such as Unity 6, can't be exported to the Vita at all. Porting one the usual way means downgrading the whole project to 2018 and rebuilding it with Unity's closed Vita engine and Sony's SDK.
- **Radical runs the game as it shipped.** No downgrade, no Unity project and no Unity Vita module: it reads the game's own Unity 6 files directly and builds with the open-source Vita toolchain.
- **The engine is open, so it can be fixed for the Vita.** When a game is slow or broken on the Vita's small CPU and memory, we change the engine itself: shaders compiled ahead of time, textures packed for the Vita, loading work kept out of gameplay frames.
- **It beats Unity's own Vita player.** Speed and memory are measured against the real game and Unity's Vita builds scene by scene. On a real PS Vita running Rubinite, Radical runs boss fights at 52.6–59.9 fps (median 59.8 fps) against 15.9–37.9 fps on Unity 2018.2's Vita player (~2.2× faster), boots in 58% of the time, and leaves more free memory ([comparison](https://github.com/xob0t/rubinite-radical/blob/main/docs/vs-unity.md)).
- **One fix helps every game.** Engine improvements carry over to every game ported with Radical; game-specific changes stay in each game's port.

## Game ports

- **[Mother Russia Bleeds](https://github.com/xob0t/mrb-radical)** ([Web VPK builder](https://xob0t.github.io/mrb-radical/)) — Full game playable end to end on PS Vita (all 34 story levels, Level 8-6, 10 Survival arenas, saves, native controls, LiveArea and 34 trophies) at 60 fps across all 46 playable scenes (59.9–60.0 fps median; only Level 7-3's heaviest boss wave briefly dips to ~50 fps).
- **[Terminator 2D: NO FATE](https://github.com/xob0t/t2d-radical)** ([Web VPK builder](https://xob0t.github.io/t2d-radical/)) — Fully playable end to end (all 19 levels, saves, native controls, LiveArea and 33 trophies) at 60 fps on PS Vita.
- **[Rubinite](https://github.com/xob0t/rubinite-radical)** ([Web VPK builder](https://xob0t.github.io/rubinite-radical/)) — Full game playable end to end on PS Vita (all 14 boss fights, saves, native controls, LiveArea and 39 trophies) at ~60 fps in most scenes, with brief dips in a few fights.
- **[SUPERHOT](https://github.com/xob0t/superhot-radical)** — First 3D port in progress: running on Windows and PS Vita (3D physics, navigation, precompiled single-pass FP16 shaders, `1.34 GiB` compacted data, QEM static mesh decimation; 60 fps menus and ~30 fps gameplay with occasional dips verified on real PS Vita hardware across early levels and heavy scenes; full story playthrough and Vita polish in progress).

### Community ports

- **[Blasphemous](https://github.com/jrefill/blasphemous-vita)** (by `jrefill`) — Full PC game running on Radical (~50–60 fps on PS Vita) with a Windows/Linux patcher for your own Steam copy.
- **[Salt and Sacrifice](https://github.com/PsV-Player/Ps-Vita-Salt-Sacrifice-Port)** (by `PsV-Player`) — Native MonoGame PS Vita port (~60 fps) reusing Radical's PS Vita `dn2cpp` support.

## Getting started

This repository contains no game files. Radical reads your own copy of the game without modifying it.

Use the linked port to prepare your game, then build and run Radical on [Windows](AGENTS.md#build-and-run), [Linux](docs/linux.md) or [PS Vita](docs/vita-game.md).

To port a new game, the most practical starting point is pointing your coding agent at this repository and one of the existing ports above (`rubinite-radical`, `t2d-radical`, `mrb-radical`, or `superhot-radical` for 3D), then iterating on the PC build before targeting PS Vita. Because Radical's core is plain C++17 with `dn2cpp`, it is also a solid base for targets beyond PS Vita (Nintendo Switch, ARM Linux / PortMaster, Android, WebAssembly).

[Architecture and roadmap](docs/plan.md) · [Game packs](docs/game-pack.md) · [Contributing](AGENTS.md)

## Acknowledgements

Radical builds on open-source projects and community tooling across the .NET, C++, and PS Vita ecosystems:

- **AOT & managed runtime:** [dn2cpp](https://github.com/takuma-komatsu/dn2cpp) (IL-to-C++17 AOT compiler and managed runtime powering Radical's PS Vita and PC builds) and [bdwgc](https://github.com/bdwgc/bdwgc) (Boehm–Demers–Weiser garbage collector).
- **PS Vita & graphics tooling:** [VitaSDK](https://github.com/vitasdk) (open-source PS Vita toolchain and runtime libraries), [Vita3K](https://github.com/Vita3K/Vita3K) & [VitaAutotests](https://github.com/Vita3K/VitaAutotests) (emulation, offline shader precompilation, and kernel behaviour references), and [DXVK](https://github.com/doitsujin/dxvk) (D3D11-over-Vulkan for headless Linux builds and tests).
- **Engine libraries:** [Box2D](https://github.com/erincatto/box2d) (Physics2D), [libogg](https://github.com/xiph/ogg) & [libvorbis](https://github.com/xiph/vorbis) (FSB5 Vorbis audio), [stb](https://github.com/nothings/stb) & [Wuffs](https://github.com/google/wuffs) (image decoding and PNG output), [LZ4](https://github.com/lz4/lz4) (texture-pack compression), [xxHash](https://github.com/Cyan4973/xxHash) (asset digests), and [bcdec](https://github.com/iOrange/bcdec) (BC1–BC7 block decoding). Full versions and licences are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES).
- **Port & schema tooling:** [Mono.Cecil](https://github.com/jbevain/cecil) (IL inspection and port repair passes) and [UnityPy](https://github.com/K0lb3/UnityPy) (local type-tree schema generation).

## Licence

Radical's code is [MIT-licensed](LICENSE). [Third-party notices](THIRD_PARTY_NOTICES) list the libraries fetched at build time.

Generate type-tree schemas locally and never commit them. The source data in UnityPy's type-tree package has no licence.

PS Vita packages built with `dn2cpp` use only open-source components (`vitasdk`, `dn2cpp` and upstream MIT `bdwgc`). Only the optional legacy PC backend (`--backend il2cpp`) reads Unity's `libil2cpp`, Baselib and IL2CPP tools from your own Unity installation. None are in this repository.
