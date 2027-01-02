# Shared FMOD Studio Compatibility Library (`tools/fmod`)

Opt-in shared FMOD Studio exporter, managed C# 5 runtime shim, and Mono.Cecil repair pass for Radical ports.

FMOD Studio stays **completely out of `runtime/`** (the C++ engine). Radical's engine exposes only generic audio primitives (`Radical.Audio.CreateFsb5Clip`, `SetFsb5Key`, `SetBus`, `AddBusCompressor`, `AddBusLimiter`, `AddBusReverb`, `SetBusSend`, `SetBusTap`, `GetBusSpectrum`), while all FMOD Studio bank parsing, event/timeline/snapshot scheduling, and `FMODUnity.dll` rewriting live here under `tools/fmod/`.

## Layout

| Path | Purpose |
| --- | --- |
| `fmod_bank.py` | Pure-Python RIFF/`FEV ` bank reader supporting FMOD Studio **2.01 (`FMT 0x87`)** and **2.03 (`FMT 0x92`)**, optional in-memory FSB5 XOR+bit-reverse decryption (`fsb5_key`, `--fsb5-key-env`, `--unity-data-dir`), timeline markers, tempo/beat regions, modulators, dynamics, and graceful plugin-effect (`PEFX`/`PEFF`) tolerance. |
| `fmod_rules.py` | Game-agnostic `events.json` builder (`Builder`, `export_events`, `write_events_json`) with optional `expected` count assertions and a `post_build(data, project, notes)` hook for per-game rules. |
| `compat/FmodConfig.cs` | Per-port configuration hooks (`AbiVersion`, makeup gains, env prefix, `ClassifyBus`, `SkipCleanBusUpdates`, `GetFsb5Key`, `IgnoreSceneName`). |
| `compat/FmodJson.cs` | Zero-reflection C# 5 `events.json` deserializer (`Radical.Fmod.FmodJson`). |
| `compat/FmodRuntime.cs` | Managed voice pool, zero-transcode FSB5 clip lifecycle, mixer bus/reverb/dynamics routing, on-demand dynamic bus allocation for bus spectrum taps, and optional FSB5 key forwarding. |
| `compat/FmodInstance.cs` | Event/timeline/transition/automation/snapshot/virtual-voice/revival state machine plus `EVENT_CALLBACK` (`TIMELINE_MARKER` / `TIMELINE_BEAT`) firing across `(prevPos, curPos]`. |
| `compat/FmodNative.cs` | FMOD Studio 2.01 & 2.03 native entry points (`FMOD_Studio_*`), managed wrapper targets (`M_*` for IL2CPP/Rewind mode), and Core FFT DSP (`FMOD5_*`) backed by `Radical.Audio.SetBusTap` + `GetBusSpectrum`. |
| `compat/TimelineFmod.cs` | Optional Unity Timeline `FMODEventPlayable` / `FMODEventTrack` driver (targets FMOD 2.02+ `EventReference`). |
| `passes/FmodRedirect.cs` | Self-contained C# 5 Mono.Cecil pass supporting both Mono `fmodstudio` P/Invoke redirection (`FmodRedirect.Run`) and IL2CPP/Rewind active C# wrapper rewriting (`FmodRedirectWrappers.Run`). |
| `tests/` | Unit tests for `0x87`/`0x92` banks, encrypted FSB5, `fmod_rules.py`, and pure-C# 5 runtime harnesses (`ResumeFade.cs`, `VoiceRevive.cs`, `TimelineFmodPause.cs`, `Fmod201Features.cs`). |

## Exporting `events.json`

### CLI

```sh
# Plaintext banks (e.g. FMOD Studio 2.03 / FMT 0x92)
python -I tools/fmod/fmod_rules.py --banks <StreamingAssets> --out <out>/events.json

# Encrypted FSB5 banks (e.g. FMOD Studio 2.01 / FMT 0x87):
# Read FMODStudioSettings.EncryptionKey in-memory from <Game>_Data (never printed or written):
python -I tools/fmod/fmod_rules.py --banks <StreamingAssets> --unity-data-dir <Game_Data> --out <out>/events.json

# Or pass the key via an environment variable:
python -I tools/fmod/fmod_rules.py --banks <StreamingAssets> --fsb5-key-env MY_FMOD_KEY --out <out>/events.json
```

### Python API (per-port wrapper)

```python
import fmod_rules as fr

def apply_game_rules(data, project, notes):
    # Optional per-game cue adjustments or metadata checks
    pass

data, notes, project = fr.write_events_json(
    banks_dir,
    out_json,
    unity_data_dir=data_dir,  # or fsb5_key_env="..."
    expected={"banks": 14, "events": 500, "snapshots": 3, "buses": 32, "vcas": 4, "parameters": 41},
    post_build=apply_game_rules,
)
```

