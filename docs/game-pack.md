# Game packs

Radical's recovered-IL pipeline (`tools/recovered/build.py`, see [recovered.md](recovered.md)) knows nothing about any one game. A game's port gives it a **game pack**: a folder with a manifest, `game-pack.json`, and the files the manifest names. The pack says which assemblies to build, which repair rules and passes to run on them, which methods the compile gate may stub, which assemblies to replace with the port's own code, what the written IL must not name, which builds of the game the rules were written for, and where the toolchain is.

```
python -I tools/recovered/pack.py <pack folder>                 # loads and checks it, prints a summary
python -I tools/recovered/build.py --pack <pack folder> [--work <dir>] [stage ...]
```

A port usually wraps `build.py` in a script of its own that finds Radical (`tools/port_locate.py`, "Port helpers" below), sets the environment variables its manifest uses, and passes `--pack` and its own `--work`. `build.py` takes no abbreviated options (`--pa` is an error, not `--pack`), so a wrapper that fixes those two only has to refuse `--pack`, `--work` and their `=` forms.

## Versions

`tools/api.json` holds the numbers a port checks before it uses Radical's tools: `pipeline` (this format, `pack.py` and `build.py`'s stages and options), `run_harness` (`tools/coverage/common.py` and `nrbf.py`, [run-harness.md](run-harness.md); 2 adds `steam_appid` to `common.run_radical`) and `vita_target` (the `vita` section below, `build.py --arch armv7`, `tools/recovered/vita.py` and `vita_emu.sh`, [vita-game.md](vita-game.md)). Each goes up by one when a change can break a port that uses it. `build.py --api-version` prints them. This is pipeline 4: Radical is store-agnostic (`pack.py` drops `Pack.steam_api`, `build.py`'s `check_game` checks build identity by binary and metadata SHA-256 alone and returns `Checked(build, binary, metadata, hashes)`, and `radical.exe --check-steam-api` is removed; pipeline 2/3 packs without `game.steam_api` still load, and legacy `game.steam_api` fails with a clear error). (3: `pack.py` reads the `vita` section, on every arch, with its `gc_time_slice_ms`; 2: stages keep provenance records.) It is vita_target 9: dn2cpp is the armv7 target's only AOT backend and its default (`build.py --arch armv7` refuses `--backend il2cpp`; the package is `cpp/` and `radical-game.txt`; the GC stops the world, so `gc_time_slice_ms` doesn't apply on the Vita), and `vita_emu.sh` takes its lock through Radical's `tools/vita-console/lock.py` (8: adds the `vita` section's `cg_programs`, the game's Cg programs for the Vita, and takes T2D's shaders out of Radical's built-in programs [vita-shaders.md](vita-shaders.md); 7: trophies and LiveArea; 6: adds the `Radical.Runtime.Target()` icall returning `"pc"` or `"vita"` (5: the `vita` section may name `gc_time_slice_ms`, the GC the vpk stage builds; 4: the `vita` section's `data` and `texture_pack` must be inside `ux0:radical-data/`, where a safe eboot can open them; 3: the section may name a `texture_pack`, which the game host opens; 2: the section needs `platform`, and `vita_emu.sh` fails a run that didn't end with exit 0). It is port_helpers 1: `tools/port_locate.py`, Radical's own repair engine (`tools/recovered/engine`) for a pack whose `toolchain` names none, and `PlatformStubs` for a pack's passes ("Port helpers" below). A port that leaves `toolchain.engine` out, loads `port_locate.py` or calls `PlatformStubs` checks `port_helpers`.

## What a pack is trusted with

The pack is the port's, and the user who runs it controls it. Radical can't know every game's builds, so it takes the pack's word for which builds the rules were written for (`game.builds`), and for the rules, passes and replacements it runs.

Radical does guarantee these, whatever the pack or the command line says:
- The binary and metadata must hash to a build the pack lists before Rewind reads them, and Rewind reads only those two files.
- Every game file the pipeline reads is a regular file inside the resolved install, after links and junctions are followed. Paths in the pack are relative, unanchored and free of `..`, devices and streams.
- Nothing skips the build identity check: no pack key, no option, no environment variable. `--rewind-output` imports only an earlier checked recovery, and runs the check again first.
- A stage reads only its predecessors' outputs as their provenance records describe them (docs/recovered.md, "Pipeline").

## The manifest

`game-pack.json` is a JSON object. `tools/recovered/pack.py` checks it fully before anything runs: a key given twice, an unknown key, a missing key, a wrong type, a name that isn't one Windows file name, a glob that matches nothing, a missing file, a malformed hash or inconsistent assemblies is an error, and nothing runs.

Paths:
- a relative path is relative to the pack folder;
- `${NAME}` anywhere in a path is the environment variable `NAME`, and an unset variable is an error. In `game.install` and `toolchain`, a variable is read only when its value is used. A tool given on the command line, or one no stage that runs needs, needs none of its variables;
- in a file list, the last part of a path may be a pattern (`rules/*.cs`), and its matches are taken in sorted order. A pattern that matches nothing is an error;
- an anchored path that isn't absolute (`\foo`, `C:foo`) is an error;
- paths inside the game install (`game.binary`, `game.metadata`) are relative to the install, with no drive, root, `..`, stream or device name, and may not leave it.

| Key | Required | What it is |
| --- | --- | --- |
| `format` | yes | the integer `1` |
| `name` | yes | the pack's name, recorded in `build-info.json` |
| `game` | yes | the game install; see below |
| `assemblies` | yes | the game assemblies, in order; see below |
| `toolchain` | no | where the tools are; see below |
| `rules` | no | C# files of repair rules, in order |
| `pass_sources` | no | C# files compiled into the driver: the pack's passes and their helpers |
| `gate` | no | the compile-gate list |
| `vita` | no | what the PS Vita target needs (`build.py --arch armv7`); see below |

### `game`

| Key | Required | What it is |
| --- | --- | --- |
| `install` | no | the usual install folder, the default for `--game`; a relative one is relative to the pack folder |
| `binary` | yes | the IL2CPP binary, e.g. `GameAssembly.dll` |
| `metadata` | yes | its `global-metadata.dat`, at `<Game>_Data/il2cpp_data/Metadata/global-metadata.dat` |
| `builds` | yes | the builds the rules were written for: `{"name", "binary", "metadata"}`, the last two the SHA-256 of `binary` and `metadata` in lower-case hex |

These drive the build identity check. Before Rewind reads anything, `binary` and `metadata` must hash to one of `builds`, and Rewind is given exactly those two files. A pack can list builds from any store (Steam, GOG, etc.); Radical checks no store DLLs. `metadata` must sit at `<Game>_Data/il2cpp_data/Metadata/global-metadata.dat` so the data folder (`pack.data`) is known. Legacy `game.steam_api` keys fail with a clear error. The build identity check cannot be switched off, and a pack can't loosen it.

### `toolchain`

All optional. Each can be given on `build.py`'s command line instead, which wins (`--rewind`, `--signatures`, `--engine`, `--cecil`, `--unity`). With no `engine` on the command line or in the pack, `build.py` uses Radical's own copy of the engine, `tools/recovered/engine` ([its README](../tools/recovered/engine/README.md)).

| Key | What it is | Needed by |
| --- | --- | --- |
| `rewind` | `rewind.exe` | recover |
| `signatures` | Rewind's signature library for the game's Unity version | recover |
| `engine` | the repair engine's folder: `Engine.cs`, `Edit.cs`, `IL.cs`, `Support.cs`, `Expr.cs`, `KnownBits.cs`, `Patterns.cs`. Leave it out for Radical's `tools/recovered/engine`; name one when the pack's rules were written against another copy | tools, repair |
| `cecil` | `Mono.Cecil.dll` 0.10.0-beta6, which the engine is written against | tools, repair |
| `unity` | the extracted Unity editor's `Editor/Data` for the game's Unity version: UnityLinker, il2cpp, the class libraries and the Windows player | repair (replacements), link, il2cpp, package |

The rules are written against one engine, and their hashes against one Rewind and signature library. So the pack names all of them, or takes Radical's engine by naming none. The repair stage's provenance record holds the engine's files by content, so a switch to an engine with other contents runs the later stages again.

### `assemblies`

Each entry is one game assembly. All of them are UnityLinker's roots, and each one is repaired or replaced.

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
| `references` | yes | `.dll` file names, with no folder, unique ignoring case, each looked up where UnityLinker looks: Unity's unityaot-win32 class libraries, their `Facades`, then the Windows IL2CPP player's engine modules |
| `bound_by` | no | other pack assemblies whose references into this one must all bind to the replacement |

The replacement is compiled with the .NET Framework's csc (`-langversion:5 -optimize+ -warnaserror+`, no standard library) as an assembly of the entry's name. The other assemblies reference it by name, as they referenced the shipped one. After the repair stage, `RecoveredRepairs bind` checks each `bound_by` assembly against it. Every type and member it references must resolve by name and full signature, with the same instance-or-static shape, accessible, and every override must have a virtual to override. Any unresolved reference stops the build. `build.py --recovered <name>` builds Rewind's repaired IL of that assembly instead, with its `rules`.

### Rules

Rules are methods of `static partial class Rules` that take the engine's `Engine`, in the engine's style: each names one method, pins hashes of the IL around what it changes, and fails the run when the IL doesn't match. The driver runs those whose names the assembly's `rules` selects. `RADICAL_REPAIRS_PIN=1` makes the engine also take rules without hashes and print the hashes to pin.

### Passes

A pass is a static class in `pass_sources` with

```csharp
public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
```

It returns its site count, adds a line to `log` for each change, and adds to `errors` for each failure. The driver runs an assembly's passes in order, after the engine (so the rules' hashes see Rewind's IL) and before Radical's shape passes. Any error fails the run, and nothing is written. Passes are compiled with the engine and the driver, so they may use the engine's `Repairs` namespace (`Engine.Name`, `StackCheck`), Radical's `AssemblyRefs` (`Names`, `AllTypes`, `Find`) and Radical's `PlatformStubs` ("Port helpers" below).

Use a pass for a change made by data, such as a platform pass that stubs a store's API in the game's code. Use a rule for one method's recovery bug.

### Forbidden assemblies

Every assembly the repair stage writes, repaired or built from a replacement, goes through one check (`RecoveredRepairs check`). The driver reads the file back, and for each name in `forbid` it is an error if anything names that assembly: an instruction operand, a signature, a field, a local, a type reference, an assembly reference, or a custom attribute or one of its arguments at any depth. Attributes are read on every provider: the assembly, the module, types, generic parameters, interface implementations, fields, properties, events, methods, parameters and return values. An attribute's `typeof()` argument is only a name in the attribute's blob, so a parameter attribute can be the one place a file names an assembly. Separately, it is an error to have a P/Invoke into a module whose name starts with one of `forbid_native`, with or without a `forbid` list. On an error the file is deleted and the build stops. Cecil keeps a read module's type reference table until it writes it, so only a check on the written file is complete. `RecoveredRepairs refs <dll> <assembly> [--native <prefix>]` counts the references in any assembly.

### `gate`

The compile gate's list: one `assembly <tab> method` line per method, by full managed name (`Namespace.Type::name(ParamTypes)`, as the gap lists spell it), with `#` comments. If IL2CPP's C++ for a method doesn't compile, the il2cpp stage resolves the error to exactly one method. It gates that method (a body that throws `NotSupportedException`) only if this list names it. Otherwise the build stops and prints the line to add. A pack with no gate list gates nothing.

### `vita`

Needed only for `--arch armv7`, the PS Vita ([vita-game.md](vita-game.md)). Its package stage writes these into the VPK's `radical-game.txt`, which the game host reads.

| Key | Required | What it is |
| --- | --- | --- |
| `title_id` | yes | the VPK's title ID: four capital letters and five digits |
| `title` | yes | the VPK's name, one line of at most 51 UTF-8 bytes (param.sfo's `STITLE` limit), without `;` or control characters |
| `short_title` | no | optional short bubble label for param.sfo `STITLE`, one line of at most 51 UTF-8 bytes without `;` or control characters (when omitted, `title` is used for both `TITLE` and `STITLE`) |
| `data` | yes | where the port stages the game's Unity data folder on the Vita: a plain path inside `ux0:radical-data/` (for example `ux0:radical-data/<game>/Data`). Radical's VPKs are safe eboots, which the kernel needs before it gives the GC its VM threads, and a safe eboot can't open `ux0:app`, the system's folders or the other devices' roots ([vita-gc.md](vita-gc.md), "What a safe eboot can open"). |
| `platform` | yes | what `Application.platform` answers on the Vita: `WindowsPlayer`, `LinuxPlayer`, `OSXPlayer` or `Android`. A game's code branches on the player it shipped for (menus, input, saves), and its recovered code is that player's, so the pack says which one its Vita build behaves as. Unity's own Vita player (`PSP2`) is gone from Unity 6. On PC, Radical answers `WindowsPlayer`. |
| `texture_pack` | no | the game port's texture pack on the Vita ([texture-pack.md](texture-pack.md)): its manifest's path, a plain file path inside `ux0:radical-data/` too (for example `ux0:radical-data/<game>/texture-pack/manifest.bin`). The port stages the manifest and its pages there. The game host opens it before the first scene loads, with a budget from free CDRAM ([vita-game.md](vita-game.md), "The texture pack"). |
| `cg_programs` | no | the game's Cg programs for its own shaders ([vita-shaders.md](vita-shaders.md)): the path of their manifest, `cg-programs.txt`, in the pack (relative to the pack folder, or with `${NAME}`). `pack.py` checks the manifest and every file it names as the engine reads them. The package stage copies them into the package as `cg/` (the manifest as `cg/cg-programs.txt`), the VPK carries them as `app0:cg/`, and the game host loads them before any shader loads. Without it, only Radical's built-in programs draw. The files are read when the package stage runs: after editing one, run `package` and `vpk` again. |
| `gc_time_slice_ms` | no | the GC the game shipped with: Unity's incremental GC time slice in ms (1 to 100; Unity's default is 3), or `0` for a GC that stops the world for each collection's whole mark. Since `vita_target` 9 the Vita builds with dn2cpp, which emits no write barriers, so the vpk stage always builds a GC that stops the world and this value is read but not applied (`build.py --vita-gc-time-slice-ms` takes 0 only). A port says what the game's own build used (Unity's "Use incremental GC" player setting); on the Vita's CPU a stop-the-world collection costs about 13 ms per MB of live data ([vita-game.md](vita-game.md), "The GC"). |

Every key is matched whole: a value with a trailing newline or anything else around it is refused.

## Engine hooks

Some things only the game's code knows in time, such as which scene it is about to show. Radical offers icalls for those in the `Radical` namespace (`runtime/bindings/radical.cpp`). A port declares the ones it uses in the game's own code, as extern methods marked `[MethodImpl(MethodImplOptions.InternalCall)]` in a class of that namespace, and calls them from code its passes add. Radical's binder looks each class up by name in every image after `il2cpp_init` and binds its methods there (`icalls.cpp`, `kRadicalNamespace`); IL2CPP resolves them by their full names at their first call, as it does Unity's. A game whose code declares none of them is unaffected. A port that calls one should catch the `MissingMethodException` an older Radical gives, and needs the API version that added it.

| Icall | Since | What it does |
| --- | --- | --- |
| `static string Radical.Runtime.Target()` | `vita_target` 6 | Returns `"pc"` on the PC host and `"vita"` on the PS Vita host. Lets shared game-pack IL (recovered once and linked per target) make host-specific choices at run time without changing `UnityEngine.Application.platform`. |
| `static int Radical.TexturePack.Preload(string group, int priority)` | `texture_pack` 8 | Names a texture pack group the game is about to draw (a named group, format 8): its pages are read ahead on the loader thread, for now (0) or for later (any other value). Any thread may call it: it only keeps the request, and the main thread applies it at its next draw from the pack or the frame's end. Returns 1 when the request is kept, 0 if nothing will be read ahead, -1 if no pack is open or it has no such group. Never waits. [texture-pack.md](texture-pack.md), "Groups the game names". |
| `static bool Radical.TexturePack.LoadImage(Texture2D tex, TextAsset asset, bool markNonReadable)` | `texture_pack` 8 | Adopts `tex` as a texture-pack stand-in directly from `asset` without reading `asset.bytes` into managed memory, identifying `asset` from the verified `source-cache.bin` or by streaming its digest once. Returns `true` if `tex` was adopted; `false` if no pack is open or `asset` is not a pack source (caller falls back to `ImageConversion.LoadImage(tex, asset.bytes, markNonReadable)`). |
| `static void Radical.QuadBatch.Push(Texture tex, Material mat, float[] coords, int colorPropId, int vecPropId)` | `texture_pack` 8 | Queues a textured 2D quad (4 corners in `coords[0..7]`, `z` in `[8]`, UVs in `[9..16]`, optional color/vector property in `[17..24]`) for `Radical.QuadBatch.Flush(Camera)`, redirecting stand-in textures through the open texture pack and merging consecutive runs sharing material, page, and properties. |
| `static void Radical.QuadBatch.DrawNow(RenderTexture target, Texture tex, Material mat, float[] coords, int colorPropId, int vecPropId)` | `texture_pack` 8 | Draws a single textured quad immediately into `target` using pixel ortho `[-coords[25], coords[25]] x [-coords[26], coords[26]]` without mutating `mat`. |
| `static void Radical.QuadBatch.Flush(Camera camera)` / `Discard()` | `texture_pack` 8 | Submits all queued quads as merged runs into `camera`'s draw queue (sorted by `z` alongside `Graphics.DrawMesh`), or discards queued quads on error. |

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

```json
{
  "format": 1,
  "name": "example",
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

## Where things go

Everything `build.py` writes goes under `--work` (default: Radical's `work/`). A port passes its own `work/`, so its recovered build stays with it:

| Path under `--work` | What |
| --- | --- |
| `recovered/rewind` | Rewind's output, or the copy from `--rewind-output`, with `provenance.json` |
| `recovered/bin/RecoveredRepairs` | the driver and ILDump built with the pack, plus `toolchain.json` |
| `recovered/il` | the repaired and replaced assemblies, with `provenance.json` |
| `recovered/repair-<assembly>.log`, `check-<assembly>.log`, `gaps-*.txt`, `bind-<assembly>.log` | what each step did |
| `recovered/<arch>-<config>` | UnityLinker's and il2cpp's output, with `link-provenance.json` and `il2cpp/provenance.json` |
| `recovered-build/<arch>` | the package `radical.exe --game-assembly` runs |

`build.py tools` with no pack (`--cecil`, and `--engine` or else Radical's engine) builds a driver with no rules and no passes. Radical's own tests use it (`tools/recovered/tests`).
