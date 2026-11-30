# Game packs

Radical's recovered-IL pipeline (`tools/recovered/build.py`, see [recovered.md](recovered.md)) knows nothing about any one game. A game's port gives it a **game pack**: a folder with a manifest, `game-pack.json`, and the files the manifest names. The pack says which assemblies to build, which repair rules and passes to run on them, which methods the compile gate may stub, which assemblies to replace with the port's own code, what the written IL must not name, which builds of the game the rules were written for, and where the toolchain is.

```
python -I tools/recovered/pack.py <pack folder>                 # loads and checks it, prints a summary
python -I tools/recovered/build.py --pack <pack folder> [--work <dir>] [stage ...]
```

A port usually wraps `build.py` in a script of its own that finds Radical, sets the environment variables its manifest uses, and passes `--pack` and its own `--work`.

## The manifest

`game-pack.json` is a JSON object. `tools/recovered/pack.py` checks it fully before anything runs: an unknown key, a missing key, a wrong type, a glob that matches nothing, a missing file, a malformed hash or inconsistent assemblies is an error, and nothing runs.

Paths:
- a relative path is relative to the pack folder;
- `${NAME}` anywhere in a path is the environment variable `NAME`, and an unset variable is an error;
- in a file list, the last part of a path may be a pattern (`rules/*.cs`), and its matches are taken in sorted order. A pattern that matches nothing is an error;
- paths inside the game install (`game.binary`, `game.metadata`, `game.steam_api`) are relative to the install and may not leave it.

| Key | Required | What it is |
| --- | --- | --- |
| `format` | yes | `1` |
| `name` | yes | the pack's name, recorded in `build-info.json` |
| `game` | yes | the game install; see below |
| `assemblies` | yes | the game assemblies, in order; see below |
| `toolchain` | no | where the tools are; see below |
| `rules` | no | C# files of repair rules, in order |
| `pass_sources` | no | C# files compiled into the driver: the pack's passes and their helpers |
| `gate` | no | the compile-gate list |

### `game`

| Key | Required | What it is |
| --- | --- | --- |
| `install` | no | the usual install folder, the default for `--game` |
| `binary` | yes | the IL2CPP binary, e.g. `GameAssembly.dll` |
| `metadata` | yes | its `global-metadata.dat`, e.g. `<Game>_Data/il2cpp_data/Metadata/global-metadata.dat` |
| `steam_api` | yes | the installed `steam_api64.dll`, e.g. `<Game>_Data/Plugins/x86_64/steam_api64.dll` |
| `builds` | yes | the builds the rules were written for: `{"name", "binary", "metadata"}`, the last two the SHA-256 of `binary` and `metadata` in lower-case hex |

These drive the ownership check. Before Rewind reads anything, `steam_api` must pass `radical.exe --check-steam-api` (WinVerifyTrust, signer O=Valve Corp.), and `binary` and `metadata` must hash to one of `builds`. Rewind is then given exactly those two files. Neither check can be switched off, and a pack can't loosen it: `steam_api` only says where the file is, and only Valve's file passes.

### `toolchain`

All optional. Each can be given on `build.py`'s command line instead, which wins (`--rewind`, `--signatures`, `--engine`, `--cecil`, `--unity`).

| Key | What it is | Needed by |
| --- | --- | --- |
| `rewind` | `rewind.exe` | recover |
| `signatures` | Rewind's signature library for the game's Unity version | recover |
| `engine` | the repair engine's folder: `Engine.cs`, `Edit.cs`, `IL.cs`, `Support.cs`, `Expr.cs`, `KnownBits.cs`, `Patterns.cs` | tools, repair |
| `cecil` | `Mono.Cecil.dll` 0.10.0-beta6, which the engine is written against | tools, repair |
| `unity` | the extracted Unity editor's `Editor/Data` for the game's Unity version: UnityLinker, il2cpp, the class libraries and the Windows player | repair (replacements), link, il2cpp, package |

The rules are written against one engine, and their hashes against one Rewind and signature library. So the pack names all of them.

### `assemblies`

Each entry is one game assembly. All of them are UnityLinker's roots, and each one is repaired or replaced.

| Key | Required | What it is |
| --- | --- | --- |
| `name` | yes | the assembly's name (`Assembly-CSharp`) |
| `rules` | no | which rules run on it: a rule-name prefix (`Lib_`), or `"*"` for every rule no other assembly's prefix claims. At most one assembly may take `"*"`. Leave it out for no rules: the engine's family patterns still run |
| `passes` | no | the pack's passes to run on it, by class name, in order |
| `forbid` | no | assemblies the written IL must name nowhere |
| `forbid_native` | no | native module name prefixes it must have no P/Invoke into |
| `replacement` | no | build this assembly from the pack's sources instead; see below |

