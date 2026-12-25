using System;
using System.Collections.Generic;
using System.Reflection;

// Pure-C# minimal Unity stubs so ResumeFade runs without external Unity DLLs.
namespace UnityEngine
{
    public enum AudioDataLoadState { Unloaded, Loading, Loaded, Failed }
    public enum FindObjectsSortMode { None, InstanceID }

    [AttributeUsage(AttributeTargets.Class)]
    public class DefaultExecutionOrderAttribute : Attribute
    {
        public DefaultExecutionOrderAttribute(int order) { }
    }

    public struct Vector3
    {
        public float x, y, z;
        public Vector3(float x, float y, float z) { this.x = x; this.y = y; this.z = z; }
        public static readonly Vector3 zero = new Vector3();
        public float magnitude { get { return (float)Math.Sqrt(x * x + y * y + z * z); } }
        public static Vector3 operator -(Vector3 a, Vector3 b) { return new Vector3(a.x - b.x, a.y - b.y, a.z - b.z); }
    }

    public static class Mathf
    {
        public static float Min(float a, float b) { return a < b ? a : b; }
        public static float Max(float a, float b) { return a > b ? a : b; }
        public static float Abs(float a) { return Math.Abs(a); }
        public static float Ceil(float a) { return (float)Math.Ceiling(a); }
        public static float Pow(float a, float b) { return (float)Math.Pow(a, b); }
        public static float Clamp(float v, float min, float max) { return v < min ? min : (v > max ? max : v); }
        public static float Clamp01(float v) { return Clamp(v, 0f, 1f); }
    }

    public class Object
    {
        public static void DontDestroyOnLoad(Object obj) { }
        public static void Destroy(Object obj) { }
        public static T[] FindObjectsByType<T>(FindObjectsSortMode mode) where T : Object { return new T[0]; }
        public static T[] FindObjectsOfType<T>() where T : Object { return new T[0]; }
    }

    public class Component : Object { public Transform transform; }
    public class Behaviour : Component { public bool enabled = true; }
    public class MonoBehaviour : Behaviour { }
    public class Transform : Component
    {
        public Vector3 position;
        public void SetParent(Transform parent, bool worldPositionStays) { }
    }
    public class GameObject : Object
    {
        public Transform transform = new Transform();
        public GameObject(string name) { }
        public T AddComponent<T>() where T : Component, new() { return new T(); }
    }
    public class Camera : Behaviour { public static Camera main { get { return null; } } }
    public class TextAsset : Object { public string text = ""; }
    public static class Resources
    {
        public static T Load<T>(string path) where T : Object { return null; }
        public static void UnloadAsset(Object asset) { }
    }
    public static class Application
    {
        public static string streamingAssetsPath = "";
        public static string dataPath = "";
        public static event Action quitting;
        public static void TriggerQuit() { if (quitting != null) quitting(); }
    }
    public static class AudioSettings { public static double dspTime; }
    public static class Time
    {
        public static int frameCount = 1;
        public static float unscaledDeltaTime = 0.02f;
        public static float realtimeSinceStartup = 0f;
    }
    public static class Debug
    {
        public static void Log(object msg) { }
        public static void LogWarning(object msg) { }
    }
    public class AudioClip : Object
    {
        public int samples;
        public int frequency;
        public AudioDataLoadState loadState = AudioDataLoadState.Loaded;
        public bool LoadAudioData() { return true; }
    }
    public class AudioSource : Component
    {
        public AudioClip clip;
        public bool loop;
        public bool playOnAwake;
        public float spatialBlend;
        public float dopplerLevel;
        public int timeSamples;
        public float volume;
        public float panStereo;
        public float pitch;
        public int priority = 128;
        public bool isPlaying;
        public void Play() { isPlaying = true; }
        public void PlayScheduled(double time) { isPlaying = true; }
        public void SetScheduledEndTime(double time) { }
        public void Stop() { isPlaying = false; }
    }
    public class AudioListener : Behaviour { public static float volume = 1f; }
}

namespace UnityEngine.SceneManagement
{
    public struct Scene { public int handle; public string name; }
    public enum LoadSceneMode { Single, Additive }
    public static class SceneManager
    {
        public static event Action<Scene, LoadSceneMode> sceneLoaded;
        public static event Action<Scene> sceneUnloaded;
        public static void FireLoaded() { if (sceneLoaded != null) sceneLoaded(new Scene(), LoadSceneMode.Single); }
        public static void FireUnloaded() { if (sceneUnloaded != null) sceneUnloaded(new Scene()); }
    }
}

namespace Radical.Fmod
{
    static class ResumeFade
    {
        static void Check(double resumeAt, bool expectLive)
        {
            // An active snapshot exposes any placement accidentally scheduled after the fade.
            var data = FmodJson.Deserialize(@"{
                ""events"":[{""snapshot"":-1,""length"":480000,""release"":1,
                             ""placements"":[{""instrument"":0,""length"":480000}]}],
                ""instruments"":[{""kind"":4,""snapshot"":0,""probability"":100}],""snapshots"":[{}]}");
            FmodRuntime.Data = data;
            var instance = new FmodInstance();
            instance.Reset(new FmodEvent { Data = data.events[0], Gain = 0.0001f });
            instance.State = FmodInstance.PLAYING;

            // A voice makes Stop(false) fade instead of stopping immediately. Pause drops it.
            var field = typeof(FmodInstance).GetField("voices", BindingFlags.NonPublic | BindingFlags.Instance);
            var voices = (List<FmodVoice>)field.GetValue(instance);
            voices.Add(new FmodVoice());
            UnityEngine.AudioSettings.dspTime = 0;
            instance.Stop(false);
            instance.SetPaused(true);
            if (!instance.Update(0) || voices.Count != 0) throw new Exception("pause failed");

            instance.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = resumeAt;
            bool live = instance.Update(resumeAt);
            if (voices.Count != 0 || FmodRuntime.Snapshots.Count != 0)
                throw new Exception("scheduled a placement after stop");
            if (live != expectLive || instance.State != (expectLive ? FmodInstance.STOPPING : FmodInstance.STOPPED))
                throw new Exception("resume at " + resumeAt + " returned " + live + " in state " + instance.State);
            if (live)
            {
                // The quiet event must accumulate only one frame of silence on resume.
                var silent = typeof(FmodInstance).GetField("silentFor", BindingFlags.NonPublic | BindingFlags.Instance);
                if ((float)silent.GetValue(instance) != UnityEngine.Time.unscaledDeltaTime) throw new Exception("advanced twice");
                if (instance.Update(1)) throw new Exception("fade never finished");
            }
        }

        static int Main()
        {
            try
            {
                Check(1, false);
                Check(2, false);
                Check(0.5, true);
                Console.WriteLine("RESUME_FADE_OK");
                return 0;
            }
            catch (Exception e) { Console.Error.WriteLine(e); return 1; }
        }
    }
}
