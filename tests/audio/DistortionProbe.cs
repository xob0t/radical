// Offline Unity 2020.3 AudioRenderer reference for audio_source_icalls_test.cpp.
using System;
using System.Collections;
using Unity.Collections;
using UnityEngine;
#if UNITY_EDITOR
using UnityEditor;
using UnityEditor.SceneManagement;
#endif

public sealed class DistortionProbe : MonoBehaviour
{
    public AudioSource source;
    public AudioDistortionFilter effect;
    const int At = 4096;
    static readonly float[] Steps = { 1f / 1024, 1f / 64, 1f / 16, .125f, .25f, .5f, .75f, .9375f };

    void Update()
    {
        if (Time.frameCount > 800) Application.Quit(2);
    }

    IEnumerator Start()
    {
        Time.captureFramerate = 50;
        if (AudioSettings.speakerMode != AudioSpeakerMode.Stereo || !AudioRenderer.Start()) { Application.Quit(1); yield break; }
        gameObject.AddComponent<AudioListener>();
        int rate = AudioSettings.outputSampleRate;
        var samples = new float[rate * 2];
        for (int i = 0; i < Steps.Length; i++)
            for (int j = 0; j < 256; j++)
            {
                int p = (At + i * 256 + j) * 2;
                samples[p] = Steps[i];
                samples[p + 1] = -Steps[i] * .5f;
            }
        source.clip = AudioClip.Create("Steps", rate, 2, rate, false);
        source.clip.SetData(samples, 0);
        var output = new float[rate * 2];

        IEnumerator Measure(string label, float level, int shots = 0)
        {
            effect.distortionLevel = level;
            int pos = 0;
            for (int i = -6; i < 16; i++)
            {
                if (i == 0)
                {
                    if (shots == 0) source.Play();
                    for (int j = 0; j < shots; ++j) source.PlayOneShot(source.clip, .5f);
                }
                yield return null;
                int n = AudioRenderer.GetSampleCountForCaptureFrame();
                using (var block = new NativeArray<float>(2 * n, Allocator.Temp))
                {
                    AudioRenderer.Render(block);
                    if (i >= 0) foreach (float v in block) output[pos++] = v;
                }
            }
            source.Stop();
            string line = $"DIST {label} {effect.distortionLevel:R}";
            for (int i = 0; i < Steps.Length; i++)
            {
                int p = (At + i * 256 + 200) * 2;
                line += $" {output[p]:F7}/{output[p + 1]:F7}";
            }
            Debug.Log(line);
            int offset = 2 * (At + 3 * 256);
            Debug.Log($"DIST edge {label} {output[offset]:F7} {output[offset + 2]:F7} {output[offset + 4]:F7} {output[offset + 10]:F7}");
        }

        try
        {
            Debug.Log($"DIST {rate} Hz {AudioSettings.speakerMode} default={effect.distortionLevel:R}");
            foreach (float level in new[] { -1f, 0, .1f, .25f, .5f, .75f, .9f, .99f, 1, 2 })
                yield return Measure("level", level);
            source.volume = .5f;
            yield return Measure("volume", .5f);
            source.volume = 1;
            yield return Measure("one-shot", .5f, 1);
            yield return Measure("double", .5f, 2);
            source.panStereo = .5f;
            yield return Measure("pan", .5f);
            source.panStereo = 0;
            AudioListener.volume = .5f;
            yield return Measure("listener", .5f);
            AudioListener.volume = 1;
            var low = source.gameObject.AddComponent<AudioLowPassFilter>();
            low.cutoffFrequency = 1000;
            yield return Measure("low-after", .5f);
            DestroyImmediate(effect);
            effect = source.gameObject.AddComponent<AudioDistortionFilter>();
            yield return Measure("low-before", .5f);
            low.enabled = false;
            source.bypassEffects = true;
            yield return Measure("bypass", .5f);
            source.bypassEffects = false;
            effect.enabled = false;
            yield return Measure("disabled", .5f);
        }
        finally
        {
            source.Stop();
            AudioRenderer.Stop();
            Application.Quit();
        }
    }

#if UNITY_EDITOR
    public static void Build()
    {
        var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene);
        var probe = new GameObject("Probe").AddComponent<DistortionProbe>();
        var go = new GameObject("Source");
        probe.source = go.AddComponent<AudioSource>();
        probe.source.playOnAwake = false;
        probe.effect = go.AddComponent<AudioDistortionFilter>();
        EditorSceneManager.SaveScene(scene, "Assets/Probe.unity");
        var result = BuildPipeline.BuildPlayer(new[] { "Assets/Probe.unity" }, "../player/Distortion.exe",
            BuildTarget.StandaloneWindows64, BuildOptions.None);
        if (result.summary.result != UnityEditor.Build.Reporting.BuildResult.Succeeded)
            throw new InvalidOperationException("Distortion probe build failed");
    }
#endif
}
