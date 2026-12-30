# Game packs

`tools/recovered/build.py` is game-agnostic; each port supplies a **game pack** (`game-pack.json` + rules/passes/replacements/Cg manifests) pinning approved game builds by SHA-256.

```sh
python -I tools/recovered/pack.py <pack folder>
python -I tools/recovered/build.py --pack <pack folder> [--work <dir>] [--backend dn2cpp] [stage ...]
python -I tools/recovered/build.py --api-version
```

## Scripting modes & pipeline stages

- **`"il2cpp"` (default — recovered IL):** Verifies `game.binary` + `game.metadata` SHA-256 before Rewind (`recover` stage; `--rewind-output` only imports verified recover provenance), repairs IL + runs port passes/replacements/forbid checks (`repair`), links (`link`), converts/compiles (`il2cpp` with `--backend dn2cpp` or legacy Windows `--backend il2cpp`), and writes `recovered-build/<arch>[-<config>][-dn2cpp]` (`package`, with `radical-manifest.txt` verified by `radical.exe`).
- **`"mono"` (direct Mono):** Copies only SHA-256-pinned `Managed/*.dll` files (`recover`, skipping Rewind), runs `repair` (passes, forbid checks, `replacement` / `new_assembly` compat shims), and compiles via `--backend dn2cpp` (`toolchain.unity` optional).
- **Tested Unity versions:** `2019.4.*` (icall aliases), `2020.3.*` (Mono/IL2CPP), `6000.0.*` (IL2CPP), `6000.3.*` (Mono).
- **Provenance & trust:** Every stage writes `provenance.json` (`link-provenance.json` for `link`) chained back to `recover`; downstream stages refuse tampered, mismatched, or cross-pack inputs. Build identity checks cannot be disabled. Radical is store-agnostic (legacy `game.steam_api` is rejected; ports stub store APIs via passes/replacements).
- **Legacy PC `--backend il2cpp`:** Runs UnityLinker + `il2cpp.exe` (MSVC via Bee); compile errors resolve to single methods and gate only methods listed in `gate` (`Gate.cs`). Run `radical.exe` with paired `--game-assembly <dll>` and `--il2cpp-data <dir>` (plus optional `--plugins <dir>`). `tools/check_icall_names.py` checks bound icall names against a reference `GameAssembly.dll`; `tools/recovered/compare.py` compares non-Steam reference vs recovered runs.

## Stage decisions in port wrappers

Check the wrapper's reserved options first, then remove only its own switches. Keep `--` and include
the target if the wrapper fixes it (e.g. `["--arch", "armv7", *forwarded]`).

```python
locate.radical_tools("recovered", exe=False)
from build import forwarded_stages

plan = forwarded_stages(forwarded)
if "package" in plan.stages:
    prepare_package()
```

`plan.stages` includes the target's defaults when no stage was given. Help and API version queries
select no stages. Forward the original arguments for a single build. To split a build, append each
pass's stages to `plan.options`, which omits positional stages and the separator while preserving
option values, repetitions and spelling. Invalid arguments raise `SystemExit` as in the build CLI.

## API versions (`tools/api.json`)

Ports check these keys via `tools/port_locate.py` before invoking Radical tools:
- `pipeline` (4): store-agnostic build identity, `vita` section + `gc_time_slice_ms`, stage provenance, direct-Mono support.
- `run_harness` (3): `tools/coverage/common.py` & `nrbf.py`, explicit `RADICAL_TEST_CALLS_ALLOW`, `shot-<f>-rt-<cam>.png` ([run-harness.md](run-harness.md)).
- `vita_target` (10): external local config for consoles/host, `dn2cpp`-only ARMv7 backend, `vita.cg_programs`, trophies/LiveArea, `Radical.Runtime.Target()`, `vita.gc_time_slice_ms` (default 3 ms incremental), `ux0:radical-data/` staging paths ([vita-game.md](vita-game.md)).
- `vita_staging` (1): shared Vita3K host and console data-staging manifests and lock helpers (`tools/vita/vita_staging.py`; [port-vita.md](port-vita.md)).
- `texture_pack` (8): frozen `LoadImage` pack format ([texture-pack.md](texture-pack.md)).
- `texture_subst` (3): whole-texture substitution including `P4_ABGR`/`P8_ABGR` and pre-swizzled DXT ([texture-subst.md](texture-subst.md)).
- `web_builder` (6): browser VPK base (`tools/web-builder/`).
- `web_site` (1): [browser builder site staging, worker runtime and Pages deployment](web-builder.md).
- `scene_cuts` (1): offline dead-subtree stripping, rules/manifest format 2 ([scene-cuts.md](scene-cuts.md)).
- `port_helpers` (1): `tools/port_locate.py`, bundled repair engine (`tools/recovered/engine`), and `PlatformStubs`.

