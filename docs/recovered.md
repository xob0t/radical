# T2D's code from recovered IL, on PC

The Vita can't run T2D's shipped x64 `GameAssembly.dll`, so the Vita build must compile the game's code from IL that Rewind recovers from that binary. The plan's verification step (`docs/plan.md`, "Managed code") builds the same recovered IL for Windows, runs it under Radical with the user's own game data, and compares it with the shipped binary on the same input. Recovery bugs then show up on PC. This page covers the pipeline, the gaps, what the comparison found, and what's left for the Vita.

Measured on 2026-11-29 from main at e5ffd81; the Steam removal (below) on 2026-11-30 from main at 3054922; InControl's replacement (below) on 2026-11-30 from main at acc9d44. T2D is Steam build 24040403 (Unity 6000.0.60f1). Rewind is the T2D port's fork at 39afe89 with its 6000.0.60f1 signature library.

## Steam

The recovered builds don't use Steam. On every target, PC and the Vita, the repair stage's platform pass (below) takes every Steamworks call out of the game's code. The game then starts without Steam and never loads `steam_api64.dll`, and Steamworks.dll isn't built. The shipped `GameAssembly.dll` still calls the real Steam, and serves only as the reference.

Owning the game is still required:
- `build.py`'s recover stage refuses to read the game unless two checks pass:
  - The game's installed `Plugins/x86_64/steam_api64.dll` must pass `radical.exe --check-steam-api`, which uses WinVerifyTrust and needs the signer O=Valve Corp. Only exit 0 together with radical.exe's own pass line (`<file>: valid, signed by O=Valve Corp.`) counts. Any other output, a timeout (60 s) or a launch error is a refusal.
  - `GameAssembly.dll` and `global-metadata.dat` must be Steam build 24040403's, by SHA-256, the pair the T2D port's `doctor.py` uses.
  - Rewind then gets exactly those two files (`decompile <GameAssembly.dll> --metadata <global-metadata.dat>`), never the folder. Given a folder, Rewind searches it: the binary by ABI rank and then path length, the metadata by shortest path (`GameInput.FromDirectory`), so a stale copy elsewhere in the install could be read instead. The stage also checks Rewind's `binary:` and `metadata:` log lines name the checked files.
- `radical.exe` checks the installed DLL itself before it loads anything (AGENTS.md).
- Neither check can be switched off.

### Runs on this PC (2026-11-30)

Valve's `steam_api64.dll` is back in the game folder: its Authenticode status is `Valid`, the signer is Valve Corp., and `radical.exe --check-steam-api` passes it. On 2026-11-29 it had been replaced by the RUNE Steam emulator. That copy is still in the folder under another name with its `steam_emu.ini`, and nothing loads either. With that DLL in place, and with InControl's replacement (see "InControl"):

- `build.py` with no options, straight from the game, passes the ownership check ("Steam build 24040403, with Valve's steam_api64.dll"). Rewind reads exactly the checked `GameAssembly.dll` and `global-metadata.dat`, as its log says. It writes Assembly-CSharp and InControl byte-identical to the port's `work/recover/assemblies`, with the same gap counts. The repair stage builds the replacement InControl, and all 91 of Assembly-CSharp's member references into InControl bind to it. One il2cpp pass compiles everything, and nothing is gated.
- **The recovered x64 build plays.** It runs under Radical with `RADICAL_WINDOW=hidden RADICAL_AUDIO=null RADICAL_FIXED_DT=1`, no `--plugins`, and every run below exits 0 with no managed exception and no icall stub:
  - The title, 600 frames: the intro draws at frames 60, 300 and 599. Before, every shot was black and every frame threw.
  - `t2d-level1-pause.txt`, 3,100 frames: Select Mode, Difficulty, the opening, Desert Town (walking, shooting with Z, jumping), then the pause menu, with Down moving in it.
  - `run_levels.py make-save` and then `run --play-frames 14400`, both with `--game-assembly ... --il2cpp-data ...`: **all 19 levels** go through the game's own menus (Options, Cheat Menu, Level Training) and play 14,400 frames each. Exceptions, stubs and warnings are 0 in every level. The scripts get as far as `docs/coverage.md` says for the shipped build: the roof's "Jump down" in Desert Town, the Corral's door in the Biker Bar, the helicopter in the Freeway Chase, the laser room in Future War 3. Mesh, Texture2D, RenderTexture and Material counts are those of the shipped build's earlier runs (154,078 / 13 / 4 / 4 in the Biker Bar for both). Frame work p50 is 0.23 to 0.55 ms against about 1.6 ms in `docs/coverage.md`, which may or may not be the absent native InControl and XInput work: the two weren't measured in the same session.
  - `save_test.py --game-assembly ... --il2cpp-data ...`: PASS. Run A rebinds Melee from V to K in Options → Controls, lowers the music and starts a story. The settings then hold `controllerKeyboard` in InControl's own format (13 actions, 15 bindings, Melee = K alone). Run B loads both files unchanged, draws the slider where A left it, and shows K for Melee in the Controls menu.
