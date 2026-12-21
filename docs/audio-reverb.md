# AudioMixer SFX Reverb on PC

The PC loader reads the 14 parameter indices of a Unity 2020 type 17 effect. Bypassed effects and
groups skip processing. Each active effect runs on its group's bus, including input from child groups.
Snapshot transitions, `SetFloat` and `ClearFloat` update the chain once per audio frame. The mixer retains
the delay lines even if an exposed control increases a delay.

Unity's Dry Level, Room, Reflections and Reverb levels are millibels. Dry gain is
`10^(Dry Level / 2000)`. Room scales both wet paths. Radical uses its existing eight-line feedback delay
network and a sparse approximation of the early reflections. It normalizes each path's impulse energy
and approximates Room HF with a wet input low-pass. The echo pattern, spectral shape and short delays
can differ from Unity. The shortest feedback line sets a lower bound on late arrival. Decay HF Ratio is
limited to 0.1–1. A bus supports four effects with a single gain before or after the chain. Split chains
with attenuation between reverbs, parallel wet mixing, sends and other serialized effects are unsupported.

## Offline conformance

[ReverbProbe.cs](../tests/audio/ReverbProbe.cs) runs separately because the shared conformance player
disables Unity audio. The probe creates a stereo impulse at sample 4096, after the source's startup ramp.
It starts `AudioRenderer` before playback to capture the result offline. The synthetic
[audio_mixer test](../tests/audio/audio_mixer_test.cpp) checks the dry samples and the energy envelope.
It can repeat the checks with the probe's actual serialized mixer.

In an empty Unity 2020.3.49f1 project under `work/reverb/project`, enable `com.unity.modules.audio` and
copy the probe into `Assets`. Use an otherwise empty directory since the probe creates `Room.mixer` and
`Probe.unity` and writes a player alongside the project. From the repo root in PowerShell, set
`$editor` to the editor executable and run these commands.

```powershell
$root = "$PWD/work/reverb"
& $editor -batchmode -nographics -quit -job-worker-count 2 -projectPath "$root/project" -executeMethod ReverbProbe.Build -logFile "$root/build.log" | Out-Null
& "$root/player/Reverb.exe" -batchmode -nographics -job-worker-count 2 --frames 2400 -logFile "$root/measure.log" | Out-Null
Select-String '^REVERB ' "$root/measure.log"
python -I tools/typetrees/gen_schema.py 2020.3.49f1
cmake --build build -j2 --target radical_audio_mixer_test
ctest --test-dir build -R '^audio_mixer$' --output-on-failure
./build/radical_audio_mixer_test.exe "$root/player/Reverb_Data" work/typetrees
```

At 48 kHz stereo, Unity returned dry gains of 0.501187 at −600 mB, 0.251189 at −1200 mB and
0.00001 at −10000 mB. Both bypass controls returned 1. With Decay HF Ratio at 1, the isolated early
and late responses at 0 mB each measured +3.01 dB from 1 to 1000 ms relative to the input, averaging
the two channels' energies. Room or Reverb at −600 mB reduced the late response to −2.99 dB.
Room HF at −3000 mB measured −12.40 dB. Shortening Decay Time from 1 to 0.35 seconds reduced late
energy in the 500–1000 ms window from −25.09 to −71.03 dB.