#### `replacement`

| Key | Required | What it is |
| --- | --- | --- |
| `sources` | yes | the C# files |
| `references` | yes | file names, each looked up where UnityLinker looks: Unity's unityaot-win32 class libraries, their `Facades`, then the Windows IL2CPP player's engine modules |
| `bound_by` | no | other pack assemblies whose references into this one must all bind to the replacement |

The replacement is compiled with the .NET Framework's csc (`-langversion:5 -optimize+ -warnaserror+`, no standard library) as an assembly of the entry's name. The other assemblies reference it by name, as they referenced the shipped one. After the repair stage, `RecoveredRepairs bind` checks each `bound_by` assembly against it. Every type and member it references must resolve by name and full signature, with the same instance-or-static shape, accessible, and every override must have a virtual to override. Any unresolved reference stops the build. `build.py --recovered <name>` builds Rewind's repaired IL of that assembly instead, with its `rules`.

### Rules

Rules are methods of `static partial class Rules` that take the engine's `Engine`, in the engine's style: each names one method, pins hashes of the IL around what it changes, and fails the run when the IL doesn't match. The driver runs those whose names the assembly's `rules` selects. `RADICAL_REPAIRS_PIN=1` makes the engine also take rules without hashes and print the hashes to pin.

### Passes

A pass is a static class in `pass_sources` with

```csharp
public static int Run(ModuleDefinition module, List<string> log, List<string> errors)
```

It returns its site count, adds a line to `log` for each change, and adds to `errors` for each failure. The driver runs an assembly's passes in order, after the engine (so the rules' hashes see Rewind's IL) and before Radical's shape passes. Any error fails the run, and nothing is written. Passes are compiled with the engine and the driver, so they may use the engine's `Repairs` namespace (`Engine.Name`, `StackCheck`) and Radical's `AssemblyRefs` (`Names`, `AllTypes`, `Find`).

Use a pass for a change made by data, such as a platform pass that stubs a store's API in the game's code. Use a rule for one method's recovery bug.

### Forbidden assemblies

For each name in `forbid`, the driver reads the assembly back after writing it. It is an error if anything names that assembly: an instruction operand, a signature, a field, a local, an attribute argument at any depth, a type reference, an assembly reference, or a P/Invoke into a module starting with one of `forbid_native`. The written file is then deleted. Cecil keeps a read module's type reference table until it writes it, so only a check on the written file is complete. `RecoveredRepairs refs <dll> <assembly> [--native <prefix>]` counts the references in any assembly.

### `gate`

The compile gate's list: one `assembly <tab> method` line per method, by full managed name (`Namespace.Type::name(ParamTypes)`, as the gap lists spell it), with `#` comments. If IL2CPP's C++ for a method doesn't compile, the il2cpp stage resolves the error to exactly one method. It gates that method (a body that throws `NotSupportedException`) only if this list names it. Otherwise the build stops and prints the line to add. A pack with no gate list gates nothing.

## An example

```json
{
  "format": 1,
  "name": "example",
  "game": {
    "install": "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Example",
    "binary": "GameAssembly.dll",
    "metadata": "Example_Data/il2cpp_data/Metadata/global-metadata.dat",
    "steam_api": "Example_Data/Plugins/x86_64/steam_api64.dll",
    "builds": [{"name": "Steam build 1", "binary": "<sha-256>", "metadata": "<sha-256>"}]
  },
  "toolchain": {
    "rewind": "${EXAMPLE_TOOLS}/rewind/rewind.exe",
    "signatures": "${EXAMPLE_TOOLS}/rewind/unity-6000.0.60f1-windows-x64.sig",
    "engine": "${EXAMPLE_TOOLS}/repairs",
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

## Where things go

Everything `build.py` writes goes under `--work` (default: Radical's `work/`). A port passes its own `work/`, so its recovered build stays with it:

| Path under `--work` | What |
| --- | --- |
| `recovered/rewind` | Rewind's output, or the copy from `--rewind-output` |
| `recovered/bin/RecoveredRepairs` | the driver and ILDump built with the pack, plus `toolchain.json` |
| `recovered/il` | the repaired and replaced assemblies |
| `recovered/repair-<assembly>.log`, `gaps-*.txt`, `bind-<assembly>.log` | what each step did |
| `recovered/<arch>-<config>` | UnityLinker's and il2cpp's output |
| `recovered-build/<arch>` | the package `radical.exe --game-assembly` runs |

`build.py tools` with no pack (`--engine`, `--cecil`) builds a driver with no rules and no passes. Radical's own tests use it (`tools/recovered/tests`).