- The options menu lists the game's own **Achievements**, and the **high-score table is local** (Arcade Mode and Infinite Mode, the game's default entries, no "- STEAM" mode). Both follow from `STEAM_BUILD` false.
- Because of that extra Achievements item, the Options menu has one item more than the shipped Steam build's before Language, the Cheat Menu and Back. `run_levels.py` and `save_test.py` press Down once more for the recovered build (`--game-assembly`). Without that, the first level pass went into the language menu and played in French with no cheats.
- The Options and pause menus used to draw their items over the title and over each other. That was a recovery bug, divergence 10 below: Rewind lost `_top + 16` on two of the three paths of `MainMenu.addFullScreenOption`'s inlined `String.Equals`. With the rule `MainMenuAddFullScreenOption` (`tools/recovered/rules/MainMenu.cs`) both menus lay their rows out one under the other.

The shipped build still needs Steam's client connection. Run again on 2026-11-30 with the Steam client running, it still stops in `UnityMain.Start` (SteamManager made, `m_bInitialized` false), so `Main.main()` never runs. `--ignore-quit` isn't used to get past it (AGENTS.md). So the comparison above is against `docs/coverage.md`'s level runs of the shipped build from 2026-11-29, not a new run.

## Pipeline

`tools/recovered/build.py` runs the stages below. Everything it writes goes under `work/`. It reads the T2D port (MIT) and Unity's extracted files in place and copies none of them into the repo.

