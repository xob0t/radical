// Offline Unity 2020.3 conformance probe for audio_mixer_test.cpp. See docs/audio-reverb.md.
using System;
using System.Collections;
using Unity.Collections;
using UnityEngine;
using UnityEngine.Audio;
#if UNITY_EDITOR
using System.Linq;
using System.Reflection;
using UnityEditor;
using UnityEditor.SceneManagement;
#endif

public sealed class ReverbProbe : MonoBehaviour
{
    public AudioMixerGroup[] groups;
    const int At = 4096;
    static readonly string[] Controls = {
        "Dry Level", "Room", "Room HF", "Decay Time", "Decay HF Ratio", "Reflections", "Reflect Delay",
        "Reverb", "Reverb Delay", "Diffusion", "Density", "HF Reference", "Room LF", "LF Reference"
    };

    void Update()
    {
        if (Time.frameCount > 2400) Application.Quit(2);
    }

    IEnumerator Start()
    {
        Time.captureFramerate = 50;
        if (!AudioRenderer.Start()) { Application.Quit(1); yield break; }
        gameObject.AddComponent<AudioListener>();
        var source = gameObject.AddComponent<AudioSource>();
        var mixer = groups[0].audioMixer;
        int rate = AudioSettings.outputSampleRate;
        var samples = new float[rate * 2];
        samples[At * 2] = samples[At * 2 + 1] = .125f;
        source.clip = AudioClip.Create("Impulse", rate, 2, rate, false);
        source.clip.SetData(samples, 0);
        var output = new float[rate * 4];

        double Energy(int startMs, int endMs)
        {
            double sum = 0;
            for (int i = 2 * (At + startMs * rate / 1000); i < 2 * (At + endMs * rate / 1000); i++)
                sum += output[i] * output[i];
            return 10 * Math.Log10(sum * 32 + 1e-20);
        }

        IEnumerator Measure(string label, int group = 0)
        {
            source.outputAudioMixerGroup = groups[group];
            int pos = 0;
            for (int i = -6; i < 90; i++)
            {
                if (i == 0) source.Play();
                yield return null;
                int n = AudioRenderer.GetSampleCountForCaptureFrame();
                using (var block = new NativeArray<float>(2 * n, Allocator.Temp))
                {
                    AudioRenderer.Render(block);
                    if (i >= 0) foreach (float v in block) output[pos++] = v;
                }
            }
            source.Stop();
            Debug.Log($"REVERB {label} dry={output[At * 2] * 8:R} wet={Energy(1, 1000):F2} " +
                      $"early={Energy(19, 50):F2} mid={Energy(250, 500):F2} tail={Energy(500, 1000):F2}");
        }

        void Set(string name, float value)
        {
            if (!mixer.SetFloat(name, value)) throw new InvalidOperationException(name);
        }

        try
        {
            Debug.Log($"REVERB {rate} Hz {AudioSettings.speakerMode}");
            yield return Measure("snapshot");
            yield return Measure("bypass", 1);
            yield return Measure("group bypass", 2);
            foreach (int dry in new[] { 0, -1200, -8000, -10000 })
            {
                Set("Dry Level", dry);
                yield return Measure("dry " + dry);
            }
            mixer.ClearFloat("Dry Level");
            yield return Measure("restored");
            Set("Dry Level", -10000);
            Set("Room", 0);
            Set("Decay HF Ratio", 1);
            yield return Measure("late");
            Set("Room", -600);
            yield return Measure("room -600");
            Set("Room", 0);
            Set("Reverb", -600);
            yield return Measure("late -600");
            Set("Reverb", 0);
            Set("Room HF", -3000);
            yield return Measure("HF -3000");
            Set("Room HF", 0);
            Set("Decay Time", .35f);
            yield return Measure("short");
            Set("Reverb", -10000);
            Set("Reflections", 0);
            yield return Measure("early");
        }
        finally
        {
            source.Stop();
            AudioRenderer.Stop();
            Application.Quit();
        }
    }

#if UNITY_EDITOR
    // Unity has no public mixer authoring API. Only the fixture builder needs editor-internal controllers.
    const BindingFlags Flags = BindingFlags.Instance | BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic;

    static Type Controller(string name) => AppDomain.CurrentDomain.GetAssemblies()
        .Select(a => a.GetType("UnityEditor.Audio." + name)).First(t => t != null);

    static object Call(object target, string name, params object[] args) =>
        target.GetType().GetMethod(name, Flags).Invoke(target, args);

    static AudioMixerGroup Add(AudioMixer mixer, string name)
    {
        var group = (AudioMixerGroup)Call(mixer, "CreateNewGroup", name, false);
        Call(mixer, "AddChildToParent", group, Call(mixer, "get_masterGroup"));
        var effect = (UnityEngine.Object)Activator.CreateInstance(Controller("AudioMixerEffectController"),
            Flags, null, new object[] { "SFX Reverb" }, null);
        Call(effect, "PreallocateGUIDs");
        Call(group, "InsertEffect", effect, 1);
        AssetDatabase.AddObjectToAsset(effect, mixer);
        if (name == "Bypass") Call(effect, "set_bypass", true);
        if (name == "GroupOff") Call(group, "set_bypassEffects", true);
        if (name == "Wet")
        {
            var parameter = Controller("ExposedAudioParameter");
            var exposed = Array.CreateInstance(parameter, Controls.Length);
            for (int i = 0; i < Controls.Length; i++)
            {
                var item = Activator.CreateInstance(parameter);
                parameter.GetField("guid", Flags).SetValue(item, Call(effect, "GetGUIDForParameter", Controls[i]));
                parameter.GetField("name", Flags).SetValue(item, Controls[i]);
                exposed.SetValue(item, i);
            }
            Call(mixer, "set_exposedParameters", exposed);
        }
        Call(effect, "SetValueForParameter", mixer, Call(mixer, "get_TargetSnapshot"), "Dry Level", -600f);
        EditorUtility.SetDirty(group);
        EditorUtility.SetDirty(effect);
        return group;
    }

    public static void Build()
    {
        var scene = EditorSceneManager.NewScene(NewSceneSetup.EmptyScene);
        const string path = "Assets/Room.mixer";
        AssetDatabase.DeleteAsset(path);
        var mixer = (AudioMixer)Controller("AudioMixerController").GetMethod("CreateMixerControllerAtPath", Flags)
            .Invoke(null, new object[] { path });
        var probe = new GameObject("Reverb").AddComponent<ReverbProbe>();
        probe.groups = new[] { Add(mixer, "Wet"), Add(mixer, "Bypass"), Add(mixer, "GroupOff") };
        EditorUtility.SetDirty(mixer);
        AssetDatabase.SaveAssets();
        EditorSceneManager.SaveScene(scene, "Assets/Probe.unity");
        var result = BuildPipeline.BuildPlayer(new[] { "Assets/Probe.unity" }, "../player/Reverb.exe",
            BuildTarget.StandaloneWindows64, BuildOptions.None);
        if (result.summary.result != UnityEditor.Build.Reporting.BuildResult.Succeeded)
            throw new InvalidOperationException("Reverb probe build failed");
    }
#endif
}
