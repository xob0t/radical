# Recovered IL on Windows with Unity's IL2CPP backend

This guide covers `--backend il2cpp`. For dn2cpp on Windows, Linux and Vita, see [the AOT runtime](aot-runtime.md). For games that ship Mono assemblies, see [the direct Mono path](game-pack.md).

The Vita can't run a game's shipped x64 `GameAssembly.dll`. For an IL2CPP game, the Vita build must compile the game's code from IL that Rewind recovers from that binary. The plan's verification step (`docs/plan.md`, "Managed code") builds the same recovered IL for Windows, runs it under Radical with the user's own game data, and compares it with the shipped binary on the same input. Recovery bugs then show up on PC.

This page covers Radical's side: the pipeline, the repair driver and its generic passes, the build identity check, and the comparison tools. They are generic. A game's port supplies the game-specific part as a **game pack**: rules, passes, the gate list, replacement assemblies, the known builds and the toolchain ([game-pack.md](game-pack.md)). The port also keeps the game's results: gap tables, divergences found and runs.

## Build identity

Radical is store-agnostic: it does not require, check or assume Steam or any other store. Instead, before reading the game, the pipeline checks which build it is reading:

- `build.py`'s recover stage refuses to read the game unless the build identity check passes:
  - The game's binary and metadata (`game.binary`, `game.metadata`) must match one of the pack's `game.builds`, by SHA-256. A pack can list builds from any store (Steam, GOG, etc.).
  - Every file is resolved, links and junctions included, and must be a regular file inside the resolved install. The pack's paths are relative and unanchored (pack.py refuses `\foo`, `C:foo` and `..`), so none can be joined onto the install and land somewhere else.
  - Rewind then gets exactly those two files (`decompile <binary> --metadata <global-metadata.dat>`), never the folder. Given a folder, Rewind searches it: the binary by ABI rank and then path length, the metadata by shortest path (`GameInput.FromDirectory`), so a stale copy elsewhere in the install could be read instead. The stage also checks Rewind's `binary:` and `metadata:` log lines name the checked files, and that both still hash as they did.
- `--rewind-output` doesn't skip the check (below).
- The check cannot be switched off, and no pack setting or option loosens it.

Store APIs (such as Steamworks) are each port's work: a pack whose game uses Steam normally stubs Steamworks in the game's code with a platform pass of its own, and forbids the Steamworks assembly and `steam_api` P/Invokes (game-pack.md, "Forbidden assemblies"). The recovered build then never loads `steam_api64.dll`. Running an un-stubbed Steam binary on PC can pass `--steam-appid <id>` to `radical.exe` if needed.

## Pipeline

