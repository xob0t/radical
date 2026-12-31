<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/assets/logos/dark/raster-horizontal-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/brand/assets/logos/light/raster-horizontal-light.svg">
    <img src="docs/brand/assets/logos/light/raster-horizontal-light.svg" alt="Radical" width="340">
  </picture>
</p>

Radical plays Unity games on the PS Vita and PC without Unity. It takes the files a game already ships with (its levels, art, sound and compiled code) and runs them on its own open-source engine.

There is no editor or GUI. Radical is just the C++ runtime and build tooling.

**Nintendo Switch support is experimental.** The [homebrew target](docs/switch.md) cross-compiles game packs to ARM64 with devkitPro and libnx. Switch testing so far is limited to Rubinite and SUPERHOT in a patched version of Ryujinx.

## Why not just use Unity?

- **PS Vita support beyond Unity 2018.2.** Radical reads shipped game data from Unity 2019.4, 2020.3 and Unity 6. The [game ports](#game-ports) compile game code with open toolchains and require neither the Unity editor nor the Sony SDK.
- **Full control over the engine.** When a game hits a bottleneck or needs platform-specific work (precompiled shaders, texture packing, moving loading work off gameplay frames), you fix the engine itself, and every port benefits.
- **Lower runtime overhead than Unity.** On the same PS Vita (444 MHz), synthetic microbenchmarks against Unity 2018.2 IL2CPP measure `Object == null` at **9 ns vs 310 ns**, `typeof(T)` at **38 ns vs ~13 µs**, `GetComponent<Camera>()` at **3.3 µs vs 13.5 µs**, and uncontended `lock` at **3.4 µs vs ~50 µs** ([`rubinite-radical#3`](https://github.com/xob0t/rubinite-radical/pull/3)). In like-for-like PC runs on the same shipped *Rubinite* (Unity 6) build, Radical uses **0.31–0.42×** of Unity's all-thread CPU time per frame and **26–50% less private memory** ([`rubinite-radical#161`](https://github.com/xob0t/rubinite-radical/pull/161)).
- **Portable base.** Because the runtime is plain C++17 with `dn2cpp`, it isn't tied to Unity's supported export targets: PC and PS Vita work today, Switch is experimental, and other platforms can be added without waiting on Unity.

The trade-off is parity gaps: 2D is in a good state, 3D is still early, and new games usually need some missing Unity APIs implemented.

## Game ports

These games are playable end to end on PS Vita. Follow each game's link for setup, performance and known limitations.

| Port | What it uses | Build for PS Vita |
| --- | --- | --- |
| [Mother Russia Bleeds](https://github.com/xob0t/mrb-radical) | [Unity 5.3 data converted to Unity 6](https://github.com/xob0t/mrb-radical/blob/main/docs/converter.md) | [Web VPK builder](https://xob0t.github.io/mrb-radical/) |
| [Terminator 2D: NO FATE](https://github.com/xob0t/t2d-radical) | Unity 6000.0.60f1, recovered IL from IL2CPP | [Web VPK builder](https://xob0t.github.io/t2d-radical/) |
| [Rubinite](https://github.com/xob0t/rubinite-radical) | Unity 6000.3, direct Mono | [Web VPK builder](https://xob0t.github.io/rubinite-radical/) |
| [SUPERHOT](https://github.com/xob0t/superhot-radical) | Unity 2020.3, direct Mono, Radical's first 3D port | [Web VPK builder](https://xob0t.github.io/superhot-radical/) |

### Community ports

- **[Blasphemous](https://github.com/jrefill/blasphemous-vita)** (by `jrefill`): Full PC game running on Radical with a Windows/Linux patcher for your own Steam copy.
- **[DELTATRAVELER](https://github.com/OtterGamingGH/OtterPorts-Repository/tree/main/ports/deltatraveler)** (by `OtterGamingGH`): PS Vita port of Classic 3.0.13 on Radical with 21 trophies, Windows/Linux patchers, and source archives in the release.

#### Closed-source

- **[Salt and Sacrifice](https://github.com/PsV-Player/Ps-Vita-Salt-Sacrifice-Port)** (by `PsV-Player`): Native MonoGame PS Vita port reusing Radical's PS Vita `dn2cpp` support.

## Getting started

This repository contains no game files. Radical reads your own copy of the game without modifying it.

Use the linked port to prepare your game, then build and run Radical on [Windows](AGENTS.md#build-and-run), [Linux](docs/linux.md) or [PS Vita](docs/vita-game.md).

To test the engine without a game, follow the [test setup](docs/conformance.md) and run `python -I tools/test.py`. The [engine gate](docs/gate.md) compares Radical with behaviour recorded in Unity.

### Start a new port

Give your coding agent https://github.com/xob0t/radical and the path to the installed game directory.

[Port template](https://github.com/xob0t/radical-port-template/generate) · [Setup guide](docs/port-template.md) · [Port workflow](docs/port-workflow.md) · [Browser VPK builder](docs/web-builder.md)

Because Radical's core is plain C++17 with `dn2cpp`, it is also a solid base for targets beyond PS Vita (Nintendo Switch, ARM Linux / PortMaster, Android, WebAssembly).

[Architecture and roadmap](docs/plan.md) · [Game packs](docs/game-pack.md) · [Contributing](AGENTS.md)

## Acknowledgements

Radical builds on open-source projects and community tooling across the .NET, C++, and PS Vita ecosystems:

- **AOT & managed runtime:** [dn2cpp](https://github.com/takuma-komatsu/dn2cpp) (IL-to-C++17 AOT compiler and managed runtime powering Radical's PS Vita and PC builds) and [bdwgc](https://github.com/bdwgc/bdwgc) (Boehm–Demers–Weiser garbage collector).
- **PS Vita & graphics tooling:** [VitaSDK](https://github.com/vitasdk) (open-source PS Vita toolchain and runtime libraries), [Vita3K](https://github.com/Vita3K/Vita3K) & [VitaAutotests](https://github.com/Vita3K/VitaAutotests) (emulation, offline shader precompilation, and kernel behaviour references), and [DXVK](https://github.com/doitsujin/dxvk) (D3D11-over-Vulkan for headless Linux builds and tests).
- **Engine libraries:** [Box2D](https://github.com/erincatto/box2d) (Physics2D), [libogg](https://github.com/xiph/ogg) & [libvorbis](https://github.com/xiph/vorbis) (FSB5 Vorbis audio), [stb](https://github.com/nothings/stb) & [Wuffs](https://github.com/google/wuffs) (image decoding and PNG output), [LZ4](https://github.com/lz4/lz4) (texture-pack compression), [xxHash](https://github.com/Cyan4973/xxHash) (asset digests), and [bcdec](https://github.com/iOrange/bcdec) (BC1/BC3–BC5/BC7 block decoding) — full versions and licences are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES). Optional/platform builds also fetch [PhysX](https://github.com/NVIDIAGameWorks/PhysX) (Physics3D, BSD 3-Clause; [docs/physics3d.md](docs/physics3d.md)), [Recast/Detour](https://github.com/recastnavigation/recastnavigation) (NavMesh, Zlib), and [TLSF](https://github.com/mattconte/tlsf) (Vita heap allocator, BSD 3-Clause).
- **Port & schema tooling:** [Mono.Cecil](https://github.com/jbevain/cecil) (IL inspection and port repair passes) and [UnityPy](https://github.com/K0lb3/UnityPy) (local type-tree schema generation).

## Licence

Radical's code is [MIT-licensed](LICENSE). [Third-party notices](THIRD_PARTY_NOTICES) list the libraries fetched at build time.

Generate type-tree schemas locally and never commit them. The source data in UnityPy's type-tree package has no licence.

PS Vita packages built with `dn2cpp` use only open-source components (`vitasdk`, `dn2cpp` and upstream MIT `bdwgc`). Only the optional legacy PC backend (`--backend il2cpp`) reads Unity's `libil2cpp`, Baselib and IL2CPP tools from your own Unity installation. None are in this repository.
