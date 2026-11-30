# A game's code from recovered IL, on PC

The Vita can't run a game's shipped x64 `GameAssembly.dll`. For an IL2CPP game, the Vita build must compile the game's code from IL that Rewind recovers from that binary. The plan's verification step (`docs/plan.md`, "Managed code") builds the same recovered IL for Windows, runs it under Radical with the user's own game data, and compares it with the shipped binary on the same input. Recovery bugs then show up on PC.

This page covers Radical's side: the pipeline, the repair driver and its generic passes, the ownership check, and the comparison tools. They are generic. A game's port supplies the game-specific part as a **game pack**: rules, passes, the gate list, replacement assemblies, the known builds and the toolchain ([game-pack.md](game-pack.md)). The port also keeps the game's results: gap tables, divergences found and runs.

## Ownership

Owning the game is required, and there is no Steam emulation (AGENTS.md):

- `build.py`'s recover stage refuses to read the game unless two checks pass:
  - The installed `steam_api64.dll` (the pack's `game.steam_api`) must pass `radical.exe --check-steam-api`, which uses WinVerifyTrust and needs the signer O=Valve Corp. Only exit 0 together with radical.exe's own pass line (`<file>: valid, signed by O=Valve Corp.`) counts. Any other output, a timeout (60 s) or a launch error is a refusal.
  - The game's binary and metadata (`game.binary`, `game.metadata`) must be one of the pack's `game.builds`, by SHA-256.
  - Rewind then gets exactly those two files (`decompile <binary> --metadata <global-metadata.dat>`), never the folder. Given a folder, Rewind searches it: the binary by ABI rank and then path length, the metadata by shortest path (`GameInput.FromDirectory`), so a stale copy elsewhere in the install could be read instead. The stage also checks Rewind's `binary:` and `metadata:` log lines name the checked files.
- `radical.exe` checks the installed DLL itself before it loads anything (AGENTS.md).
- Neither check can be switched off, and a pack can't loosen them.

A pack whose game uses Steam normally takes Steamworks out of the game's code with a pass of its own, and forbids the Steamworks assembly and `steam_api` P/Invokes (game-pack.md, "Forbidden assemblies"). The recovered build then never loads `steam_api64.dll`. The shipped `GameAssembly.dll` still calls the real Steam, and serves only as the reference.

## Pipeline

`tools/recovered/build.py --pack <pack>` runs the stages below. Everything it writes goes under `--work` (default: this repo's `work/`). It reads the pack, the toolchain and Unity's extracted files in place and copies none of them into the repo.

| Stage | What it does |
| --- | --- |
| `tools` | Not part of a full run, which builds the driver as it needs it. Compiles the repair driver: the engine's files, the pack's rules, Radical's driver and shape passes, and the pack's passes, with the .NET Framework's csc (C# 5) against Mono.Cecil 0.10.0-beta6. With no pack (`--engine`, `--cecil`) the driver has no rules and no passes. |
| `recover` | First the ownership check (above): if it fails, the stage stops before Rewind reads anything. Then Rewind on the two checked files (`rewind.exe decompile <binary> --metadata <metadata> -o <work>/recovered/rewind --no-source --signatures <library>`). With `--rewind-output <dir>` it copies an existing output instead and doesn't read the game. That folder may not be in the game install. Only the pack's assemblies and the assemblies they reference, transitively (`RecoveredRepairs closure`), are copied, each resolved inside the folder. |
| `repair` | For each pack assembly, the driver (`RecoveredRepairs.cs`) runs the engine on Rewind's IL as Rewind wrote it: the rules the assembly selects and the engine's family patterns, then the pack's passes, then the shape passes and the compile gate (below). It reads the written assembly back, and that assembly must name nothing the pack forbids. There is no retargeting: Radical keeps Unity 6's engine and class libraries. An assembly with a replacement is compiled from the pack's sources instead, and each assembly the pack lists must bind to it (`RecoveredRepairs bind`, `bind-<assembly>.log`). `--recovered <assembly>` repairs Rewind's IL of it instead. Output: `<work>/recovered/il`, plus the gap lists. |
| `link` | UnityLinker on the pack's assemblies as root assemblies. A forbidden assembly is neither a root nor on the search path, so a reference left to it would stop the link. It links against the IL2CPP Windows player's own engine modules (`Variations/il2cpp/Managed`) and `unityaot-win32`, with `--rule-set=Minimal --core-action=link`. Rewind's own mscorlib and engine modules are not used. |
| `il2cpp` | `il2cpp.exe --convert-to-cpp --compile-cpp`, WindowsDesktop x64 or x86, with null checks and array bounds checks on and incremental GC at 3 ms. It compiles with the installed MSVC through IL2CPP's own Bee build. Release configuration by default, `--config Master` for ReleasePlus. If the C++ compiler rejects a method, the stage resolves each error to exactly one managed method (`cpp_errors.py`, below) and gates it, but only if the pack's gate list names it. Then it runs repair, link and il2cpp again. |
| `package` | `<work>/recovered-build/<arch>`: `GameAssembly.dll`, the PDB, `baselib.dll` (the player's), `Data/il2cpp_data/{Metadata,Resources}`, `build-info.json` (the pack, hashes, gap counts, which assemblies were replaced) and `radical-manifest.txt`. The manifest holds the SHA-256 of the DLL and of its `global-metadata.dat`, and `radical.exe` checks both before loading the DLL. |

Each stage from `repair` on writes which assemblies it replaced next to its output (`replaced.txt` in `il`, in `<arch>-<config>` beside `linked`, and in `il2cpp`). Each later stage refuses an input built with other replacements, or with no stamp, so `build.py package` on its own can't mislabel a build.

The C++ build embeds its output paths and a link timestamp, so a clean build in another `--work` folder makes a different `GameAssembly.dll` from the same IL. The generated C++ and `global-metadata.dat` don't change. A replacement assembly gets a new MVID on every compile, which changes neither.

Toolchain choices:
- **MSVC through IL2CPP's Bee**, not MinGW or clang. libil2cpp's Windows build is Bee's, and Bee drives MSVC.
- **Release, not Master.** It's faster to iterate. Master adds LTCG. Neither was compared for behaviour.
- Bee runs each compile through `cmd /c`, and this machine's AutoRun calls doskey. So il2cpp runs in a folder with a no-op `doskey.cmd`, and `NoDefaultCurrentDirectoryInExePath` is dropped.

Running it uses the host options in `hosts/pc/main.cpp`, once the installed `steam_api64.dll` is Valve's:

```
python -I tools/recovered/build.py --pack <pack> [--work <dir>]                 # all stages
RADICAL_WINDOW=hidden RADICAL_AUDIO=null RADICAL_FIXED_DT=1 build/radical.exe --game "<game folder>" --frames 600 \
    --game-assembly <work>/recovered-build/x64/GameAssembly.dll --il2cpp-data <work>/recovered-build/x64/Data/il2cpp_data
python -I tools/recovered/compare.py run --game "<game folder>" --name title --frames 600 --shots 60,300,599
python -I -m unittest discover -s tools/recovered/tests      # the checks, on synthetic inputs
```

- `--game-assembly <dll>` and `--il2cpp-data <dir>` go together: code built from other IL needs the metadata built with it. Both must match the manifest next to the DLL, or `radical.exe` exits 2. Scenes, assets and settings still come from `--game`.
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
- **`tools/recovered/compare.py run|diff`.** It runs both builds hidden, silent and deterministic, on the same input script. Its verdict is identical (exit 0), diverged (exit 1) or inconclusive (exit 3). It reports equality only when all of these hold:
  - both children exited 0 from an explicit positive `--frames`;
  - both traces exist and hold at least one frame;
  - every screenshot asked for is there;
  - no compared frame holds an `<unsupported:..>` value.

  It reports the first divergence in each of these:
  - the icall trace, with context;
  - the draw commands (Graphics, GL, Mesh, Material, Texture, RenderTexture and Shader calls with their normalized arguments);
  - Radical's progress lines (key managed state);
  - managed exceptions and stubs;
  - screenshots, byte for byte.

  `--work` puts its output under a port's `work/`, and `--build` names the recovered build.
- **Helpers.** `tools/recovered/disasm.py` (capstone) reads the user's `GameAssembly.dll` at an address. `ILDump.exe` (built with the driver) prints a method's recovered IL, or a struct's layout and marshaling (`type:<name>`), to the console.
- **The run harness.** `tools/coverage/common.py` gives every tool that runs `radical.exe` the same rules: output only under the work folder, delete only folders it made, a clean child environment (hidden, silent, deterministic). `tools/coverage/nrbf.py` reads .NET BinaryFormatter saves. A port's scripts use both ([run-harness.md](run-harness.md)).

## Pointer size: x86

`build.py --arch x86` builds an x86 `GameAssembly.dll`. It isn't run: `radical.exe` is an x64 host, and its icall thunks are Win64 code.

What to expect on 32-bit:

- Rewind's int64-for-native-int artifacts compile on x86, because IL2CPP's C++ widens `intptr_t`.
- An x64 image address baked in as `ldc.i8` is wrong there.
- Struct offsets and sizes that Rewind computed for x64 (`__store8(t + 40L)` and similar in marker text) would be wrong on x86. The repairs compile them only where a rule binds a field.

These need a 32-bit host or the Vita to test.

## For the Vita

This pipeline is the template: the same `repair` output, linked for the Vita's IL2CPP target and compiled with vitasdk GCC. What blocks it, beyond each game's own gaps: the x64 artifacts above, and libil2cpp on vitasdk itself ([vita-il2cpp.md](vita-il2cpp.md)).

## Rewind issues to file

Shapes the passes above work around, which belong in Rewind:
- FieldMarshal recovery from the metadata's native sizes (IL2CPP keeps no FieldMarshal, so `Marshal.SizeOf` falls short on structs with fixed arrays or `ByValTStr`);
- `il2cpp_codegen_get_type` as `Type.GetType`;
- `this.GetType()`;
- inlined delegate construction;
- `List<T>.Add` and `AsReadOnly` shared code;
- `typeof`;
- kernel32 import calls as `Marshal` methods.
