# T2D's code from recovered IL, on PC

The Vita can't run T2D's shipped x64 `GameAssembly.dll`, so the Vita build must compile the game's code from IL that Rewind recovers from that binary. The plan's verification step (`docs/plan.md`, "Managed code") builds the same recovered IL for Windows, runs it under Radical with the user's own game data, and compares it with the shipped binary on the same input. Recovery bugs then show up on PC. This page covers the pipeline, the gaps, what the comparison found, and what's left for the Vita.

Measured on 2026-11-29 from main at e5ffd81. T2D is Steam build 24040403 (Unity 6000.0.60f1). Rewind is the T2D port's fork at 39afe89 with its 6000.0.60f1 signature library.

## Blocker: Steam on this PC

**Neither build gets past frame 0 on this PC right now, and the cause is the environment, not Radical.**

- The game folder's `Plugins/x86_64/steam_api64.dll` was replaced on 2026-11-29 at 14:11 by the RUNE Steam emulator. It is 981 KB and its Authenticode check gives `HashMismatch`, next to `steam_emu.ini` ("RUNE"). Valve's own DLL sits beside it as `steam_api64.rne` and `steam_api64 - Copy.dll` (300 KB, signature `Valid`, Valve Corp.).
- AGENTS.md forbids Steam emulation, and that includes running through a `--plugins` override. So nothing may run the game on this PC until the installed DLL is Valve's again.
  - `radical.exe` checks the installed `steam_api64.dll` and any override before it loads anything (WinVerifyTrust; the signer must be O=Valve Corp.). If either fails, it refuses with exit 1.
  - `tools/recovered/compare.py` makes the same checks before its runs.
  - The frame-0 results below come from one comparison made earlier, through a `--plugins` folder holding Valve's DLL, before that rule was written down. They aren't repeated.
- With Valve's DLL, `SteamAPI_InitFlat` fails with `ConnectToGlobalUser failed` (checked directly with ctypes from `work/steamcheck`). The Steam client is running, and its active user is the app's `LastOwner`. So the game logs `SteamAPI_Init() failed` and calls `Application.Quit` in `SteamManager.Awake`, as Unity's player would. `--ignore-quit` isn't used to get past it (AGENTS.md).
- Someone needs to restore Valve's DLL (Steam: Verify integrity of game files) and get Steam's client connection working again, for example by restarting Steam. After that, the title screen, the level-1 script and `run_levels.py` can run on both builds with the tools here. Until then, the comparison covers start-up and frame 0 only.

The level runs in `docs/coverage.md` can't be repeated on this PC either until this is fixed.

## Pipeline

`tools/recovered/build.py` runs the stages below. Everything it writes goes under `work/`. It reads the T2D port (MIT) and Unity's extracted files in place and copies none of them into the repo.

