# Game packs

Radical's build pipeline (`tools/recovered/build.py`, see [recovered.md](recovered.md) and [aot-runtime.md](aot-runtime.md)) knows nothing about any one game. A game's port gives it a **game pack**: a folder with a manifest, `game-pack.json`, and the files the manifest names. The pack says whether the game ships as IL2CPP or Mono, which builds are approved, which assemblies to build, which repair rules and passes to run on them, which methods the compile gate may stub, which assemblies to replace or add from the port's own code, what the written IL must not name, and where the toolchain is.

```
python -I tools/recovered/pack.py <pack folder>                 # loads and checks it, prints a summary
python -I tools/recovered/build.py --pack <pack folder> [--work <dir>] [--backend dn2cpp] [stage ...]
```

A port usually wraps `build.py` in a script of its own that finds Radical (`tools/port_locate.py`, "Port helpers" below), sets the environment variables its manifest uses, and passes `--pack` and its own `--work`. `build.py` takes no abbreviated options (`--pa` is an error, not `--pack`), so a wrapper that fixes those two only has to refuse `--pack`, `--work` and their `=` forms.

## Scripting modes and tested Unity versions

A game pack supports two scripting modes via `game.scripting`:

- **`"il2cpp"` (default — recovered-IL path):** For games that ship only an IL2CPP binary (`GameAssembly.dll` + `global-metadata.dat`). `recover` verifies the binary and metadata hashes and runs Rewind to recover IL; `repair` runs recovery rules, port passes, shape passes, replacements, and forbidden-assembly checks; downstream stages link and AOT-compile with `--backend dn2cpp` (required on PS Vita and Linux x64, optional on Windows x64) or `--backend il2cpp` (Unity's `il2cpp.exe`, the Windows default).
- **`"mono"` (direct-Mono path):** For games that ship managed assemblies directly under `<Game>_Data/Managed/`. `recover` skips Rewind completely and copies only the SHA-256-pinned `Managed/*.dll` files from the verified install into `<work>/recovered/rewind/assemblies/`, re-verifying every copied DLL before recording provenance. `repair` still runs port passes, forbidden-assembly checks, and port replacement/compat assemblies (`replacement`, including `new_assembly: true` for port-added compat shims), and downstream stages transpile directly with `--backend dn2cpp` without needing Unity's editor extraction (`toolchain.unity` is optional).

Tested Unity versions:
- **Unity 2020.3** (`2020.3.*`, e.g. `2020.3.49f1`) — direct-Mono path (`dn2cpp` x64 on PC and ARMv7 on PS Vita, including 3D physics, Detour NavMesh, legacy deferred lighting, and Unity 2020 bindings).
- **Unity 6000.0** (`6000.0.60f1`, plus `6000.0.51f1` built-in resources) — IL2CPP recovered-IL path (`dn2cpp` on PC and PS Vita; Unity's `il2cpp` on PC).
- **Unity 6000.3** (`6000.3.*`) — direct-Mono path (`dn2cpp` x64 on PC and ARMv7 on PS Vita, including `app.info` fallback for `PlayerSettings`, `TagManager` sorting layers, and multi-assembly rooting).

## Versions

`tools/api.json` holds the numbers a port checks before it uses Radical's tools: `pipeline` (this format, `pack.py` and `build.py`'s stages and options), `run_harness` (`tools/coverage/common.py` and `nrbf.py`, [run-harness.md](run-harness.md)), `vita_target` (the `vita` section below, `build.py --arch armv7`, `tools/recovered/vita.py` and `vita_emu.sh`, [vita-game.md](vita-game.md)), `texture_pack` ([texture-pack.md](texture-pack.md)), `texture_subst` ([texture-subst.md](texture-subst.md)), `web_builder` (`tools/web-builder/`), `scene_cuts` (`tools/scene-cuts/`) and `port_helpers` ("Port helpers" below). Each goes up by one when a change can break a port that uses it. `build.py --api-version` prints `pipeline`, `run_harness` and `vita_target`. Read `tools/api.json` for the other versions.

- `pipeline` 4: Radical is store-agnostic (`pack.py` drops `Pack.steam_api`, `build.py`'s `check_game` checks build identity by file SHA-256 alone and returns `Checked(build, binary, metadata, hashes)`, and `radical.exe --check-steam-api` is removed; pipeline 2/3 packs without `game.steam_api` still load, and legacy `game.steam_api` fails with a clear error). 3: `pack.py` reads the `vita` section, on every arch, with its `gc_time_slice_ms`; 2: stages keep provenance records. Direct-Mono (`game.scripting: "mono"`, `game.managed_dir`, `replacement.unsafe`, `replacement.new_assembly`) is additive within format 1.
- `run_harness` 3: `RADICAL_TEST_CALLS` refuses every call unless `RADICAL_TEST_CALLS_ALLOW` names it, and camera-target screenshots are named `shot-<frame>-rt-<camera>.png`; 2 adds `steam_appid` to `common.run_radical`.
- `vita_target` 10 (and, since radical#135 with no bump, `vita.gc_time_slice_ms` 0–100 ms, default 3, configures Boehm's incremental mode over dn2cpp's write barriers; 0 stops the world): the consoles the console tools drive and their lock files, the `vita3k-<n>` lock folder and the Vita host (ssh name, working folder) come from the local config outside the repo ([local-config.md](local-config.md)); Radical's tools name no hosts or local paths. 9: dn2cpp is the armv7 target's only AOT backend and its default (`build.py --arch armv7` refuses `--backend il2cpp`; the package is `cpp/` and `radical-game.txt`; the GC stopped the world then, so `gc_time_slice_ms` didn't apply on the Vita; superseded since radical#135, see 10), and `vita_emu.sh` takes its lock through Radical's `tools/vita-console/lock.py`. 8 adds `vita.cg_programs` and takes T2D's shaders out of Radical's built-in programs ([vita-shaders.md](vita-shaders.md)); 7 adds trophies and LiveArea; 6 adds `Radical.Runtime.Target()`; 5 adds `vita.gc_time_slice_ms`; 4 requires `vita.data` and `vita.texture_pack` inside `ux0:radical-data/`; 3 adds `vita.texture_pack`; 2 requires `vita.platform`, and `vita_emu.sh` fails a run that didn't end with exit 0.
- `texture_pack` 8: page containers, source XXH3-128, and draw and named groups ([texture-pack.md](texture-pack.md)).
- `texture_subst` 3 adds the paletted formats `P4_ABGR` and `P8_ABGR`. Readable assets still require `approved_readable=True` in `Writer.add()`. See [texture-subst.md](texture-subst.md).
- `scene_cuts` remains at API 1. The [scene cuts tool](scene-cuts.md) uses format 2 for both its rules and `scene-cuts.json`.
- `port_helpers` 1: `tools/port_locate.py`, Radical's own repair engine (`tools/recovered/engine`) for a pack whose `toolchain` names none, and `PlatformStubs` for a pack's passes. A port that leaves `toolchain.engine` out, loads `port_locate.py` or calls `PlatformStubs` checks `port_helpers`.

## What a pack is trusted with

The pack is the port's, and the user who runs it controls it. Radical can't know every game's builds, so it takes the pack's word for which builds the rules were written for (`game.builds`), and for the rules, passes and replacements it runs.

Radical does guarantee these, whatever the pack or the command line says:
- **Build identity before reading:** For `"il2cpp"`, the binary and metadata must hash to a build the pack lists before Rewind reads them, and Rewind reads only those two files. For `"mono"`, every pinned file in the matching `game.builds` entry (which must include every non-`new_assembly` pack assembly under `game.managed_dir`) must hash before `recover` copies only those pinned `Managed/*.dll` files, and every copied file is re-hashed before provenance is recorded.
- Every game file the pipeline reads is a regular file inside the resolved install, after links and junctions are followed. Paths in the pack are relative, unanchored and free of `..`, devices and streams.
- Nothing skips the build identity check: no pack key, no option, no environment variable. `--rewind-output` (for `"il2cpp"` packs only) imports only an earlier checked recovery, and runs the check again first.
- A stage reads only its predecessors' outputs as their provenance records describe them ([recovered.md](recovered.md), "Pipeline").

## The manifest

`game-pack.json` is a JSON object. `tools/recovered/pack.py` checks it fully before anything runs: a key given twice, an unknown key, a missing key, a wrong type, a name that isn't one Windows file name, a glob that matches nothing, a missing file, a malformed hash or inconsistent assemblies is an error, and nothing runs.

Paths:
- a relative path is relative to the pack folder;
- `${NAME}` anywhere in a path is the environment variable `NAME`, and an unset variable is an error. In `game.install` and `toolchain`, a variable is read only when its value is used. A tool given on the command line, or one no stage that runs needs, needs none of its variables;
- in a file list, the last part of a path may be a pattern (`rules/*.cs`), and its matches are taken in sorted order. A pattern that matches nothing is an error;
- an anchored path that isn't absolute (`\foo`, `C:foo`) is an error;
- paths inside the game install (`game.binary`, `game.metadata`, `game.managed_dir`, `game.builds[].files`) are relative to the install, with no drive, root, `..`, stream or device name, and may not leave it.

| Key | Required | What it is |
| --- | --- | --- |
| `format` | yes | the integer `1` |
| `name` | yes | the pack's name, recorded in `build-info.json` |
| `game` | yes | the game install and build identity; see below |
| `assemblies` | yes | the game assemblies, in order; see below |
| `toolchain` | no | where the tools are; see below |
| `rules` | no | C# files of repair rules, in order |
| `pass_sources` | no | C# files compiled into the driver: the pack's passes and their helpers |
| `gate` | no | the compile-gate list |
| `keep_ui_toolkit` | no | boolean (default `false`): keep `UnityEngine.UIElements` / UI Toolkit interop in `dn2cpp` builds even when no game assembly or serialized `MonoScript` references it (equivalent to `build.py --dn2cpp-keep-ui-toolkit`) |
| `vita` | no | what the PS Vita target needs (`build.py --arch armv7`); see below |

Float semantics is not a pack field: a pack builds the same game for every target, and Mono's double float32 intermediates (`build.py --dn2cpp-float-semantics mono`, [aot-runtime.md](aot-runtime.md#float-semantics---float-semantics-mono)) are for PC parity builds only. A port's parity build passes the flag.

### `game`

Common keys:

| Key | Required | What it is |
| --- | --- | --- |
| `scripting` | no | `"il2cpp"` (default) or `"mono"` |
| `install` | no | the usual install folder, the default for `--game`; a relative one is relative to the pack folder |

When `scripting` is `"il2cpp"` (default):

| Key | Required | What it is |
| --- | --- | --- |
| `binary` | yes | the IL2CPP binary, e.g. `GameAssembly.dll` |
| `metadata` | yes | its `global-metadata.dat`, at `<Game>_Data/il2cpp_data/Metadata/global-metadata.dat` |
| `builds` | yes | approved builds: `{"name", "binary", "metadata"}`, the last two the SHA-256 of `binary` and `metadata` in lower-case hex |

When `scripting` is `"mono"`:

| Key | Required | What it is |
| --- | --- | --- |
| `managed_dir` | yes | the game's managed assembly folder, at `<Game>_Data/Managed` |
| `binary` | no | optional game executable/binary inside the install if a build entry pins `"binary"` |
| `builds` | yes | approved builds: `{"name", "files": {"<relpath>": "<sha256>", ...}}` (with optional `"binary": "<sha256>"` when `game.binary` is set). `files` must pin `Managed/*.dll` inputs including every pack assembly that is not `new_assembly: true`. |

These drive the build identity check. A pack can list builds from any store (Steam, GOG, itch.io, etc.); Radical checks no store DLLs. Legacy `game.steam_api` keys fail with a clear error. The build identity check cannot be switched off, and a pack can't loosen it.

### `toolchain`

All optional. Each can be given on `build.py`'s command line instead, which wins (`--rewind`, `--signatures`, `--engine`, `--cecil`, `--unity`). With no `engine` on the command line or in the pack, `build.py` uses Radical's own copy of the engine, `tools/recovered/engine` ([its README](../tools/recovered/engine/README.md)). Direct-Mono packs building with `--backend dn2cpp` need neither `rewind`, `signatures` nor `unity`. `dn2cpp` itself is found by `--dn2cpp`, `RADICAL_DN2CPP_ROOT` or `work/dn2cpp` ([aot-runtime.md](aot-runtime.md)).

| Key | What it is | Needed by |
| --- | --- | --- |
| `rewind` | `rewind.exe` | recover (`il2cpp` packs) |
| `signatures` | Rewind's signature library for the game's Unity version | recover (`il2cpp` packs) |
| `engine` | the repair engine's folder: `Engine.cs`, `Edit.cs`, `IL.cs`, `Support.cs`, `Expr.cs`, `KnownBits.cs`, `Patterns.cs`. Leave it out for Radical's `tools/recovered/engine`; name one when the pack's rules were written against another copy | tools, repair |
| `cecil` | `Mono.Cecil.dll` 0.10.0-beta6, which the engine is written against | tools, repair |
| `unity` | the extracted Unity editor's `Editor/Data` for the game's Unity version: UnityLinker, il2cpp, the class libraries, the engine's managed modules and the Windows player | `il2cpp` packs: repair (replacements), link and il2cpp with either backend, package with `--backend il2cpp`. `mono` packs: optional (with it, dn2cpp's link and il2cpp stages also take the engine's managed modules from it) |

The rules are written against one engine, and their hashes against one Rewind and signature library. So the pack names all of them, or takes Radical's engine by naming none. The repair stage's provenance record holds the engine's files by content, so a switch to an engine with other contents runs the later stages again.

### `assemblies`

Each entry is one game assembly (or port-added compat assembly). All of them are AOT/linker roots, and each one is repaired, passed through, or replaced.

| Key | Required | What it is |
| --- | --- | --- |
| `name` | yes | the assembly's name (`Assembly-CSharp`): one Windows file name without `.dll` (letters, digits, `_`, `.`, `-`), unique ignoring case |
| `rules` | no | which rules run on it: a rule-name prefix (`Lib_`: letters, digits, `_`), or `"*"` for every rule no other assembly's prefix claims. At most one assembly may take `"*"`. Leave it out for no rules: the engine's family patterns still run |
| `passes` | no | the pack's passes to run on it, by class name, in order |
| `forbid` | no | assemblies the written IL must name nowhere (assembly names, as `name`) |
| `forbid_native` | no | native module name prefixes it must have no P/Invoke into (file names) |
| `replacement` | no | build this assembly from the pack's sources instead; see below |

#### `replacement`

| Key | Required | What it is |
| --- | --- | --- |
| `sources` | yes | the C# files |
| `references` | yes | `.dll` file names, with no folder, unique ignoring case, resolved against the game's `Managed/` (for `mono` packs) or Unity's class libraries and engine modules. A reference to a pack assembly that is itself built from a replacement earlier in the pack's order resolves to that built replacement, so a compat assembly can use the types a replacement adds. |
| `bound_by` | no | other pack assemblies whose references into this one must all bind to the replacement |
| `unsafe` | no | boolean (default `false`): pass `-unsafe+` to `csc` when compiling the replacement |
| `new_assembly` | no | boolean (default `false`): marks a port-added assembly with no shipped copy in `Managed/` (useful for direct-Mono compat/shim assemblies) |

The replacement is compiled with the .NET Framework's csc (`-langversion:5 -optimize+ -warnaserror+`, no standard library) as an assembly of the entry's name. The other assemblies reference it by name, as they referenced the shipped one. After the repair stage, `RecoveredRepairs bind` checks each `bound_by` assembly against it. Every type and member it references must resolve by name and full signature, with the same instance-or-static shape, accessible, and every override must have a virtual to override. Any unresolved reference stops the build. `build.py --recovered <name>` builds Rewind's repaired IL of that assembly instead, with its `rules`.

Port-level replacements are the preferred first step for third-party middleware and heavy legacy libraries (FMOD Studio, `BinaryFormatter`, `Newtonsoft.Json`, store APIs, `VideoPlayer`, Post-Processing) before adding implementations to Radical (see `AGENTS.md`, "Architecture & Scope Discipline").

### Rules

Rules are methods of `static partial class Rules` that take the engine's `Engine`, in the engine's style: each names one method, pins hashes of the IL around what it changes, and fails the run when the IL doesn't match. The driver runs those whose names the assembly's `rules` selects. `RADICAL_REPAIRS_PIN=1` makes the engine also take rules without hashes and print the hashes to pin.

### Passes

A pass is a static class in `pass_sources` with

```csharp
public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
```

It returns its site count, adds a line to `log` for each change, and adds to `errors` for each failure. The driver runs an assembly's passes in order, after the engine (so the rules' hashes see the input IL) and before Radical's shape passes. Any error fails the run, and nothing is written. Passes are compiled with the engine and the driver, so they may use the engine's `Repairs` namespace (`Engine.Name`, `StackCheck`), Radical's `AssemblyRefs` (`Names`, `AllTypes`, `Find`) and Radical's `PlatformStubs` ("Port helpers" below).

Use a pass for a change made by data, such as a platform pass that stubs a store's API in the game's code. Use a rule for one method's recovery bug.

### Forbidden assemblies

Every assembly the repair stage writes, repaired or built from a replacement, goes through one check (`RecoveredRepairs check`). The driver reads the file back, and for each name in `forbid` it is an error if anything names that assembly: an instruction operand, a signature, a field, a local, a type reference, an assembly reference, or a custom attribute or one of its arguments at any depth. Attributes are read on every provider: the assembly, the module, types, generic parameters, interface implementations, fields, properties, events, methods, parameters and return values. An attribute's `typeof()` argument is only a name in the attribute's blob, so a parameter attribute can be the one place a file names an assembly. Separately, it is an error to have a P/Invoke into a module whose name starts with one of `forbid_native`, with or without a `forbid` list. On an error the file is deleted and the build stops. Cecil keeps a read module's type reference table until it writes it, so only a check on the written file is complete. `RecoveredRepairs refs <dll> <assembly> [--native <prefix>]` counts the references in any assembly.

### `gate`

The compile gate's list: one `assembly <tab> method` line per method, by full managed name (`Namespace.Type::name(ParamTypes)`, as the gap lists spell it), with `#` comments. Used by the PC `--backend il2cpp` MSVC compile gate: if IL2CPP's C++ for a method doesn't compile, the stage resolves the error to exactly one method and gates it (throwing `NotSupportedException`) only if this list names it. A pack with no gate list gates nothing.

### `vita`

Needed only for `--arch armv7`, the PS Vita ([vita-game.md](vita-game.md)). `dn2cpp` is the Vita's only AOT backend: `--arch armv7` builds with it by default and refuses `--backend il2cpp` (`vita_target` 9). The package stage writes these into the VPK's `radical-game.txt`, which the game host reads.

The staged Unity data folder can also include an optional [Shader.Find catalog](shader-catalog.md) to avoid opening every shared asset file on a missing shader lookup. It needs no game pack key.

| Key | Required | What it is |
| --- | --- | --- |
| `title_id` | yes | the VPK's title ID: four capital letters and five digits |
| `title` | yes | the VPK's name, one line of at most 51 UTF-8 bytes (param.sfo's `STITLE` limit), without `;` or control characters |
| `short_title` | no | optional short bubble label for param.sfo `STITLE`, one line of at most 51 UTF-8 bytes without `;` or control characters (when omitted, `title` is used for both `TITLE` and `STITLE`) |
| `data` | yes | where the port stages the game's Unity data folder on the Vita: a plain path inside `ux0:radical-data/` (for example `ux0:radical-data/<game>/Data`). Radical's VPKs are safe eboots, which the kernel needs before it gives the GC its VM threads, and a safe eboot can't open `ux0:app`, the system's folders or the other devices' roots ([vita-gc.md](vita-gc.md), "What a safe eboot can open"). |
| `platform` | yes | what `Application.platform` answers on the Vita: `WindowsPlayer`, `LinuxPlayer`, `OSXPlayer` or `Android`. A game's code branches on the player it shipped for (menus, input, saves), and its recovered code is that player's, so the pack says which one its Vita build behaves as. Unity's own Vita player (`PSP2`) is gone from Unity 6. On PC, Radical answers `WindowsPlayer`. |
| `texture_pack` | no | the game port's texture pack on the Vita ([texture-pack.md](texture-pack.md)): its manifest's path, a plain file path inside `ux0:radical-data/` too (for example `ux0:radical-data/<game>/texture-pack/manifest.bin`). The port stages the manifest and its pages there. The game host opens it before the first scene loads, with a budget from free CDRAM ([vita-game.md](vita-game.md), "The texture pack"). |
| `cg_programs` | no | the game's Cg programs for its own shaders ([vita-shaders.md](vita-shaders.md)): the path of their manifest, `cg-programs.txt`, in the pack (relative to the pack folder, or with `${NAME}`). `pack.py` checks the manifest and every file it names as the engine reads them. The package stage copies them into the package as `cg/` (the manifest as `cg/cg-programs.txt`), the VPK carries them as `app0:cg/`, and the game host loads them before any shader loads. Without it, only Radical's built-in programs draw. The files are read when the package stage runs: after editing one, run `package` and `vpk` again. |
| `data_stage_sha256` | no | SHA-256 of the staged data marker (`.radical-stage`), as 64 hex digits |
| `texture_subst_sha256` | no | SHA-256 of the texture substitution manifest, as 64 hex digits |
| `texture_pack_sha256` | no | SHA-256 of the texture pack manifest, as 64 hex digits |
| `gc_time_slice_ms` | no | the GC the game shipped with: Unity's incremental GC time slice in ms (1 to 100; Unity's default is 3), or `0` for a GC that stops the world for each collection's whole mark. The vpk stage builds Boehm's incremental mode with this time slice, its dirty bits from dn2cpp's write barriers (3 when the pack doesn't say; `build.py --vita-gc-time-slice-ms` overrides it). A port says what the game's own build used (Unity's "Use incremental GC" player setting); on the Vita's CPU a stop-the-world collection costs about 13 ms per MB of live data ([vita-game.md](vita-game.md), "The GC"). |
| `env` | no | default Vita environment variables as a JSON object mapping variable names (`[A-Z_][A-Z0-9_]*`, e.g. `RADICAL_*` or a game-declared prefix) to valid UTF-8 single-line string values (no newlines, line-break or control characters, no trailing whitespace, and each `env NAME=VALUE` line at most 1022 UTF-8 bytes so it fits in `game_main.cpp`'s 1024-byte `fgets` line buffer). `RADICAL_TEXTURE_PACK` and `RADICAL_TEXTURE_PACK_SHA256` are refused here (use `vita.texture_pack`, which `tools/vita-console/run.py` hashes and pins). The package stage (and browser VPK exporter) emits one `env NAME=VALUE` line per entry into `radical-game.txt` in sorted name order. **Precedence:** `hosts/vita/game_main.cpp` reads `app0:radical-game.txt` first and `ux0:data/radical-game/<TITLE_ID>/run.txt` second, applying `env` lines in order via `setenv(..., 1)`, so later `env` lines in `radical-game.txt` and any `env` line in `run.txt` always override pack defaults (for both `RADICAL_*` and game-declared names). Separately, the console and emulator launchers' `--env` flags (`tools/vita-console/run.py --env`, `tools/recovered/vita_emu.sh --env`) only accept `RADICAL_*` names and reject non-`RADICAL_` names such as `GAME_MODE`. TEST-ONLY controls (`RADICAL_TEST_CALLS`, `RADICAL_TEST_CALLS_ALLOW`, `RADICAL_VITA_CDRAM_BALLAST_MIB`, `RADICAL_VITA_GXM_CDRAM_CAP_MIB`) are still ignored unless the VPK is built with `--vita-test-controls`. Avoid setting other variables that already have dedicated `vita.*` keys (`RADICAL_DATA`, `RADICAL_CG_PROGRAMS`, etc.), since environment variables take precedence over plain keys in both config files. |
| `physics3d` | no | boolean (default `false`): compile and link the PhysX 4.1 3D physics backend (`-DRADICAL_PHYSICS3D=ON`) into the Vita VPK. Keep `false` (omitted) for 2D games so their VPKs don't link PhysX. `build.py --vita-physics3d` also enables it for a run. |
| `navmesh` | no | boolean (default `false`): compile and link Detour NavMesh support (`-DRADICAL_NAVMESH=ON`) into the Vita VPK. Keep `false` (omitted) for games without NavMesh. `build.py --vita-navmesh` also enables it for a run. |

Every key is matched whole: a value with a trailing newline or anything else around it is refused.

## Engine hooks

Some things only the game's code knows in time, such as target-specific behaviour. Radical exposes a small set of icalls in the `Radical` namespace (`runtime/bindings/radical.cpp`, plus `Radical.Audio` in `runtime/bindings/audio.cpp`). A port declares the ones it uses as extern methods marked `[MethodImpl(MethodImplOptions.InternalCall)]` in that namespace. Radical's binder looks each class up by name in every image after runtime init and binds its methods there (`icalls.cpp`, `kRadicalNamespace`). A game whose code declares none of them is unaffected. A port that calls one should catch `MissingMethodException` for older Radical builds and check `tools/api.json`.

**Scope discipline (`AGENTS.md`):** Prefer standard Unity APIs over new `Radical.*` icalls. Any new `Radical.*` hook must justify why standard Unity APIs or a port-level replacement cannot solve it (ideally needed by 2+ games). `Radical.Trophy`, `Radical.QuadBatch`, and `Radical.TexturePack.LoadImage` are frozen (bug-fix only).

| Icall | Since | What it does |
| --- | --- | --- |
| `static string Radical.Runtime.Target()` | `vita_target` 6 | Returns `"pc"` on the PC host and `"vita"` on the PS Vita host. Lets shared game-pack IL make host-specific choices at run time without changing `UnityEngine.Application.platform`. |
| `static bool Radical.Trophy.Unlock(int trophyId)` / `Available()` | `vita_target` 7 (frozen) | Requests a native platform trophy unlock (`0..127`, thread-safe and deduplicated) and reports whether native trophy support is active on the PS Vita (or `RADICAL_TROPHIES_TEST=1` on PC). |
| `static bool Radical.Input.BackTouchSupported()` | no api.json number (catch `MissingMethodException`) | Returns `true` when the PS Vita rear touch panel (`SCE_TOUCH_PORT_BACK`) is available, or when a `RADICAL_INPUT_SCRIPT` drives `backtouch` events on PC; `false` otherwise (standard Unity 6 `Input.touches` exposes only the front screen). |
| `static int Radical.Input.BackTouchCount()` | no api.json number (catch `MissingMethodException`) | Number of active or just-ended/canceled rear touch contacts latched for the current frame. Independent of front `Input.touches` and never simulates mouse input. |
| `static bool Radical.Input.GetBackTouch(int index, out int fingerId, out float x, out float y, out int phase)` | no api.json number (catch `MissingMethodException`) | Reads rear touch contact `index` in normalized `[0, 1]` coordinates (origin bottom-left: `x=0` left, `x=1` right, `y=0` bottom, `y=1` top) and `TouchPhase` (`0=Began`, `1=Moved`, `2=Stationary`, `3=Ended`, `4=Canceled`). Returns `false` and zeroes out parameters when `index` is out of range. |
| `static AudioClip Radical.Audio.CreateFsb5Clip(string bankPath, int subsoundIndex, bool stream)` | no api.json number (catch `MissingMethodException`) | Creates an `AudioClip` backed by one subsound of an FSB5 or RIFF FEV/SND `.bank` file (sandboxed to `StreamingAssets` / data directories, caching only the bank's FSB5 header table). |
| `static void Radical.Audio.ReleaseFsb5Clip(AudioClip clip)` | no api.json number (catch `MissingMethodException`) | **Deprecated; kept for compatibility.** Releases a runtime `AudioClip` created by `CreateFsb5Clip()`, detaching its managed wrapper and dropping its audio reference. New code calls `Object.Destroy(clip)` instead ("Lifetime of `Radical.Audio` clips" below). |
| `static void Radical.Audio.ClearFsb5BankCache()` | no api.json number (catch `MissingMethodException`) | Clears cached FSB5 bank header tables and file handles opened by `CreateFsb5Clip()`. Supported, but only for a port that replaces bank files during a run. It frees no clip ("Lifetime of `Radical.Audio` clips" below). |
| `static void Radical.Audio.SetBus(int busId, int parentBusId, float gain, float postGain)` | no api.json number (catch `MissingMethodException`) | Configures a stereo mixer bus (`busId` `1..63`; `parentBusId` `0` routes to master) with pre-DSP `gain` and post-DSP `postGain` (ramped on updates, snapped after a reset-clear). |
| `static void Radical.Audio.ClearBusEffects(int busId, bool resetState)` | no api.json number (catch `MissingMethodException`) | Clears effects on `busId`. When `resetState` is `true`, resets envelope state and snaps bus gains on the next `SetBus` (for dynamic bus reuse); when `false`, preserves envelope state across matching re-adds. |
| `static void Radical.Audio.AddBusCompressor(int busId, float thresholdDb, float ratio, float attackMs, float releaseMs, float makeupDb, bool linked, bool useSidechain, int sidechainBusId)` | no api.json number (catch `MissingMethodException`) | Appends an FMOD-compatible stereo compressor (`<= 4` effects per bus; optional external sidechain bus, topologically ordered before the consumer). |
| `static void Radical.Audio.AddBusLimiter(int busId, float releaseMs, float ceilingDb, float maximizerGainDb, bool linked)` | no api.json number (catch `MissingMethodException`) | Appends an FMOD-compatible 0-latency peak limiter (`<= 4` effects per bus) with pre-limiter maximizer gain and exponential release. |
| `static void Radical.Audio.AddBusReverb(int busId, float decayMs, float earlyDelayMs, float lateDelayMs, float hfReferenceHz, float hfDecayRatio, float diffusion, float density, float lowShelfHz, float lowShelfGainDb, float highCutHz, float earlyLateMix, float wetDb, float dryDb)` | no api.json number (catch `MissingMethodException`) | Appends a reverb with the parameters of FMOD's SFX Reverb DSP (Unity's AudioMixer SFX Reverb has the same), in FMOD's order and units (`runtime/audio/reverb.h`): early reflections, an 8-line feedback delay network with HF damping, the wet low shelf and high cut, wet and dry levels. Its delay lines are allocated here, on the calling thread. A re-add after `ClearBusEffects(busId, false)` keeps the tail. A bus whose reverb still rings is processed while nothing plays into it. |
| `static bool Radical.Audio.SetBusSend(int busId, int targetBusId, float gain)` | no api.json number (catch `MissingMethodException`) | Sends `busId`'s signal after its effects, times `gain` (linear, ramped), into `targetBusId` as well (a return bus, usually with a reverb). Up to 8 sends per bus; `gain` `0` turns a send off and frees its slot. Returns `false` when a new send is refused: the bus has 8 on, or the target already feeds `busId` (a cycle). Buses are ordered so a sender runs before its targets. `ClearBusEffects` and the `Add*` calls after it reach the mixer as one edit, so no block is mixed with half a chain. |
| `static void Radical.Audio.SetSourceBus(AudioSource source, int busId, float inputScale)` | no api.json number (catch `MissingMethodException`) | Routes `source` into `busId` (`0` = direct to master), multiplying voice samples by `inputScale` on bus entry so dynamics thresholds see true signal level despite voice headroom scaling. |
| `static int Radical.TexturePack.Preload(string group, int priority)` | `texture_pack` 8 | Names a texture pack group the game is about to draw (format 8): its pages are read ahead on the loader thread, for now (0) or for later (non-zero). Thread-safe, non-blocking. Returns 1 when queued, 0 if nothing to read ahead, -1 if no pack is open or group missing ([texture-pack.md](texture-pack.md)). |
| `static bool Radical.TexturePack.LoadImage(Texture2D tex, TextAsset asset, bool markNonReadable)` | `texture_pack` 8 (frozen) | Adopts `tex` as a texture-pack stand-in directly from `asset` without reading `asset.bytes` into managed memory. Returns `false` if no pack is open or `asset` is not a pack source. |
| `static void Radical.QuadBatch.Push(...)` / `DrawNow(...)` / `Flush(Camera)` / `Discard()` | `texture_pack` 8 (frozen) | Queues and flushes textured 2D quads through the open texture pack, merging consecutive runs sharing material, page, and properties. |

### Lifetime of `Radical.Audio` clips

A clip from `CreateFsb5Clip` belongs to the port, not to a scene. It carries `HideFlags.DontUnloadUnusedAsset`, so `Resources.UnloadUnusedAssets` and scene unloads leave it alone (`runtime/audio/audio.cpp`, `create_fsb5_clip`). It lives until the port destroys it, or until the audio engine shuts down and frees what's left (`audio::shutdown`).

**Free a clip with `Object.Destroy(clip)`** (or `DestroyImmediate`). It does what `ReleaseFsb5Clip` does. Both retire the clip (`retire_object`). The clip's retire hook (`AudioClip::on_retire` → `audio::clip_gone`) then:

- takes the clip off every `AudioSource` that holds it;
- drops its queued primes and background loads and its decoded audio;
- removes it from the set of clips `CreateFsb5Clip` owns.

Its memory waits in the graveyard until the next safe point, so a source that mixed it this frame isn't left holding freed memory. Three differences remain:

- `Destroy` waits for the frame's destroy point, as Unity's does. `DestroyImmediate` and `ReleaseFsb5Clip` retire the clip at once.
- `ReleaseFsb5Clip` ignores a clip that `CreateFsb5Clip` didn't make. `Destroy` destroys any clip that isn't a persistent asset.
- `Destroy` also forgets the object's asset origin, which a `CreateFsb5Clip` clip doesn't have.

`ReleaseFsb5Clip` stays bound so ports that already call it keep working. Removing it needs a search of every port's compat sources and a full gate.

**`ClearFsb5BankCache` is not a release.** It drops the bank cache that `CreateFsb5Clip` and the first-use preload share: the resolved bank paths, the parsed FSB5 header tables and the bank file handles (`audio::clear_fsb5_bank_cache`). Clips that already exist keep playing:

- A streaming clip, or one whose payload hasn't been read yet, holds its own reference to the bank file.
- A loaded non-streaming clip needs nothing from the bank.

`tests/audio/fsb5_clip_policy_test.cpp` checks that the bank file can be deleted while such clips stay alive. After a clear, each bank's next clip opens and parses it again, including banks the first-use preload had opened. That costs a visible frame on the Vita ([first-use.md](first-use.md)). Call it only when a port replaces bank files or the folders they are read from during a run. The engine clears the cache itself at audio shutdown. Destroying a clip never clears it, and shouldn't: other clips from the same bank use the cached table.

## Port helpers

What every port's own code needs, kept in Radical so ports don't each carry a copy. `tools/api.json`'s `port_helpers` covers them.

**`tools/port_locate.py`** finds Radical and a port's other checkouts, and checks the Radical found before a tool uses it. A port's `scripts/locate.py` finds Radical's checkout (`RADICAL_ROOT`, else a `radical` folder beside the repo or one of its parents, or in their `projects/`), loads `tools/port_locate.py` from it by path, and describes itself; the module's docstring has the whole bootstrap, and Radical's tests run it. The port passes:

| | What |
| --- | --- |
| `Locator(repo, api, checkouts=(), env=None, stream=None)` | `repo`: the port's root; `api`: `{key: version}` it is written for (keys of `tools/api.json`); `checkouts`: its other checkouts |
| `Checkout(name, env, marker, aliases=(), required=True)` | a checkout found by `env` (or a deprecated alias, with one warning), else by a folder `name` holding `marker` |

and uses `radical(needs=("pipeline",), exe=True, root=None)` (the root, after the API check and the `build/radical.exe` freshness check, reported once on stderr), `radical_tools(*subdirs, exe=True, needs=None)` (also puts `tools/<subdir>` on `sys.path`), `checkout(name, required=None)`, `game(var, default)` (the install: the variable, else the first default that exists), and `sources(repo_name=None)` (revisions for a build record). `git_revision`, `radical_api`, `check_api` and `exe_status` are module functions. Every failure raises `LocateError`, a `SystemExit` whose code is the message.

**Radical's repair engine**, `tools/recovered/engine` (MIT, from xob0t/t2d-no-fate-vita): what a pack with no `toolchain.engine` gets.

**`PlatformStubs`** (`tools/recovered/repairs/PlatformStubs.cs`), for a pass that takes a dropped library (a store SDK, analytics, a crash reporter) out of a game assembly. Each method takes a `tag` for its log lines, adds to `log` and `errors` as a pass does, and returns its site count:

| Method | What |
| --- | --- |
| `Stub(method)` | the body becomes: zero the out parameters, return the result type's default. Returns null, or why it can't (a constructor, a by-ref return) |
| `StubType(module, typeName, tag, changed, log, errors, nested = true)` | `Stub` on every method with a body in the type (and its nested types), constructors aside |
| `StubMethod(module, fullName, tag, changed, log, errors)` | `Stub` on the one method with that Cecil full name; no match lists the methods of that name |
| `StubCallsInto(module or method, assembly, tag, changed, log, errors)` | each `call`/`callvirt` to a method that names the assembly becomes pops of its arguments and the default of its result (a generic one as the call site instantiates it) |
| `Default(body, type)` | the instructions that push a type's default |
| `CheckStacks(changed, tag, errors)` | the engine's `StackCheck` on each changed method |
| `Prune(module, assembly, tag, log, errors)` | removes the unused fields, methods, properties, events and attributes that name the assembly; an unused local of its type becomes `object`. Anything still used is an error |
| `Drop(module, assemblies, native, tag, log, errors)` | if nothing names the assemblies (`AssemblyRefs.Find`) and nothing P/Invokes a module starting with one of the `native` prefixes, removes their assembly and module references; otherwise each thing left is an error and nothing is removed |

`changed` (an `ISet<MethodDefinition>`, may be null) collects the methods changed, for `CheckStacks`. The usual order is the stubs, `CheckStacks`, `Prune`, then `Drop`. The driver still checks the written file against the pack's `forbid` and `forbid_native`.

## An example

IL2CPP recovered-IL pack:

```json
{
  "format": 1,
  "name": "example-il2cpp",
  "game": {
    "install": "C:\\Games\\Example",
    "binary": "GameAssembly.dll",
    "metadata": "Example_Data/il2cpp_data/Metadata/global-metadata.dat",
    "builds": [{"name": "PC build 1", "binary": "<sha-256>", "metadata": "<sha-256>"}]
  },
  "toolchain": {
    "rewind": "${EXAMPLE_TOOLS}/rewind/rewind.exe",
    "signatures": "${EXAMPLE_TOOLS}/rewind/unity-6000.0.60f1-windows-x64.sig",
    "cecil": "${EXAMPLE_TOOLS}/Mono.Cecil.dll",
    "unity": "${EXAMPLE_TOOLS}/unity-6000.0.60f1/Editor/Data"
  },
  "rules": ["rules/*.cs"],
  "pass_sources": ["passes/*.cs"],
  "gate": "gate.txt",
  "assemblies": [
    {"name": "Assembly-CSharp", "rules": "*", "passes": ["Platform"],
     "forbid": ["Steamworks"], "forbid_native": ["steam_api"]},
    {"name": "SomeLibrary", "rules": "SomeLibrary_",
     "replacement": {"sources": ["somelibrary/*.cs"], "references": ["mscorlib.dll", "UnityEngine.CoreModule.dll"],
                     "bound_by": ["Assembly-CSharp"]}}
  ]
}
```

The example takes Radical's repair engine: its `toolchain` names none.

Direct-Mono pack (`game` and port-added compat assembly excerpt):

```json
{
  "format": 1,
  "name": "example-mono",
  "game": {
    "scripting": "mono",
    "install": "C:\\Games\\ExampleMono",
    "managed_dir": "ExampleMono_Data/Managed",
    "builds": [
      {
        "name": "PC Mono build 1",
        "files": {
          "ExampleMono_Data/Managed/Assembly-CSharp.dll": "<sha-256>",
          "ExampleMono_Data/Managed/UnityEngine.CoreModule.dll": "<sha-256>"
        }
      }
    ]
  },
  "assemblies": [
    {"name": "Assembly-CSharp", "forbid": ["com.rlabrecque.steamworks.net"], "forbid_native": ["steam_api"]},
    {"name": "PortCompat",
     "replacement": {"sources": ["compat/*.cs"], "references": ["mscorlib.dll", "UnityEngine.CoreModule.dll"],
                     "new_assembly": true}}
  ]
}
```

## Where things go

Everything `build.py` writes goes under `--work` (default: Radical's `work/`). A port passes its own `work/`, so its build stays with it:

| Path under `--work` | What |
| --- | --- |
| `recovered/rewind` | Rewind's output (for `il2cpp` packs) or verified `Managed/*.dll` copies (for `mono` packs), with `provenance.json` |
| `recovered/bin/RecoveredRepairs` | the driver and ILDump built with the pack, plus `toolchain.json` |
| `recovered/il` | the repaired, passed, and replaced assemblies, with `provenance.json` |
| `recovered/repair-<assembly>.log`, `check-<assembly>.log`, `gaps-*.txt`, `bind-<assembly>.log` | what each step did |
| `recovered/<arch>-<config>[-dn2cpp]` | linked and transpiled/converted outputs, with provenance records |
| `recovered-build/<arch>[-<config>][-dn2cpp]` | Windows `GameAssembly.dll`, Linux `GameAssembly.so` or the ARM package for the `vpk` stage |

Both paths use lowercase configuration names. Only the package path omits `-release`. For example, a Linux Release build writes intermediate files under `recovered/linux-x64-release-dn2cpp` and packages under `recovered-build/linux-x64-dn2cpp`.

`build.py tools` with no pack (`--cecil`, and `--engine` or else Radical's engine) builds a driver with no rules and no passes. Radical's own tests use it (`tools/recovered/tests`).