`tools/recovered/build.py --pack <pack>` runs the stages below. Everything it writes goes under `--work` (default: this repo's `work/`). It reads the pack, the toolchain and Unity's extracted files in place and copies none of them into the repo.

| Stage | What it does |
| --- | --- |
| `tools` | Not part of a full run, which builds the driver as it needs it. Compiles the repair driver: the engine's files, the pack's rules, Radical's driver and shape passes, and the pack's passes, with the .NET Framework's csc (C# 5) against Mono.Cecil 0.10.0-beta6. With no pack (`--cecil`, and `--engine` or else Radical's engine in `tools/recovered/engine`) the driver has no rules and no passes. |
| `recover` | First the build identity check (above): if it fails, the stage stops before Rewind reads anything. Then Rewind on the two checked files (`rewind.exe decompile <binary> --metadata <metadata> -o <work>/recovered/rewind --no-source --signatures <library>`). With `--rewind-output <dir>` it imports an earlier recover stage's output instead (that stage's `<work>/recovered/rewind`), after the same build identity check on the install. The folder must hold that stage's provenance record, for this pack's name and the installed build, and each file in `assemblies/` must be one the record lists, by SHA-256, with no other DLL there. It may not be in the game install. Only the pack's assemblies and the assemblies they reference, transitively (`RecoveredRepairs closure`), are copied, each resolved inside the folder. A folder of DLLs with no record, such as a port's own Rewind cache, is refused: nothing says which build it came from. Rewind takes about 30 s, so a fresh recover stage is the way to make one. |
| `repair` | For each pack assembly, the driver (`RecoveredRepairs.cs`) runs the engine on Rewind's IL as Rewind wrote it: the rules the assembly selects and the engine's family patterns, then the pack's passes, then the shape passes and the compile gate (below). It reads the written assembly back, and that assembly must name nothing the pack forbids (`RecoveredRepairs check`, the same check for a replacement). There is no retargeting: Radical keeps Unity 6's engine and class libraries. An assembly with a replacement is compiled from the pack's sources instead, and each assembly the pack lists must bind to it (`RecoveredRepairs bind`, `bind-<assembly>.log`). `--recovered <assembly>` repairs Rewind's IL of it instead. Output: `<work>/recovered/il`, plus the gap lists. |
| `link` | UnityLinker on the pack's assemblies as root assemblies. A forbidden assembly is neither a root nor on the search path, so a reference left to it would stop the link. It links against the IL2CPP Windows player's own engine modules (`Variations/il2cpp/Managed`) and `unityaot-win32`, with `--rule-set=Minimal --core-action=link`. Rewind's own mscorlib and engine modules are not used. |
| `il2cpp` | `il2cpp.exe --convert-to-cpp --compile-cpp`, WindowsDesktop x64 or x86, with null checks and array bounds checks on and incremental GC at 3 ms. It compiles with the installed MSVC through IL2CPP's own Bee build. Release configuration by default, `--config Master` for ReleasePlus. If the C++ compiler rejects a method, the stage resolves each error to exactly one managed method (`cpp_errors.py`, below) and gates it, but only if the pack's gate list names it. Then it runs repair, link and il2cpp again. |
| `package` | `<work>/recovered-build/<arch>`: `GameAssembly.dll`, the PDB, `baselib.dll` (the player's), `Data/il2cpp_data/{Metadata,Resources}`, `build-info.json` (the pack, hashes, gap counts, which assemblies were replaced) and `radical-manifest.txt`. The manifest holds the SHA-256 of the DLL and of its `global-metadata.dat`, and `radical.exe` checks both before loading the DLL. |

Each stage from `recover` on writes a provenance record beside its output: `provenance.json` in `rewind`, `il`, `il2cpp` and the package, and `link-provenance.json` in `<arch>-<config>` beside `linked`. A record holds:
- its format (1), the stage and Radical's pipeline API;
- the pack's name and content digest (the SHA-256 of the manifest and every file it lists: rules, passes, gate list, replacement sources);
- `after`: the SHA-256 of the record of the stage before it;
- the replacements, and for link and later stages the arch and config;
- the toolchain files that made it, by content SHA-256: Rewind and its signature library, the engine's files, Cecil, Radical's driver sources and csc, Unity's deploy directory (`UnityLinker`, `monolinker`, `il2cpp`, `bee_backend` and their libraries), `LinkerDescriptors`, `libil2cpp` and `external`, Unity's class libraries and engine modules, and the player;
- the SHA-256 of each output; for recover, also the build and the hashes of the checked files; for repair, also the shared `gate-work.txt` (beside `il/`) and replacement references.

Before a stage reads its input, it checks every record back to recover. Each must be there and be the one the next was made after. Its outputs must be the files recorded, and `rewind/assemblies` and `linked` must hold no other DLL. The pack must be this one with the same content; for recover, the same name and one of its builds. The replacements, arch, config, `gate-work.txt` and replacement references must match. Downstream stages verify `repair`'s driver and csc (and engine/cecil when configured), and Unity stages verify every upstream Unity toolchain key so switching `--unity` is refused. A stage that starts validates its inputs before removing its own record, every later stage's and the package (`--rewind-output` also refuses a source overlapping this build's `rewind` folder). So `build.py package` on its own can't label another pack's build, a build from an older version of this pack, or one with other `--recovered` options. `build-info.json` lists the digest of each record. The digest primitives and the output and recover-record checks are in `tools/recovered/provenance.py` (`build.py` re-exports them); `build.py` writes, invalidates and chains the records.

The C++ build embeds its output paths and a link timestamp, so a clean build in another `--work` folder makes a different `GameAssembly.dll` from the same IL. The generated C++ and `global-metadata.dat` don't change. A replacement assembly gets a new MVID on every compile, which changes neither.

Toolchain choices:
- **MSVC through IL2CPP's Bee**, not MinGW or clang. libil2cpp's Windows build is Bee's, and Bee drives MSVC.
- **Release, not Master.** It's faster to iterate. Master adds LTCG. Neither was compared for behaviour.
- Bee runs each compile through `cmd /c`, and this machine's AutoRun calls doskey. So il2cpp runs in a folder with a no-op `doskey.cmd`, and `NoDefaultCurrentDirectoryInExePath` is dropped.

Running it uses the host options in `hosts/common/host_common.cpp` (shared by `hosts/pc/main.cpp` and `hosts/linux/main.cpp`):

```
python -I tools/recovered/build.py --pack <pack> [--work <dir>]                 # all stages
RADICAL_WINDOW=hidden RADICAL_AUDIO=null RADICAL_FIXED_DT=1 build/radical.exe --game "<game folder>" --frames 600 \
    --game-assembly <work>/recovered-build/x64/GameAssembly.dll --il2cpp-data <work>/recovered-build/x64/Data/il2cpp_data
python -I -m unittest discover -s tools/recovered/tests      # the checks, on synthetic inputs
```

- `--game-assembly <dll>` and `--il2cpp-data <dir>` go together for IL2CPP builds: code built from other IL needs the metadata built with it (`dn2cpp` builds embed their metadata and take no `--il2cpp-data`). Both must match `radical-manifest.txt` next to the library, or `radical.exe` exits 2. Scenes, assets and settings still come from `--game`.
- `--plugins <dir>` replaces `<data>/Plugins/x86_64`. The folder must exist and hold every DLL the game's own plugins folder holds, so a mistyped path can't send a library to the system search; otherwise `radical.exe` exits 2.

## The driver's passes

Gaps are counted as methods with a Rewind marker left. A marker method throws `NotSupportedException` when it reaches the marker. A gated method throws on entry, because its recovered IL doesn't compile. `RecoveredRepairs gaps` writes the list (`gaps-<assembly>-rewind.txt` before, `gaps-<assembly>.txt` after), and `gaps-summary.txt` sums them.

The shape passes (`tools/recovered/repairs`) name no game method. Each fixes one shape of Rewind's output and logs every site:

- `StructBits.cs`: an 8-byte two-field struct shifted and narrowed as an integer becomes reads of its two fields.
- `Typing.cs`:
  - an inlined `typeof(T)` (`InternalBoxEnum(typeof(T), …) + 32`, then `GetType()`) becomes `ldtoken T; Type.GetTypeFromHandle`;
  - an inlined `this.GetType()`, which Rewind recovers as a `RuntimeFieldInfo::GetParentType` callvirt;
  - the cast a narrower-typed local needs (Rewind issue 24's shape).
- `Delegates.cs`: an inlined `new D(target, method)`, written as stores to `Delegate`'s fields (with x64 addresses in `extra_arg`), becomes `newobj D(target, ldftn)`.
- `ArrayStores.cs`: `__ArraySetAt(arr, i, __frame())` after a struct is built into a local becomes `stelem`.
- `Gate.cs`: the compile gate (below).

The checks:
- `AssemblyRefs.cs`: where an assembly names another one, by the assembly a type reference is scoped to (game-pack.md, "Forbidden assemblies"). Adapted from xob0t/t2d-no-fate-vita's `Inventory.cs` (MIT), which matches by type-name prefix. `RecoveredRepairs refs <dll> <assembly> [<out.tsv>] [--native <prefix>]` prints the counts.
- `PlatformStubs.cs`: not a check, but what a pack's platform pass calls to take a dropped library out: stub methods, replace calls into it with defaults, prune what names it, then drop its references once nothing does (game-pack.md, "Port helpers"). Taken from the platform passes of xob0t/t2d-radical and xob0t/rubinite-radical (MIT).
- `Bind.cs`: whether one assembly's references into another all resolve, by name and full signature, with the same instance-or-static shape, accessible, and with a virtual for every override (game-pack.md, "replacement").

### The compile gate

How the gate decides:

- `cpp_errors.py` keeps the whole generated symbol `<Type>_<Method>_m<hash>`.
- A non-generic method resolves by its position in IL2CPP's `<Assembly>_CodeGen.c` method-pointer table: index i is the linked assembly's method with RID i + 1.
- A generic method's code (`_gshared`, or one value-type instantiation) resolves by name among the pack assemblies' generic methods, and only if exactly one matches.
- An error outside any method, a symbol in no table, or an ambiguous match stops the build. So does a resolved method that the pack's gate list doesn't name; the build prints the line to add.
- `Gate.cs` then gates by exact managed name. A name that matches no method, or several, is an error.

## Comparison tooling

- **The icall trace.** `RADICAL_ICALL_TRACE=<file>` (`runtime/scripting/trace.cpp`) writes one line per main-thread call of every icall we implement or stub, in call order, by frame. Start-up calls (the scene's Awake and OnEnable) go under `frame -1`. Arguments are normalized:
  - numbers by value;
  - strings by length and a hash of every character;
  - engine objects by instance id, whether they arrive as a managed wrapper or as Unity 6's `IntPtr _unity_self`;
  - `System.Type` objects by type name;
  - structs by their fields;
  - arrays by a hash: of the raw storage only when the elements are flat (numbers and enums, no padding), otherwise of each element as it prints;
  - `ManagedSpanWrapper`s by a hash of their bytes. The element size comes from the managed method the icall serves: a string is 2 bytes, `T[]` is T's size.

  Anything that can't be normalized prints as `<unsupported:why>`. Other managed objects print only their class.

  The counting thunk passes its register save area to the C side, so the trace reads the Win64 argument registers and stack slots. `RADICAL_ICALL_TRACE_FRAMES=a-b` limits the trace to a range of frames. `RADICAL_ICALL_TRACE_MODE=hash` writes one line per frame with the number of calls and a hash, for long runs.
- **`tools/recovered/compare.py run|diff`.** The `run` command starts the shipped binary as well as the recovered Windows IL2CPP build. It expects `Data/il2cpp_data` in the recovered package. Do not use it for a shipped Steam binary that can relaunch Steam. Use a store-stubbed port build and the [gate](gate.md) for unattended checks. For compatible games it runs both builds hidden, silent and deterministic, on the same input script. Its verdict is identical (exit 0), diverged (exit 1) or inconclusive (exit 3). It reports equality only when all of these hold:
  - both children exited 0 from an explicit positive `--frames`;
  - both traces exist and hold at least one frame;
  - every screenshot asked for is there;
  - no compared frame holds an `<unsupported:..>` value.

  It reports the first divergence in each of these:
  - the icall trace, with context;
  - the draw commands (Graphics, GL, Mesh, Material, Texture, RenderTexture and Shader calls with their normalized arguments);
  - Radical's progress lines (the active scene and the scenes loaded, at each checkpoint);
  - managed exceptions and stubs;
  - screenshots, byte for byte.

  `--work` puts its output under a port's `work/`, and `--build` names the recovered build.
- **Helpers.** `tools/recovered/disasm.py` (capstone) reads the user's `GameAssembly.dll` at an address. `tools/check_icall_names.py <GameAssembly.dll> <names>` checks that Radical binds icalls by the names an IL2CPP build resolves. It compares the icall name strings in the DLL (it only reads the file, never runs it) with the names `radical --dump-icalls <names>` writes, and reports the misses both ways under `work/icall-names` (`--prefix` picks the namespace, `UnityEngine.` by default). Run it when a new Unity version or a new reference build arrives. `ILDump.exe` (built with the driver) prints a method's recovered IL, or a struct's layout and marshaling (`type:<name>`), to the console.
- **The run harness.** `tools/coverage/common.py` gives every tool that runs `radical.exe` the same rules: output only under the work folder, delete only folders it made, a clean child environment (hidden, silent, deterministic). `tools/coverage/nrbf.py` reads .NET BinaryFormatter saves. A port's scripts use both ([run-harness.md](run-harness.md)).

## Pointer size: x86

`build.py --arch x86` builds an x86 `GameAssembly.dll`. It isn't run: `radical.exe` is an x64 host, and its icall thunks are Win64 code.

What to expect on 32-bit:

- Rewind's int64-for-native-int artifacts compile on x86, because IL2CPP's C++ widens `intptr_t`.
- An x64 image address baked in as `ldc.i8` is wrong there.
- Struct offsets and sizes that Rewind computed for x64 (`__store8(t + 40L)` and similar in marker text) would be wrong on x86. The repairs compile them only where a rule binds a field.

These need a 32-bit host or the Vita to test.

## For the Vita

`build.py --arch armv7` is the Vita target: the same `repair` output, transpiled to C++17 by Radical's clean-room dn2cpp backend (the Vita's only AOT backend and its default; [aot-runtime.md](aot-runtime.md)), compiled with vitasdk GCC with the dn2cpp runtime and upstream bdwgc on Radical's GC platform layer ([vita-gc.md](vita-gc.md)), and linked with Radical's engine into a VPK ([vita-game.md](vita-game.md)). The libil2cpp Vita track is retired: `--arch armv7 --backend il2cpp` is refused. The x64 artifacts above show up in its 32-bit layout.

## Rewind issues to file

Shapes the passes above work around, which belong in Rewind:
- FieldMarshal recovery from the metadata's native sizes (IL2CPP keeps no FieldMarshal, so `Marshal.SizeOf` falls short on structs with fixed arrays or `ByValTStr`);
- `il2cpp_codegen_get_type` as `Type.GetType`;
- `this.GetType()`;
- inlined delegate construction;
- `List<T>.Add` and `AsReadOnly` shared code;
- `typeof`;
- kernel32 import calls as `Marshal` methods.
