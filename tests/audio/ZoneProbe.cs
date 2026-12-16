// Unity 2020.3 offline AudioRenderer reference for AudioReverbZone sends.
using System;
using System.Collections;
using Unity.Collections;
using UnityEngine;
#if UNITY_EDITOR
using System.Linq;
using System.Reflection;
using UnityEditor;
using UnityEditor.SceneManagement;
#endif

public sealed class ZoneProbe : MonoBehaviour
{
    public AudioSource source;
    public UnityEngine.Audio.AudioMixerGroup group;
    public AudioReverbZone zone;
    const int At = 4096;

    void Update()
    {
        if (Time.frameCount > 7000) Application.Quit(2);
    }

    IEnumerator Start()
    {
        Time.captureFramerate = 50;
        if (AudioSettings.speakerMode != AudioSpeakerMode.Stereo || !AudioRenderer.Start()) { Application.Quit(1); yield break; }
        var listener = gameObject.AddComponent<AudioListener>();
        int rate = AudioSettings.outputSampleRate;
        var samples = new float[rate];
        samples[At] = .125f;
        source.clip = AudioClip.Create("Impulse", rate, 1, rate, false);
        source.clip.SetData(samples, 0);
        var output = new float[rate * 2];

        void Settings(string label)
        {
            Debug.Log($"ZONE {label} mix={source.reverbZoneMix:R} min={zone.minDistance} max={zone.maxDistance} preset={(int)zone.reverbPreset} room={zone.room} hf={zone.roomHF} lf={zone.roomLF} time={zone.decayTime} ratio={zone.decayHFRatio} early={zone.reflections} delay={zone.reflectionsDelay} late={zone.reverb} delay={zone.reverbDelay} diffuse={zone.diffusion} density={zone.density} ref={zone.HFReference} lf={zone.LFReference}");
        }
        IEnumerator Measure(string label, float distance = 0, float mix = 1, bool shot = false, bool curve = false)
        {
            transform.position = new Vector3(0, 0, distance);
            if (curve) source.SetCustomCurve(AudioSourceCurveType.ReverbZoneMix, AnimationCurve.Linear(0, 0, 1, 1));
            else source.reverbZoneMix = mix;
            int pos = 0;
            for (int i = -55; i < 45; i++)
            {
                if (i == 0)
                {
                    if (shot) source.PlayOneShot(source.clip);
                    else source.Play();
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
            int first = -1;
            double energy = 0;
            for (int i = 2 * (At + 1); i < pos; ++i)
            {
                if (first == -1 && Math.Abs(output[i]) > 1e-7f) first = i / 2 - At;
                energy += output[i] * output[i];
            }
            Debug.Log($"ZONE run {label} {distance} {source.reverbZoneMix:R} dry={output[2 * At]:F7} wet={Math.Sqrt(energy):F8} first={first} amplitude={(first < 0 ? 0 : output[2 * (At + first)]):F8}");
        }

        try
        {
            Debug.Log($"ZONE {rate} Hz {AudioSettings.speakerMode}");
            Settings("loaded");
            var fresh = new GameObject("Fresh").AddComponent<AudioReverbZone>();
            var original = zone;
            zone = fresh;
            Settings("fresh");
            fresh.minDistance = -2;
            Settings("negative");
            fresh.minDistance = 24;
            Settings("larger");
            fresh.maxDistance = 8;
            Settings("smaller");
            DestroyImmediate(fresh.gameObject);
            zone = original;
            zone.minDistance = 2;
            zone.maxDistance = 10;
            zone.reverbPreset = AudioReverbPreset.Room;
            foreach (float d in new[] { 0f, 2, 2.1f, 2.5f, 3, 4, 5, 6, 7, 8, 9, 10, 11 }) yield return Measure("distance", d);
            foreach (float m in new[] { -1f, 0, .1f, .25f, .5f, .75f, 1, 1.05f, 1.1f, 2 }) yield return Measure("mix", 0, m);
            source.bypassListenerEffects = true;
            yield return Measure("listener");
            source.bypassListenerEffects = false;
            source.bypassEffects = true;
            yield return Measure("effects");
            source.bypassEffects = false;
            source.bypassReverbZones = true;
            yield return Measure("zones");
            source.bypassReverbZones = false;
            yield return Measure("shot", shot: true);
            source.outputAudioMixerGroup = group;
            yield return Measure("group");
            source.outputAudioMixerGroup = null;
            source.maxDistance = 22;
            source.transform.position = new Vector3(0, 0, 11);
            yield return Measure("curve", curve: true);
            yield return Measure("source-out");
            source.spatialBlend = 1;
            yield return Measure("spatial-out");
            source.transform.position = Vector3.zero;
            yield return Measure("spatial");
            source.spatialBlend = 0;
            zone.reverbPreset = AudioReverbPreset.User;
            foreach (int hf in new[] { 0, -100, -300, -454, -1000, -2000, -3000, -6000 })
            {
                zone.roomHF = hf;
                Settings("user");
                yield return Measure("hf" + hf);
            }
            zone.roomHF = 0;
            foreach (float decay in new[] { .1f, .2f, .4f, .6f, 1, 1.5f, 2, 3, 5 })
            {
                zone.decayTime = decay;
                yield return Measure("decay" + decay);
            }
            zone.reverbPreset = AudioReverbPreset.Off;
            yield return Measure("off");
            zone.reverbPreset = AudioReverbPreset.Generic;
            yield return Measure("generic");
            foreach (float d in new[] { 2f, 3, 4, 6, 8, 10 }) yield return Measure("generic", d);
            zone.reverbPreset = AudioReverbPreset.Cave;
            yield return Measure("cave");
            zone.enabled = false;
            yield return Measure("disabled");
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
        var probe = new GameObject("Probe").AddComponent<ZoneProbe>();
        probe.source = new GameObject("Source").AddComponent<AudioSource>();
        // Unity has no public editor API for creating a mixer. Use an empty master group.
        const BindingFlags flags = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic;
        var type = AppDomain.CurrentDomain.GetAssemblies().Select(a => a.GetType("UnityEditor.Audio.AudioMixerController"))
            .First(t => t != null);
        const string path = "Assets/Probe.mixer";
        if (!AssetDatabase.LoadAssetAtPath<UnityEngine.Audio.AudioMixer>(path))
            type.GetMethod("CreateMixerControllerAtPath", flags).Invoke(null, new object[] { path });
        probe.group = AssetDatabase.LoadAssetAtPath<UnityEngine.Audio.AudioMixer>(path).FindMatchingGroups("Master")[0];
        probe.source.playOnAwake = false;
        probe.source.reverbZoneMix = .375f;
        probe.zone = new GameObject("Zone").AddComponent<AudioReverbZone>();
        probe.zone.reverbPreset = AudioReverbPreset.Room;
        EditorSceneManager.SaveScene(scene, "Assets/Probe.unity");
        var result = BuildPipeline.BuildPlayer(new[] { "Assets/Probe.unity" }, "../player/Zone.exe",
            BuildTarget.StandaloneWindows64, BuildOptions.None);
        if (result.summary.result != UnityEditor.Build.Reporting.BuildResult.Succeeded)
            throw new InvalidOperationException("Zone probe build failed");
    }
#endif
}
