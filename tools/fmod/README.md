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

### Event descriptions

Regenerate `events.json` to expose authored Studio metadata. The scheduler still uses `length` and `oneshot` for playback and voice limits. When Studio reports different values, `descriptionLength` includes muted placements and destination fade-ins in 48 kHz ticks, and `descriptionOneshot` accounts for conditional loops and bounded child events. Snapshots always report false for `isOneshot`.

`descriptionStream` reports whether any reachable source waveform uses streaming, including muted instruments. The port's duration threshold still controls clip loading. Older exports without description fields fall back to the scheduler and clip settings. A GUID-only event remains accessible by ID and returns `ERR_EVENT_NOTFOUND` from `getPath`.

### Three-band track EQ

`placements[].threeBandEq` carries one static track EQ per voice. The exporter follows the instrument's track and parent groups up to the event master. The fields are `lowDb`, `midDb`, `highDb`, `lowHz`, `highHz` and `slope` (0, 1 or 2 for 12, 24 or 48 dB/octave). Missing or null EQ leaves the voice dry. Bypassed and flat EQs need no entry.

The mixer processes source EQ before track buses. The exporter therefore omits EQ that follows an active compressor, limiter, distortion or send anywhere along that track chain. It also omits EQ on nested event instruments because the child event allocates its own voices. The child's own placement EQ still applies. The exporter's `notes` count each affected placement once by reason, including controlled or modulated EQ, malformed settings and multiple active EQs. Event master EQ remains unsupported.

## Playback behavior measured with FMOD Studio 2.01.09

### Parameter scope and readback

Studio `System` parameter calls by name or ID accept only globals. Local parameters return `ERR_EVENT_NOTFOUND`. Use the event instance for local values.

System globals and unstarted instance locals report clamped writes immediately in `value`. Each Studio update publishes `finalValue`, truncating discrete values toward zero. A new instance reports zero for `finalValue` until its first update. For globals read through an unstarted instance, `value` stays at the slot default while `finalValue` follows the published global.

The shim limits deferred instance readback to the period before first start. After that, both fields return the live playback value, including linked parameters.

### Streamed loop returns

Across three streams with and without crossfades, Studio committed to a loop return about 450 ms before the jump. A fade-out stop before that decision cancels the return. A later stop preserves the queued jump and lets playback exit on the next available path.

The shim applies this estimate only to backward point transitions with 100% chance and a single inverted stopping condition (jump while running). Every placement must be a direct, unconditional, synchronous stream, with coverage at both the jump and its destination. Mixed placements, child events, snapshots and parameter sheets rule out early commitment.

Loops shorter than the 500 ms stream lookahead, looping instruments and instruments with a positive `maxVoices` limit still decide at the jump.

When muted voices revive, the shim restores each overlapping stream at its own playback position and fade level. This includes the outgoing tail and a queued loop return followed by a stop exit. Future voices keep their scheduled starts, and expired voices stay silent.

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

### Synthetic condition tests

The default suite runs `test_fmod_conditions.py` with csc or mcs and requires Mono outside Windows.
It sends synthetic range, inversion, stopping and conjunction predicates through Radical's parser,
exporter, JSON reader and both managed gates (transition and placement). These regression tests
run without banks or a native library and do not establish FMOD Studio parity.

### Optional Studio condition comparison

On Windows x64 with csc or mcs, set `RADICAL_FMOD_DLL` to the absolute local path of a trusted FMOD 2.01.09 x64 `fmodstudio.dll` and run

```sh
python -I -m unittest discover -s tools/fmod/tests -p test_fmod_studio_conditions.py -v
```

The test builds a silent event in memory and observes whether Studio jumps at a timeline point. It compares that result with both managed gates. It needs no external banks, samples or audio device. The native observation covers transitions only.

In Studio 2.01.09, parameter word `0x5320` passed on its own and left the other operand of an AND in control. Regenerate `events.json` to apply this behavior to format `0x87`. Format `0x92` keeps its previous interpretation pending a 2.03 measurement.

### Optional three-band EQ comparison

Run `python -I tools/fmod/tests/test_fmod_eq_response.py -v` to check the gain comparator.
For a live response comparison, use Windows x64 Python with g++ on PATH and set
`RADICAL_FMOD_DLL` to the absolute local path of a trusted FMOD 2.01.09 x64
`fmod.dll` or `fmodstudio.dll` exporting the Core API. The test uses synthetic tones and requires no banks or audio device.