### Three-band track EQ

`placements[].threeBandEq` carries one static track EQ per voice. The exporter follows the instrument's track and parent groups up to the event master. The fields are `lowDb`, `midDb`, `highDb`, `lowHz`, `highHz` and `slope` (0, 1 or 2 for 12, 24 or 48 dB/octave). Missing or null EQ leaves the voice dry. Bypassed and flat EQs need no entry.

The mixer processes source EQ before track buses. The exporter therefore omits EQ that follows an active compressor, limiter, distortion or send anywhere along that track chain. It also omits EQ on nested event instruments because the child event allocates its own voices. The child's own placement EQ still applies. The exporter's `notes` count each affected placement once by reason, including controlled or modulated EQ, malformed settings and multiple active EQs. Event master EQ remains unsupported.

## Referencing `tools/fmod` in `game-pack.json`

Ports resolve shared Radical paths relative to the Radical repo root (or pass them via a thin port-local wrapper).

### 1. Compat assembly (`FmodCompat` or port compat assembly)

Add the core runtime files to a `replacement` assembly with `"unsafe": true` (required by pointer overloads in `FmodNative.cs`). Include `TimelineFmod.cs` only if the game uses `Unity.Timeline` + `FMODUnity.FMODEventPlayable`:

```json
{
  "name": "FmodCompat",
  "replacement": {
    "unsafe": true,
    "sources": [
      "${RADICAL}/tools/fmod/compat/FmodConfig.cs",
      "${RADICAL}/tools/fmod/compat/FmodJson.cs",
      "${RADICAL}/tools/fmod/compat/FmodRuntime.cs",
      "${RADICAL}/tools/fmod/compat/FmodInstance.cs",
      "${RADICAL}/tools/fmod/compat/FmodNative.cs",
      "recovered/compat/MyGameFmodSetup.cs"
    ]
  }
}
```

In `MyGameFmodSetup.cs`, configure `Radical.Fmod.FmodConfig` during startup (e.g. `[RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.BeforeSceneLoad)]`):

```csharp
using Radical.Fmod;
using UnityEngine;

public static class MyGameFmodSetup
{
    [RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.BeforeSceneLoad)]
    static void Configure()
    {
        // Set V201 for FMOD Studio 2.01 (no guid in PARAMETER_DESCRIPTION); V203 is the default.
        FmodConfig.AbiVersion = FmodAbiVersion.V201;
        FmodConfig.EnvPrefix = "MYGAME_FMOD_";
        FmodConfig.LogTag = "MYGAME_FMOD";
        // Optional: classify port-specific buses, skip transient scenes, or provide an FSB5 key callback.
    }
}
```

### 2. Repair pass (`FMODUnity.dll`)

Include `tools/fmod/passes/FmodRedirect.cs` in `pass_sources` and select the pass mode for `FMODUnity.dll`:

- **Mono / direct P/Invoke mode** (e.g. FMOD Studio 2.03 Mono builds): run `FmodRedirect` (`RewriteWrappers = false`). All active `fmodstudio` P/Invokes redirect to `Radical.Fmod.FmodNative`; inactive P/Invokes are stubbed and all `fmodstudio` `ModuleReference`s are stripped.
- **IL2CPP / Rewind wrapper mode** (e.g. FMOD Studio 2.01 IL2CPP builds where Rewind leaves P/Invoke marshaling gaps on `FMOD.*` / `FMOD.Studio.*` wrappers): run `FmodRedirectWrappers` (`RewriteWrappers = true`). Active managed wrappers are rewritten to call `Radical.Fmod.FmodNative` directly, remaining gapped inactive FMOD wrappers are stubbed, and all `fmodstudio` P/Invokes and `ModuleReference`s are removed.

To point `FmodRedirect` at a custom compat assembly name (if you bundle `tools/fmod/compat/*.cs` into a port assembly like `MyCompat` instead of `FmodCompat`), set `FmodRedirect.DefaultOptions.ShimAssembly = "MyCompat";` from a small port pass wrapper before invoking `FmodRedirect.Run` / `FmodRedirectWrappers.Run`.

## Running Tests

```sh
python -I -m unittest discover -s tools/fmod/tests -v
```

To also verify C# 5 compilation of `passes/FmodRedirect.cs`, point `RADICAL_CECIL` at `Mono.Cecil.dll` (or build `tools/recovered` tools first).