## Manifest (`game-pack.json`)

Checked strictly by `pack.py` (no duplicate/unknown keys, relative unanchored install paths, `${ENV}` expansion, sorted globs).

| Key | Req | Meaning |
|---|---|---|
| `format`, `name` | yes | `1`, pack name recorded in `build-info.json` |
| `game` | yes | `scripting` (`"il2cpp"`\|`"mono"`), optional `install`; for `il2cpp`: `binary`, `metadata`, `builds[{name,binary,metadata}]`; for `mono`: `managed_dir`, optional `binary`, `builds[{name,files{rel:sha256},binary?}]` |
| `assemblies` | yes | Ordered list of `{name, rules?, passes?, forbid?, forbid_native?, replacement?}` |
| `toolchain` | no | Optional `{rewind, signatures, engine, cecil, unity}` (CLI flags override; omitting `engine` uses `tools/recovered/engine`) |
| `rules`, `pass_sources`, `gate` | no | C# repair rules (`static partial class Rules`, `RADICAL_REPAIRS_PIN=1`), C# pass sources (`Run(ModuleDefinition, List<string> log, List<string> errors)`), compile-gate method list |
| `keep_ui_toolkit` | no | Keep `UnityEngine.UIElements` in `dn2cpp` builds (default `false`; CLI `--dn2cpp-keep-ui-toolkit`) |
| `vita` | no | Vita packaging config (below) |