| Stage | What it does |
| --- | --- |
| `recover` | Rewind (`rewind.exe decompile <game> -o work/recovered/rewind --no-source --signatures <port's 60f1 library>`). With `--rewind-output <dir>` it copies an existing output instead. The port's `work/recover/assemblies` is that output, made from the same game files, Rewind build and library (`t2d-recover.txt` stamps it), and is what these figures use. |
| `repair` | The port's repair engine (`Engine`, `Edit`, `IL`, `Support`, `Expr`, `KnownBits`, `Patterns`) and all of its rules, plus this repo's rules (`tools/recovered/rules`) and shape passes (`tools/recovered/repairs`). They are compiled with the .NET Framework's csc against Cecil 0.10.0-beta6, as the port does. Our driver (`RecoveredRepairs.cs`) runs the engine on Rewind's IL as Rewind wrote it and writes the result **without the 2018.2 retargeting, fold-back or platform passes**: Radical keeps Unity 6's engine and class libraries, InControl and Steam. Output: `work/recovered/il`, plus the gap lists. |
| `link` | UnityLinker 6000.0.60f1 on Assembly-CSharp, InControl and Steamworks as root assemblies. It links against the IL2CPP Windows player's own engine modules (`Variations/il2cpp/Managed`) and `unityaot-win32`, with `--rule-set=Minimal --core-action=link`. Rewind's own mscorlib and engine modules are not used. It keeps 42 assemblies, the same set the game ships minus `UnityEngine.dll` and `__Generated.dll`. |
| `il2cpp` | `il2cpp.exe --convert-to-cpp --compile-cpp`, WindowsDesktop x64 or x86, with null checks and array bounds checks on and incremental GC at 3 ms (T2D's settings). It compiles with the installed MSVC 14.44 (VS 2022 Build Tools) through IL2CPP's own Bee build. Release configuration by default, `--config Master` for ReleasePlus (T2D's). If the C++ compiler rejects a method, the stage resolves each error to exactly one managed method (`cpp_errors.py`, below) and gates it, but only if the checked-in `tools/recovered/gate.txt` names it. Then it runs repair, link and il2cpp again. |
| `package` | `work/recovered-build/<arch>`: `GameAssembly.dll`, the PDB, `baselib.dll` (the player's, byte-identical to the game's), `Data/il2cpp_data/{Metadata,Resources}`, `build-info.json` (hashes, gap counts) and `radical-manifest.txt`. The manifest holds the SHA-256 of the DLL and of its `global-metadata.dat`, and `radical.exe` checks both before loading the DLL. |

A clean x64 run takes about 6 minutes: about 1 minute to repair and link, and 2 minutes for each of the two il2cpp passes, since the C++ object cache makes the second pass cheaper.

Toolchain choices:
- **MSVC through IL2CPP's Bee**, not MinGW or clang. libil2cpp's Windows build is Bee's, and Bee drives MSVC. The game itself was built with 14.50, which the port has in `tools/external/msvc-14.50`; for behaviour the installed 14.44 is close enough. `build_sigtest.py`'s `replay_msvc.py` can relink with 14.50 if a byte-level match is ever needed.
- **Release, not Master.** It's faster to iterate. Master adds LTCG. Neither was compared for behaviour.
- Bee runs each compile through `cmd /c`, and this machine's AutoRun calls doskey. So il2cpp runs in a folder with a no-op `doskey.cmd`, and `NoDefaultCurrentDirectoryInExePath` is dropped, as the port's `build_sigtest.py` does.

Running it uses the new host options (`hosts/pc/main.cpp`), once the installed `steam_api64.dll` is Valve's:

```
python -I tools/recovered/build.py --rewind-output <port>/work/recover/assemblies     # all stages
RADICAL_WINDOW=hidden RADICAL_AUDIO=null RADICAL_FIXED_DT=1 build/radical.exe --game "<T2D folder>" --frames 600 \
    --game-assembly work/recovered-build/x64/GameAssembly.dll --il2cpp-data work/recovered-build/x64/Data/il2cpp_data
python -I tools/recovered/compare.py run --name title --frames 600 --shots 60,300,599
python -I tools/recovered/compare.py run --name level1 --frames 3100 --input-script tools/input-scripts/t2d-level1-pause.txt
python -I -m unittest discover -s tools/recovered/tests      # the checks below, on synthetic inputs
```

- `--game-assembly <dll>` and `--il2cpp-data <dir>` go together: code built from other IL needs the metadata built with it. Both must match the manifest next to the DLL, or `radical.exe` exits 2. Scenes, assets and settings still come from `--game`.
- `--plugins <dir>` replaces `<data>/Plugins/x86_64`. The folder must exist and hold every DLL the game's own plugins folder holds, so a mistyped path can't send a library to the system search; otherwise `radical.exe` exits 2.

## Gaps and repairs

Methods with a Rewind marker left after each step. A marker method throws `NotSupportedException` when it reaches the marker. A gated method throws on entry, because its recovered IL doesn't compile.

| Assembly | Rewind | After the port's rules and patterns | Now, markers + gated |
| --- | ---: | ---: | ---: |
| Assembly-CSharp | 163 methods, 1,050 markers | 10 methods, 163 markers | 4 + 2 |
| InControl | 183 methods, 933 markers | 112 methods, 836 markers (patterns only) | 87 (638 markers) + 12 |
| Steamworks | 52 methods, 224 markers | 52 methods, 224 markers | 44 (137 markers) + 2 |

The port's rules apply to this Rewind output unchanged: 71 rules, 434 sites, no drift errors. Its family patterns finish 86 methods in Assembly-CSharp and 71 in InControl. The port never repaired InControl or Steamworks, because its Vita build replaces both, and Rewind leaves both full of gaps.

What this repo adds:

- **Shape passes** (`tools/recovered/repairs`, naming no game method; each logs every site):
  - `StructBits.cs`: an 8-byte two-field struct shifted and narrowed as an integer becomes reads of its two fields. 8 sites.
  - `Typing.cs`:
    - an inlined `typeof(T)` (`InternalBoxEnum(typeof(T), …) + 32`, then `GetType()`) becomes `ldtoken T; Type.GetTypeFromHandle`. 25 sites.
    - an inlined `this.GetType()`, which Rewind recovers as a `RuntimeFieldInfo::GetParentType` callvirt. 2 sites.
    - the cast that a narrower-typed local needs (Rewind issue 24's shape). 1 site.
  - `Delegates.cs`: an inlined `new D(target, method)`, written as stores to `Delegate`'s fields (with x64 addresses in `extra_arg`), becomes `newobj D(target, ldftn)`. 5 sites.
  - `ArrayStores.cs`: `__ArraySetAt(arr, i, __frame())` after a struct is built into a local becomes `stelem`. 97 sites, in InControl's key table.
  - `Gate.cs`: the compile gate.
- **Rules** (`tools/recovered/rules`, in the port's style, pinned by hash, written from the native code read with `tools/recovered/disasm.py`):
  - `SteamManager.cs`:
    - `Awake`: `RestartAppIfNecessary`, `BIsSubscribedApp`, and `Packsize.Test`'s typeofs.
    - `OnEnable`: `SetWarningMessageHook`.
  - `Steamworks.cs`:
    - `InitEx`: `AllocHGlobal`, `SteamInternal_SteamAPI_Init` and `FreeHGlobal`.
    - `UTF8StringHandle`: its constructor and `ReleaseHandle`.
    - `PtrToStringUTF8`.
    - the `ByValArray(50)` marshaling of `RemoteStorageEnumerateUserSubscribedFilesResult_t`.
  - `InControl.cs`:
    - `InputDevice` ctor: `Guid.NewGuid()`.
    - `InputManager.SetupInternal`: `AsReadOnly()` twice.
    - `AddDeviceManager`, both overloads.
    - `UnityMouseProvider.Update`: an inlined `Array.Copy`.
    - `InputDeviceProfile.CreateInstanceOfType(string)`: a silent wrong callee.
    - the device managers: six `List<T>.Add` calls.

### The compile gate

The 16 gated methods are these:

- **Assembly-CSharp:** `SteamManager.DownloadTop10` and `DownloadJustMe`.
- **Steamworks:** `CallbackDispatcher.RunFrame` and `Callback<T>.OnRunCallback`.
- **InControl:**
  - `XInputDeviceManager.Update`, `StopWorker` and `Destroy`;
  - `GamePad.GetState`;
  - `RingBuffer<T>.Dequeue`;
  - `NativeInputDeviceManager.Update`;
  - `UnityInputDevice.ReadRawButtonState` and `ReadRawAnalogValue`;
  - `UnityInputDeviceManager.DetectJoystickDevice`;
  - `TouchManager.UpdateScreenSize`;
  - `SingletonMonoBehavior<T>.FindInstances`;
  - `EightBitdoSN30ProWindowsNativeProfile.Define`.

Almost all of them use an int64 stack slot as an object reference. The rest cast a struct to a different-sized struct, or shift a pointer. They are listed, by full signature, in `tools/recovered/gate.txt`.

How the gate decides:

- `cpp_errors.py` keeps the whole generated symbol `<Type>_<Method>_m<hash>`.
- A non-generic method resolves by its position in IL2CPP's `<Assembly>_CodeGen.c` method-pointer table: index i is the linked assembly's method with RID i + 1.
- A generic method's code (`_gshared`, or one value-type instantiation) resolves by name among the game assemblies' generic methods, and only if exactly one matches.
- An error outside any method, a symbol in no table, or an ambiguous match stops the build. So does a resolved method that `gate.txt` doesn't name; the build prints the line to add.
- `Gate.cs` then gates by exact managed name. A name that matches no method, or several, is an error.
- Earlier, gating matched only the short name `<Type>_<Method>`, so it gated every overload (`AddDeviceManager`'s two, `CreateInstanceOfType`'s two). It no longer does.

### Which gaps T2D reaches on PC

These are on paths the game runs, so on PC they matter where they didn't for the port:

- **Every frame once Steam is up:** `CallbackDispatcher.RunFrame` (gated), through `SteamAPI.RunCallbacks` in `SteamManager.Update`. Steam callbacks (the overlay pause, stats) never arrive.
- **The high-score table with Steam (`STEAM_BUILD` is true on PC):**
  - `HighscoreTable.draw`'s 7 leaderboard-row markers;
  - `SteamManager.FindLeaderboard`, `UploadScore`, `DownloadTop10` and `DownloadJustMe`. The last two are gated.
- **Start-up, every run:** InControl's set-up path, on which the recovered build now stops (below). The keyboard provider's table is repaired.
- **Every frame, depending on the devices:**
  - `UnityInputDevice.ReadRaw*` (gated), the Unity-joystick path;
  - `XInputDeviceManager.Update` and `GamePad.GetState` (gated), the XInput path;
  - `NativeInputDeviceManager.Update` (gated), InControl's native path.

Off the game's paths, as the port found: `SaveStats.saveStats` (119 markers, the Xbox and UWP writers), `Runtime.eq`'s Decimal path (9), and `UnityMain.dlcSteamFound` (1, never called).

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

  The counting thunk now passes its register save area to the C side, so the trace reads the Win64 argument registers and stack slots. `RADICAL_ICALL_TRACE_FRAMES=a-b` limits the trace to a range of frames. `RADICAL_ICALL_TRACE_MODE=hash` writes one line per frame with the number of calls and a hash, for long runs.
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
- **Helpers.** `tools/recovered/disasm.py` (capstone) reads the user's `GameAssembly.dll` at an address. `ILDump.exe` prints a method's recovered IL, or a struct's layout and marshaling (`type:<name>`), to the console.

## Divergences found

Only frames -1 and 0 can be compared on this PC (see the blocker). Results from `compare.py run --name f0 --frames 60`:

| # | Where | What | Class | Status |
| --- | --- | --- | --- | --- |
| 1 | Start-up: InControl's `InputManager` initializer | `InputDevice`'s constructor hits `__frame()`, the lost stack address of an inlined `Guid.NewGuid()`, so every InControl type fails to initialize | Rewind gap | Rule |
| 2 | `SteamManager` initializer | the local typed `OrdinalCaseSensitiveComparer` that `StringComparer.Ordinal` is stored into doesn't compile, so the whole class is unusable and the game never starts | Rewind error (issue 24's shape) | Narrow-store pass |
| 3 | `SteamManager.Awake`, `OnEnable` | P/Invokes lost (`RestartAppIfNecessary`, `BIsSubscribedApp`, `SetWarningMessageHook`), inlined delegates and typeofs | Rewind gaps | Rules, typeof and delegate passes |
| 4 | `SteamAPI.InitEx`, `UTF8StringHandle`, `PtrToStringUTF8` | `Marshal.AllocHGlobal` and `FreeHGlobal` compiled to kernel32 imports (`GlobalAlloc`, `GlobalFree`; Rewind prints their import-name RVAs), the lost `SteamInternal_SteamAPI_Init` P/Invoke, `ReadByte` and `Copy` inlined | Rewind gaps | Rules |
| 5 | `Packsize.Test` in `SteamManager.Awake` | The recovered build logs "Packsize Test returned false". `RemoteStorageEnumerateUserSubscribedFilesResult_t` lost `[MarshalAs(ByValArray, SizeConst = 50)]` on two fields: IL2CPP keeps no FieldMarshal in its metadata, so `Marshal.SizeOf` falls short of the 616 Packsize.Test expects. Every Steam callback struct with a fixed array or a `ByValTStr` is marshaled wrong the same way | Rewind error (metadata loss) | Rule for this struct. The general fix, from the metadata's native sizes, belongs in Rewind |
| 6 | `InputDeviceProfile.CreateInstanceOfType(string)` | IL2CPP compiles `Type.GetType(string)` into `il2cpp_codegen_get_type`, and Rewind recovered that as a call to the method itself. Silent, no marker | Rewind error | Rule |
| 7 | `InputDeviceProfile.Define`, `IsHidden` | `this.GetType()` recovered as a virtual `RuntimeFieldInfo.GetParentType(bool)` on an undefined value | Rewind error | Pass |
| 8 | InControl device managers | `List<T>.Add` shared code (0x180066270) not identified | Rewind gap | Rules |
| 9 | **Open**: `NativeInputDeviceManager`'s constructor | `__store4(__frame(), 0)`: the stack-built `NativeInputOptions` struct for the `Native.Init` P/Invoke | Rewind gap | Next |

Where the comparison stands:

- The shipped build makes 453 icalls at start-up. The recovered build matches the first 18 (InControl reading `Application.unityVersion` in `SetupInternal`), then stops at #9. Its InControl set-up throws, and it makes no InControl calls after that.
- Both builds then log `SteamAPI_Init() failed` and quit in frame 0.
- The frame-0 draw commands match up to `Graphics.Internal_GetMaxDrawMeshInstanceCount`: the shipped build reaches `Graphics`' static constructor through InControl's code first.
- Progress lines and both screenshots (frames 0 and 59) are identical.
- No engine or nondeterminism divergence has shown up yet.

## Pointer size: x86

`build.py --arch x86` builds as it stands: link, il2cpp and package give `work/recovered-build/x86/GameAssembly.dll` (21.5 MB), and the C++ compiler raises no error beyond the x64 gate list. It isn't run: `radical.exe` is an x64 host, and its icall thunks are Win64 code.

What to expect on 32-bit:

- Rewind's int64-for-native-int artifacts compile on x86, because IL2CPP's C++ widens `intptr_t`. The repaired IL has 3,913 `conv.i8`/`conv.u8` in Assembly-CSharp. It also has 36 `GetCachedPtr()` results compared with `ldc.i8 0`.
- One x64 image address is still baked in as `ldc.i8`, in InControl. The delegate pass removed SteamManager's.
- Struct offsets and sizes that Rewind computed for x64 (`__store8(t + 40L)` and similar in marker text) would be wrong on x86, but the repairs here compile them only where the rule binds a field.

These need a 32-bit host or the Vita to test.

## Next steps

1. **Restore Steam** (see the blocker), then run `compare.py` on the title screen, `t2d-level1-pause.txt` and `run_levels.py`'s levels. `run_levels.py` will need `--game-assembly` and `--il2cpp-data` passed through.
2. **InControl's start-up path:**
   - `NativeInputDeviceManager`'s constructor (`Native.Init` with its options struct);
   - then `Update` and the device detection;
   - then the XInput and Unity-joystick managers.

   Re-run `compare.py` after each fix: the first divergence moves forward.
3. **Steamworks.** Most remaining Steamworks gaps are one shape, `__call_indirect(__pinvoke(), CSteamAPIContext.GetSteamX(), ...)` inside `SteamX.Foo`, which is `NativeMethods.ISteamX_Foo(...)`. A pass keyed on Steamworks.NET's naming would clear them. `CallbackDispatcher.RunFrame` needs a rule.
4. **Rewind issues to file:**
   - FieldMarshal recovery from the metadata's native sizes;
   - `il2cpp_codegen_get_type` as `Type.GetType`;
   - `this.GetType()`;
   - inlined delegate construction;
   - `List<T>.Add` and `AsReadOnly` shared code;
   - `typeof`;
   - kernel32 import calls as `Marshal` methods.
5. **For the Vita**, this pipeline is the template: the same `repair` output, linked for the Vita's IL2CPP target and compiled with vitasdk GCC. What blocks T2D's code there:
   - InControl and Steamworks as Rewind leaves them. The Vita plan runs InControl "as shipped", and that needs the repairs above.
   - Steam calls the Vita can't make. They need the port's offline-store approach or stubs.
   - The x64 artifacts listed above.
   - libil2cpp on vitasdk itself (PR #9).
