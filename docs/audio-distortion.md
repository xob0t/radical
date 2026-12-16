# AudioSource distortion on PC

An enabled `AudioDistortionFilter` on an AudioSource's GameObject applies to that source's playback
and one-shots. Each source has its own `bypassEffects` switch. Disabling or removing the filter
restores dry playback. The [components probe](../tests/conformance/probes/components.md) checks
serialized settings, cloning, defaults, writes and removal.

## Signal path

The [offline probe](../tests/audio/DistortionProbe.cs) renders stereo amplitude steps through
Unity 2020.3's AudioRenderer. With input sample `x` and distortion level `d`, its output matches
`(1 + d) * x / (1 - d + 2 * d * abs(x))`. The property defaults to 0.5 and stores the value written.
The mixer clamps the effective level to 0 through 0.9999. Nonfinite levels use dry playback.

Source volume, stereo pan, one-shot scale and listener volume all affect the drive. At level 0.5,
an input of 0.125 yields 0.3. A half-scale one-shot yields 0.166667 and two simultaneous half-scale
one-shots on the same source yield 0.3. The mixer therefore sums voices per source in a reusable
stereo buffer, then shapes each channel before routing to the bus. Low-pass and high-pass filters
run before or after distortion according to component order.

This covers source filters only. Listener filters and distortion effects on AudioMixer groups
remain unsupported. The reference uses stereo output at 48 kHz.

## Reproduce the measurement

Create an empty Unity 2020.3.49f1 project under `work/distortion/project` with
`com.unity.modules.audio` enabled. Set `$editor` to the Unity editor executable. The probe
creates a scene and a headless player, renders synthetic samples offline and logs the results.

```powershell
$root = "$PWD/work/distortion"
Copy-Item tests/audio/DistortionProbe.cs "$root/project/Assets/"
& $editor -batchmode -nographics -quit -job-worker-count 2 -projectPath "$root/project" -executeMethod DistortionProbe.Build -logFile "$root/build.log" | Out-Null
& "$root/player/Distortion.exe" -batchmode -nographics -job-worker-count 2 --frames 800 -logFile "$root/reference.log" | Out-Null
Select-String -Pattern '^DIST ' -Path "$root/reference.log"
cmake --build build -j2 --target radical_audio_source_icalls_test radical_audio_mixer_core_test
ctest --test-dir build -R '^(audio_source_icalls|audio_mixer_core)$' --output-on-failure
```