Float semantics (`--dn2cpp-float-semantics mono`, [aot-runtime.md](aot-runtime.md#float-semantics---float-semantics-mono)) is a CLI flag only, not a pack key.

### `assemblies[].replacement` & checks

- `replacement`: `{sources, references, bound_by?, unsafe?, new_assembly?}`. Compiled with `csc -langversion:5 -optimize+ -warnaserror+` (no stdlib). `RecoveredRepairs bind` verifies every `bound_by` assembly resolves against it (`build.py --recovered <name>` bypasses replacement for IL2CPP).
- `forbid` / `forbid_native`: `RecoveredRepairs check` reads back every written DLL and rejects any type/member/attribute/assembly ref to `forbid` or P/Invoke prefix in `forbid_native` (`RecoveredRepairs refs <dll> <asm> [--native <pfx>]`).
- Generic shape passes (`tools/recovered/repairs/`): `StructBits`, `Typing`, `Delegates`, `ArrayStores`, `Gate`.

### `vita`

Required for `--arch armv7` ([vita-game.md](vita-game.md)). An optional `radical-shaders.bin` catalog (`tools/shader_catalog.py`) can be placed in staged data with no pack key.

| Key | Req | Meaning |
|---|---|---|
| `title_id`, `title`, `short_title` | yes/yes/no | `AAAA00000`; UTF-8 title/bubble label (<= 51 bytes, no `;`/control chars) |
| `data` | yes | Staged data path inside `ux0:radical-data/` (required for safe eboots; [vita-gc.md](vita-gc.md)) |
| `platform` | yes | `Application.platform`: `WindowsPlayer`, `LinuxPlayer`, `OSXPlayer`, or `Android` |
| `cg_programs` | no | Path to `cg-programs.txt` manifest packed into `app0:cg/` ([vita-shaders.md](vita-shaders.md)) |
| `texture_pack` | no | Frozen `LoadImage` pack manifest path inside `ux0:radical-data/` |
| `data_stage_sha256`, `texture_subst_sha256`, `texture_pack_sha256` | no | Optional 64-hex boot-time pins |
| `gc_time_slice_ms` | no | Incremental GC frame slice in ms (`1..100`, default `3`; `0` = stop-the-world; `--vita-gc-time-slice-ms` overrides) |
| `env` | no | Default Vita env vars (`[A-Z_][A-Z0-9_]*` -> single-line string, `env K=V` <= 1022 bytes; `run.txt` overrides; refuses `RADICAL_TEXTURE_PACK*`; TEST-ONLY vars need `--vita-test-controls`) |
| `physics3d`, `navmesh` | no | Booleans (default `false`): link PhysX 4.1.2 / Detour (`--vita-physics3d`, `--vita-navmesh`) |

## Engine hooks (`Radical.*`)

Declared as `[MethodImpl(MethodImplOptions.InternalCall)]` externs in the `Radical` namespace (`runtime/bindings/radical.cpp`, `audio.cpp`; catch `MissingMethodException` for older builds). Prefer standard Unity APIs; `Trophy`, `QuadBatch`, and `TexturePack.LoadImage` are frozen.

| Icall | What it does |
|---|---|
| `Radical.Runtime.Target()` | Returns `"pc"` or `"vita"` (`vita_target` 6). |
| `Radical.Trophy.Unlock(int)` / `Available()` | Native Vita trophy unlock (`0..127`) / availability (frozen). |
| `Radical.Input.BackTouchSupported()` / `BackTouchCount()` / `GetBackTouch(int, out int, out float, out float, out int)` | Vita rear touch (`SCE_TOUCH_PORT_BACK`) or PC `RADICAL_INPUT_SCRIPT` `backtouch` events (normalized `0..1`, bottom-left). |
| `Radical.Audio.CreateFsb5Clip(string bankPath, int subsound, bool stream)` / `SetFsb5Key(string)` | Creates a `DontUnloadUnusedAsset` `AudioClip` from an FSB5/RIFF bank under `StreamingAssets`/data (optional decryption key via `SetFsb5Key`). Free via `Object.Destroy(clip)` (`ReleaseFsb5Clip` is deprecated; `ClearFsb5BankCache()` drops cached bank header tables only—call only if bank files change at runtime). |
| `Radical.Audio.SetBus` / `ClearBusEffects` / `AddBusCompressor` / `AddBusLimiter` / `AddBusReverb` / `AddBusDistortion` / `SetBusSend` / `SetSourceBus` / `SetSourceFilters` / `SetBusTap` / `SetBusInputTap` / `GetBusSpectrum` / `GetBusInputSpectrum` | Mixer buses (`1..63`, `0`=master), <=4 DSP effects/bus, up to 8 cycle-checked sends/bus, source routing with input scale and per-source filters, and bus output/input spectrum taps. |
| `Radical.TexturePack.Preload(string, int)` / `LoadImage(...)` | Frozen `LoadImage` texture-pack preload and stand-in adoption (`texture_pack` 8). |
| `Radical.QuadBatch.Push` / `DrawNow` / `Flush` / `Discard` | Frozen 2D quad batcher (`texture_pack` 8). |

## Port helpers

- **`tools/port_locate.py`:** `Locator(repo, api, checkouts=())` + `Checkout(name, env, marker, aliases=(), required=True)` locates Radical (`RADICAL_ROOT` or sibling/`projects/`), verifies `tools/api.json`, checks `build/radical.exe` freshness, and exposes `radical()`, `radical_tools()`, `checkout()`, `game()`, `sources()`.
- **`tools/recovered/repairs/PlatformStubs.cs`:** Helpers for port platform passes (`Stub`, `StubType`, `StubMethod`, `StubCallsInto`, `Default`, `CheckStacks`, `Prune`, `Drop`).

## Output layout (`--work`)

- `recovered/rewind/`: Rewind IL or verified `Managed/*.dll` + `provenance.json`
- `recovered/bin/RecoveredRepairs/`: compiled repair driver + `ILDump.exe`
- `recovered/il/`: repaired/replaced DLLs + logs (`repair-*`, `check-*`, `bind-*`, `gaps-*`)
- `recovered/<arch>-<config>[-dn2cpp]/`: linked & transpiled intermediates
- `recovered-build/<arch>[-<config>][-dn2cpp]/`: packaged `GameAssembly.{dll,so}` or ARMv7 VPK staging (`-release` omitted)
