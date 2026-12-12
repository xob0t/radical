<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/assets/logos/dark/raster-horizontal-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/brand/assets/logos/light/raster-horizontal-light.svg">
    <img src="docs/brand/assets/logos/light/raster-horizontal-light.svg" alt="Radical" width="340">
  </picture>
</p>

Radical is an open, Unity-compatible runtime for PS Vita and PC. It loads a game's original Unity data and runs the game's own code.

## What runs

| Game port | Windows (x64) | PS Vita and Vita3K |
| --- | --- | --- |
| [Terminator 2D: NO FATE](https://github.com/xob0t/t2d-radical) | All 19 levels with Unity's IL2CPP, through Level 1 with `dn2cpp` | Menus, opening cutscene, Level 1, pause and saves |
| [Rubinite](https://github.com/xob0t/rubinite-radical) | Story, tutorial and all 14 boss fights | Title menu, tutorial, church hub and all 14 boss fights |

Both games also build on [Linux](docs/linux.md), where Radical runs headless for automated tests.

## Getting started

This repository contains no game files. Radical reads your own copy of the game without modifying it.

Use the linked port to prepare your game, then build and run Radical on [Windows](AGENTS.md#build-and-run) or [PS Vita](docs/vita-game.md).

[Architecture and roadmap](docs/plan.md) · [Game packs](docs/game-pack.md) · [Contributing](AGENTS.md) · [Brand guide](docs/brand/guidelines.md)

## Licence

Radical's code is [MIT-licensed](LICENSE). [Third-party notices](THIRD_PARTY_NOTICES) list the libraries fetched at build time.

Generate type-tree schemas locally and never commit them. The source data in UnityPy's type-tree package has no licence.

PS Vita packages built with `dn2cpp` use only open-source components (`vitasdk`, `dn2cpp` and upstream MIT `bdwgc`). Only the optional legacy PC backend (`--backend il2cpp`) reads Unity's `libil2cpp`, Baselib and IL2CPP tools from your own Unity installation. None are in this repository.
