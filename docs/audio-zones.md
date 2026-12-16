# AudioReverbZone on PC

An active listener inside an enabled zone receives a shared stereo return. Each AudioSource keeps
its normal output and sends a copy of the signal after source filters, spatial gain and panning.
Regular playback and one-shots share the same controls.

- `bypassReverbZones` suppresses new input from this source. Other sources and the existing tail
  continue to sound. `bypassEffects` and `bypassListenerEffects` leave the zone send enabled.
  Listener filter processing remains unsupported, so the listener bypass flag stores state only.
- `reverbZoneMix` defaults to 1 and clamps to 0 through 1.1. Input gain is linear through 1 and
  climbs by 10 dB over the last 0.1. A serialized curve uses source distance divided by maxDistance,
  including for 2D playback. A scalar write replaces that curve.
- The listener gets the full effect within the zone's minimum radius. In the transition to the
  maximum radius Radical shortens reflection delays linearly and interpolates a measured relative
  gain envelope. At the outer boundary the zone stops contributing. The engine updates this once
  per frame. `RADICAL_AUDIO_REVERB=off` skips the return entirely.

## Measurements and limits

The [offline probe](../tests/audio/ZoneProbe.cs) uses Unity 2020.3.49f1 AudioRenderer to record a mono
0.125 impulse at 48 kHz stereo. The wet norm is the square root of the sum of squares of both
channels after the direct sample. With Room selected, minimum distance 2 and maximum distance 10,
Unity gave the following results.

| Listener distance | First reflection in samples | Wet norm |
|---:|---:|---:|
| 0 | 95 | 0.02033109 |
| 2 | 95 | 0.02033109 |
| 4 | 71 | 0.00506185 |
| 6 | 47 | 0.00267809 |
| 8 | 23 | 0.00079823 |
| 10 | none | 0 |

An empty master group, a one-shot and moving just the 2D emitter outside the zone gave the same
full-strength result. At mix 0.5 Unity gave 0.01016625, and at 1.1 it gave 0.06429256.
The [native test](../tests/audio/audio_source_icalls_test.cpp) uses equal stereo samples to match the
reference's centred mono level, independently of Radical's existing 2D mono gain.

The return uses the [SFX Reverb approximation](audio-reverb.md). A sweep of decay times from 0.1 to
5 seconds with Room HF at 0 mB showed that the existing tank overestimates short tails. Radical uses
a fitted correction to late gain in dB, `min(0, 0.3 - 1.6 / (0.125 + decaySeconds))`. This affects
the zone return only. The resulting full-strength stereo impulse norms at 48 kHz were

| Preset | Unity | Radical | First reflection in both, samples |
|---|---:|---:|---:|
| Room | 0.02033 | 0.01986 | 95 |
| Generic | 0.03756 | 0.03884 | 335 |
| Cave | 0.04821 | 0.04672 | 719 |

The relative gain envelope fits Room
and Generic. Other environments, absolute wet level, spectral changes, reflection patterns and
tails can differ. Overlaps use the zone with the largest linear distance weight, breaking ties by
instance ID. Losing the last zone clears the tail. The send precedes group processing. Interaction
with group effects and automation is unverified. The loader uses the preset's serialized parameters.
Script access covers zone radii and enabled state. Runtime preset changes, individual acoustic
parameter writes and custom curve setters remain unsupported.

## Reproduce

Create an empty Unity 2020.3.49f1 project in `work/zone/project` with `com.unity.modules.audio` enabled.
Set `$editor` to the editor executable. The fixture creates a mixer, scene and player.

```powershell
$root = "$PWD/work/zone"
Copy-Item tests/audio/ZoneProbe.cs "$root/project/Assets/"
& $editor -batchmode -nographics -quit -job-worker-count 2 -projectPath "$root/project" -executeMethod ZoneProbe.Build -logFile "$root/build.log" | Out-Null
& "$root/player/Zone.exe" -batchmode -nographics -job-worker-count 2 --frames 7000 -logFile "$root/reference.log" | Out-Null
Select-String '^ZONE ' "$root/reference.log"
python -I tools/typetrees/gen_schema.py 2020.3.49f1
cmake --build build -j2 --target radical_audio_source_icalls_test radical_audio_mixer_core_test
ctest --test-dir build -R '^(audio_source_icalls|audio_mixer_core)$' --output-on-failure
./build/radical_audio_source_icalls_test.exe "$root/player/Zone_Data" work/typetrees
```