| Stage | What it does |
| --- | --- |
| `recover` | First the ownership check (see "Steam"): no Valve-signed `steam_api64.dll`, or a different game build, and the stage stops before Rewind reads anything. Then Rewind on the two checked files (`rewind.exe decompile <game>/GameAssembly.dll --metadata <data>/il2cpp_data/Metadata/global-metadata.dat -o work/recovered/rewind --no-source --signatures <port's 60f1 library>`). With `--rewind-output <dir>` it copies an existing output instead and doesn't read the game. That folder may not be in the game install. Only Assembly-CSharp, InControl and the assemblies they reference, transitively (`RecoveredRepairs closure`), are copied, 15 of the port's 44, each resolved inside the folder. The port's `work/recover/assemblies` is that output, made from the same game files, Rewind build and library (`t2d-recover.txt` stamps it). |
| `repair` | The port's repair engine (`Engine`, `Edit`, `IL`, `Support`, `Expr`, `KnownBits`, `Patterns`) and all of its rules, plus this repo's rules (`tools/recovered/rules`), the platform pass and the shape passes (`tools/recovered/repairs`). They are compiled with the .NET Framework's csc against Cecil 0.10.0-beta6, as the port does. Our driver (`RecoveredRepairs.cs`) runs the engine on Rewind's IL as Rewind wrote it. On Assembly-CSharp it then runs the platform pass, which takes Steamworks out (below). It reads the written assembly back, and that assembly must name Steamworks nowhere. It doesn't run the port's 2018.2 retargeting or its fold-back passes: Radical keeps Unity 6's engine and class libraries. Steamworks isn't repaired or built. InControl isn't repaired either: the stage compiles the replacement (`tools/recovered/incontrol`, see "InControl") into `il/InControl.dll` in its place, then checks that every reference Assembly-CSharp makes into InControl binds to it (`RecoveredRepairs bind`, `bind-InControl.log`). `--incontrol recovered` repairs Rewind's InControl instead, as before. Output: `work/recovered/il`, plus the gap lists. |
| `link` | UnityLinker 6000.0.60f1 on Assembly-CSharp and InControl as root assemblies. Steamworks.dll is neither a root nor on the search path, so a reference left to it would stop the link. It links against the IL2CPP Windows player's own engine modules (`Variations/il2cpp/Managed`) and `unityaot-win32`, with `--rule-set=Minimal --core-action=link`. Rewind's own mscorlib and engine modules are not used. It keeps 41 assemblies: the set the game ships minus `UnityEngine.dll`, `__Generated.dll` and `Steamworks.dll`. |
| `il2cpp` | `il2cpp.exe --convert-to-cpp --compile-cpp`, WindowsDesktop x64 or x86, with null checks and array bounds checks on and incremental GC at 3 ms (T2D's settings). It compiles with the installed MSVC 14.44 (VS 2022 Build Tools) through IL2CPP's own Bee build. Release configuration by default, `--config Master` for ReleasePlus (T2D's). If the C++ compiler rejects a method, the stage resolves each error to exactly one managed method (`cpp_errors.py`, below) and gates it, but only if the checked-in `tools/recovered/gate.txt` names it. Then it runs repair, link and il2cpp again. |
| `package` | `work/recovered-build/<arch>`: `GameAssembly.dll`, the PDB, `baselib.dll` (the player's, byte-identical to the game's), `Data/il2cpp_data/{Metadata,Resources}`, `build-info.json` (hashes, gap counts) and `radical-manifest.txt`. The manifest holds the SHA-256 of the DLL and of its `global-metadata.dat`, and `radical.exe` checks both before loading the DLL. |

A clean x64 run takes about 6 minutes: about 1 minute to repair and link, and 2 minutes for each of the two il2cpp passes, since the C++ object cache makes the second pass cheaper.

Toolchain choices:
- **MSVC through IL2CPP's Bee**, not MinGW or clang. libil2cpp's Windows build is Bee's, and Bee drives MSVC. The game itself was built with 14.50, which the port has in `tools/external/msvc-14.50`; for behaviour the installed 14.44 is close enough. `build_sigtest.py`'s `replay_msvc.py` can relink with 14.50 if a byte-level match is ever needed.
- **Release, not Master.** It's faster to iterate. Master adds LTCG. Neither was compared for behaviour.
- Bee runs each compile through `cmd /c`, and this machine's AutoRun calls doskey. So il2cpp runs in a folder with a no-op `doskey.cmd`, and `NoDefaultCurrentDirectoryInExePath` is dropped, as the port's `build_sigtest.py` does.

`--incontrol replacement|recovered` (default `replacement`) picks the InControl, and `build-info.json` records which. Each stage from `repair` on writes the mode next to its output (`incontrol-mode.txt` in `il`, in `<arch>-<config>` beside `linked`, and in `il2cpp`). Each later stage refuses an input built with the other mode, or with no stamp, so `build.py package` on its own can't relabel a legacy build as the replacement.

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

| Assembly | Rewind | After the port's rules and patterns | Before the Steam removal, markers + gated | After it, markers + gated | Now |
| --- | ---: | ---: | ---: | ---: | ---: |
| Assembly-CSharp | 163 methods, 1,050 markers | 10 methods, 163 markers | 4 + 2 | 3 (135 markers) + 0 | 3 (135 markers) + 0 |
| InControl | 183 methods, 933 markers | 112 methods, 836 markers (patterns only) | 87 (638 markers) + 12 | 87 (638 markers) + 12 | replaced; 87 + 12 with `--incontrol recovered` |
| Steamworks | 52 methods, 224 markers | 52 methods, 224 markers | 44 (137 markers) + 2 | not built | not built |

The port's rules apply to this Rewind output unchanged: 71 rules, 429 sites, no drift errors. With this repo's `MainMenu.cs` rule the Assembly-CSharp run is 72 rules and 431 sites. The count was 434 before this repo's two Steam rules were retired. Its family patterns finish 86 methods in Assembly-CSharp and 71 in InControl. The port never repaired InControl or Steamworks, because its Vita build replaces both, and Rewind leaves both full of gaps.

In Assembly-CSharp the platform pass took `SteamManager.DownloadTop10` and `DownloadJustMe` off the gate, because they are stubs now. It also removed `UnityMain.dlcSteamFound`'s one marker. Three methods still have markers: `SaveStats.saveStats` (119), `Runtime.eq` (9) and `HighscoreTable.draw` (7). All seven of `draw`'s markers sit in its leaderboard branch, which runs only with `STEAM_BUILD`.

What this repo adds:

- **The platform pass** (`tools/recovered/repairs/Platform.cs`, adapted from the port's `PlatformRules.cs` and `PlatformPasses.cs`; see "The platform pass" below).
- **Shape passes** (`tools/recovered/repairs`, naming no game method; each logs every site):
  - `StructBits.cs`: an 8-byte two-field struct shifted and narrowed as an integer becomes reads of its two fields. 8 sites.
  - `Typing.cs`:
    - an inlined `typeof(T)` (`InternalBoxEnum(typeof(T), …) + 32`, then `GetType()`) becomes `ldtoken T; Type.GetTypeFromHandle`. 19 sites, all in InControl. There were 25 before the Steam removal took out SteamManager's code and Steamworks.
    - an inlined `this.GetType()`, which Rewind recovers as a `RuntimeFieldInfo::GetParentType` callvirt. 2 sites.
    - the cast that a narrower-typed local needs (Rewind issue 24's shape). 1 site.
  - `Delegates.cs`: an inlined `new D(target, method)`, written as stores to `Delegate`'s fields (with x64 addresses in `extra_arg`), becomes `newobj D(target, ldftn)`. 5 sites before the Steam removal, all in `SteamManager.OnEnable`, which is now a stub, so the pass finds none in this game.
  - `ArrayStores.cs`: `__ArraySetAt(arr, i, __frame())` after a struct is built into a local becomes `stelem`. 97 sites, in InControl's key table.
  - `Gate.cs`: the compile gate.
- **Rules** (`tools/recovered/rules`, in the port's style, pinned by hash, written from the native code read with `tools/recovered/disasm.py`). The Steam rules are retired. `SteamManager.cs` covered `Awake` and `OnEnable`. `Steamworks.cs` covered `InitEx`, `UTF8StringHandle`, `PtrToStringUTF8` and the `ByValArray(50)` marshaling that `Packsize.Test` checks. They existed only to make the real Steam work, and now the platform pass stubs those methods or leaves them out of the build. Git history keeps them.
  - `MainMenu.cs`: `MainMenu.addFullScreenOption`, a silent error (divergence 10). The native code (0x1804E7BF0) does `add ebx, 0x10` on all three exits of the inlined `String.Equals` of the display state against `StageDisplayState.NORMAL`: the same object (0x1804E7DB0), a null or a length mismatch (0x1804E7DA4), and the characters compared (0x1804E7D67). Rewind kept only the last. On the other two the row's y and the return value stayed 0, and `MainMenu.showOptions` and `Game.pause` placed every row after it from 0. The rule moves the store before the compare. A scan of all 31 `String.Equals` sites in the repaired Assembly-CSharp (an inlined `String.Equals` or `op_Equality` whose fast paths skip code between the slow path's flag store and the flag's test) finds no other one, so this is a rule rather than a shape pass. The port has no rule for this method.
  - `InControl.cs`:
    - `InputDevice` ctor: `Guid.NewGuid()`.
    - `InputManager.SetupInternal`: `AsReadOnly()` twice.
    - `AddDeviceManager`, both overloads.
    - `UnityMouseProvider.Update`: an inlined `Array.Copy`.
    - `InputDeviceProfile.CreateInstanceOfType(string)`: a silent wrong callee.
    - the device managers: six `List<T>.Add` calls.

### InControl

The recovered build doesn't use Rewind's InControl. It links a replacement: `tools/recovered/incontrol` (`InControl.cs`, `Pad.cs`, `Keys.cs`), adapted from the T2D port's `tools/downgrade/compat` (MIT, credited in the files and in `THIRD_PARTY_NOTICES`), which its Vita build runs on the console. It is the subset of InControl the game uses, written over Unity's legacy Input:
- `InputManager`'s set-up, update and device events;
- `PlayerActionSet` and `PlayerAction` with InControl's dead zones, thresholds and `WasPressed`/`WasReleased` ticks;
- device and key bindings, rebinding (`ListenForBindingReplacing` with `BindingListenOptions` and the game's callbacks);
- binding names (InControl's control and key names, which the game turns into glyphs), device styles;
- `Save` and `Load`.

The port's version is renamed `T2DCompat.InControl_<Name>` and reached through a rewriter. Here the types keep InControl's own namespace, names and signatures and are built as an assembly named `InControl`, so Assembly-CSharp binds to them as Rewind wrote it, with no rewriting. `RecoveredRepairs bind` (`tools/recovered/repairs/Bind.cs`) checks that during the build: each of the 19 types and 91 members Assembly-CSharp references must resolve by name and full signature, and each override must have a virtual to override. The game reads and writes some of InControl's fields itself, inlined by IL2CPP (`OneAxisInputControl.thisState`, `lastState`, `enabled`, `ownerEnabled`, `lowerDeadZone`, `stateThreshold`), so those are public fields of the same names and types.

Changes from the port's version:
- **Saved bindings use InControl's own format**: base64 of "BIND", version 2, and each action's name and bindings, read from Rewind's IL of `PlayerActionSet.SaveData`/`LoadData`, `PlayerAction.Save`/`Load`, `KeyCombo` and each binding source's `Save`/`Load`. The port wrote its own text format, so the controller strings in a PC save (`SettingsBlob.controllerKeyboard`, `controllerXB1`, ...) were lost there. Here they load, and a save the recovered build writes loads in the shipped one. Mouse and unknown-device bindings in a save are read, kept and written back, but read no value.
- A device binding's `Name` is the control's name on the device the action reads, or the control type's name ("Action1") with no device, as in InControl's `DeviceBindingSource`. The game maps both to glyphs.
- The PS Vita layout is chosen when joystick 1 is "PS Vita", as Radical's Vita names it, or when the platform is PSP2. Radical answers `WindowsPlayer` on every target, and Unity 6 has no PSP2. Radical publishes the pads there at start-up before the scene's first Awake (`input::init`), so `UnityMain.OnEnable`, which sets InControl up and adds the default bindings, already sees "PS Vita". `Pad.Vita` keeps its answer only once joystick 1 has a name. An empty list gives "not the PS Vita" for now and is asked again, so it can't fix the PC layout for good. An input script names a pad at start-up with `frame -1 connect joystick1 "PS Vita"`.
- Each PC trigger reads its own axis, 8 or 9. T2D's InputManager names axes 0 to 7 per pad, so on the shared axis 2 the triggers cancel: LT and RT held together read 0, and a full LT stops Aim as RT rises. Radical answers `joystick <n> analog <a>` from the device when the InputManager doesn't name it (`input::get_axis`; Unity throws there). The shared axis is read only when axes 8 and 9 can't be.
- As in InControl, the active device is the one whose controls had input (`HasInput`: any value after the dead zone) latest. On equal ticks the active one stays. Before any input the first pad is active, as in the port.
- One `InputDevice` per pad slot. A pad that comes back is attached again as the same object, as InControl's XInput manager does, because the game finds a player by its device (`UnityMain.FindPlayerUsingJoystick`). A detached device's controls are cleared, so nothing stays held.
- Rebinding follows InControl's listeners. Each one waits until nothing is held, then for a press, then for its release, and only then calls `OnBindingFound`. Keys go through InControl's `KeyCombo.Detect`; T2D sets `IncludeModifiersAsFirstClassKeys`, so a modifier binds alone. `OnBindingEnded` runs at the action's next update, so a callback that listens again still gets it.
- `Load` reads the whole saved string before it changes any action. It refuses a key combination outside 0 to 8 keys, and an action or binding count below 0 or larger than the bytes left could hold, and then keeps the default bindings. Before, a `BIND` v2 string with `includeSize` -1 loaded and then threw `OverflowException` when the controls menu read the binding's name. `tools/recovered/tests/test_incontrol.py` has the fixtures.
- The pad log is `RADICAL_INCONTROL_LOG=1`.

Why the replacement and not repairs:
- Rewind's InControl still had 87 methods with markers and 12 that don't compile. They sit on the paths the game runs: `PlayerAction.AddDefaultBinding`, `AddBinding`, `ReplaceBinding`, `ResetBindings`, `InputManager.UpdateActiveDevice` and `AttachDevice`, `SingletonMonoBehavior<T>`, `RingBuffer<T>`, and every device manager (native, XInput, Unity joystick) with their profiles' `Define` methods. Gap 9 was only the first.
- The shipped build's native path needs `InControlNative.dll`. Radical doesn't implement it: under Radical, the shipped build loads the game's own DLL from its plugins folder. The Vita has no such DLL, so InControl there would need the Unity-joystick manager, whose methods are among the gated ones.
- Radical's PC pads are XInput pads, which it reports in the layout of Unity's Windows player and names "Controller (Xbox One For Windows)", the layout `Pad.cs` reads. The Vita's pad is joystick 1 in the PSP2 layout, the other layout `Pad.cs` reads. The replacement is proven on the console.

What is lost on PC against the shipped InControl:
- non-XInput pads through InControl's native HID path (a DualShock over USB with its PlayStation glyphs, for example). Radical doesn't read such pads anyway;
- per-pad profiles: every PC pad is an Xbox One pad;
- vibration and light colour, which do nothing;
- mouse and touch bindings, which the game doesn't use.

`--incontrol recovered` still builds the repaired Rewind InControl, with the rules in `tools/recovered/rules/InControl.cs` and the gate list's 12 InControl entries, for work on it.

### The platform pass

`tools/recovered/repairs/Platform.cs` runs on Assembly-CSharp after the port's engine, whose rule hashes see Rewind's IL, and before the shape passes. Its rules are data written in the game's own names, as in the port. Each rule must match as written, or the pass fails and writes nothing. These all fail it:
- a rule that matches nothing (`NO MATCH`);
- a named stub whose full signature isn't exactly one method of its type (an overload is left alone);
- a run of instructions found 0 times or more than once;
- a sequence whose branch goes the other way: from the constant, the code that follows must reach the rule's continuation, and must not reach it with the opposite value;
- a call found a different number of times than expected;
- a branch into a replaced run;
- a bad stack in a changed method (the port's `StackCheck`).

So a different release of the game stops the build instead of building wrong.

| Kind | Target | Becomes | Sites |
| --- | --- | --- | ---: |
| Stub (defaults) | `SteamManager`: every method of it and of its 4 closures, but not its constructors | `Awake` never calls `SteamAPI.InitEx` or `RestartAppIfNecessary` and never quits. `Update`, `OnEnable`, `OnDestroy` and the leaderboard methods return defaults. `getInstance()` returns null | 21 |
| | `System.Void Utils::setSteamDeck()`, `System.Boolean UnityMain::dlcSteamFound(System.Int32)` (no callers), by full signature | defaults | 2 |
| Sequence | `UnityMain.Start`: `SteamManager.getInstance().m_bInitialized`, followed by `ldc.i4.0; ceq; brtrue` | `true`: `Main.main()` runs without waiting for Steam, and no SteamManager is made. The pass checks that true falls through to `call Main::main()` and false branches past it | 1 |
| | `Utils.initUtils`: `STEAM_BUILD = true` | `false` | 1 |
| | `Utils.initUtils`: `STEAM_DECK = ISteamUtils.IsSteamRunningOnSteamDeck()` (inlined) | `false` | 1 |
| Default | `SteamUserStats.SetAchievement` and `StoreStats` (`Achievements.unlock`, `Platform.awardTrophy`, `mapTrophiesAndAward`) | arguments popped, `false` | 3 + 3 |
| | `SteamUserStats.SetStat` (`Game.storyModeCompleted`, `Platform.sendEventTotalKills`, `sendEventCompleteGame`) | arguments popped, `false` | 5 |
| Forward | `Utils.systemLanguageSteam` | `Utils.systemLanguageStandalone()` (`Application.systemLanguage`), which it fell back to without Steam. Radical's `Application.systemLanguage` is the user's: on PC their UI language (`GetUserDefaultUILanguage`), on the Vita the system language (`sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG)`), mapped to Unity's `SystemLanguage` (`runtime/core/language.cpp`, tested by `radical_language_test`). It used to be English always | 1 |
| Constructor store | `SteamManager`'s static constructor: `_pendingFinds`, `_pendingUploads`, `_pendingDownloads` (`List<CallResult<T>>`) | not set | 3 |
| Prune | what still names Steamworks and nothing uses: 7 SteamManager fields, `LeaderboardState.Handle`, the 4 closures' `cr` fields and `b__0` callbacks, `OnGameOverlayActivated`, `OnUserStatsReceived`, the `MonoPInvokeCallback(typeof(SteamAPIWarningMessageHook_t))` on `SteamAPIDebugTextHook`, and the stubbed bodies' unused locals, which become `object` | removed | 19, plus locals |

After the pass, nothing in the module may name the Steamworks assembly: no instruction operand, signature, field, local, attribute or type reference. Attribute arguments are searched at any depth: a `typeof`, a `Type[]` or `object[]`, and a value boxed in an `object` parameter. The pass drops the assembly reference. The driver checks again on the assembly it wrote, because Cecil keeps a read module's type reference table until it writes. `RecoveredRepairs refs <dll> Steamworks` (`SteamRefs.cs`, adapted from the port's `Inventory.cs`) counts the references:

| Assembly-CSharp | Steamworks members | Instruction sites | Methods | Other references (fields, locals, signatures, attributes, type refs) |
| --- | ---: | ---: | ---: | ---: |
| Rewind's output | 109 | 173 | 25 | 87 |
| After the port's engine | 109 | 173 | 25 | 58, not counting the type reference table |
| After the platform pass, as written | 0 | 0 | 0 | 0 |

The port's inventory counts 75 members at 123 sites in 23 methods, because it matches only a member's declaring type. This count also includes every operand whose signature names a Steamworks type anywhere, such as `List<CallResult<T>>::Add` and the `ldftn` of a closure that takes a Steamworks parameter.

With the pass, the linked set holds no Steamworks.dll. The built `GameAssembly.dll`, its `global-metadata.dat` and the generated C++ hold no `steam_api` or `Steamworks` string. The DLL imports only system DLLs and `baselib.dll`.

`STEAM_BUILD` is false. The port made the same choice, and it gives the game's plain PC build:
- `HighscoreTable` shows the local scores. With `true` it would ask SteamManager for leaderboards that never answer. The "- STEAM" mode and `leaderboardRange` are reachable only with `STEAM_BUILD` or `EPIC_BUILD`, and so are `draw`'s seven leaderboard markers.
- `MainMenu.showOptions` lists the game's own achievements. It hides them when `CONSOLE_BUILD`, `STEAM_BUILD` or `EPIC_BUILD` is set.
- `Achievements.unlock` records the achievement in the save, as before, and shows the game's own banner and sound. On Steam it leaves that to Steam's overlay.

`STEAM_DECK` is false, so there are no Steam Deck glyphs. The other switches keep the game's own logic: the console ones (from `Application.platform`), `FULL_SCREEN`, `NO_EXIT`, `VIBRATION_BUILD` and `CIRCLE_ENTER`. `Utils.setSteamBuild`, which sets `STEAM_BUILD = true`, has no caller and is left alone.

Unlike the port, the pass doesn't stub `EpicManager`, `GalaxyManager`, `PlayerPrefsX` or the console DLC loaders. They don't touch Steam, and nothing calls them. It doesn't need the port's `Achievements.unlock` cut either: after the port's repairs, `StoreStats` there is a plain call, which the Default rule covers.

### The compile gate

With InControl's replacement the default build gates nothing: all 12 entries are InControl's, and apply only with `--incontrol recovered`. The gate holds 12 methods. Four left it with the Steam removal: `SteamManager.DownloadTop10`, `SteamManager.DownloadJustMe`, `CallbackDispatcher.RunFrame` and `Callback<T>.OnRunCallback`. The 12 are these:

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

With InControl replaced, none. With `--incontrol recovered`:
- **Start-up, every run:** InControl's set-up path, on which that build stops (gap 9). The keyboard provider's table is repaired.
- **Every frame, depending on the devices:**
  - `UnityInputDevice.ReadRaw*` (gated), the Unity-joystick path;
  - `XInputDeviceManager.Update` and `GamePad.GetState` (gated), the XInput path;
  - `NativeInputDeviceManager.Update` (gated), InControl's native path.

Off the game's paths, as the port found: `SaveStats.saveStats` (119 markers, the Xbox and UWP writers) and `Runtime.eq`'s Decimal path (9). Since the Steam removal, `HighscoreTable.draw`'s leaderboard branch (7) is off them too.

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

Only frames -1 and 0 were compared, through a `--plugins` folder before that was ruled out; the shipped build still needs Steam's client connection (see "Runs on this PC"). Results from `compare.py run --name f0 --frames 60`:

| # | Where | What | Class | Status |
| --- | --- | --- | --- | --- |
| 1 | Start-up: InControl's `InputManager` initializer | `InputDevice`'s constructor hits `__frame()`, the lost stack address of an inlined `Guid.NewGuid()`, so every InControl type fails to initialize | Rewind gap | Rule |
| 2 | `SteamManager` initializer | the local typed `OrdinalCaseSensitiveComparer` that `StringComparer.Ordinal` is stored into doesn't compile, so the whole class is unusable and the game never starts | Rewind error (issue 24's shape) | Narrow-store pass |
| 3 | `SteamManager.Awake`, `OnEnable` | P/Invokes lost (`RestartAppIfNecessary`, `BIsSubscribedApp`, `SetWarningMessageHook`), inlined delegates and typeofs | Rewind gaps | Was rules, typeof and delegate passes; now a stub (platform pass) |
| 4 | `SteamAPI.InitEx`, `UTF8StringHandle`, `PtrToStringUTF8` | `Marshal.AllocHGlobal` and `FreeHGlobal` compiled to kernel32 imports (`GlobalAlloc`, `GlobalFree`; Rewind prints their import-name RVAs), the lost `SteamInternal_SteamAPI_Init` P/Invoke, `ReadByte` and `Copy` inlined | Rewind gaps | Was rules; Steamworks isn't built now |
| 5 | `Packsize.Test` in `SteamManager.Awake` | The recovered build logs "Packsize Test returned false". `RemoteStorageEnumerateUserSubscribedFilesResult_t` lost `[MarshalAs(ByValArray, SizeConst = 50)]` on two fields: IL2CPP keeps no FieldMarshal in its metadata, so `Marshal.SizeOf` falls short of the 616 Packsize.Test expects. Every Steam callback struct with a fixed array or a `ByValTStr` is marshaled wrong the same way | Rewind error (metadata loss) | Was a rule for this struct; now `Awake` is a stub and Steamworks isn't built. The general fix, from the metadata's native sizes, still belongs in Rewind |
| 6 | `InputDeviceProfile.CreateInstanceOfType(string)` | IL2CPP compiles `Type.GetType(string)` into `il2cpp_codegen_get_type`, and Rewind recovered that as a call to the method itself. Silent, no marker | Rewind error | Rule |
| 7 | `InputDeviceProfile.Define`, `IsHidden` | `this.GetType()` recovered as a virtual `RuntimeFieldInfo.GetParentType(bool)` on an undefined value | Rewind error | Pass |
| 8 | InControl device managers | `List<T>.Add` shared code (0x180066270) not identified | Rewind gap | Rules |
| 9 | `NativeInputDeviceManager`'s constructor | `__store4(__frame(), 0)`: the stack-built `NativeInputOptions` struct for the `Native.Init` P/Invoke | Rewind gap | InControl replaced (see "InControl"); open with `--incontrol recovered` |
| 10 | `MainMenu.addFullScreenOption` | `_top + 16` kept only on the character-compare path of the inlined `String.Equals`. On the same-object and null/length paths the full-screen row sat at y 0 and 0 came back, so the Options and pause menus drew their rows over the title and each other. Silent, no marker | Rewind error (a computation MSVC duplicated into each exit of an inlined compare, kept on one) | Rule (`MainMenu.cs`) |

Where the comparison stands:

- On 2026-11-30, with the replacement, `compare.py run --name title --frames 600 --shots 60,300,599` diverges, as expected: in frame -1 at call 3. The shipped build's InControl reads `Application.platform` there, and the replacement reads `Input.GetJoystickNames` first (`Pad.Vita`). The shipped build makes 453 calls in frame -1, the recovered 7: the shipped InControl's start-up (its native manager, profiles and `Application.unityVersion`) isn't in the replacement. Both exit 0 with no exception or stub, but the shipped build then stops in `UnityMain.Start` for Steam and draws nothing, so its three screenshots are missing. Past start-up there is nothing to compare against until the shipped build gets past Steam.

Before the replacement, on 2026-11-29:

- The shipped build makes 453 icalls at start-up. The recovered build matches the first 18 (InControl reading `Application.unityVersion` in `SetupInternal`), then stops at #9. Its InControl set-up throws, and it makes no InControl calls after that.
- Both builds then logged `SteamAPI_Init() failed` and quit in frame 0. That was before the Steam removal. The recovered build now makes no SteamManager.
- The frame-0 draw commands match up to `Graphics.Internal_GetMaxDrawMeshInstanceCount`: the shipped build reaches `Graphics`' static constructor through InControl's code first.
- Progress lines and both screenshots (frames 0 and 59) are identical.
- No engine or nondeterminism divergence has shown up yet.
- After the Steam removal the two builds part on purpose in `UnityMain.Start`:
  - The shipped build makes SteamManager's GameObject, runs its `Awake` and `OnEnable` (the `GameObject`, `AddComponent` and `DontDestroyOnLoad` icalls) and waits for Steam.
  - The recovered build goes straight to `Main.main()`.
  - The high-score table and the options menu differ too (`STEAM_BUILD`).

  `compare.py` will report the first of these as the divergence, so it needs to account for them before it can compare past start-up (next steps).

## Pointer size: x86

`build.py --arch x86` builds as it stands: link, il2cpp and package give `work/recovered-build/x86/GameAssembly.dll` (21.5 MB), and the C++ compiler raises no error beyond the x64 gate list. It isn't run: `radical.exe` is an x64 host, and its icall thunks are Win64 code.

What to expect on 32-bit:

- Rewind's int64-for-native-int artifacts compile on x86, because IL2CPP's C++ widens `intptr_t`. The repaired IL has 3,913 `conv.i8`/`conv.u8` in Assembly-CSharp. It also has 36 `GetCachedPtr()` results compared with `ldc.i8 0`.
- One x64 image address is still baked in as `ldc.i8`, in InControl. SteamManager's went with the delegate pass, and its code is a stub now anyway.
- Struct offsets and sizes that Rewind computed for x64 (`__store8(t + 40L)` and similar in marker text) would be wrong on x86, but the repairs here compile them only where the rule binds a field.

These need a 32-bit host or the Vita to test.

## Next steps

1. **Achievements:** check that an achievement unlock shows the game's banner. (The menus drawn over their titles were divergence 10, now fixed.)
2. **Compare across the Steam difference.** Make `compare.py` account for the start-up divergence the Steam removal causes on purpose: SteamManager's GameObject and its calls in the shipped trace. One way is to compare from `Main.main()` on. The shipped build also needs Steam's client connection.
3. **InControl:** the replacement makes `compare.py`'s icall traces part in frame -1 (InControl's own start-up calls). To compare past start-up, compare from `Main.main()` on (item 2), or leave out InControl's calls. Only with `--incontrol recovered`: its start-up path (gap 9, `Native.Init` with its options struct), then `Update` and the device detection, then the XInput and Unity-joystick managers.
4. **Rewind issues to file:**
   - FieldMarshal recovery from the metadata's native sizes;
   - `il2cpp_codegen_get_type` as `Type.GetType`;
   - `this.GetType()`;
   - inlined delegate construction;
   - `List<T>.Add` and `AsReadOnly` shared code;
   - `typeof`;
   - kernel32 import calls as `Marshal` methods.
5. **For the Vita**, this pipeline is the template: the same `repair` output, linked for the Vita's IL2CPP target and compiled with vitasdk GCC. What blocks T2D's code there:
   - Steamworks is out. InControl is the replacement, which reads Radical's Vita pad (joystick 1 "PS Vita", the PSP2 layout) and has run on the console in the port. Not yet run under Radical on the Vita.
   - The x64 artifacts listed above.
   - libil2cpp on vitasdk itself (PR #9).
