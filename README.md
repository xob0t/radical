<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/assets/logos/dark/raster-horizontal-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/brand/assets/logos/light/raster-horizontal-light.svg">
    <img src="docs/brand/assets/logos/light/raster-horizontal-light.svg" alt="Radical" width="340">
  </picture>
</p>

Radical plays Unity games on the PS Vita and PC without Unity. It takes the files a game already ships with (its levels, art, sound and compiled code) and runs them on its own open-source engine.

## Why not just use Unity?

- **Unity can't build for the Vita any more.** The last version that can is Unity 2018.2. Games made with newer Unity, such as Unity 6, can't be exported to the Vita at all. Porting one the usual way means downgrading the whole project to 2018 and rebuilding it with Unity's closed Vita engine and Sony's SDK.
- **Radical runs the game as it shipped.** No downgrade, no Unity project and no Unity Vita module: it reads the game's own Unity 6 files directly and builds with the open-source Vita toolchain.
- **The engine is open, so it can be fixed for the Vita.** When a game is slow or broken on the Vita's small CPU and memory, we change the engine itself: shaders compiled ahead of time, textures packed for the Vita, loading work kept out of gameplay frames.
- **It's aimed at beating Unity's own Vita player.** Speed and memory are measured against the real game and Unity's Vita builds scene by scene. A like-for-like comparison on a real PS Vita is still in progress.
- **One fix helps every game.** Engine improvements carry over to every game ported with Radical; game-specific changes stay in each game's port.

## What runs

| Game port | Windows (x64) | PS Vita and Vita3K |
| --- | --- | --- |
| [Terminator 2D: NO FATE](https://github.com/xob0t/t2d-radical) | All 19 levels with Unity's IL2CPP, through Level 1 with `dn2cpp` | Menus, opening cutscene, Level 1, pause and saves |
| [Rubinite](https://github.com/xob0t/rubinite-radical) | Story, tutorial and all 14 boss fights | Title menu, tutorial, church hub and all 14 boss fights |
| [Mother Russia Bleeds](https://github.com/xob0t/mrb-radical) | All 49 scenes (34 story levels, Level 8-6, 10 Survival arenas, menus and credits) with `dn2cpp` | All 49 scenes, persistent saves, native Vita controls, LiveArea and 34 trophies |

T2D and Rubinite also build on [Linux](docs/linux.md), where Radical runs headless for automated tests.

## Getting started

This repository contains no game files. Radical reads your own copy of the game without modifying it.

Use the linked port to prepare your game, then build and run Radical on [Windows](AGENTS.md#build-and-run) or [PS Vita](docs/vita-game.md).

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
