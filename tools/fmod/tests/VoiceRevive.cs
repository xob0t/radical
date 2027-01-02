using System;
using System.Collections.Generic;
using System.Reflection;

// Pure-C# stubs of UnityEngine types used by FmodRuntime / FmodInstance / FmodNative so we can execute
// the real voice allocation, stealing, virtualization, and revival state machine without UnityPlayer.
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

    public class Component : Object
    {
        public Transform transform;
    }

    public class Behaviour : Component
    {
        public bool enabled = true;
    }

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

    public class Camera : Behaviour
    {
        public static Camera main { get { return null; } }
    }

    public class TextAsset : Object
    {
        public string text = "";
    }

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

    public static class AudioSettings
    {
        public static double dspTime;
    }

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
        public int loadAudioDataCalls;
        public AudioDataLoadState loadState = AudioDataLoadState.Loaded;
        public bool LoadAudioData() { loadAudioDataCalls++; return true; }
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
        public double scheduledStart = -1;
        public double scheduledEnd = -1;
        public int playCount;
        public int stopCount;

        public void Play()
        {
            isPlaying = true;
            scheduledStart = -1;
            playCount++;
        }

        public void PlayScheduled(double time)
        {
            isPlaying = true;
            scheduledStart = time;
            playCount++;
        }

        public void SetScheduledEndTime(double time)
        {
            scheduledEnd = time;
        }

        public void Stop()
        {
            isPlaying = false;
            stopCount++;
        }
    }

    public class AudioListener : Behaviour
    {
        public static float volume = 1f;
    }
}

namespace UnityEngine.SceneManagement
{
    public struct Scene
    {
        public int handle;
        public string name;
    }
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
    static class VoiceRevive
    {
        static void Assert(bool cond, string msg)
        {
            if (!cond) throw new Exception("ASSERT FAILED: " + msg);
        }

        static FieldInfo Field(Type t, string name)
        {
            FieldInfo f = t.GetField(name, BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.Instance);
            if (f == null) throw new Exception("Missing field " + t.Name + "." + name);
            return f;
        }

        static List<FmodVoice> VoicesOf(FmodInstance inst)
        {
            return (List<FmodVoice>)Field(typeof(FmodInstance), "voices").GetValue(inst);
        }

        static void SetupPool(int voiceCount, FmodData data, UnityEngine.AudioClip[] mockClips)
        {
            FmodConfig.ClassifyBus = delegate(string path, FmodBusCategory parent)
            {
                FmodBusCategory cat = FmodConfig.DefaultClassifyBus(path, parent);
                if ((cat & (FmodBusCategory.Music | FmodBusCategory.Environment)) != 0) return cat;
                if ((parent & FmodBusCategory.PlayerFeedback) != 0 ||
                    FmodConfig.IsBusPath(path, "bus:/SFX/Gameplay/Player") ||
                    FmodConfig.IsBusPath(path, "bus:/SFX/Gameplay/SkillHit") ||
                    FmodConfig.IsBusPath(path, "bus:/SFX/UI"))
                    return FmodBusCategory.PlayerFeedback;
                return cat;
            };
            FmodRuntime.Quitting = false;
            FmodRuntime.OnTick = null;
            FmodRuntime.VoiceHeadroom = 1f;
            FmodRuntime.BurstCoalesceEnabled = false;
            FmodRuntime.ResetSfxOpenBudget();
            FmodRuntime.Data = data;
            var buses = new FmodBus[data.buses.Length];
            for (int i = 0; i < buses.Length; i++)
            {
                var bus = new FmodBus { Data = data.buses[i], Index = i, Gain = FmodRuntime.Decibels(data.buses[i].volume), OwnGain = FmodRuntime.Decibels(data.buses[i].volume) };
                if (bus.Data.parent >= 0 && bus.Data.parent < i)
                {
                    bus.Parent = buses[bus.Data.parent];
                    bus.Gain *= bus.Parent.Gain;
                }
                FmodRuntime.ClassifyBus(bus);
                buses[i] = bus;
            }
            FmodRuntime.Buses = buses;
            FmodRuntime.Globals = new float[0];
            FmodRuntime.VcaVolumes = new float[0];
            FmodRuntime.Snapshots.Clear();

            var freeVoices = (List<FmodVoice>)Field(typeof(FmodRuntime), "freeVoices").GetValue(null);
            var usedVoices = (List<FmodVoice>)Field(typeof(FmodRuntime), "usedVoices").GetValue(null);
            var updating = (List<FmodInstance>)Field(typeof(FmodRuntime), "updating").GetValue(null);
            var standbyEvents = (List<FmodEvent>)Field(typeof(FmodRuntime), "standbyEvents").GetValue(null);
            freeVoices.Clear();
            usedVoices.Clear();
            updating.Clear();
            standbyEvents.Clear();
            Field(typeof(FmodRuntime), "streams").SetValue(null, 0);
            Field(typeof(FmodRuntime), "envStreams").SetValue(null, 0);
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            Field(typeof(FmodRuntime), "maxEnvStreamsOverride").SetValue(null, -1);
            Field(typeof(FmodRuntime), "isVita").SetValue(null, false);
            Field(typeof(FmodRuntime), "host").SetValue(null, null);
            Field(typeof(FmodRuntime), "lastUpdateFrame").SetValue(null, -1);
            FmodRuntime.TickSerial = 0;
            Field(typeof(FmodRuntime), "clips").SetValue(null, mockClips);
            ((Dictionary<int, HashSet<int>>)Field(typeof(FmodRuntime), "scenePinnedClips").GetValue(null)).Clear();
            Field(typeof(FmodRuntime), "scenePreloadedSamples").SetValue(null, 0L);
            Field(typeof(FmodRuntime), "scenePreloadedStreams").SetValue(null, 0);
            ((List<FmodInstance>)Field(typeof(FmodNative), "slots").GetValue(null)).Clear();

            for (int i = 0; i < voiceCount; i++)
                freeVoices.Add(new FmodVoice { Source = new UnityEngine.AudioSource() });

            FmodRuntime.Events = new FmodEvent[data.events.Length];
            for (int i = 0; i < data.events.Length; i++)
            {
                FmodEventData ed = data.events[i];
                var ev = new FmodEvent { Data = ed, Index = i, Gain = FmodRuntime.Decibels(ed.volume) };
                if (ed.transitions != null)
                    for (int t = 0; t < ed.transitions.Length; t++) ev.HasStoppingTransition |= ed.transitions[t].stopping;
                if (ed.bus >= 0 && ed.bus < buses.Length)
                {
                    ev.Bus = buses[ed.bus];
                    ev.IsMusic = ev.Bus.IsMusic;
                    ev.IsEnvironment = ev.Bus.IsEnvironment;
                    ev.IsPlayerFeedback = ev.Bus.IsPlayerFeedback;
                }
                FmodRuntime.Events[i] = ev;
                FmodRuntime.EventClips(ev);
            }
        }

        static FmodInstance StartEvent(int eventIndex, double now)
        {
            UnityEngine.AudioSettings.dspTime = now;
            var inst = new FmodInstance();
            inst.Reset(FmodRuntime.Events[eventIndex]);
            inst.StartAt(now, 0);
            return inst;
        }

        // Scenario 1: Long sync cutscene track + looping BGM (sync loop & async loop) stolen by loud SFX burst,
        // then automatically revived at current cursor once burst ends.
        static void TestCutsceneAndBgmReviveAfterBurst()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":2880000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":-1,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/CutsceneSync"",""snapshot"":-1,""length"":2880000,""volume"":-3,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":2880000,""async"":false,""volume"":0}]},
                    {""path"":""event:/BgmSyncLoop"",""snapshot"":-1,""length"":480000,""volume"":-8,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":480000,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":456000,""end"":456000,""destination"":0,""chance"":100}]},
                    {""path"":""event:/BgmAsyncLoop"",""snapshot"":-1,""length"":480000,""volume"":-8,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":480000,""async"":true,""volume"":0}],
                     ""transitions"":[{""start"":456000,""end"":456000,""destination"":0,""chance"":100}]},
                    {""path"":""event:/LoudEyeBurst"",""snapshot"":-1,""length"":48000,""volume"":3,
                     ""placements"":[{""instrument"":3,""start"":0,""length"":48000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 2880000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
            };
            SetupPool(4, data, clips);

            FmodInstance cutscene = StartEvent(0, 0.0);
            FmodInstance bgmSync = StartEvent(1, 0.0);
            FmodInstance bgmAsync = StartEvent(2, 0.0);

            Assert(VoicesOf(cutscene).Count == 1, "cutscene initially has 1 voice");
            Assert(VoicesOf(bgmSync).Count == 1, "bgmSync initially has 1 voice");
            Assert(VoicesOf(bgmAsync).Count == 1, "bgmAsync initially has 1 voice");
            Assert(FmodRuntime.BusyVoices == 3, "3 voices busy initially");

            // Advance to t=5.0s; burst of 4 loud eyes steals all 3 voices.
            UnityEngine.Time.frameCount = 250;
            UnityEngine.AudioSettings.dspTime = 5.0;
            Assert(cutscene.Update(5.0), "cutscene alive at 5.0");
            Assert(bgmSync.Update(5.0), "bgmSync alive at 5.0");
            Assert(bgmAsync.Update(5.0), "bgmAsync alive at 5.0");

            var eyes = new FmodInstance[4];
            for (int i = 0; i < 4; i++) eyes[i] = StartEvent(3, 5.0);

            Assert(FmodRuntime.BusyVoices == 4, "all 4 voices taken by loud eyes");
            Assert(VoicesOf(cutscene).Count == 0, "cutscene voice stolen");
            Assert(VoicesOf(bgmSync).Count == 0, "bgmSync voice stolen");
            Assert(VoicesOf(bgmAsync).Count == 0, "bgmAsync voice stolen");

            // Mid-burst (t=5.5s): stolen instances stay alive and virtualized, no thrashing.
            UnityEngine.Time.frameCount = 275;
            UnityEngine.AudioSettings.dspTime = 5.5;
            for (int i = 0; i < 4; i++) Assert(eyes[i].Update(5.5), "eye alive at 5.5");
            Assert(cutscene.Update(5.5), "cutscene stays alive while stolen");
            Assert(bgmSync.Update(5.5), "bgmSync stays alive while stolen");
            Assert(bgmAsync.Update(5.5), "bgmAsync stays alive while stolen");
            Assert(VoicesOf(cutscene).Count == 0, "cutscene stays virtual during burst");
            Assert(VoicesOf(bgmSync).Count == 0, "bgmSync stays virtual during burst");
            Assert(VoicesOf(bgmAsync).Count == 0, "bgmAsync stays virtual during burst");
            Assert(cutscene.State == FmodInstance.PLAYING, "cutscene still PLAYING");
            Assert(bgmSync.State == FmodInstance.PLAYING, "bgmSync still PLAYING");
            Assert(bgmAsync.State == FmodInstance.PLAYING, "bgmAsync still PLAYING");

            // Post-burst (t=6.2s): loud eyes finish and free slots; cutscene and both BGMs revive!
            UnityEngine.Time.frameCount = 310;
            UnityEngine.AudioSettings.dspTime = 6.2;
            for (int i = 0; i < 4; i++) Assert(!eyes[i].Update(6.2), "eye finished at 6.2");
            Assert(FmodRuntime.BusyVoices == 0, "all eye voices freed");

            Assert(cutscene.Update(6.2), "cutscene alive at 6.2");
            Assert(bgmSync.Update(6.2), "bgmSync alive at 6.2");
            Assert(bgmAsync.Update(6.2), "bgmAsync alive at 6.2");

            Assert(VoicesOf(cutscene).Count == 1, "cutscene revived 1 voice");
            Assert(VoicesOf(bgmSync).Count == 1, "bgmSync revived 1 voice");
            Assert(VoicesOf(bgmAsync).Count == 1, "bgmAsync revived 1 voice");
            Assert(FmodRuntime.BusyVoices == 3, "3 voices busy after revival");

            // Sync tracks must resume at current cursor (6.2s = 297600 samples), not sample 0.
            int expectedSample = (int)(6.2 * 48000.0);
            int cutsceneSample = VoicesOf(cutscene)[0].Source.timeSamples;
            int bgmSyncSample = VoicesOf(bgmSync)[0].Source.timeSamples;
            Assert(Math.Abs(cutsceneSample - expectedSample) <= 64, "cutscene resumed at cursor: " + cutsceneSample);
            Assert(Math.Abs(bgmSyncSample - expectedSample) <= 64, "bgmSync resumed at cursor: " + bgmSyncSample);
            Assert(VoicesOf(cutscene)[0].Source.isPlaying, "cutscene source playing");
            Assert(VoicesOf(bgmAsync)[0].Source.isPlaying && VoicesOf(bgmAsync)[0].Source.loop, "bgmAsync looping & playing");
        }

        // Scenario 2: Stolen sync streaming track does not finish prematurely when StreamLookahead crosses data.length.
        static void TestNoPrematureFinishInLookaheadTail()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/SyncTenSec"",""snapshot"":-1,""length"":480000,""volume"":-6,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false,""volume"":0}]},
                    {""path"":""event:/LoudBlocker"",""snapshot"":-1,""length"":96000,""volume"":3,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };
            SetupPool(1, data, clips);

            FmodInstance track = StartEvent(0, 0.0);
            Assert(VoicesOf(track).Count == 1, "track started");

            // Steal at t=9.0s.
            UnityEngine.AudioSettings.dspTime = 9.0;
            Assert(track.Update(9.0), "track alive at 9.0");
            FmodInstance blocker = StartEvent(1, 9.0);
            Assert(VoicesOf(track).Count == 0, "track stolen at 9.0");

            // At t=9.6s: planPos crosses 10.0s (StreamLookahead=0.5s -> timelineDone=true), but cursor=9.6s < 10.0s.
            UnityEngine.AudioSettings.dspTime = 9.6;
            Assert(blocker.Update(9.6), "blocker alive at 9.6");
            Assert(track.Update(9.6), "track must NOT finish prematurely at 9.6s");
            Assert(track.State == FmodInstance.PLAYING, "track still PLAYING at 9.6s");

            // At t=10.1s: cursor >= data.length -> finishes cleanly.
            UnityEngine.AudioSettings.dspTime = 10.1;
            Assert(!track.Update(10.1), "track finishes after 10.0s");
            Assert(track.State == FmodInstance.STOPPED, "track STOPPED at 10.1s");
        }

        // Scenario 3: Sync placement with start > 0 dropped during lookahead revives with future scheduled DSP and sample 0.
        static void TestFutureScheduledPlacementRevive()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/DelayedStart"",""snapshot"":-1,""length"":259200,""volume"":-3,
                     ""placements"":[{""instrument"":0,""start"":19200,""length"":240000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ShortLoud"",""snapshot"":-1,""length"":4800,""volume"":3,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":4800,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
            };
            SetupPool(1, data, clips);

            FmodInstance blocker = StartEvent(1, 0.0);
            // Start DelayedStart while voice pool is full; StreamLookahead (0.5s) triggers placement at start=0.4s -> dropped.
            FmodInstance delayed = StartEvent(0, 0.0);
            Assert(VoicesOf(delayed).Count == 0, "delayed dropped at t=0.0");

            // Blocker ends by t=0.2s (before delayed placement's 0.4s start!).
            UnityEngine.AudioSettings.dspTime = 0.2;
            Assert(!blocker.Update(0.2), "blocker finished at 0.2");
            Assert(delayed.Update(0.2), "delayed alive at 0.2");
            Assert(VoicesOf(delayed).Count == 1, "delayed revived at 0.2");
            FmodVoice v = VoicesOf(delayed)[0];
            Assert(v.Source.timeSamples == 0, "future placement must start at sample 0, got " + v.Source.timeSamples);
            Assert(Math.Abs(v.StartDsp - 0.4) < 0.002, "future placement scheduled at 0.4s, got " + v.StartDsp);
            Assert(Math.Abs(v.Source.scheduledStart - 0.4) < 0.002, "PlayScheduled(0.4) called");
        }

        // Scenario 4: Multi-placement event where only the quieter placement is stolen revives without duplicating the louder one.
        static void TestPartialPlacementReviveNoDuplicate()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":-1,""volume"":-8,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":-3,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/TwoLayer"",""snapshot"":-1,""length"":480000,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":480000,""async"":true,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":480000,""async"":true,""volume"":0}
                     ],
                     ""transitions"":[{""start"":456000,""end"":456000,""destination"":0,""chance"":100}]},
                    {""path"":""event:/MidSfx"",""snapshot"":-1,""length"":48000,""volume"":0,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":48000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
            };
            SetupPool(2, data, clips);

            FmodInstance layered = StartEvent(0, 0.0);
            Assert(VoicesOf(layered).Count == 2, "both layers active");

            // MidSfx (-3 dB) steals only layer 1 (-8 dB), leaving layer 0 (0 dB) intact.
            FmodInstance mid = StartEvent(1, 1.0);
            Assert(VoicesOf(layered).Count == 1, "one layer survived");
            Assert(VoicesOf(layered)[0].Placement == 0, "louder placement 0 survived");
            FmodVoice survivingVoice = VoicesOf(layered)[0];

            // MidSfx ends at t=2.2s -> layer 1 revives, layer 0 is untouched (not duplicated!).
            UnityEngine.AudioSettings.dspTime = 2.2;
            Assert(!mid.Update(2.2), "mid ended");
            Assert(layered.Update(2.2), "layered alive");
            Assert(VoicesOf(layered).Count == 2, "both layers active again, count=" + VoicesOf(layered).Count);
            Assert(VoicesOf(layered)[0] == survivingVoice, "surviving voice untouched");
            Assert(VoicesOf(layered)[1].Placement == 1, "revived placement 1");
        }

        // Scenario 5: One-shot async placement stolen does NOT restart from sample 0; hysteresis prevents equal-gain ping-pong.
        static void TestOneShotNoRestartAndHysteresis()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/AsyncOneShot"",""snapshot"":-1,""length"":240000,""volume"":-6,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":240000,""async"":true,""volume"":0}]},
                    {""path"":""event:/LoudOneShot"",""snapshot"":-1,""length"":48000,""volume"":3,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/EqualSync"",""snapshot"":-1,""length"":480000,""volume"":-6,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":480000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
            };
            SetupPool(1, data, clips);

            FmodInstance oneShot = StartEvent(0, 0.0);
            Assert(VoicesOf(oneShot).Count == 1, "oneShot started");
            FmodInstance loud = StartEvent(1, 0.5);
            Assert(VoicesOf(oneShot).Count == 0, "oneShot stolen");

            UnityEngine.AudioSettings.dspTime = 2.0;
            Assert(!loud.Update(2.0), "loud finished");
            Assert(oneShot.Update(2.0), "oneShot timeline still running");
            Assert(VoicesOf(oneShot).Count == 0, "stolen async one-shot must NOT restart from 0");

            // Hysteresis: a fresh equal-gain trigger (eq2) steals the older voice (eq1), and the
            // virtualized voice (eq1) must NOT ping-pong revive back at equal gain.
            SetupPool(1, data, clips);
            FmodInstance eq1 = StartEvent(2, 0.0);
            FmodInstance eq2 = StartEvent(2, 0.0);
            Assert(VoicesOf(eq2).Count == 1 && VoicesOf(eq1).Count == 0, "fresh equal-gain eq2 steals older eq1");
            UnityEngine.AudioSettings.dspTime = 1.0;
            Assert(eq1.Update(1.0) && eq2.Update(1.0), "both alive");
            Assert(VoicesOf(eq2).Count == 1 && VoicesOf(eq1).Count == 0, "no equal-gain ping-pong revive steal");

            // If eq2 drops to -12 dB (Volume=0.25), eq1 (0 dB relative) revives and steals cleanly!
            eq2.Volume = 0.25f;
            UnityEngine.AudioSettings.dspTime = 1.1;
            Assert(eq2.Update(1.1), "eq2 updated with lower volume");
            Assert(eq1.Update(1.1), "eq1 revived over quieter eq2");
            Assert(VoicesOf(eq1).Count == 1 && VoicesOf(eq2).Count == 0, "louder virtualized voice stole quieter voice");
        }

        // Scenario 6 (Blocking #1): Loop transition with outgoing crossfade voice at MaxStreams cap (long BGM).
        // When a stream slot frees up before the crossfade finishes, the incoming epoch voice must revive without being
        // masked by the outgoing crossfade voice, and stay audible past crossfade end.
        static void TestLoopTransitionCrossfadeReviveAtStreamCap()
        {
            // Long BGM: sync streaming placement [0, 110.45s], loop transition at 107.4s -> 0 with 3.05s fadeOut & 1.0s fadeIn.
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":5301600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":5760000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":62400,""rate"":48000,""channels"":2,""stream"":true}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/StorySceneMusic"",""snapshot"":-1,""length"":5301600,""volume"":-6,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":5301600,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":5155200,""end"":5155200,""destination"":0,""fadeOut"":146400,""fadeIn"":48000,""chance"":100}]},
                    {""path"":""event:/LongStreamBlocker"",""snapshot"":-1,""length"":5760000,""volume"":0,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":5760000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ShortStreamBlocker"",""snapshot"":-1,""length"":62400,""volume"":0,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":62400,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 5301600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 5760000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 62400, frequency = 48000 },
            };
            // Plenty of voice slots (24), so only MaxStreams (12) constrains stream allocation.
            SetupPool(24, data, clips);

            FmodInstance music = StartEvent(0, 0.0);
            Assert(VoicesOf(music).Count == 1, "music started with 1 voice");
            int epoch1 = VoicesOf(music)[0].Occurrence;

            // At t=106.0s, fill the remaining 11 stream slots (10 long blockers + 1 short blocker ending at 107.3s).
            UnityEngine.AudioSettings.dspTime = 106.0;
            Assert(music.Update(106.0), "music alive at 106.0");
            int longCount = FmodRuntime.MaxStreams - 2;
            var longBlockers = new FmodInstance[longCount];
            for (int i = 0; i < longCount; i++) longBlockers[i] = StartEvent(1, 106.0);
            FmodInstance shortBlocker = StartEvent(2, 106.0);
            Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == FmodRuntime.MaxStreams, "at MaxStreams cap");

            // At t=107.0s (within 0.5s StreamLookahead of 107.4s loop jump), outgoing voice gets fadeOut [107.4..110.45],
            // while incoming epoch 2 voice fails to allocate due to stream cap.
            UnityEngine.AudioSettings.dspTime = 107.0;
            Assert(music.Update(107.0), "music alive at 107.0");
            Assert(VoicesOf(music).Count == 1, "only outgoing crossfade voice exists at 107.0");
            Assert(VoicesOf(music)[0].Occurrence == epoch1 && VoicesOf(music)[0].FadeOutEnd > 110.4, "outgoing voice fading out");

            // Step another frame while still capped (107.1s): HasVoice must NOT miscount outgoing voice and clear needsRevive!
            UnityEngine.AudioSettings.dspTime = 107.1;
            Assert(music.Update(107.1), "music alive at 107.1");
            Assert(VoicesOf(music).Count == 1, "still only outgoing voice at 107.1");

            // At t=107.32s, shortBlocker finishes and frees 1 stream slot! Incoming epoch 2 voice MUST revive!
            UnityEngine.AudioSettings.dspTime = 107.32;
            Assert(!shortBlocker.Update(107.32), "shortBlocker ended at 107.32");
            Assert(music.Update(107.32), "music alive at 107.32");
            Assert(VoicesOf(music).Count == 2, "incoming loop voice revived alongside outgoing crossfade, count=" + VoicesOf(music).Count);
            FmodVoice incoming = VoicesOf(music)[1];
            Assert(incoming.Occurrence > epoch1, "incoming voice has newer epoch");
            Assert(incoming.Source.timeSamples == 0, "incoming voice starts at sample 0");
            Assert(Math.Abs(incoming.StartDsp - 107.4) < 0.002, "incoming voice scheduled at jumpDsp 107.4, got " + incoming.StartDsp);
            Assert(Math.Abs(incoming.FadeInEnd - 108.4) < 0.002, "incoming voice preserves jump fadeIn, got " + incoming.FadeInEnd);

            // Advance past crossfade end (110.45s) and through 120.0s: outgoing ends, incoming stays audible!
            double[] times = { 108.5, 110.5, 115.0, 120.0 };
            for (int t = 0; t < times.Length; t++)
            {
                double now = times[t];
                UnityEngine.AudioSettings.dspTime = now;
                for (int i = 0; i < longBlockers.Length; i++) longBlockers[i].Update(now);
                Assert(music.Update(now), "music alive at " + now);
                if (now >= 110.5)
                {
                    Assert(VoicesOf(music).Count == 1, "exactly 1 live voice after crossfade at " + now + ", got " + VoicesOf(music).Count);
                    Assert(VoicesOf(music)[0] == incoming, "incoming voice survived past crossfade at " + now);
                    Assert(incoming.Source.isPlaying && incoming.AudibleVolume > 0.1f, "incoming voice audible at " + now);
                }
            }
        }

        // Scenario 7 (Blocking #2): Two equal-gain instances with attack > 0 competing for 1 slot never ping-pong,
        // and reviving a voice stolen mid-attack preserves elapsed attack progress instead of resetting to 0.
        static void TestAttackEnvelopeHysteresisNoPingPong()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""attack"":0.2,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/BossA_Attack_StartUp"",""snapshot"":-1,""length"":240000,""volume"":0,""attack"":0.2,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":0}]},
                    {""path"":""event:/LoudInterrupt"",""snapshot"":-1,""length"":2880,""volume"":6,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":2880,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
            };
            SetupPool(1, data, clips);

            FmodInstance instA = StartEvent(0, 0.0);
            Assert(VoicesOf(instA).Count == 1, "instA acquires sole slot");
            UnityEngine.AudioSource soleSource = VoicesOf(instA)[0].Source;
            Assert(soleSource.playCount == 1, "initial playCount == 1");

            // Second identical instance starts during instA's attack envelope (t=0.01s):
            // fresh non-reviving trigger steals older equal-gain instA once, then zero ping-pong!
            UnityEngine.AudioSettings.dspTime = 0.01;
            Assert(instA.Update(0.01), "instA alive at 0.01");
            FmodInstance instB = StartEvent(0, 0.01);
            Assert(VoicesOf(instB).Count == 1 && VoicesOf(instA).Count == 0, "fresh equal-gain instB steals older instA");
            Assert(soleSource.playCount == 2, "one fresh-trigger steal, playCount == 2");

            // Step 12 frames over 120 ms: zero ping-pong, playCount stays 2, instB's attack ramps monotonically.
            float prevVol = soleSource.volume;
            for (int step = 2; step <= 14; step++)
            {
                double now = step * 0.01;
                UnityEngine.AudioSettings.dspTime = now;
                Assert(instA.Update(now), "instA alive at " + now);
                Assert(instB.Update(now), "instB alive at " + now);
                Assert(VoicesOf(instB).Count == 1 && VoicesOf(instA).Count == 0, "no ping-pong at t=" + now);
                Assert(soleSource.playCount == 2, "zero extra starts at t=" + now + ", got " + soleSource.playCount);
                Assert(soleSource.volume >= prevVol, "attack volume ramps monotonically at t=" + now);
                prevVol = soleSource.volume;
            }
            Assert(soleSource.volume > 0.35f, "instB actually ramped up, vol=" + soleSource.volume);

            // Part B: Steal instA mid-attack (t=0.04s) with louder interrupt (ends at 0.10s), then verify revival at 0.11s
            // continues attack from ~55% instead of resetting attack to 0!
            SetupPool(1, data, clips);
            FmodInstance attacker = StartEvent(0, 0.0);
            Assert(VoicesOf(attacker).Count == 1, "attacker started");

            UnityEngine.AudioSettings.dspTime = 0.04;
            Assert(attacker.Update(0.04), "attacker alive at 0.04");
            FmodInstance loud = StartEvent(1, 0.04); // length 2880 samples = 0.06s -> ends at 0.10s
            Assert(VoicesOf(attacker).Count == 0 && VoicesOf(loud).Count == 1, "loud stole attacker at 0.04");

            for (int step = 5; step <= 11; step++)
            {
                double now = step * 0.01;
                UnityEngine.AudioSettings.dspTime = now;
                loud.Update(now);
                Assert(attacker.Update(now), "attacker alive at " + now);
            }
            Assert(VoicesOf(attacker).Count == 1, "attacker revived at 0.11");
            FmodVoice revived = VoicesOf(attacker)[0];
            Assert(Math.Abs(revived.AttackStartDsp - 0.0) < 1e-4, "instrument AttackStartDsp preserved at 0.0, got " + revived.AttackStartDsp);
            // Both event attack (0.11/0.2 = 0.55) and instrument attack (0.11/0.2 = 0.55) -> combined ~0.3025 (not 0!).
            Assert(revived.Source.volume > 0.25f, "attack did not reset to 0 on revival, vol=" + revived.Source.volume);
        }

        // Scenario 8 (Blocking #3): Multi-instrument revival mid-clip preserves picked leaf, rolled randoms, and elapsed offset.
        static void TestMultiInstrumentRevivePreservesLeafRandomsAndOffset()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":21600,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":1,""clip"":-1,""loopCount"":0,""volume"":0,""volumeRandom"":6,""pitch"":0,""pitchRandom"":4,""startOffset"":5,""startOffsetRandom"":10,""shuffle"":false,""children"":[1,2,3],""probability"":100},
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":-1,""volumeRandom"":3,""pitch"":1,""pitchRandom"":2,""trim"":240,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-2,""volumeRandom"":3,""pitch"":-1,""pitchRandom"":2,""trim"":480,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":-3,""volumeRandom"":3,""pitch"":2,""pitchRandom"":2,""trim"":720,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/CampfirePropMulti"",""snapshot"":-1,""length"":240000,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":0}]},
                    {""path"":""event:/LoudShort"",""snapshot"":-1,""length"":21600,""volume"":12,
                     ""placements"":[{""instrument"":4,""start"":0,""length"":21600,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 21600, frequency = 48000 },
            };
            SetupPool(1, data, clips);

            FmodInstance multi = StartEvent(0, 0.0);
            Assert(VoicesOf(multi).Count == 1, "multi started");
            FmodVoice orig = VoicesOf(multi)[0];
            int origClip = orig.Clip;
            int origLeaf = orig.LeafInstrument;
            float origDb = orig.Db;
            float origPitch = orig.Pitch;
            float origRatio = orig.Ratio;
            float origStartOffset = orig.StartOffset;
            int origSample0 = orig.Source.timeSamples;

            // Steal at t=0.20s with 0.45s loud blocker (ends at 0.65s).
            UnityEngine.AudioSettings.dspTime = 0.20;
            Assert(multi.Update(0.20), "multi alive at 0.20");
            FmodInstance loud = StartEvent(1, 0.20);
            Assert(VoicesOf(multi).Count == 0 && VoicesOf(loud).Count == 1, "multi stolen at 0.20");

            // At t=0.66s, loud finishes -> multi revives!
            UnityEngine.AudioSettings.dspTime = 0.66;
            Assert(!loud.Update(0.66), "loud finished at 0.66");
            Assert(multi.Update(0.66), "multi alive at 0.66");
            Assert(VoicesOf(multi).Count == 1, "multi revived at 0.66");

            FmodVoice revived = VoicesOf(multi)[0];
            Assert(revived.Clip == origClip, "revival kept same clip: " + revived.Clip + " vs " + origClip);
            Assert(revived.LeafInstrument == origLeaf, "revival kept same leaf: " + revived.LeafInstrument + " vs " + origLeaf);
            Assert(Math.Abs(revived.Db - origDb) < 1e-5f, "revival kept same rolled Db");
            Assert(Math.Abs(revived.Pitch - origPitch) < 1e-5f, "revival kept same rolled Pitch");
            Assert(Math.Abs(revived.StartOffset - origStartOffset) < 1e-5f, "revival kept same rolled StartOffset");
            int expectedSample = origSample0 + (int)(0.66 * 48000.0 * origRatio);
            Assert(Math.Abs(revived.Source.timeSamples - expectedSample) <= 64,
                "revival resumed at elapsed offset (" + expectedSample + "), got " + revived.Source.timeSamples);
        }

        // Scenario 9 (Blocking #4): Pausing & resuming an async one-shot (Limb_Grow-style) BOTH before deferred playback
        // (pendingStart) AND mid-playback resumes audibly at the paused position and finishes cleanly without replaying finished ones.
        static void TestAsyncOneShotPauseAndResume()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":1,""clip"":-1,""loopCount"":0,""volume"":0,""shuffle"":false,""children"":[1,2],""probability"":100},
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":-1,""volumeRandom"":2,""pitch"":0,""pitchRandom"":1,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-2,""volumeRandom"":2,""pitch"":0,""pitchRandom"":1,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/Limb_Grow"",""snapshot"":-1,""length"":96000,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""volume"":0}]},
                    {""path"":""event:/LongTimelineShortAsync"",""snapshot"":-1,""length"":240000,""volume"":0,
                     ""placements"":[{""instrument"":3,""start"":0,""length"":240000,""async"":true,""volume"":0}]},
                    {""path"":""event:/ShortBoxLongAsyncTail"",""snapshot"":-1,""length"":19200,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":19200,""async"":true,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
            };
            SetupPool(4, data, clips);

            // Part A: Pause BEFORE deferred playback (pendingStart == true), then unpause -> must start from sample 0!
            UnityEngine.AudioSettings.dspTime = 0.0;
            var arm = new FmodInstance();
            arm.Reset(FmodRuntime.Events[0]);
            arm.Start();
            Assert(arm.PendingStart, "arm is pendingStart after Start()");
            arm.SetPaused(true);

            // First Update runs BeginDeferredPlayback while paused.
            Assert(arm.Update(0.0), "arm stays alive paused on BeginDeferredPlayback");
            Assert(!arm.PendingStart && arm.EffectivePaused, "arm deferred-paused cleanly");
            Assert(VoicesOf(arm).Count == 0, "no voices while paused before first run");

            // Remain paused for 2s, then unpause at t=2.0s.
            UnityEngine.AudioSettings.dspTime = 1.0;
            Assert(arm.Update(1.0), "arm stays paused at 1.0");
            arm.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 2.0;
            Assert(arm.Update(2.0), "arm starts playing on unpause from pendingStart");
            Assert(!arm.EffectivePaused, "arm unpaused");
            Assert(VoicesOf(arm).Count == 1, "arm spawned its async one-shot voice on first unpause!");

            FmodVoice firstVoice = VoicesOf(arm)[0];
            int origClip = firstVoice.Clip;
            int origLeaf = firstVoice.LeafInstrument;
            float origDb = firstVoice.Db;
            float origRatio = firstVoice.Ratio;
            Assert(firstVoice.Source.isPlaying && firstVoice.Source.timeSamples == 0, "arm started at sample 0");

            // Part B: Pause MID-PLAYBACK at t=2.6s (0.6s elapsed), stay paused until t=10.0s, then resume!
            UnityEngine.AudioSettings.dspTime = 2.6;
            arm.SetPaused(true);
            Assert(arm.Update(2.6), "arm paused mid-playback at 2.6");
            Assert(arm.EffectivePaused && VoicesOf(arm).Count == 0, "arm voice freed on pause");

            UnityEngine.AudioSettings.dspTime = 6.0;
            Assert(arm.Update(6.0), "arm still paused at 6.0");

            arm.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 10.0;
            Assert(arm.Update(10.0), "arm resumed mid-playback at 10.0");
            Assert(VoicesOf(arm).Count == 1, "arm restored async one-shot voice on resume!");
            FmodVoice resumed1 = VoicesOf(arm)[0];
            Assert(resumed1.Source.isPlaying, "resumed voice is playing");
            Assert(resumed1.Clip == origClip && resumed1.LeafInstrument == origLeaf, "resumed voice kept exact leaf");
            Assert(Math.Abs(resumed1.Db - origDb) < 1e-5f, "resumed voice kept exact rolled Db");
            int expectedSample1 = (int)(0.6 * 48000.0 * origRatio);
            Assert(Math.Abs(resumed1.Source.timeSamples - expectedSample1) <= 64,
                "resumed at 0.6s (" + expectedSample1 + "), got " + resumed1.Source.timeSamples);

            // Pause a SECOND time at t=10.5s (+0.5s -> 1.1s total elapsed) and resume at t=15.0s!
            UnityEngine.AudioSettings.dspTime = 10.5;
            arm.SetPaused(true);
            Assert(arm.Update(10.5), "arm paused second time at 10.5");
            Assert(VoicesOf(arm).Count == 0, "voice freed on second pause");

            arm.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 15.0;
            Assert(arm.Update(15.0), "arm resumed second time at 15.0");
            Assert(VoicesOf(arm).Count == 1, "arm restored voice on second resume");
            FmodVoice resumed2 = VoicesOf(arm)[0];
            int expectedSample2 = (int)(1.1 * 48000.0 * origRatio);
            Assert(Math.Abs(resumed2.Source.timeSamples - expectedSample2) <= 64,
                "resumed at 1.1s (" + expectedSample2 + "), got " + resumed2.Source.timeSamples);

            // Simulate natural clip completion in Unity (remaining ~0.9s finishes by t=16.5s) -> finishes cleanly!
            resumed2.Source.isPlaying = false;
            UnityEngine.AudioSettings.dspTime = 16.5;
            Assert(!arm.Update(16.5), "arm finishes cleanly after resumed voice ends");
            Assert(arm.State == FmodInstance.STOPPED && VoicesOf(arm).Count == 0, "arm STOPPED cleanly");

            // Part C: An async one-shot that ALREADY finished before pause must NOT replay on resume.
            UnityEngine.AudioSettings.dspTime = 20.0;
            FmodInstance doneShot = StartEvent(1, 20.0);
            Assert(VoicesOf(doneShot).Count == 1, "doneShot started");
            VoicesOf(doneShot)[0].Source.isPlaying = false;
            UnityEngine.AudioSettings.dspTime = 21.2;
            Assert(doneShot.Update(21.2), "doneShot timeline still running after 1s clip finished");
            Assert(VoicesOf(doneShot).Count == 0, "finished async voice removed");

            doneShot.SetPaused(true);
            UnityEngine.AudioSettings.dspTime = 22.0;
            Assert(doneShot.Update(22.0), "doneShot paused at 22.0");
            doneShot.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 23.0;
            Assert(doneShot.Update(23.0), "doneShot resumed at 23.0");
            Assert(VoicesOf(doneShot).Count == 0, "already-finished async one-shot must NOT replay on resume");

            // Part D: Async one-shot paused in its tail (past placement.end and event.length) still restores & finishes cleanly.
            UnityEngine.AudioSettings.dspTime = 30.0;
            FmodInstance tailShot = StartEvent(2, 30.0);
            Assert(VoicesOf(tailShot).Count == 1, "tailShot started");
            float tailRatio = VoicesOf(tailShot)[0].Ratio;
            int tailClip = VoicesOf(tailShot)[0].Clip;
            UnityEngine.AudioSettings.dspTime = 30.6;
            Assert(tailShot.Update(30.6), "tailShot still alive past 0.4s placement end while 2.0s clip plays");
            tailShot.SetPaused(true);
            Assert(tailShot.Update(30.6), "tailShot paused in tail at 30.6");
            Assert(VoicesOf(tailShot).Count == 0, "tailShot voice freed on pause");

            tailShot.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 35.0;
            Assert(tailShot.Update(35.0), "tailShot must NOT finish prematurely on resume in tail");
            Assert(VoicesOf(tailShot).Count == 1, "tailShot restored voice in tail");
            Assert(VoicesOf(tailShot)[0].Clip == tailClip, "tailShot kept exact clip");
            int expectedTailSample = (int)(0.6 * 48000.0 * tailRatio);
            Assert(Math.Abs(VoicesOf(tailShot)[0].Source.timeSamples - expectedTailSample) <= 64,
                "tailShot resumed at 0.6s (" + expectedTailSample + "), got " + VoicesOf(tailShot)[0].Source.timeSamples);
            VoicesOf(tailShot)[0].Source.isPlaying = false;
            UnityEngine.AudioSettings.dspTime = 36.5;
            Assert(!tailShot.Update(36.5), "tailShot finishes cleanly after tail clip ends");
            Assert(tailShot.State == FmodInstance.STOPPED, "tailShot STOPPED");
        }

        // Scenario 10 (Non-blocking Nit): Stolen long stream with 350 ms remaining in StreamLookahead tail revives cleanly
        // when a slot frees up even though Placements() already crossed placement.end at the lookahead horizon.
        static void TestStolenStreamRevivesInLookaheadTail()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":31200,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/CutsceneTrack01"",""snapshot"":-1,""length"":480000,""volume"":-6,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ShortLoudBlocker"",""snapshot"":-1,""length"":31200,""volume"":3,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":31200,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 31200, frequency = 48000 },
            };
            SetupPool(1, data, clips);

            FmodInstance track = StartEvent(0, 0.0);
            Assert(VoicesOf(track).Count == 1, "CutsceneTrack01 started");

            // Steal at t=9.0s with 0.65s blocker (ends at 9.65s, leaving 350 ms before 10.0s).
            UnityEngine.AudioSettings.dspTime = 9.0;
            Assert(track.Update(9.0), "track alive at 9.0");
            FmodInstance blocker = StartEvent(1, 9.0);
            Assert(VoicesOf(track).Count == 0, "track stolen at 9.0");

            // At t=9.55s, StreamLookahead (0.5s) crosses 10.0s -> Placements() runs EndPlacement(0, 10.0, 0) & clears active[0]!
            UnityEngine.AudioSettings.dspTime = 9.55;
            Assert(blocker.Update(9.55), "blocker alive at 9.55");
            Assert(track.Update(9.55), "track stays alive in lookahead tail at 9.55");
            Assert(VoicesOf(track).Count == 0, "still virtual while blocked at 9.55");

            // At t=9.65s (350 ms left!), blocker finishes and frees the slot -> track MUST revive!
            UnityEngine.AudioSettings.dspTime = 9.65;
            Assert(!blocker.Update(9.65), "blocker finished at 9.65");
            Assert(track.Update(9.65), "track alive at 9.65");
            Assert(VoicesOf(track).Count == 1, "track revived in last 350 ms of lookahead tail!");
            FmodVoice revived = VoicesOf(track)[0];
            int expectedSample = (int)(9.65 * 48000.0);
            Assert(Math.Abs(revived.Source.timeSamples - expectedSample) <= 64,
                "revived at 9.65s (" + expectedSample + "), got " + revived.Source.timeSamples);
            Assert(Math.Abs(revived.EndDsp - 10.0) < 0.005, "revived voice ends cleanly at 10.0s, got " + revived.EndDsp);

            // At t=10.05s, track finishes cleanly.
            UnityEngine.AudioSettings.dspTime = 10.05;
            Assert(!track.Update(10.05), "track finished at 10.05");
            Assert(track.State == FmodInstance.STOPPED && VoicesOf(track).Count == 0, "track STOPPED cleanly");
        }

        // Scenario 11 (Re-review Blocking #1): Pausing inside the StreamLookahead window before a loop crossfade
        // (StoryScene paused at 107.12s before 107.448s loop jump, resumed 2s later) must preserve the outgoing
        // voice's full gain (not reuse the incoming occurrence's FadeInEnd) AND schedule the incoming crossfade cleanly.
        static void TestPauseBeforeLoopCrossfadePreservesOutgoingGain()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":5316924,""rate"":48000,""channels"":2,""stream"":true}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/2D/Music/StoryScene"",""snapshot"":-1,""length"":5316924,""volume"":-8,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":5316924,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":5157504,""end"":5157504,""destination"":0,""fadeOut"":144000,""fadeIn"":144000,""chance"":100}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 5316924, frequency = 48000 },
            };
            SetupPool(4, data, clips);

            FmodInstance music = StartEvent(0, 0.0);
            Assert(VoicesOf(music).Count == 1, "StoryScene started");
            float expectedGain = (float)Math.Pow(10.0, -8.0 / 20.0); // ~0.3981

            // Advance into StreamLookahead window (0.5s) just before the 107.448s (5157504 / 48000) loop jump.
            // At t=107.12s, Plan(107.62s) schedules the incoming crossfade voice at 107.448s (FadeInEnd=110.448s).
            UnityEngine.AudioSettings.dspTime = 107.12;
            Assert(music.Update(107.12), "StoryScene alive at 107.12");
            Assert(VoicesOf(music).Count == 2, "both outgoing and lookahead incoming voices exist at 107.12");
            Assert(Math.Abs(VoicesOf(music)[0].Volume - expectedGain) < 0.01f,
                "outgoing voice at full ~0.398 gain before pause, got " + VoicesOf(music)[0].Volume);

            // Pause at 107.12s and resume 2s later at 109.12s.
            music.SetPaused(true);
            Assert(music.Update(107.12), "StoryScene paused at 107.12");
            Assert(VoicesOf(music).Count == 0, "voices freed on pause");

            music.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 109.12;
            Assert(music.Update(109.12), "StoryScene resumed at 109.12");
            Assert(VoicesOf(music).Count == 2, "resumed outgoing + rescheduled lookahead incoming voice at 109.12");

            FmodVoice outVoice = null, inVoice = null;
            foreach (FmodVoice v in VoicesOf(music))
            {
                if (v.StartDsp <= 109.13) outVoice = v;
                else inVoice = v;
            }
            Assert(outVoice != null && inVoice != null, "found both outgoing and future incoming voice after resume");
            Assert(outVoice.FadeInEnd == 0, "outgoing voice must NOT inherit incoming FadeInEnd, got " + outVoice.FadeInEnd);
            Assert(Math.Abs(outVoice.Volume - expectedGain) < 0.01f,
                "outgoing voice retains ~0.398 gain immediately on resume, got " + outVoice.Volume);
            Assert(Math.Abs(inVoice.StartDsp - 109.448) < 0.01 && Math.Abs(inVoice.FadeInEnd - 112.448) < 0.01,
                "incoming voice scheduled cleanly at 109.448..112.448, got " + inVoice.StartDsp + ".." + inVoice.FadeInEnd);

            // Advance 0.15s (109.27s, still before 109.448s boundary) -> outgoing voice must stay at ~0.398!
            UnityEngine.AudioSettings.dspTime = 109.27;
            Assert(music.Update(109.27), "StoryScene alive at 109.27");
            Assert(Math.Abs(outVoice.Volume - expectedGain) < 0.01f,
                "outgoing voice stays at ~0.398 through 109.27s before boundary, got " + outVoice.Volume);

            // Also verify pausing AT the loop boundary (107.448188s) and shortly after (107.698188s) during the
            // active crossfade: since pause drops the outgoing partner, resuming restores full ~0.3981 gain.
            double[] boundaryPositions = { 107.448188, 107.698188 };
            for (int b = 0; b < boundaryPositions.Length; b++)
            {
                double pauseAt = boundaryPositions[b];
                SetupPool(4, data, clips);
                FmodInstance m = StartEvent(0, 0.0);
                UnityEngine.AudioSettings.dspTime = 107.12;
                Assert(m.Update(107.12), "pre-boundary update at 107.12");
                UnityEngine.AudioSettings.dspTime = pauseAt;
                Assert(m.Update(pauseAt), "at/after boundary update at " + pauseAt);
                m.SetPaused(true);
                Assert(m.Update(pauseAt), "paused at " + pauseAt);
                Assert(VoicesOf(m).Count == 0, "voices freed on pause at " + pauseAt);

                m.SetPaused(false);
                double resumeAt = pauseAt + 2.0;
                UnityEngine.AudioSettings.dspTime = resumeAt;
                Assert(m.Update(resumeAt), "resumed at " + resumeAt);
                Assert(VoicesOf(m).Count == 1, "rebuilt voice at " + resumeAt);
                Assert(VoicesOf(m)[0].FadeInEnd == 0, "no orphaned crossfade fade-in after pause at " + pauseAt);
                Assert(Math.Abs(VoicesOf(m)[0].Volume - expectedGain) < 0.01f,
                    "resumed gain at " + pauseAt + " must be ~0.3981, got " + VoicesOf(m)[0].Volume);
            }

            // A lookahead selection can have a different loop count and origin from the audible voice.
            // Enter the outgoing selection one second into the region, then pause just before the jump.
            data.instruments = new[]
            {
                new FmodInstrumentData { kind = 1, clip = -1, children = new[] { 1, 2 }, probability = 100 },
                new FmodInstrumentData { clip = 0, loopCount = -1 },
                new FmodInstrumentData { clip = 0, loopCount = 0 }
            };
            SetupPool(4, data, clips);
            UnityEngine.AudioSettings.dspTime = 0;
            var alternating = new FmodInstance();
            alternating.Reset(FmodRuntime.Events[0]);
            alternating.StartAt(0, 48000);
            UnityEngine.AudioSettings.dspTime = 106.12;
            Assert(alternating.Update(106.12), "alternating selector before boundary");
            Assert(VoicesOf(alternating).Count == 2 && VoicesOf(alternating)[0].Loop &&
                   !VoicesOf(alternating)[1].Loop, "looping outgoing and one-shot incoming");
            alternating.SetPaused(true);
            Assert(alternating.Update(106.12), "pause alternating selector");
            alternating.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 108.12;
            Assert(alternating.Update(108.12), "resume alternating selector");
            FmodVoice restored = VoicesOf(alternating)[0];
            Assert(restored.StartDsp <= 108.12 && restored.LeafInstrument == 1 && restored.Source.loop,
                "audible selection keeps its own loop count");
            Assert(Math.Abs(restored.Source.timeSamples - 106.12 * 48000) <= 1,
                "audible selection keeps its own origin, got " + restored.Source.timeSamples);
            Assert(VoicesOf(alternating).Count == 2 && VoicesOf(alternating)[1].LeafInstrument == 2 &&
                !VoicesOf(alternating)[1].Loop, "incoming selection survives pause without reroll");
            alternating.Stop(true);

            // Also verify pausing during an active crossfade when BOTH crossfade voices were stolen right before pause:
            // FadeInEnd must still be cleared unconditionally so resuming after slots free up restores full ~0.3981 gain.
            var stealData = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":5316924,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/2D/Music/StoryScene"",""snapshot"":-1,""length"":5316924,""volume"":-8,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":5316924,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":5157504,""end"":5157504,""destination"":0,""fadeOut"":144000,""fadeIn"":144000,""chance"":100}]},
                    {""path"":""event:/LoudStream"",""snapshot"":-1,""length"":480000,""volume"":3,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":480000,""async"":false,""volume"":0}]}
                ]
            }");
            var stealClips = new[]
            {
                new UnityEngine.AudioClip { samples = 5316924, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
            };
            for (int b = 0; b < boundaryPositions.Length; b++)
            {
                double pauseAt = boundaryPositions[b];
                SetupPool(16, stealData, stealClips);
                FmodInstance m = StartEvent(0, 0.0);
                UnityEngine.AudioSettings.dspTime = 107.12;
                Assert(m.Update(107.12), "steal-pause pre-boundary update");
                UnityEngine.AudioSettings.dspTime = pauseAt;
                Assert(m.Update(pauseAt), "steal-pause active crossfade update at " + pauseAt);
                // Exhaust all 12 streams to steal both crossfade voices before pausing.
                var blockers = new List<FmodInstance>();
                for (int k = 0; k < 12; k++) blockers.Add(StartEvent(1, pauseAt));
                Assert(VoicesOf(m).Count == 0, "both crossfade voices stolen before pause at " + pauseAt);

                m.SetPaused(true);
                Assert(m.Update(pauseAt), "paused while stolen at " + pauseAt);
                for (int k = 0; k < blockers.Count; k++) blockers[k].Stop(true);

                m.SetPaused(false);
                double resumeAt = pauseAt + 2.0;
                UnityEngine.AudioSettings.dspTime = resumeAt;
                Assert(m.Update(resumeAt), "resumed after stolen crossfade pause at " + resumeAt);
                Assert(VoicesOf(m).Count == 1, "rebuilt voice after stolen crossfade pause at " + pauseAt);
                Assert(VoicesOf(m)[0].FadeInEnd == 0, "FadeInEnd cleared even when stolen before pause at " + pauseAt);
                Assert(Math.Abs(VoicesOf(m)[0].Volume - expectedGain) < 0.01f,
                    "resumed gain after stolen crossfade pause at " + pauseAt + " must be ~0.3981, got " + VoicesOf(m)[0].Volume);
            }
        }

        // Scenario 12 (Re-review Blocking #2): Seeking while paused clears saved async voices and restarts planning
        // with unpaused seek semantics so async one-shots (Limb_Grow) trigger cleanly on resume.
        static void TestSeekWhilePausedTriggersAsyncOneShotOnResume()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/Limb_Grow"",""snapshot"":-1,""length"":96000,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };
            SetupPool(4, data, clips);

            FmodInstance arm = StartEvent(0, 0.0);
            Assert(VoicesOf(arm).Count == 1, "Limb_Grow started at 0.0");

            // Pause at 250 ms, seek to 0 while paused, then resume at 2.0s.
            UnityEngine.AudioSettings.dspTime = 0.25;
            arm.SetPaused(true);
            Assert(arm.Update(0.25), "Limb_Grow paused at 0.25");
            Assert(arm.EffectivePaused && VoicesOf(arm).Count == 0, "voice freed on pause");

            arm.Seek(0);
            Assert(arm.TimelineMilliseconds == 0, "timeline position is 0 after paused seek");

            arm.SetPaused(false);
            UnityEngine.AudioSettings.dspTime = 2.0;
            Assert(arm.Update(2.0), "Limb_Grow resumed after paused seek");
            Assert(VoicesOf(arm).Count == 1, "Limb_Grow MUST trigger async one-shot voice at sample 0 after paused seek!");
            Assert(VoicesOf(arm)[0].Source.isPlaying && VoicesOf(arm)[0].Source.timeSamples == 0,
                "Limb_Grow restarted at sample 0, got " + VoicesOf(arm)[0].Source.timeSamples);
        }

        static void TestLateTickFlushesNonPendingStartWithoutDoubleDt()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""bank"":""Master"",""subsound"":0,""samples"":480000,""rate"":48000,""channels"":2,""stream"":false}],
                ""instruments"":[{""kind"":0,""clip"":0,""volume"":0,""probability"":100}],
                ""events"":[
                    {""path"":""event:/LateTickTest"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false}]}
                ]
            }");
            var clips = new[] { new UnityEngine.AudioClip { samples = 480000, frequency = 48000 } };
            SetupPool(4, data, clips);
            var lastUpdateField = typeof(FmodRuntime).GetField("lastUpdateFrame", BindingFlags.NonPublic | BindingFlags.Static);
            lastUpdateField.SetValue(null, -1);

            int onTickCalls = 0;
            FmodInstance inst = StartEvent(0, 0.0);
            inst.Volume = 0.0001f; // quiet so silentFor accumulates
            inst.MarkDirty();

            FmodRuntime.OnTick = () =>
            {
                onTickCalls++;
                // Mutate an already-playing (non-PendingStart) instance during LateTick.
                inst.SetPaused(true);
            };

            UnityEngine.Time.frameCount = 10;
            UnityEngine.Time.unscaledDeltaTime = 0.02f;
            UnityEngine.AudioSettings.dspTime = 0.02;
            FmodRuntime.Update();
            Assert(onTickCalls == 0, "FmodRuntime.Update must NOT invoke OnTick before DirectorUpdate");
            Assert(!inst.EffectivePaused, "inst not paused before LateTick");
            var silentField = typeof(FmodInstance).GetField("silentFor", BindingFlags.NonPublic | BindingFlags.Instance);
            float silentAfterUpdate = (float)silentField.GetValue(inst);
            Assert(Math.Abs(silentAfterUpdate - 0.02f) < 1e-5f, "one frame of silentFor after Update");

            // Now LateTick runs on the same frame: invokes OnTick once and flushes SetPaused(true) immediately!
            FmodRuntime.LateTick();
            Assert(onTickCalls == 1, "FmodRuntime.LateTick invokes OnTick once");
            Assert(inst.EffectivePaused, "LateTick must flush non-PendingStart SetPaused(true) on same frame");
            Assert(VoicesOf(inst).Count == 0, "voices freed on same frame as LateTick pause");

            // Next frame: unpause via OnTick, verify silentFor does NOT double-advance when LateTick flushes!
            FmodRuntime.OnTick = () =>
            {
                onTickCalls++;
                inst.SetPaused(false);
            };
            UnityEngine.Time.frameCount = 11;
            UnityEngine.AudioSettings.dspTime = 0.04;
            FmodRuntime.Update();
            Assert(inst.EffectivePaused, "still paused during Update");
            FmodRuntime.LateTick();
            Assert(!inst.EffectivePaused, "LateTick flushed unpause on same frame");
            float silentAfterUnpause = (float)silentField.GetValue(inst);
            Assert(Math.Abs(silentAfterUnpause - silentAfterUpdate) < 1e-5f,
                "LateTick must NOT double-advance dt on same frame, got " + silentAfterUnpause);

            FmodRuntime.OnTick = null;
        }

        static void TestScenePreloadPinsUntilSceneUnloaded()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""bank"":""Master"",""subsound"":0,""samples"":48000,""rate"":48000,""channels"":1,""stream"":false}],
                ""instruments"":[{""kind"":0,""clip"":0,""volume"":0,""probability"":100}],
                ""events"":[
                    {""path"":""event:/CutscenePreload"",""snapshot"":-1,""length"":48000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false}]}
                ]
            }");
            var clipObj = new UnityEngine.AudioClip { samples = 48000, frequency = 48000 };
            SetupPool(4, data, new[] { clipObj });
            var clipsField = typeof(FmodRuntime).GetField("clips", BindingFlags.NonPublic | BindingFlags.Static);
            var clipArr = (UnityEngine.AudioClip[])clipsField.GetValue(null);
            // Preload on scene handle 42 -> calls LoadAudioData() and pins against SweepClips().
            FmodRuntime.PreloadClips(FmodRuntime.Events[0], 42, false);
            Assert(clipObj.loadAudioDataCalls >= 1, "PreloadClips must call AudioClip.LoadAudioData()");
            FmodRuntime.SweepClips();
            Assert(clipArr[0] != null, "SweepClips must keep clips pinned to an active scene");

            // Unloading an unrelated additive scene (handle 99) keeps scene 42's clips pinned.
            FmodRuntime.OnSceneUnloaded(new UnityEngine.SceneManagement.Scene { handle = 99 });
            Assert(clipArr[0] != null, "unloading another scene must keep scene 42 clips pinned");

            // Unloading scene 42 releases the pin and SweepClips destroys the unreferenced clip.
            FmodRuntime.OnSceneUnloaded(new UnityEngine.SceneManagement.Scene { handle = 42 });
            Assert(clipArr[0] == null, "unloading owning scene must allow SweepClips to free clip");
        }

        static void TestSeekInLateTickDoesNotDoubleCountDt()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""bank"":""Master"",""subsound"":0,""samples"":480000,""rate"":48000,""channels"":2,""stream"":false}],
                ""instruments"":[{""kind"":0,""clip"":0,""volume"":0,""probability"":100}],
                ""events"":[
                    {""path"":""event:/SeekDtTest"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false}]}
                ]
            }");
            var clips = new[] { new UnityEngine.AudioClip { samples = 480000, frequency = 48000 } };
            SetupPool(4, data, clips);
            var lastUpdateField = typeof(FmodRuntime).GetField("lastUpdateFrame", BindingFlags.NonPublic | BindingFlags.Static);
            lastUpdateField.SetValue(null, -1);

            FmodInstance inst = StartEvent(0, 0.0);
            inst.Volume = 0.0001f; // quiet so silentFor accumulates
            inst.MarkDirty();

            UnityEngine.Time.frameCount = 20;
            UnityEngine.Time.unscaledDeltaTime = 0.02f;
            UnityEngine.AudioSettings.dspTime = 0.02;
            FmodRuntime.Update();
            var silentField = typeof(FmodInstance).GetField("silentFor", BindingFlags.NonPublic | BindingFlags.Instance);
            float silentAfterUpdate = (float)silentField.GetValue(inst);
            Assert(Math.Abs(silentAfterUpdate - 0.02f) < 1e-5f,
                "expected 0.02s silentFor after Update, got " + silentAfterUpdate);

            // LateTick triggers a synchronous Seek(500) on the same frame: MUST NOT double-count dt!
            FmodRuntime.OnTick = () => { inst.Seek(500); };
            FmodRuntime.LateTick();
            float silentAfterSeek = (float)silentField.GetValue(inst);
            Assert(Math.Abs(silentAfterSeek - 0.02f) < 1e-5f,
                "Seek in LateTick must NOT double-count frame dt, got " + silentAfterSeek);
            FmodRuntime.OnTick = null;
        }

        static void TestLateTickParentVolumeReachesChildSameFrame()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[{""bank"":""Master"",""subsound"":0,""samples"":480000,""rate"":48000,""channels"":2,""stream"":false}],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""volume"":0,""probability"":100},
                    {""kind"":3,""event"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/ChildEv"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false}]},
                    {""path"":""event:/ParentEv"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":480000,""async"":false}]}
                ]
            }");
            var clips = new[] { new UnityEngine.AudioClip { samples = 480000, frequency = 48000 } };
            SetupPool(4, data, clips);
            var lastUpdateField = typeof(FmodRuntime).GetField("lastUpdateFrame", BindingFlags.NonPublic | BindingFlags.Static);
            lastUpdateField.SetValue(null, -1);

            UnityEngine.Time.frameCount = 30;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance parent = StartEvent(1, 0.0);
            var childrenField = typeof(FmodInstance).GetField("children", BindingFlags.NonPublic | BindingFlags.Instance);
            var children = (List<FmodInstance>)childrenField.GetValue(parent);
            Assert(children.Count == 1, "parent spawned child event");
            FmodInstance child = children[0];
            Assert(VoicesOf(child).Count == 1, "child has active voice");
            Assert(Math.Abs(VoicesOf(child)[0].Source.volume - 1.0f) < 1e-3f,
                "child initial volume is 1.0, got " + VoicesOf(child)[0].Source.volume);

            // Frame 31: Update runs at volume 1.0, then LateTick's OnTick lowers parent.Volume to 0.25!
            UnityEngine.Time.frameCount = 31;
            UnityEngine.AudioSettings.dspTime = 0.02;
            FmodRuntime.Update();
            FmodRuntime.OnTick = () =>
            {
                parent.Volume = 0.25f;
                parent.MarkDirty();
            };
            FmodRuntime.LateTick();
            FmodRuntime.OnTick = null;

            float childVol = VoicesOf(child)[0].Source.volume;
            Assert(Math.Abs(childVol - 0.25f) < 1e-3f,
                "child voice MUST receive parent's LateTick volume change (0.25) on the same frame, got " + childVol);
        }

        static void TestVitaInactivePreloadBudgetCountsCachedUnpinnedClips()
        {
            // Clip 0 = 150s (already cached unpinned), Clip 1 = 100s (uncached). Vita inactive budget = 180s.
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""bank"":""Master"",""subsound"":0,""samples"":7200000,""rate"":48000,""channels"":1,""stream"":false},
                    {""bank"":""Master"",""subsound"":1,""samples"":4800000,""rate"":48000,""channels"":1,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/CachedUnpinned150s"",""snapshot"":-1,""length"":7200000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":7200000,""async"":false}]},
                    {""path"":""event:/Uncached100s"",""snapshot"":-1,""length"":4800000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":4800000,""async"":false}]}
                ]
            }");
            var clip0 = new UnityEngine.AudioClip { samples = 7200000, frequency = 48000 };
            var clip1 = new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 };
            // Pre-populate clip0 as cached (unpinned) and clip1 as already present too so Clip() won't hit native CreateFsb5Clip.
            SetupPool(4, data, new[] { clip0, clip1 });
            var isVitaField = typeof(FmodRuntime).GetField("isVita", BindingFlags.NonPublic | BindingFlags.Static);
            var clipsField = typeof(FmodRuntime).GetField("clips", BindingFlags.NonPublic | BindingFlags.Static);
            var clipArr = (UnityEngine.AudioClip[])clipsField.GetValue(null);
            bool prevVita = (bool)isVitaField.GetValue(null);
            isVitaField.SetValue(null, true);
            try
            {
                // Pin clip1 (100s) within 180s Vita inactive budget -> succeeds.
                FmodRuntime.PreloadClips(FmodRuntime.Events[1], 10, true);
                Assert(clip1.loadAudioDataCalls == 1, "clip1 (100s) prewarmed within 180s budget");

                // Attempt to preload clip0 (150s, ALREADY cached in clips[0] but unpinned): 100s + 150s = 250s > 180s -> MUST be refused!
                FmodRuntime.PreloadClips(FmodRuntime.Events[0], 10, true);
                Assert(clip0.loadAudioDataCalls == 0,
                    "cached unpinned clip0 exceeding Vita inactive budget must NOT be prewarmed");

                // SweepClips must evict unpinned clip0 while keeping pinned clip1!
                FmodRuntime.SweepClips();
                Assert(clipArr[0] == null, "over-budget cached clip0 must remain unpinned so SweepClips frees it");
                Assert(clipArr[1] != null, "in-budget clip1 must stay pinned");

                FmodRuntime.OnSceneUnloaded(new UnityEngine.SceneManagement.Scene { handle = 10 });
                Assert(clipArr[1] == null, "scene unload releases clip1");
            }
            finally
            {
                isVitaField.SetValue(null, prevVita);
            }
        }

        static void TestLateTickCompetingMaxInstances1KeepsNewer()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":48000,""rate"":48000,""channels"":1,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/MaxOne"",""snapshot"":-1,""length"":48000,""bus"":-1,""volume"":0,""maxInstances"":1,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false}]}
                ]
            }");
            SetupPool(4, data, new[] { new UnityEngine.AudioClip { samples = 48000, frequency = 48000 } });

            UnityEngine.Time.frameCount = 50;
            UnityEngine.Time.unscaledDeltaTime = 0.016f;
            UnityEngine.AudioSettings.dspTime = 10.0;
            FmodRuntime.Update();

            // Two instances of a maxInstances=1 event start after Update() on the same frame.
            FmodInstance older = new FmodInstance();
            older.Reset(FmodRuntime.Events[0]);
            FmodInstance newer = new FmodInstance();
            newer.Reset(FmodRuntime.Events[0]);
            older.Start();
            newer.Start();

            FmodRuntime.LateTick();
            Assert(newer.State == FmodInstance.PLAYING, "newer maxInstances=1 instance must win in LateTick");
            Assert(VoicesOf(newer).Count == 1, "newer instance holds the voice");
            Assert(older.State == FmodInstance.STOPPED && VoicesOf(older).Count == 0,
                "older maxInstances=1 instance must be stolen by newer, not vice versa");
        }

        // Scenario 19: Quantized transitions decode FMOD Studio's exact units (q=1 measures/bars, q=2 eighth-note subdivisions),
        // default to 120 BPM 4/4 when tempos is empty, respect tempo crossings, handle multi-grid-point windows & stopping transitions,
        // and never double-roll a grid point when planPos lands on a grid boundary.
        static void TestEmptyTempoQuantizedTransitionAndGridBoundary()
        {
            // Event 0: BossB_Phase2_WindWind (tempos=[], start=7.0s, end=85.0s, dest=0, q=1/5 -> 5 bars = 10.0s grid).
            // Event 1: BossB_Minion_Item_Fire_Loop_Space (tempos=[], start=0.3s, end=1.9s, dest=0, q=2/3 -> 3 eighths = 0.75s grid -> 0.75s, 1.50s).
            // Event 2: BossB_Minion_SuicideStartUp (tempos=[], start=7.8s, end=11.2s, dest=12.0s, q=2/1 -> 1 eighth = 0.25s grid -> 8.00, 8.25, 8.50s...).
            // Event 3: BossB_Phase2_FireCracking (120 BPM 4/4, start=3.0s, end=4.721s, dest=48, q=2/2 -> 2 eighths = 0.50s grid -> 3.0, 3.5, 4.0, 4.5s).
            // Event 4: Tempo-marker crossing (tempo at 1.5s = 60 BPM 4/4, q=1/1 -> crosses into 1.5s, next bar at 5.5s).
            // Event 5: Master_LevelBGM_Story stopping transition (tempo at 748481 = 15.59335s, 77 BPM 4/4, q=1/1, stopping=true -> 18.710s).
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":4320000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":600000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/WindWind"",""snapshot"":-1,""length"":4320000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":4320000,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":336000,""end"":4080000,""destination"":0,""quantization"":1,""quantizationCount"":5,""chance"":100,""fadeOut"":624000,""fadeIn"":624000}]},
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":124800,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":14400,""end"":91200,""destination"":0,""quantization"":2,""quantizationCount"":3,""chance"":100,""fadeOut"":48000,""fadeIn"":48000}]},
                    {""path"":""event:/SuicideStartUp"",""snapshot"":-1,""length"":600000,""bus"":-1,""volume"":0,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":576000,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":374400,""end"":537600,""destination"":576000,""quantization"":2,""quantizationCount"":1,""chance"":100,""fadeOut"":38400,""fadeIn"":48000}]},
                    {""path"":""event:/FireCracking"",""snapshot"":-1,""length"":240000,""bus"":-1,""volume"":0,
                     ""tempos"":[{""position"":0,""bpm"":120,""upper"":4,""lower"":4}],
                     ""placements"":[{""instrument"":1,""start"":0,""length"":240000,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":144000,""end"":226623,""destination"":48,""quantization"":2,""quantizationCount"":2,""chance"":100,""fadeOut"":48000,""fadeIn"":48000}]},
                    {""path"":""event:/TempoCrossing"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":0,
                     ""tempos"":[{""position"":72000,""bpm"":60,""upper"":4,""lower"":4}],
                     ""placements"":[{""instrument"":1,""start"":0,""length"":480000,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":48000,""end"":432000,""destination"":0,""quantization"":1,""quantizationCount"":1,""chance"":100,""fadeOut"":48000,""fadeIn"":48000}]},
                    {""path"":""event:/MemoryStopping"",""snapshot"":-1,""length"":4000000,""bus"":-1,""volume"":0,
                     ""tempos"":[{""position"":748481,""bpm"":77,""upper"":4,""lower"":4}],
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":2911216,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":3218737,""length"":480000,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":748481,""end"":2911216,""destination"":3218737,""stopping"":true,""quantization"":1,""quantizationCount"":1,""chance"":100,""fadeOut"":0,""fadeIn"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 4320000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 600000, frequency = 48000 },
            };

            // Part A: BossB_Phase2_WindWind (tempos=[], q=1/5 -> 5 measures = 10.0s grid).
            SetupPool(16, data, clips);
            FmodInstance wind = StartEvent(0, 0.0);
            Assert(VoicesOf(wind).Count == 1, "wind started with 1 voice");
            // Step up to t=9.48s (horizon = 9.98s < 10.0s): must NOT jump at 7.0s or 7.5s or 9.98s!
            for (int f = 1; f <= 474; f++)
            {
                double t = f * 0.02;
                UnityEngine.Time.frameCount = f + 1;
                UnityEngine.AudioSettings.dspTime = t;
                Assert(wind.Update(t), "wind alive at " + t);
            }
            Assert(VoicesOf(wind).Count == 1, "wind must not jump before 10.0s measure boundary, got " + VoicesOf(wind).Count);
            UnityEngine.Time.frameCount = 476;
            UnityEngine.AudioSettings.dspTime = 9.52; // horizon = 10.02s >= 10.0s
            Assert(wind.Update(9.52), "wind alive at 9.52");
            Assert(VoicesOf(wind).Count == 2, "wind jumped at 10.0s -> 2 crossfading voices");
            Assert(Math.Abs(VoicesOf(wind)[1].StartDsp - 10.0) < 0.002,
                "wind incoming voice scheduled at 10.0s, got " + VoicesOf(wind)[1].StartDsp);

            // Part A2: Exact grid boundary landing at 10.0s must NEVER double-roll on the next frame!
            SetupPool(16, data, clips);
            data.events[0].transitions[0].chance = 0f;
            FmodInstance boundary = StartEvent(0, 0.0);
            UnityEngine.Time.frameCount = 1000;
            UnityEngine.AudioSettings.dspTime = 9.5; // horizon = 9.5 + 0.5 = 10.0s EXACTLY
            Assert(boundary.Update(9.5), "boundary alive at 9.5");
            Assert(VoicesOf(boundary).Count == 1, "chance=0 failed at 10.0s");
            data.events[0].transitions[0].chance = 100f;
            UnityEngine.Time.frameCount = 1001;
            UnityEngine.AudioSettings.dspTime = 9.52; // horizon = 10.02s
            Assert(boundary.Update(9.52), "boundary alive at 9.52");
            Assert(VoicesOf(boundary).Count == 1, "grid point 10.0s must NOT re-evaluate after exact boundary landing");
            UnityEngine.Time.frameCount = 1002;
            UnityEngine.AudioSettings.dspTime = 19.52; // horizon = 20.02s
            Assert(boundary.Update(19.52), "boundary alive at 19.52");
            Assert(VoicesOf(boundary).Count == 2 && Math.Abs(VoicesOf(boundary)[1].StartDsp - 20.0) < 0.002,
                "boundary jumped at next 10s grid point (20.0s), got " + VoicesOf(boundary)[1].StartDsp);

            // Part B: BossB_Minion_Item_Fire_Loop_Space (tempos=[], q=2/3 -> 3 eighths = 0.75s grid: 0.75s and 1.50s).
            SetupPool(16, data, clips);
            FmodInstance fireSpace = StartEvent(1, 0.0);
            UnityEngine.Time.frameCount = 1100;
            UnityEngine.AudioSettings.dspTime = 0.60; // horizon = 0.72s < 0.75s
            Assert(fireSpace.Update(0.60), "fireSpace alive at 0.60");
            Assert(VoicesOf(fireSpace).Count == 1, "fireSpace must not jump before 0.75s");
            UnityEngine.Time.frameCount = 1101;
            UnityEngine.AudioSettings.dspTime = 0.65; // horizon = 0.77s >= 0.75s
            Assert(fireSpace.Update(0.65), "fireSpace alive at 0.65");
            Assert(VoicesOf(fireSpace).Count == 2 && Math.Abs(VoicesOf(fireSpace)[1].StartDsp - 0.75) < 0.002,
                "fireSpace jumped at 0.75s, got " + (VoicesOf(fireSpace).Count > 1 ? VoicesOf(fireSpace)[1].StartDsp.ToString() : "none"));

            // If 0.75s fails chance, next jump is at 1.50s!
            SetupPool(16, data, clips);
            data.events[1].transitions[0].chance = 0f;
            FmodInstance fireSpace2 = StartEvent(1, 0.0);
            UnityEngine.Time.frameCount = 1110;
            UnityEngine.AudioSettings.dspTime = 0.65; // crosses 0.75s with chance=0
            Assert(fireSpace2.Update(0.65), "fireSpace2 alive at 0.65");
            Assert(VoicesOf(fireSpace2).Count == 1, "fireSpace2 missed 0.75s");
            data.events[1].transitions[0].chance = 100f;
            UnityEngine.Time.frameCount = 1111;
            UnityEngine.AudioSettings.dspTime = 1.40; // horizon = 1.52s >= 1.50s
            Assert(fireSpace2.Update(1.40), "fireSpace2 alive at 1.40");
            Assert(VoicesOf(fireSpace2).Count == 2 && Math.Abs(VoicesOf(fireSpace2)[1].StartDsp - 1.50) < 0.002,
                "fireSpace2 jumped at 1.50s, got " + (VoicesOf(fireSpace2).Count > 1 ? VoicesOf(fireSpace2)[1].StartDsp.ToString() : "none"));

            // Part C: BossB_Minion_SuicideStartUp (tempos=[], q=2/1 -> 1 eighth = 0.25s grid: 8.00, 8.25, 8.50s...).
            // Also exercises multiple grid points in one planning window (chance=50% over a 2.0s window = 8 grid points).
            SetupPool(16, data, clips);
            data.events[2].transitions[0].chance = 0f;
            FmodInstance suicide = StartEvent(2, 0.0);
            UnityEngine.Time.frameCount = 1200;
            UnityEngine.AudioSettings.dspTime = 7.90; // horizon = 8.02s -> crosses 8.00s with chance=0
            Assert(suicide.Update(7.90), "suicide alive at 7.90");
            Assert(VoicesOf(suicide).Count == 1 && VoicesOf(suicide)[0].FadeOutEnd == 0, "suicide missed 8.00s");
            data.events[2].transitions[0].chance = 100f;
            UnityEngine.Time.frameCount = 1201;
            UnityEngine.AudioSettings.dspTime = 8.15; // horizon = 8.27s -> crosses 8.25s!
            Assert(suicide.Update(8.15), "suicide alive at 8.15");
            Assert(Math.Abs(VoicesOf(suicide)[0].FadeOutStart - 8.25) < 0.002,
                "suicide jumped at 8.25s (next eighth note), got " + VoicesOf(suicide)[0].FadeOutStart);

            // Multi-grid-point single window with chance=50% over 8.0s..10.5s (11 eighth-note steps): must evaluate multiple grid points in one Update().
            SetupPool(16, data, clips);
            data.events[2].transitions[0].chance = 50f;
            int jumpedCount = 0;
            for (int trial = 0; trial < 20; trial++)
            {
                FmodInstance multiGrid = StartEvent(2, 0.0);
                UnityEngine.Time.frameCount = 1220 + trial;
                UnityEngine.AudioSettings.dspTime = 10.5; // single wide window covering 8.0, 8.25, ..., 10.5 (11 grid points)
                bool alive = multiGrid.Update(10.5);
                bool tookJump = !alive || multiGrid.TimelineMilliseconds >= 12000 ||
                                (VoicesOf(multiGrid).Count > 0 && VoicesOf(multiGrid)[0].FadeOutStart > 0);
                if (tookJump) jumpedCount++;
                multiGrid.Stop(true);
            }
            Assert(jumpedCount >= 18, "multi-grid-point window must roll across grid points inside window, jumped=" + jumpedCount + "/20");

            // Part D: BossB_Phase2_FireCracking (120 BPM 4/4, q=2/2 -> 2 eighths = 0.50s grid: 3.0, 3.5, 4.0, 4.5s).
            SetupPool(16, data, clips);
            data.events[3].transitions[0].chance = 0f;
            FmodInstance fireCrack = StartEvent(3, 0.0);
            UnityEngine.Time.frameCount = 1300;
            UnityEngine.AudioSettings.dspTime = 2.90; // horizon = 3.02s -> crosses 3.00s with chance=0
            Assert(fireCrack.Update(2.90), "fireCrack alive at 2.90");
            Assert(VoicesOf(fireCrack).Count == 1, "fireCrack missed 3.00s");
            data.events[3].transitions[0].chance = 100f;
            UnityEngine.Time.frameCount = 1301;
            UnityEngine.AudioSettings.dspTime = 3.40; // horizon = 3.52s -> crosses 3.50s!
            Assert(fireCrack.Update(3.40), "fireCrack alive at 3.40");
            Assert(VoicesOf(fireCrack).Count == 2 && Math.Abs(VoicesOf(fireCrack)[1].StartDsp - 3.50) < 0.002,
                "fireCrack jumped at 3.50s, got " + (VoicesOf(fireCrack).Count > 1 ? VoicesOf(fireCrack)[1].StartDsp.ToString() : "none"));

            // Part E: Tempo-marker crossing (default 120 BPM 0..1.5s -> 60 BPM 4/4 at 1.5s; q=1/1 -> 1.5s then 5.5s).
            SetupPool(16, data, clips);
            data.events[4].transitions[0].chance = 0f;
            FmodInstance crossing = StartEvent(4, 0.0);
            UnityEngine.Time.frameCount = 1400;
            UnityEngine.AudioSettings.dspTime = 1.40; // horizon = 1.52s -> hits tempo marker at 1.50s with chance=0
            Assert(crossing.Update(1.40), "crossing alive at 1.40");
            Assert(VoicesOf(crossing).Count == 1, "crossing missed 1.50s");
            data.events[4].transitions[0].chance = 100f;
            UnityEngine.Time.frameCount = 1401;
            UnityEngine.AudioSettings.dspTime = 5.30; // horizon = 5.42s < 5.50s (1.5s + 4.0s bar at 60 BPM)
            Assert(crossing.Update(5.30), "crossing alive at 5.30");
            Assert(VoicesOf(crossing).Count == 1, "crossing must wait for 60 BPM bar at 5.50s");
            UnityEngine.Time.frameCount = 1402;
            UnityEngine.AudioSettings.dspTime = 5.40; // horizon = 5.52s >= 5.50s
            Assert(crossing.Update(5.40), "crossing alive at 5.40");
            Assert(VoicesOf(crossing).Count == 2 && Math.Abs(VoicesOf(crossing)[1].StartDsp - 5.50) < 0.002,
                "crossing jumped at 5.50s (1.5s + 4.0s bar), got " + (VoicesOf(crossing).Count > 1 ? VoicesOf(crossing)[1].StartDsp.ToString() : "none"));

            // Part F: Master_LevelBGM_Story stopping transition (77 BPM 4/4 at 748481 = 15.59335s, q=1/1, stopping=true -> 18.710s).
            SetupPool(16, data, clips);
            FmodInstance mem = StartEvent(5, 0.0);
            // Advance to t=16.0s while playing: stopping=false, so must NOT jump!
            UnityEngine.Time.frameCount = 1500;
            UnityEngine.AudioSettings.dspTime = 16.0;
            Assert(mem.Update(16.0), "mem alive at 16.0");
            Assert(VoicesOf(mem).Count == 1 && VoicesOf(mem)[0].Placement == 0, "mem does not jump before Stop(false)");
            // Request Stop(false) at t=16.0s: next 77 BPM measure after 15.59335s is 18.71024s!
            mem.Stop(false);
            Assert(mem.State == FmodInstance.STOPPING, "mem entered STOPPING");
            UnityEngine.Time.frameCount = 1501;
            UnityEngine.AudioSettings.dspTime = 18.10; // horizon = 18.60s < 18.710s
            Assert(mem.Update(18.10), "mem alive at 18.10");
            Assert(VoicesOf(mem).Count == 1 && VoicesOf(mem)[0].Placement == 0, "mem waits for 18.710s bar boundary");
            UnityEngine.Time.frameCount = 1502;
            UnityEngine.AudioSettings.dspTime = 18.25; // horizon = 18.75s >= 18.710s
            Assert(mem.Update(18.25), "mem alive at 18.25");
            Assert(VoicesOf(mem).Count == 2 && VoicesOf(mem)[1].Placement == 1, "mem jumped to outro placement 1");
            double expectedBar = (748481.0 + 60.0 / 77.0 * 4.0 * 48000.0) / 48000.0; // 18.71024s
            Assert(Math.Abs(VoicesOf(mem)[1].StartDsp - expectedBar) < 0.002,
                "mem stopping jump scheduled at " + expectedBar.ToString("F3") + "s, got " + VoicesOf(mem)[1].StartDsp.ToString("F3"));
        }

        // Scenario 20: Music bus is strictly protected over loud SFX/ambience, fading-out voices are stolen first,
        // AudioSource.priority reflects bus/fading tier, Event.Data.priority does NOT override CompareVolume,
        // and Stop(false) immediately demotes Music so replacement Music succeeds on the same tick.
        static void TestMusicBusProtectionFadingOutStealAndSourcePriority()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/StageA_LevelBGM"",""snapshot"":-1,""length"":480000,""bus"":1,""priority"":2,""volume"":-9,""release"":1.0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false,""volume"":0}]},
                    {""path"":""event:/WindAmbience"",""snapshot"":-1,""length"":480000,""bus"":3,""priority"":2,""volume"":3,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":480000,""async"":false,""volume"":0}],
                     ""transitions"":[{""start"":48000,""end"":48000,""destination"":0,""chance"":100,""fadeOut"":192000,""fadeIn"":48000}]},
                    {""path"":""event:/StealMode0QuietSfx"",""snapshot"":-1,""length"":96000,""bus"":4,""priority"":0,""volume"":-6,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":96000,""async"":false,""volume"":0}]},
                    {""path"":""event:/StealMode4LoudSfx"",""snapshot"":-1,""length"":96000,""bus"":4,""priority"":4,""volume"":6,
                     ""placements"":[{""instrument"":3,""start"":0,""length"":96000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };

            // Part A: 1 voice pool with quiet (-9 dB) Music; loud (+6 dB) SFX must NOT steal Music!
            SetupPool(1, data, clips);
            FmodInstance bgm = StartEvent(0, 0.0);
            Assert(VoicesOf(bgm).Count == 1, "BGM acquired sole voice");
            Assert(VoicesOf(bgm)[0].Source.priority == 16, "active music AudioSource.priority == 16, got " + VoicesOf(bgm)[0].Source.priority);

            FmodInstance loudSfx = StartEvent(3, 0.1);
            Assert(VoicesOf(bgm).Count == 1, "quiet Music MUST NOT be stolen by loud SFX");
            Assert(VoicesOf(loudSfx).Count == 0, "loud SFX dropped when only Music occupies pool");

            // Part A2: Immediate fade-out replacement on same tick!
            // Stopping bgm with ALLOWFADEOUT immediately demotes its voice to TierMusicFading (priority=32),
            // so a replacement Music track starting immediately on the same tick steals the sole voice cleanly!
            UnityEngine.AudioSettings.dspTime = 0.2;
            bgm.Stop(false);
            Assert(VoicesOf(bgm).Count == 1, "bgm still fading out");
            Assert(VoicesOf(bgm)[0].StealTier == FmodRuntime.TierMusicFading,
                "Stop(false) must immediately demote Music to TierMusicFading, got " + VoicesOf(bgm)[0].StealTier);
            Assert(VoicesOf(bgm)[0].Source.priority == 32,
                "Stop(false) must immediately update AudioSource.priority to 32, got " + VoicesOf(bgm)[0].Source.priority);
            FmodInstance bgmNext = StartEvent(0, 0.2);
            Assert(VoicesOf(bgmNext).Count == 1 && VoicesOf(bgm).Count == 0,
                "replacement Music MUST immediately steal fading-out Music on the same tick");
            Assert(VoicesOf(bgmNext)[0].Source.priority == 16, "replacement Music has active priority 16");

            // Part B: 3 voice pool: BGM + active Wind + fading-out Wind.
            // New SFX must steal the fading-out Wind voice first, leaving active Wind and BGM intact!
            SetupPool(3, data, clips);
            bgm = StartEvent(0, 0.0);
            FmodInstance wind = StartEvent(1, 0.0);
            UnityEngine.Time.frameCount = 200;
            UnityEngine.AudioSettings.dspTime = 1.2;
            Assert(bgm.Update(1.2), "bgm alive at 1.2");
            Assert(wind.Update(1.2), "wind alive at 1.2");
            Assert(VoicesOf(wind).Count == 2, "wind has outgoing fading + incoming active voice");
            FmodVoice windOut = VoicesOf(wind)[0];
            FmodVoice windIn = VoicesOf(wind)[1];
            Assert(windOut.Source.priority == 224 && windIn.Source.priority == 160,
                "fading-out env priority (224) and active env priority (160), got " + windOut.Source.priority + "/" + windIn.Source.priority);
            Assert(VoicesOf(bgm)[0].Source.priority == 16, "music priority 16");

            FmodInstance sfx = StartEvent(3, 1.2);
            Assert(VoicesOf(sfx).Count == 1, "SFX acquired a voice by stealing fading-out ambience");
            Assert(VoicesOf(bgm).Count == 1, "BGM untouched");
            Assert(VoicesOf(wind).Count == 1 && VoicesOf(wind)[0] == windIn, "active wind voice survived; fading-out wind was stolen first");
            Assert(VoicesOf(sfx)[0].Source.priority == 112, "active SFX priority == 112, got " + VoicesOf(sfx)[0].Source.priority);

            // Part B2: Scheduled fade elapsed before owner's next Mix() is refreshed in FindVictim(),
            // and stale captured `now` in Mix() does not reverse an immediate fade-out demotion.
            SetupPool(3, data, clips);
            FmodInstance windSched = StartEvent(1, 0.0);
            FmodInstance quietAmb = StartEvent(1, 0.5);
            quietAmb.Volume = 0.25f; // quieter active ambience (-12 dB relative, transition at t=1.5)
            // At t=0.99, windSched lookahead (0.12s) schedules the transition fadeOut starting at t=1.00 (not elapsed yet).
            UnityEngine.Time.frameCount = 210;
            UnityEngine.AudioSettings.dspTime = 0.99;
            Assert(windSched.Update(0.99), "windSched alive at 0.99");
            Assert(quietAmb.Update(0.99), "quietAmb alive at 0.99");
            Assert(VoicesOf(windSched).Count == 2, "windSched scheduled crossfade at 0.99 -> 2 voices");
            FmodVoice schedOut = VoicesOf(windSched)[0];
            FmodVoice schedIn = VoicesOf(windSched)[1];
            Assert(schedOut.FadeOutEnd > 0 && schedOut.FadeOutStart > 0.99, "schedOut has future FadeOutStart");
            Assert(schedOut.StealTier == FmodRuntime.TierEnvActive && schedOut.Source.priority == 160,
                "schedOut remains active at 0.99 before FadeOutStart");
            // Stale captured now (0.99) when live dspTime has already reached 1.01 must NOT revert demotion.
            UnityEngine.AudioSettings.dspTime = 1.01;
            Assert(windSched.Update(0.99), "windSched updated with stale captured now=0.99 while live dsp=1.01");
            Assert(schedOut.StealTier == FmodRuntime.TierNonMusicFading && schedOut.Source.priority == 224,
                "stale captured now in Mix() must NOT revert elapsed fade demotion, got tier=" + schedOut.StealTier + " prio=" + schedOut.Source.priority);

            // Now repeat without calling windSched.Update() at 1.01: FindVictim() itself must refresh elapsed fade!
            SetupPool(3, data, clips);
            FmodInstance windSched2 = StartEvent(1, 0.0);
            FmodInstance quietAmb2 = StartEvent(1, 0.5);
            quietAmb2.Volume = 0.25f;
            UnityEngine.Time.frameCount = 215;
            UnityEngine.AudioSettings.dspTime = 0.99;
            Assert(windSched2.Update(0.99), "windSched2 alive at 0.99");
            Assert(quietAmb2.Update(0.99), "quietAmb2 alive at 0.99");
            Assert(VoicesOf(windSched2).Count == 2 && VoicesOf(quietAmb2).Count == 1, "3 voices busy (windOut, windIn, quietAmb2)");
            FmodVoice schedOut2 = VoicesOf(windSched2)[0];
            FmodVoice schedIn2 = VoicesOf(windSched2)[1];
            Assert(VoicesOf(quietAmb2)[0].FadeOutEnd <= 0, "quietAmb2 has no fade scheduled at 0.99");
            Assert(schedOut2.StealTier == FmodRuntime.TierEnvActive, "schedOut2 still active at 0.99");
            Assert(VoicesOf(quietAmb2)[0].CompareVolume < schedOut2.CompareVolume,
                "quietAmb2 is strictly quieter than schedOut2 so without fade refresh quietAmb2 would be stolen");
            // At t=1.01, BEFORE windSched2 mixes again, a new SFX allocates: must steal schedOut2 (elapsed fade), NOT quietAmb2!
            UnityEngine.AudioSettings.dspTime = 1.01;
            FmodInstance lateSfx = StartEvent(3, 1.01);
            Assert(VoicesOf(lateSfx).Count == 1, "lateSfx acquired voice");
            Assert(VoicesOf(quietAmb2).Count == 1, "quieter active ambience MUST survive; elapsed scheduled fade stolen instead");
            Assert(VoicesOf(windSched2).Count == 1 && VoicesOf(windSched2)[0] == schedIn2, "schedOut2 was stolen, schedIn2 survived");

            // Part C: Exported Event.Data.priority (per-event stealing mode 0..4) does NOT override CompareVolume!
            // Louder SFX (priority=4, +6 dB) steals quieter SFX (priority=0, -6 dB), and quieter priority=0 cannot steal louder priority=4.
            SetupPool(1, data, clips);
            FmodInstance quietMode0 = StartEvent(2, 0.0); // priority=0, -6 dB
            Assert(VoicesOf(quietMode0).Count == 1 && VoicesOf(quietMode0)[0].Source.priority == 112, "quietMode0 started at SFX priority 112");
            FmodInstance loudMode4 = StartEvent(3, 0.1); // priority=4, +6 dB
            Assert(VoicesOf(loudMode4).Count == 1 && VoicesOf(quietMode0).Count == 0,
                "louder active SFX (+6 dB, prio=4) MUST steal quieter active SFX (-6 dB, prio=0)");
            Assert(VoicesOf(loudMode4)[0].Source.priority == 112, "loudMode4 also has SFX priority 112");
            FmodInstance quietMode0b = StartEvent(2, 0.2); // priority=0, -6 dB
            Assert(VoicesOf(loudMode4).Count == 1 && VoicesOf(quietMode0b).Count == 0,
                "quieter active SFX (-6 dB, prio=0) MUST NOT steal louder active SFX (+6 dB, prio=4)");
        }

        // Scenario 21: Fade-in PROP_FADE curve does not cause CompareVolume=0 self-stealing,
        // near-silent streams do not churn revivals, and same-frame steal+revive is prevented.
        static void TestFadeInNoSelfStealAndNoNearSilentOrSameFrameReviveThrash()
        {
            var data = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/ShootAttackFadeIn"",""snapshot"":-1,""length"":96000,""bus"":-1,""volume"":1,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0,""automation"":[0]}],
                     ""automation"":[{""property"":4,""parameter"":-1,""x"":[0,4800],""y"":[0,1]}]},
                    {""path"":""event:/QuieterSfx"",""snapshot"":-1,""length"":96000,""bus"":-1,""volume"":-6,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":0}]},
                    {""path"":""event:/SlowFadeInWind"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":-20,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":480000,""async"":false,""volume"":0,""automation"":[0]}],
                     ""automation"":[{""property"":4,""parameter"":-1,""x"":[0,240000],""y"":[0,1]}]},
                    {""path"":""event:/LoudBlocker"",""snapshot"":-1,""length"":48000,""bus"":-1,""volume"":6,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/StuckOnGroundDecay"",""snapshot"":-1,""length"":77986,""bus"":-1,""volume"":3,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":77986,""async"":false,""volume"":0,""automation"":[0]}],
                     ""automation"":[{""property"":4,""parameter"":-1,""x"":[4800,77986],""y"":[1,0]}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
            };

            // Part A: ShootAttackFadeIn starts with Source.volume == 0.0 (PROP_FADE fade-in) but CompareVolume > 0,
            // so a quieter SFX (-6 dB) must NOT steal it at t=0!
            SetupPool(1, data, clips);
            FmodInstance shoot = StartEvent(0, 0.0);
            Assert(VoicesOf(shoot).Count == 1, "shoot started");
            Assert(VoicesOf(shoot)[0].Source.volume < 0.001f, "shoot audible volume starts at 0 due to fade-in");
            Assert(VoicesOf(shoot)[0].CompareVolume > 0.5f, "shoot CompareVolume uses sustain gain, got " + VoicesOf(shoot)[0].CompareVolume);
            FmodInstance quieter = StartEvent(1, 0.0);
            Assert(VoicesOf(shoot).Count == 1 && VoicesOf(quieter).Count == 0,
                "quieter SFX must NOT steal fade-in ShootAttack at t=0");

            // Part A2: Active SFX with an authored PROP_FADE decay envelope (StuckOnGround-style) stays in active SFX tier
            // while still loud, so a much quieter active SFX must NOT steal it!
            SetupPool(1, data, clips);
            FmodInstance stuck = StartEvent(4, 0.0);
            UnityEngine.Time.frameCount = 10;
            UnityEngine.AudioSettings.dspTime = 0.2;
            Assert(stuck.Update(0.2), "stuck alive at 0.2");
            Assert(VoicesOf(stuck)[0].StealTier == FmodRuntime.TierSfxActive,
                "active PROP_FADE decay SFX must stay TierSfxActive, got " + VoicesOf(stuck)[0].StealTier);
            FmodInstance quieterDecayTest = StartEvent(1, 0.2); // -6 dB < stuck (~+2.4 dB at 0.2s)
            Assert(VoicesOf(stuck).Count == 1 && VoicesOf(quieterDecayTest).Count == 0,
                "quieter active SFX must NOT steal louder active PROP_FADE decay SFX");

            // Part B: Near-silent stream revival is suppressed until instantaneous audible gain crosses -66 dB (0.0005).
            SetupPool(1, data, clips);
            FmodInstance blocker = StartEvent(3, 0.0);
            FmodInstance slowWind = StartEvent(2, 0.0); // dropped at t=0; 5s fade-in from -20 dB (0.1 linear)
            Assert(VoicesOf(slowWind).Count == 0, "slowWind initially dropped");
            // Free the slot immediately at t=0.01s: slowWind audible gain = 0.1 * (0.01/5.0) = 0.0002 <= 0.0005 -> MUST NOT revive yet!
            blocker.Stop(true);
            Assert(FmodRuntime.BusyVoices == 0, "pool is free");
            UnityEngine.Time.frameCount = 2;
            UnityEngine.AudioSettings.dspTime = 0.01;
            Assert(slowWind.Update(0.01), "slowWind alive at 0.01");
            Assert(VoicesOf(slowWind).Count == 0, "near-silent slowWind (0.0002) must NOT revive at 0.01s");

            // Advance to t=0.10s: slowWind audible gain = 0.1 * (0.10/5.0) = 0.002 > 0.0005 -> MUST revive cleanly now!
            UnityEngine.Time.frameCount = 6;
            UnityEngine.AudioSettings.dspTime = 0.10;
            Assert(slowWind.Update(0.10), "slowWind alive at 0.10");
            Assert(VoicesOf(slowWind).Count == 1, "slowWind revived once audible (> 0.0005) at 0.10s");

            // Part C: Same-tick steal + free must NOT revive even when AudioSettings.dspTime advances mid-tick!
            // Inside FmodRuntime.Update() (monotonic TickSerial), advancing dspTime between steal and victim's Update()/LateTick()
            // still blocks same-tick revival, and victim revives cleanly on the next FmodRuntime.Update() tick!
            SetupPool(1, data, clips);
            UnityEngine.Time.frameCount = 50;
            UnityEngine.AudioSettings.dspTime = 1.0;
            FmodRuntime.Update(); // TickSerial = 1
            FmodInstance victim = StartEvent(1, 1.0); // -6 dB
            Assert(VoicesOf(victim).Count == 1, "victim started");
            // Simulate mixer DSP clock advancing mid-tick (+21.333 ms) BEFORE stealer steals victim on frame 50!
            UnityEngine.AudioSettings.dspTime = 1.021333;
            FmodInstance stealer = StartEvent(3, 1.021333); // +6 dB steals victim on TickSerial = 1
            Assert(VoicesOf(victim).Count == 0 && VoicesOf(stealer).Count == 1, "stealer took slot");
            // Free the slot and advance dspTime AGAIN mid-tick (+21.333 ms) before victim runs in LateTick on the SAME frame 50!
            stealer.Stop(true);
            UnityEngine.AudioSettings.dspTime = 1.042667;
            victim.MarkDirty();
            FmodRuntime.LateTick();
            Assert(VoicesOf(victim).Count == 0,
                "mid-tick DSP clock advance must NOT break same-tick revival blocking on TickSerial=1");
            // Even a direct victim.Update(1.0) using the tick's captured `now` must stay blocked on TickSerial=1!
            Assert(victim.Update(1.0), "victim updated with captured tick dsp");
            Assert(VoicesOf(victim).Count == 0, "captured-now Update on same TickSerial must remain blocked");

            // Advance to next frame (TickSerial = 2): victim revives cleanly!
            UnityEngine.Time.frameCount = 51;
            UnityEngine.AudioSettings.dspTime = 1.06;
            FmodRuntime.Update();
            Assert(VoicesOf(victim).Count == 1, "victim revived cleanly on next TickSerial (frame 51)");

            // Part C2: Virtualization -> audible restore on the SAME tick must NOT bypass same-tick theft guard,
            // and must preserve pending retry for the next tick!
            SetupPool(1, data, clips);
            UnityEngine.Time.frameCount = 55;
            UnityEngine.AudioSettings.dspTime = 2.0;
            FmodRuntime.Update(); // TickSerial = 1
            FmodInstance virtVictim = StartEvent(1, 2.0); // -6 dB
            Assert(VoicesOf(virtVictim).Count == 1, "virtVictim started");
            UnityEngine.Time.frameCount = 56;
            UnityEngine.AudioSettings.dspTime = 2.02;
            FmodRuntime.Update(); // TickSerial = 2
            // Steal virtVictim on TickSerial = 2, then virtualize it (volume=0), free the slot, and restore volume before LateTick!
            FmodInstance virtStealer = StartEvent(3, 2.02); // +6 dB steals virtVictim on TickSerial = 2
            Assert(VoicesOf(virtVictim).Count == 0 && VoicesOf(virtStealer).Count == 1, "virtStealer took slot on TickSerial=2");
            virtVictim.Volume = 0f;
            Assert(virtVictim.Update(2.02, 0f), "virtVictim virtualized on TickSerial=2");
            virtStealer.Stop(true);
            virtVictim.Volume = 1f;
            virtVictim.MarkDirty();
            FmodRuntime.LateTick(); // still frame 56, TickSerial = 2!
            Assert(VoicesOf(virtVictim).Count == 0,
                "virtual-to-audible restore on same TickSerial MUST NOT bypass same-tick theft guard");
            // Next frame (TickSerial = 3): pending retry revives virtVictim cleanly!
            UnityEngine.Time.frameCount = 57;
            UnityEngine.AudioSettings.dspTime = 2.04;
            FmodRuntime.Update();
            Assert(VoicesOf(virtVictim).Count == 1,
                "virtVictim must revive on next TickSerial after deferred virtual-to-audible retry");

            // Part D: Multi-placement event reviving into 1 free slot revives loudest placement first
            // without opening and immediately stealing quieter sibling placements on the same frame!
            var multiData = FmodJson.Deserialize(@"{
                ""clips"":[
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":-9,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":3,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":9,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/TwoLayerWind"",""snapshot"":-1,""length"":480000,""bus"":-1,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":480000,""async"":true,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":480000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/HugeBlocker"",""snapshot"":-1,""length"":48000,""bus"":-1,""volume"":9,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":48000,""async"":false,""volume"":0}]}
                ]
            }");
            var multiClips = new[]
            {
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
            };
            SetupPool(1, multiData, multiClips);
            FmodInstance huge = StartEvent(1, 0.0);
            UnityEngine.AudioSource sole = VoicesOf(huge)[0].Source;
            FmodInstance twoLayer = StartEvent(0, 0.0); // both placements dropped
            Assert(VoicesOf(twoLayer).Count == 0, "twoLayer dropped while blocked");
            huge.Stop(true);
            int playsBefore = sole.playCount;

            UnityEngine.Time.frameCount = 60;
            UnityEngine.AudioSettings.dspTime = 0.2;
            Assert(twoLayer.Update(0.2), "twoLayer alive at 0.2");
            Assert(VoicesOf(twoLayer).Count == 1 && VoicesOf(twoLayer)[0].Placement == 1,
                "loudest placement (1) must revive into the sole slot");
            Assert(sole.playCount == playsBefore + 1,
                "must open ONLY 1 voice (no quieter-then-louder self-steal), plays=" + (sole.playCount - playsBefore));
        }

        // Scenario 22: Stolen non-Music streams wait for revive cooldown AND a genuinely free stream slot
        // (no steal/revive ping-pong with fading SFX or rival Ambience), Tier 0 Music is never delayed,
        // and short (<= 2.0s) non-streaming oneshots do not revive mid-tail after being stolen.
        static void TestStreamReviveCooldownAndFreeSlotOnlyNoPingPong()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":41760,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":14400,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":4,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":5,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/BossBGM"",""snapshot"":-1,""length"":4800000,""bus"":1,""volume"":-7.5,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0}]},
                    {""path"":""event:/WindWind"",""snapshot"":-1,""length"":4800000,""bus"":3,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":false,""volume"":3},
                        {""instrument"":2,""start"":0,""length"":4800000,""async"":false,""volume"":-4}
                     ]},
                    {""path"":""event:/FireCracking"",""snapshot"":-1,""length"":4800000,""bus"":3,""volume"":0,
                     ""placements"":[{""instrument"":2,""start"":0,""length"":4800000,""async"":false,""volume"":1}]},
                    {""path"":""event:/FireStreamSfx"",""snapshot"":-1,""length"":480000,""bus"":4,""volume"":0,""release"":1.2,
                     ""placements"":[{""instrument"":3,""start"":0,""length"":480000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ShortBulletOneShot"",""snapshot"":-1,""length"":41760,""bus"":4,""oneshot"":true,""volume"":-3,
                     ""placements"":[{""instrument"":4,""start"":0,""length"":41760,""async"":false,""volume"":0}]},
                    {""path"":""event:/LoudShortBlocker"",""snapshot"":-1,""length"":14400,""bus"":4,""oneshot"":true,""volume"":6,
                     ""placements"":[{""instrument"":5,""start"":0,""length"":14400,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 41760, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 14400, frequency = 48000 },
            };

            // Part A: MaxStreams=4 filled by BGM (1) + WindWind (2) + FireCracking (1).
            // Tier 2 FireStreamSfx steals the quietest Tier 3 stream (WindWind pl=1, -4 dB).
            // While FireStreamSfx fades out (Tier 4), WindWind MUST NOT steal the fading stream back!
            // Once FireStreamSfx finishes (free slot opens), WindWind STILL waits for EnvStreamReviveCooldown (0.85s),
            // then revives cleanly into the free slot.
            SetupPool(16, data, clips);
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 4);
            try
            {
                UnityEngine.Time.frameCount = 1;
                FmodInstance bgm = StartEvent(0, 0.0);
                FmodInstance wind = StartEvent(1, 0.0);
                FmodInstance crack = StartEvent(2, 0.0);
                Assert(VoicesOf(bgm).Count == 1, "BGM holds 1 stream");
                Assert(VoicesOf(wind).Count == 2, "WindWind holds 2 streams");
                Assert(VoicesOf(crack).Count == 1, "FireCracking holds 1 stream");
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 4, "4/4 streams busy");

                // At t=1.0s, FireStreamSfx (Tier 2) steals WindWind's quieter stream (pl=1).
                UnityEngine.Time.frameCount = 50;
                UnityEngine.AudioSettings.dspTime = 1.0;
                FmodInstance fireSfx = StartEvent(3, 1.0);
                Assert(VoicesOf(fireSfx).Count == 1, "fireSfx acquired stream");
                Assert(VoicesOf(bgm).Count == 1, "BGM untouched");
                Assert(VoicesOf(wind).Count == 1, "WindWind lost its quieter stream");
                Assert(VoicesOf(crack).Count == 1, "FireCracking untouched");

                // Immediately fade out fireSfx (Tier 4 fading for 1.2s, ending at t=2.22s вЂ” BEYOND EnvStreamReviveCooldown 0.85s!).
                UnityEngine.Time.frameCount = 51;
                UnityEngine.AudioSettings.dspTime = 1.02;
                fireSfx.Stop(false);
                Assert(VoicesOf(fireSfx)[0].StealTier == FmodRuntime.TierNonMusicFading, "fireSfx demoted to Tier 4");

                // Step through 1.02s..2.10s (past t=1.85s cooldown expiry!): even after EnvStreamReviveCooldown (0.85s)
                // has elapsed, RevivalRequiresFreeSlot() MUST still prevent WindWind from stealing the fading stream!
                for (int step = 1; step <= 54; step++)
                {
                    double t = 1.02 + step * 0.02;
                    UnityEngine.Time.frameCount = 51 + step;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                    Assert(VoicesOf(fireSfx).Count == 1, "fading fireSfx stream must NOT be stolen by reviving Ambience at t=" + t);
                    Assert(VoicesOf(wind).Count == 1, "WindWind must stay blocked by RevivalRequiresFreeSlot even after cooldown at t=" + t);
                }

                // At t=2.24s, fireSfx finishes -> stream slot is now FREE (3/4) and cooldown already elapsed -> immediate recovery!
                UnityEngine.Time.frameCount = 110;
                UnityEngine.AudioSettings.dspTime = 2.24;
                FmodRuntime.Update();
                Assert(fireSfx.State == FmodInstance.STOPPED && VoicesOf(fireSfx).Count == 0, "fireSfx finished at 2.24");
                Assert(VoicesOf(wind).Count == 2, "WindWind revived immediately once slot freed after cooldown at t=2.24");
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 4, "all 4 streams active again");

                // Also verify EnvStreamReviveCooldown (0.85s) independently when the slot frees BEFORE 0.85s:
                // Steal at t=3.0s, stop fireSfx immediately at t=3.1s -> must wait until t=3.85s before reviving.
                UnityEngine.Time.frameCount = 120;
                UnityEngine.AudioSettings.dspTime = 3.0;
                FmodInstance fireSfx2 = StartEvent(3, 3.0);
                Assert(VoicesOf(fireSfx2).Count == 1 && VoicesOf(wind).Count == 1, "fireSfx2 stole WindWind stream at t=3.0");
                fireSfx2.Stop(true);
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 3, "stream slot freed immediately at t=3.0");
                UnityEngine.Time.frameCount = 130;
                UnityEngine.AudioSettings.dspTime = 3.54; // dt=0.54s < 0.85s
                FmodRuntime.Update();
                Assert(VoicesOf(wind).Count == 1, "WindWind still respects EnvStreamReviveCooldown (0.85s) at t=3.54");
                UnityEngine.Time.frameCount = 146;
                UnityEngine.AudioSettings.dspTime = 3.86; // dt=0.86s >= 0.85s
                FmodRuntime.Update();
                Assert(VoicesOf(wind).Count == 2, "WindWind revived cleanly after EnvStreamReviveCooldown at t=3.86");

                // Part D: Independent Tier 2 SFX stream cooldown (0.50s) regression test!
                SetupPool(16, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 1);
                UnityEngine.Time.frameCount = 150;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var tier2Quiet = new FmodInstance();
                tier2Quiet.Reset(FmodRuntime.Events[3]); // bus:/SFX/World (Tier 2 SFX)
                tier2Quiet.Volume = 0.5f;
                tier2Quiet.StartAt(0.0, 0);
                Assert(VoicesOf(tier2Quiet).Count == 1, "tier2Quiet holds sole stream");

                // Steal tier2Quiet at t=1.0s with louder Tier 2 stream, then free slot at t=1.1s.
                UnityEngine.Time.frameCount = 160;
                UnityEngine.AudioSettings.dspTime = 1.0;
                var tier2Loud = new FmodInstance();
                tier2Loud.Reset(FmodRuntime.Events[3]);
                tier2Loud.Volume = 2.0f;
                tier2Loud.StartAt(1.0, 0);
                Assert(VoicesOf(tier2Quiet).Count == 0 && VoicesOf(tier2Loud).Count == 1, "tier2Loud stole tier2Quiet at t=1.0");
                tier2Loud.Stop(true);
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 0, "sole stream slot is free");

                // At t=1.48s (dt=0.48s < SfxStreamReviveCooldown 0.50s): MUST still be blocked!
                UnityEngine.Time.frameCount = 170;
                UnityEngine.AudioSettings.dspTime = 1.48;
                FmodRuntime.Update();
                Assert(VoicesOf(tier2Quiet).Count == 0, "Tier 2 SFX stream must wait for SfxStreamReviveCooldown (0.50s) at t=1.48");

                // At t=1.52s (dt=0.52s >= 0.50s): revives cleanly into the free slot!
                UnityEngine.Time.frameCount = 172;
                UnityEngine.AudioSettings.dspTime = 1.52;
                FmodRuntime.Update();
                Assert(VoicesOf(tier2Quiet).Count == 1, "Tier 2 SFX stream revived cleanly after 0.50s cooldown at t=1.52");

                // Part B: Tier 0 bus:/Music is NEVER blocked by stream revive cooldown or free-slot-only rule!
                // Fill all 4 streams with 2 WindWind + 2 FireCracking; start BGM -> immediately steals Tier 3.
                SetupPool(16, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 4);
                UnityEngine.Time.frameCount = 100;
                StartEvent(1, 0.0);
                StartEvent(2, 0.0);
                StartEvent(2, 0.0);
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 4, "4 Env streams busy");
                FmodInstance bgmA = StartEvent(0, 0.0);
                Assert(VoicesOf(bgmA).Count == 1, "Tier 0 Music steals Tier 3 Env immediately");
                // Steal bgmA with 4 louder Music tracks (Volume=4 before StartAt), then stop one on the next tick (dt=0.02s):
                // bgmA MUST revive immediately on next tick with ZERO cooldown!
                var musicFillers = new FmodInstance[4];
                for (int i = 0; i < 4; i++)
                {
                    var m = new FmodInstance();
                    m.Reset(FmodRuntime.Events[0]);
                    m.Volume = 4f;
                    m.StartAt(0.1, 0);
                    musicFillers[i] = m;
                }
                Assert(VoicesOf(bgmA).Count == 0, "bgmA stolen by louder Music tracks");
                musicFillers[0].Stop(true); // frees 1 stream slot immediately
                UnityEngine.Time.frameCount = 101;
                UnityEngine.AudioSettings.dspTime = 0.12; // only 20 ms later!
                FmodRuntime.Update();
                Assert(VoicesOf(bgmA).Count == 1, "Tier 0 Music MUST revive immediately on next tick (zero cooldown)");
            }
            finally
            {
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }

            // Part C: Short (<= 2.0s) non-streaming oneshot SFX stolen mid-playback does NOT revive mid-tail.
            SetupPool(1, data, clips);
            UnityEngine.Time.frameCount = 200;
            FmodInstance shortShot = StartEvent(4, 0.0);
            Assert(VoicesOf(shortShot).Count == 1, "shortShot started");
            UnityEngine.Time.frameCount = 205;
            UnityEngine.AudioSettings.dspTime = 0.1;
            FmodInstance blocker = StartEvent(5, 0.1); // 0.3s loud blocker -> ends at 0.4s
            Assert(VoicesOf(shortShot).Count == 0 && VoicesOf(blocker).Count == 1, "blocker stole shortShot");
            UnityEngine.Time.frameCount = 225;
            UnityEngine.AudioSettings.dspTime = 0.45;
            Assert(!blocker.Update(0.45), "blocker finished at 0.45");
            Assert(FmodRuntime.BusyVoices == 0, "voice slot is free");
            shortShot.Update(0.45);
            Assert(VoicesOf(shortShot).Count == 0, "stolen short (0.87s) oneshot MUST NOT revive mid-tail");
        }

        // Scenario 23: Rapid Fire_Loop_Space burst (16x/sec) uses standby instead of killing/reopening streams,
        // promotes closest alive standby when an active fire stops, handles independent Stop()/Release() cleanly,
        // and same-frame cooldown siblings do NOT spuriously steal live Fire_Appear instances.
        static void TestRapidFireLoopBurstStandbyPromotionAndCooldownOrdering()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":244800,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":105600,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-4,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":2,""maxInstances"":4,""cooldown"":0.0001,""oneshot"":false,""is3D"":true,""minDistance"":1,""maxDistance"":20,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":1,""start"":0,""length"":124800,""async"":false,""volume"":-4},
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":110400,""end"":110400,""destination"":0,""chance"":100}]},
                    {""path"":""event:/FireAppear"",""snapshot"":-1,""length"":98695,""bus"":2,""maxInstances"":5,""cooldown"":0.0001,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":3,""start"":0,""length"":98695,""async"":false,""volume"":0},
                        {""instrument"":3,""start"":0,""length"":38400,""async"":false,""volume"":-4}
                     ]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 244800, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 105600, frequency = 48000 },
            };

            // Part A: Vita stream cap (MaxStreams=8 -> EffectiveMaxActiveInstances=1 for multi-stream looping FireLoopSpace).
            // Fire 24 starts at 16x/sec (every 60 ms) + same-frame duplicates: ZERO kills of fire[0], ZERO stream churn!
            SetupPool(24, data, clips);
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
            try
            {
                var fires = new List<FmodInstance>();
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var fire0 = new FmodInstance();
                fire0.Reset(FmodRuntime.Events[0]);
                fire0.Start();
                fires.Add(fire0);
                FmodRuntime.LateTick();
                Assert(VoicesOf(fire0).Count == 3 && !fire0.Standby, "fire0 started with 3 voices (2 streams + 1 non-stream)");
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2, "2 streams open");
                UnityEngine.AudioSource origSrc0 = VoicesOf(fire0)[0].Source;
                int origPlays0 = origSrc0.playCount;

                // Spawn 20 more fires across 1.2 seconds (every 60 ms, plus 2 extra same-frame calls per wave).
                for (int wave = 1; wave <= 20; wave++)
                {
                    double t = wave * 0.06;
                    UnityEngine.Time.frameCount = 1 + wave * 3;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                    for (int dup = 0; dup < 3; dup++)
                    {
                        var f = new FmodInstance();
                        f.Reset(FmodRuntime.Events[0]);
                        f.Start();
                        fires.Add(f);
                    }
                    FmodRuntime.LateTick();
                    Assert(fire0.State == FmodInstance.PLAYING && !fire0.Standby && VoicesOf(fire0).Count == 3,
                        "fire0 must remain continuously playing at wave " + wave);
                    Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2,
                        "streams must stay at 2 (zero churn) at wave " + wave);
                }
                Assert(origSrc0.playCount == origPlays0,
                    "fire0's original stream must NEVER have been killed/reopened during 16x/sec burst, plays=" + origSrc0.playCount);

                // Stopping a standby fire must NOT affect fire0.
                FmodInstance standbyFire = null;
                for (int i = fires.Count - 1; i >= 1; i--)
                    if (fires[i].Standby && fires[i].State == FmodInstance.PLAYING) { standbyFire = fires[i]; break; }
                Assert(standbyFire != null, "found live standby fire");
                standbyFire.Stop(true);
                standbyFire.Release();
                Assert(standbyFire.State == FmodInstance.STOPPED, "stopped standby fire cleanly");
                Assert(fire0.State == FmodInstance.PLAYING && VoicesOf(fire0).Count == 3, "fire0 unaffected by standby Stop()");

                // Stopping fire0 promotes a still-alive standby fire on the same frame's LateTick!
                UnityEngine.Time.frameCount = 200;
                UnityEngine.AudioSettings.dspTime = 1.50;
                fire0.Stop(true);
                FmodRuntime.LateTick();
                Assert(fire0.State == FmodInstance.STOPPED && VoicesOf(fire0).Count == 0, "fire0 stopped");
                int activeAfterPromote = 0;
                for (int i = 1; i < fires.Count; i++)
                    if (fires[i].State == FmodInstance.PLAYING && !fires[i].Standby && VoicesOf(fires[i]).Count == 3)
                        activeAfterPromote++;
                Assert(activeAfterPromote == 1, "exactly 1 standby fire promoted to active, got " + activeAfterPromote);
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2, "promoted fire opened 2 streams");

                // Stop every remaining fire -> all voices & streams freed cleanly.
                for (int i = 0; i < fires.Count; i++) fires[i].Stop(true);
                FmodRuntime.LateTick();
                Assert(FmodRuntime.BusyVoices == 0 && (int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 0,
                    "all fire voices and streams released cleanly");
                Assert(FmodRuntime.Events[0].Playing.Count == 0, "Playing list empty after stopping all fires");

                // Part B: PC stream cap (MaxStreams=12 -> EffectiveMaxActiveInstances=2) + closest 3D standby promoted!
                // Create pNear BEFORE pFar and pNaN AFTER pFar so distance selection (not reverse order) chooses pNear,
                // and NaN positions never win promotion!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 12);
                FmodRuntime.ListenerSet = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                try
                {
                    UnityEngine.Time.frameCount = 300;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    FmodInstance p0 = StartEvent(0, 0.0); p0.Position = new UnityEngine.Vector3(1f, 0f, 0f);
                    UnityEngine.AudioSettings.dspTime = 0.05;
                    FmodInstance p1 = StartEvent(0, 0.05); p1.Position = new UnityEngine.Vector3(2f, 0f, 0f);
                    UnityEngine.AudioSettings.dspTime = 0.08;
                    FmodInstance pNaNFirst = StartEvent(0, 0.08); pNaNFirst.Position = new UnityEngine.Vector3(float.NaN, 0f, 0f);
                    UnityEngine.AudioSettings.dspTime = 0.10;
                    FmodInstance pNear = StartEvent(0, 0.10); pNear.Position = new UnityEngine.Vector3(0.5f, 0f, 0f);
                    UnityEngine.AudioSettings.dspTime = 0.15;
                    FmodInstance pFar = StartEvent(0, 0.15); pFar.Position = new UnityEngine.Vector3(25f, 0f, 0f); // > maxDistance 20 (inaudible finite)
                    UnityEngine.AudioSettings.dspTime = 0.20;
                    FmodInstance pNaNLast = StartEvent(0, 0.20); pNaNLast.Position = new UnityEngine.Vector3(float.NaN, 0f, 0f);
                    Assert(!p0.Standby && !p1.Standby, "2 active instances on PC (MaxStreams=12)");
                    Assert(pNaNFirst.Standby && pNear.Standby && pFar.Standby && pNaNLast.Standby, "standby instances entered standby");
                    p0.Stop(true);
                    UnityEngine.Time.frameCount = 301;
                    UnityEngine.AudioSettings.dspTime = 0.25;
                    FmodRuntime.LateTick();
                    Assert(!pNear.Standby && VoicesOf(pNear).Count == 3, "earlier closest standby (pNear) promoted over newer pFar & NaN standbys");
                    Assert(pFar.Standby && VoicesOf(pFar).Count == 0, "pFar stays in standby");
                    Assert(pNaNFirst.Standby && pNaNLast.Standby, "NaN-position standbys (first & last) rejected and stay in standby");
                    // Now stop both audible active instances (p1 and pNear) so ONLY inaudible standbys [pNaNFirst, pFar, pNaNLast] remain:
                    // without explicit IsNaN validation, pNaNLast would beat finite pFar because (625 < NaN) is false!
                    p1.Stop(true);
                    pNear.Stop(true);
                    UnityEngine.Time.frameCount = 302;
                    UnityEngine.AudioSettings.dspTime = 0.30;
                    FmodRuntime.LateTick();
                    Assert(!pFar.Standby, "finite inaudible pFar MUST promote over NaN standbys when no audible standby exists");
                    Assert(pNaNFirst.Standby && pNaNLast.Standby, "NaN standbys MUST remain rejected even with no audible standby");
                }
                finally
                {
                    FmodRuntime.ListenerSet = false;
                }
            }
            finally
            {
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }

            // Part C: Same-frame cooldown siblings on FireAppear MUST NOT spuriously steal already-playing instances,
            // and once saturated at maxInstances=5, back-to-back retriggers obey SaturatedRetriggerFloor (0.05s).
            SetupPool(24, data, clips);
            UnityEngine.Time.frameCount = 400;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodRuntime.Update();
            var fa0 = new FmodInstance(); fa0.Reset(FmodRuntime.Events[1]); fa0.Start();
            FmodRuntime.LateTick();

            UnityEngine.Time.frameCount = 403;
            UnityEngine.AudioSettings.dspTime = 0.06;
            FmodRuntime.Update();
            var fa1 = new FmodInstance(); fa1.Reset(FmodRuntime.Events[1]); fa1.Start();
            FmodRuntime.LateTick();
            Assert(fa0.State == FmodInstance.PLAYING && fa1.State == FmodInstance.PLAYING, "2 live FireAppear instances");

            // Frame 406 (t=0.12): 5 FireAppear instances start on the SAME frame (2 live + 5 pending = 7 > maxInstances=5).
            // 4 siblings must be dismissed by cooldown BEFORE maxInstances stealing, so BOTH fa0 and fa1 survive!
            UnityEngine.Time.frameCount = 406;
            UnityEngine.AudioSettings.dspTime = 0.12;
            FmodRuntime.Update();
            var burst = new FmodInstance[5];
            for (int i = 0; i < 5; i++)
            {
                burst[i] = new FmodInstance();
                burst[i].Reset(FmodRuntime.Events[1]);
                burst[i].Start();
            }
            FmodRuntime.LateTick();
            Assert(fa0.State == FmodInstance.PLAYING && fa1.State == FmodInstance.PLAYING,
                "same-frame cooldown burst MUST NOT spuriously steal fa0 or fa1");
            Assert(FmodRuntime.Events[1].Playing.Count == 3,
                "exactly 3 live FireAppear instances after same-frame dedup, got " + FmodRuntime.Events[1].Playing.Count);

            // Fill remaining 2 slots to reach maxInstances=5 (t=0.18, t=0.24).
            double[] fillTimes = { 0.18, 0.24 };
            for (int k = 0; k < fillTimes.Length; k++)
            {
                UnityEngine.Time.frameCount = 410 + k * 3;
                UnityEngine.AudioSettings.dspTime = fillTimes[k];
                FmodRuntime.Update();
                var f = new FmodInstance(); f.Reset(FmodRuntime.Events[1]); f.Start();
                FmodRuntime.LateTick();
            }
            Assert(FmodRuntime.Events[1].Playing.Count == 5, "saturated at maxInstances=5");

            // At t=0.26 (only 20 ms after last start while saturated): suppressed by SaturatedRetriggerFloor (0.05s)!
            UnityEngine.Time.frameCount = 417;
            UnityEngine.AudioSettings.dspTime = 0.26;
            FmodRuntime.Update();
            var tooSoon = new FmodInstance(); tooSoon.Reset(FmodRuntime.Events[1]); tooSoon.Start();
            FmodRuntime.LateTick();
            Assert(tooSoon.State == FmodInstance.STOPPED, "saturated 20 ms retrigger suppressed by 50 ms floor");
            Assert(fa0.State == FmodInstance.PLAYING, "fa0 survived suppressed burst");

            // At t=0.30 (60 ms >= 50 ms): allowed and steals oldest (fa0) cleanly!
            UnityEngine.Time.frameCount = 419;
            UnityEngine.AudioSettings.dspTime = 0.30;
            FmodRuntime.Update();
            var allowed = new FmodInstance(); allowed.Reset(FmodRuntime.Events[1]); allowed.Start();
            FmodRuntime.LateTick();
            Assert(allowed.State == FmodInstance.PLAYING, "saturated 60 ms retrigger allowed");
            Assert(fa0.State == FmodInstance.STOPPED, "oldest fa0 stolen cleanly when floor elapsed");
        }

        // Scenario 24: Inaudible or paused active multi-stream fires cannot suppress audible standby fires,
        // and paused standby candidates never beat audible unpaused candidates on promotion.
        static void TestStandbyInaudibleAndPausedActiveDemotion()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":244800,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-4,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":2,""maxInstances"":4,""cooldown"":0.0001,""oneshot"":false,""is3D"":true,""minDistance"":1,""maxDistance"":11,""rolloff"":0,""volume"":0,""release"":0.82,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":1,""start"":0,""length"":124800,""async"":false,""volume"":-4},
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":110400,""end"":110400,""destination"":0,""chance"":100}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 244800, frequency = 48000 },
            };

            // Repro 1: Start fire A out of range (dist=12 > maxDist=11 -> 0 voices), then B at dist=1 after 60 ms.
            // A must demote to standby and B must play actively!
            SetupPool(24, data, clips);
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
            FmodRuntime.ListenerSet = true;
            FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
            try
            {
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var fireA = new FmodInstance();
                fireA.Reset(FmodRuntime.Events[0]);
                fireA.Position = new UnityEngine.Vector3(12f, 0f, 0f);
                fireA.Start();
                FmodRuntime.LateTick();
                Assert(fireA.State == FmodInstance.PLAYING && VoicesOf(fireA).Count == 0, "fireA out of range -> 0 voices");

                UnityEngine.Time.frameCount = 4;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var fireB = new FmodInstance();
                fireB.Reset(FmodRuntime.Events[0]);
                fireB.Position = new UnityEngine.Vector3(1f, 0f, 0f);
                fireB.Start();
                FmodRuntime.LateTick();
                Assert(fireA.Standby && VoicesOf(fireA).Count == 0, "inaudible fireA must demote to standby");
                Assert(!fireB.Standby && VoicesOf(fireB).Count == 3, "audible fireB must claim active slot and play");
                Assert(FmodRuntime.BusyVoices == 3, "3 busy voices for fireB");

                // Repro 2: Active A + audible standby B (dist=5) + closer PAUSED standby C (dist=1).
                // Stopping A must promote audible B, NOT paused C!
                // Pausing active B must demote B and promote unpaused audible C; later unpausing B keeps cap=1!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                UnityEngine.Time.frameCount = 10;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(1f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                Assert(!a.Standby && VoicesOf(a).Count == 3, "a active");

                UnityEngine.Time.frameCount = 13;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var b = new FmodInstance(); b.Reset(FmodRuntime.Events[0]); b.Position = new UnityEngine.Vector3(5f, 0f, 0f); b.Start();
                FmodRuntime.LateTick();
                Assert(b.Standby, "b standby");

                UnityEngine.Time.frameCount = 16;
                UnityEngine.AudioSettings.dspTime = 0.12;
                var c = new FmodInstance(); c.Reset(FmodRuntime.Events[0]); c.Position = new UnityEngine.Vector3(1f, 0f, 0f); c.SetPaused(true); c.Start();
                FmodRuntime.LateTick();
                Assert(c.Standby && c.Paused, "c standby & paused");

                // Stop a -> audible b wins over closer paused c!
                UnityEngine.Time.frameCount = 20;
                UnityEngine.AudioSettings.dspTime = 0.20;
                a.Stop(true);
                FmodRuntime.LateTick();
                Assert(!b.Standby && VoicesOf(b).Count == 3, "audible b must win promotion over closer paused c");
                Assert(c.Standby && VoicesOf(c).Count == 0, "paused c must stay standby");

                // Unpausing c while b is actively playing keeps cap=1 (b stays active, c stays standby).
                c.SetPaused(false);
                UnityEngine.Time.frameCount = 21;
                UnityEngine.AudioSettings.dspTime = 0.22;
                FmodRuntime.LateTick();
                Assert(!b.Standby && VoicesOf(b).Count == 3 && c.Standby, "unpausing c while b plays keeps active cap=1");

                // Pausing active b demotes b to standby and promotes audible unpaused c!
                b.SetPaused(true);
                UnityEngine.Time.frameCount = 22;
                UnityEngine.AudioSettings.dspTime = 0.24;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(b.Standby && VoicesOf(b).Count == 0, "paused b demoted to standby");
                Assert(!c.Standby && VoicesOf(c).Count == 3, "audible c promoted when b paused");

                // Unpausing b while c plays keeps active cap=1!
                b.SetPaused(false);
                UnityEngine.Time.frameCount = 23;
                UnityEngine.AudioSettings.dspTime = 0.26;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(!c.Standby && VoicesOf(c).Count == 3 && b.Standby && VoicesOf(b).Count == 0,
                    "unpausing demoted b while c plays must keep active cap=1");

                // Unpausing a paused standby when the active occupant is ALSO paused promotes immediately on same-frame LateTick!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                UnityEngine.Time.frameCount = 30;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update(); // already updated frame 30 so LateTick does NOT call Update()
                var pActive = new FmodInstance(); pActive.Reset(FmodRuntime.Events[0]); pActive.Position = new UnityEngine.Vector3(1f, 0f, 0f); pActive.SetPaused(true); pActive.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 33;
                UnityEngine.AudioSettings.dspTime = 0.06;
                FmodRuntime.Update();
                var pWait = new FmodInstance(); pWait.Reset(FmodRuntime.Events[0]); pWait.Position = new UnityEngine.Vector3(1f, 0f, 0f); pWait.SetPaused(true); pWait.Start();
                FmodRuntime.LateTick();
                Assert(!pActive.Standby && pActive.EffectivePaused && pWait.Standby, "pActive paused, pWait standby paused");
                // Now unpause pWait on frame 33: NotifyStandbyStateChanged() MUST promote pWait IMMEDIATELY
                // (even BEFORE LateTick() runs!) and demote paused pActive!
                pWait.SetPaused(false);
                Assert(!pWait.Standby && pWait.PendingStart && pActive.Standby,
                    "SetPaused(false) must immediately promote standby pWait and demote paused pActive before LateTick");
                FmodRuntime.LateTick();
                Assert(!pWait.Standby && VoicesOf(pWait).Count == 3 && pActive.Standby,
                    "promoted pWait plays with 3 voices on same-frame LateTick");
            }
            finally
            {
                FmodRuntime.ListenerSet = false;
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }
        }

        // Scenario 25: Stop(false) fade-outs count against the standby cap so rapid Stop(false) + replacement
        // bursts never bypass standby, never exceed authored maxInstances, and promote standby once fade finishes.
        static void TestStopFadeOutBurstRespectsStandbyCapAndMaxInstances()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":244800,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-4,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":2,""maxInstances"":4,""cooldown"":0.0001,""oneshot"":false,""is3D"":false,""volume"":0,""release"":0.82,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":1,""start"":0,""length"":124800,""async"":false,""volume"":-4},
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":110400,""end"":110400,""destination"":0,""chance"":100}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 244800, frequency = 48000 },
            };

            SetupPool(28, data, clips);
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8); // maxActive = 1, authored maxInstances = 4
            try
            {
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var prev = new FmodInstance();
                prev.Reset(FmodRuntime.Events[0]);
                prev.Start();
                FmodRuntime.LateTick();
                Assert(!prev.Standby && VoicesOf(prev).Count == 3, "initial fire started");

                FmodInstance fadingFirst = prev;
                FmodInstance survivor = null;
                // Every 60 ms for 10 waves (0.60s < 0.82s release tail): Stop(false) previous fire + start replacement.
                for (int wave = 1; wave <= 10; wave++)
                {
                    double t = wave * 0.06;
                    UnityEngine.Time.frameCount = 1 + wave * 3;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                    prev.Stop(false);
                    var next = new FmodInstance();
                    next.Reset(FmodRuntime.Events[0]);
                    next.Start();
                    FmodRuntime.LateTick();

                    int nonStandby = 0;
                    for (int i = 0; i < FmodRuntime.Events[0].Playing.Count; i++)
                        if (!FmodRuntime.Events[0].Playing[i].Standby) nonStandby++;
                    Assert(nonStandby <= 1, "active+fading non-standby count must stay <= maxActive (1), got " + nonStandby + " at wave " + wave);
                    Assert(FmodRuntime.BusyVoices <= 3, "busy voices must stay <= 3 during fade burst, got " + FmodRuntime.BusyVoices);
                    Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) <= 2,
                        "streams must stay <= 2 during fade burst, got " + Field(typeof(FmodRuntime), "streams").GetValue(null));
                    prev = next;
                    survivor = next;
                }
                Assert(fadingFirst.State == FmodInstance.STOPPING, "fadingFirst still fading out at 0.60s");
                Assert(survivor != null && survivor.Standby, "replacement survivor waiting cleanly in standby");

                // Advance past fadingFirst's 0.82s release tail (started at t=0.06 -> ends at t=0.88):
                // fadingFirst finishes cleanly and survivor promotes to active!
                UnityEngine.Time.frameCount = 100;
                UnityEngine.AudioSettings.dspTime = 0.92;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(fadingFirst.State == FmodInstance.STOPPED && VoicesOf(fadingFirst).Count == 0, "fadingFirst finished");
                Assert(!survivor.Standby && VoicesOf(survivor).Count == 3, "survivor promoted cleanly after fade-out finished");
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2, "survivor holds 2 streams");
            }
            finally
            {
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }
        }

        // Scenario 26: Externally stopped or mixer-failed looping AudioSources release their voice & stream slots
        // within <= 1.0s via bounded-frequency health checks instead of leaking slots forever.
        static void TestStoppedLoopingSourcesReleaseSlotsPromptly()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":-1,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/Sound_StageB_BGM_Environment"",""snapshot"":-1,""length"":4800000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":true,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":true,""volume"":0}
                     ]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
            };

            SetupPool(16, data, clips);
            UnityEngine.Time.frameCount = 1;
            FmodInstance env = StartEvent(0, 0.0);
            Assert(VoicesOf(env).Count == 2, "2 looping streams started");
            Assert(FmodRuntime.BusyVoices == 2 && (int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2,
                "2 busy voices and 2 busy streams");

            // Part A: Stop both looping sources at t=0.12s and step only to t=0.60s (0.48s after stop):
            // with 0.50s health-check interval, slots are freed at t=0.50s (fails if interval is bumped to 0.70s or 1.0s!).
            VoicesOf(env)[0].Source.isPlaying = false;
            VoicesOf(env)[1].Source.isPlaying = false;
            for (int f = 6; f <= 30; f++)
            {
                double t = f * 0.02;
                UnityEngine.Time.frameCount = f;
                UnityEngine.AudioSettings.dspTime = t;
                env.Update(t);
            }
            Assert(VoicesOf(env).Count == 0, "stopped looping voices must be freed by t=0.60s (catches >=0.70s/1.0s interval), got " + VoicesOf(env).Count);
            Assert(FmodRuntime.BusyVoices == 0 && (int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 0,
                "busy voices and streams must return to 0 by t=0.60s");

            // Part B: Advance past first 0.50s check while healthy (t=0.52s), then stop both sources right after the check
            // and verify worst-case full interval frees both slots by t=1.04s (0.52s after stop).
            SetupPool(16, data, clips);
            UnityEngine.Time.frameCount = 1;
            env = StartEvent(0, 0.0);
            for (int f = 2; f <= 26; f++)
            {
                double t = f * 0.02;
                UnityEngine.Time.frameCount = f;
                UnityEngine.AudioSettings.dspTime = t;
                env.Update(t);
            }
            Assert(VoicesOf(env).Count == 2, "healthy looping voices stay alive past first 0.50s check");
            VoicesOf(env)[0].Source.isPlaying = false;
            VoicesOf(env)[1].Source.isPlaying = false;

            for (int f = 27; f <= 52; f++)
            {
                double t = f * 0.02;
                UnityEngine.Time.frameCount = f;
                UnityEngine.AudioSettings.dspTime = t;
                env.Update(t);
            }
            Assert(VoicesOf(env).Count == 0, "stopped looping voices after 0.52s must be freed by t=1.04s, got " + VoicesOf(env).Count);
            Assert(FmodRuntime.BusyVoices == 0, "busy voices must return to 0, got " + FmodRuntime.BusyVoices);
            Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 0,
                "stream count must return to 0, got " + Field(typeof(FmodRuntime), "streams").GetValue(null));
        }

        // Scenario 27: ReconcileStandby & worst-first standby trimming handle listener movement, pausing a newly
        // promoted standby before deferred playback, bus pause/stop/resume, pausing a fading fire, and 8-standby trim
        // when the oldest standby is the sole audible candidate.
        static void TestStandbyListenerMovePromotePauseFadeAndTrim()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":244800,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-4,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":2,""maxInstances"":4,""cooldown"":0.0001,""oneshot"":false,""is3D"":true,""minDistance"":1,""maxDistance"":11,""rolloff"":0,""volume"":0,""release"":0.82,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":1,""start"":0,""length"":124800,""async"":false,""volume"":-4},
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":110400,""end"":110400,""destination"":0,""chance"":100}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 244800, frequency = 48000 },
            };

            FmodRuntime.ListenerSet = true;
            try
            {
                // Part A: Listener movement from 0 to +20 (A at -20, B at +20, maxDistance=11) -> B promotes & plays!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(-20f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 4;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var b = new FmodInstance(); b.Reset(FmodRuntime.Events[0]); b.Position = new UnityEngine.Vector3(20f, 0f, 0f); b.Start();
                FmodRuntime.LateTick();
                Assert(b.Standby && FmodRuntime.BusyVoices == 0, "both out of range at listener=0");

                // Move listener to +20: next Update() must swap out-of-range A to standby and promote audible B!
                FmodRuntime.ListenerPosition = new UnityEngine.Vector3(20f, 0f, 0f);
                UnityEngine.Time.frameCount = 5;
                UnityEngine.AudioSettings.dspTime = 0.08;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(a.Standby && VoicesOf(a).Count == 0, "out-of-range A demoted to standby after listener moved");
                Assert(!b.Standby && VoicesOf(b).Count == 3 && FmodRuntime.BusyVoices == 3,
                    "audible standby B must promote and play after listener moved to +20");

                // Part B: Stop A -> promote B -> pause B BEFORE deferred playback begins -> audible C promotes!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                UnityEngine.Time.frameCount = 10;
                UnityEngine.AudioSettings.dspTime = 0.0;
                a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(1f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 13;
                UnityEngine.AudioSettings.dspTime = 0.06;
                b = new FmodInstance(); b.Reset(FmodRuntime.Events[0]); b.Position = new UnityEngine.Vector3(1f, 0f, 0f); b.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 16;
                UnityEngine.AudioSettings.dspTime = 0.12;
                var c = new FmodInstance(); c.Reset(FmodRuntime.Events[0]); c.Position = new UnityEngine.Vector3(2f, 0f, 0f); c.Start();
                FmodRuntime.LateTick();
                Assert(!a.Standby && b.Standby && c.Standby, "a active, b & c standby");

                // Stop a (promotes closer b into pendingStart), then pause b BEFORE LateTick/Update runs!
                UnityEngine.Time.frameCount = 20;
                UnityEngine.AudioSettings.dspTime = 0.20;
                a.Stop(true);
                Assert(!b.Standby && b.PendingStart, "b promoted to pendingStart");
                b.SetPaused(true);
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(b.Standby && VoicesOf(b).Count == 0, "paused-before-start b returned to standby");
                Assert(!c.Standby && VoicesOf(c).Count == 3, "audible c promoted when b was paused before deferred playback");

                // Part C: Bus pause -> stop A -> bus resume -> B promotes!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                UnityEngine.Time.frameCount = 30;
                UnityEngine.AudioSettings.dspTime = 0.0;
                a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(1f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 33;
                UnityEngine.AudioSettings.dspTime = 0.06;
                b = new FmodInstance(); b.Reset(FmodRuntime.Events[0]); b.Position = new UnityEngine.Vector3(1f, 0f, 0f); b.Start();
                FmodRuntime.LateTick();
                FmodRuntime.Buses[2].Paused = true;
                FmodRuntime.UpdateBuses();
                UnityEngine.Time.frameCount = 35;
                UnityEngine.AudioSettings.dspTime = 0.10;
                FmodRuntime.Update();
                a.Stop(true);
                FmodRuntime.LateTick();
                Assert(b.Standby && VoicesOf(b).Count == 0, "b stays standby while bus is paused");
                FmodRuntime.Buses[2].Paused = false;
                FmodRuntime.UpdateBuses();
                UnityEngine.Time.frameCount = 36;
                UnityEngine.AudioSettings.dspTime = 0.12;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(!b.Standby && VoicesOf(b).Count == 3, "b promoted cleanly once bus resumed");

                // Part D: Stop(false) + SetPaused(true) on active A -> paused 0-voice STOPPING A must NOT block audible B!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                UnityEngine.Time.frameCount = 40;
                UnityEngine.AudioSettings.dspTime = 0.0;
                a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(1f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 43;
                UnityEngine.AudioSettings.dspTime = 0.06;
                b = new FmodInstance(); b.Reset(FmodRuntime.Events[0]); b.Position = new UnityEngine.Vector3(1f, 0f, 0f); b.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 46;
                UnityEngine.AudioSettings.dspTime = 0.12;
                a.Stop(false);
                a.SetPaused(true);
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(a.State == FmodInstance.STOPPING && VoicesOf(a).Count == 0, "fading paused A holds 0 voices");
                Assert(!b.Standby && VoicesOf(b).Count == 3, "audible B promoted promptly when fading A is paused");

                // Part E: 8 standbys where oldest (s0) is SOLE audible candidate + pause active A -> s0 preserved & promoted!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                UnityEngine.Time.frameCount = 50;
                UnityEngine.AudioSettings.dspTime = 0.0;
                a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(1f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 53;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var soleAudible = new FmodInstance(); soleAudible.Reset(FmodRuntime.Events[0]); soleAudible.Position = new UnityEngine.Vector3(2f, 0f, 0f); soleAudible.Start();
                FmodRuntime.LateTick();
                Assert(soleAudible.Standby, "soleAudible entered standby");
                for (int k = 0; k < 8; k++)
                {
                    // Add 8 inaudible standbys (dist=20 > maxDist=11) -> exceeds standbyCap=8, MUST NOT evict soleAudible!
                    UnityEngine.Time.frameCount = 56 + k * 3;
                    UnityEngine.AudioSettings.dspTime = 0.12 + k * 0.06;
                    var far = new FmodInstance(); far.Reset(FmodRuntime.Events[0]); far.Position = new UnityEngine.Vector3(20f + k, 0f, 0f); far.Start();
                    FmodRuntime.LateTick();
                }
                Assert(soleAudible.State == FmodInstance.PLAYING && soleAudible.Standby,
                    "oldest sole audible standby must NOT be evicted by newer inaudible standbys");

                // Pause active A -> A demotes into standby (at cap=8) and soleAudible promotes cleanly!
                a.SetPaused(true);
                UnityEngine.Time.frameCount = 90;
                UnityEngine.AudioSettings.dspTime = 0.80;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(a.Standby && VoicesOf(a).Count == 0, "paused A demoted to standby");
                Assert(soleAudible.State == FmodInstance.PLAYING && !soleAudible.Standby && VoicesOf(soleAudible).Count == 3,
                    "sole audible standby preserved and promoted when active A paused");
            }
            finally
            {
                FmodRuntime.ListenerSet = false;
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }
        }

        // Scenario 28: Bus resume/unmute preserves nearby active fire over weak standby, incoming worse standby
        // is rejected instead of evicting closer standbys (including while bus is paused/muted), resuming an empty
        // paused fade does not reclaim the active cap, and boundary listener jitter does not thrash streams.
        static void TestStandbyBusResumeMuteTrimPausedFadeAndJitter()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":244800,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":-4,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":2,""maxInstances"":4,""cooldown"":0.0001,""oneshot"":false,""is3D"":true,""minDistance"":1,""maxDistance"":11,""rolloff"":1,""volume"":0,""attack"":0.38,""release"":0.82,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":1,""start"":0,""length"":124800,""async"":false,""volume"":-4},
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":110400,""end"":110400,""destination"":0,""chance"":100}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 244800, frequency = 48000 },
            };

            FmodRuntime.ListenerSet = true;
            try
            {
                // Part A (Finding 1): Bus pause+resume AND bus mute+unmute MUST keep nearby A (dist=1) active
                // rather than demoting A via stale effectivePaused/virtualVoices in favor of barely audible B (dist=10.9)!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var a = new FmodInstance(); a.Reset(FmodRuntime.Events[0]); a.Position = new UnityEngine.Vector3(1f, 0f, 0f); a.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 4;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var b = new FmodInstance(); b.Reset(FmodRuntime.Events[0]); b.Position = new UnityEngine.Vector3(10.9f, 0f, 0f); b.Start();
                FmodRuntime.LateTick();
                Assert(!a.Standby && VoicesOf(a).Count == 3 && b.Standby, "nearby A active, distant B standby");

                // Pause bus for 2 ticks, then resume bus!
                FmodRuntime.Buses[2].Paused = true;
                FmodRuntime.UpdateBuses();
                for (int f = 5; f <= 7; f++)
                {
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = f * 0.02;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                }
                Assert(!a.Standby && a.EffectivePaused && b.Standby, "bus pause keeps A in active slot (paused)");
                FmodRuntime.Buses[2].Paused = false;
                FmodRuntime.UpdateBuses();
                for (int f = 8; f <= 10; f++)
                {
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = f * 0.02;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                }
                Assert(!a.Standby && VoicesOf(a).Count == 3, "bus resume MUST keep nearby A active (not replaced by dist=10.9 B)");
                Assert(b.Standby && VoicesOf(b).Count == 0, "barely audible B stays standby after bus resume");

                // Mute bus for 2 ticks, then unmute bus!
                FmodRuntime.Buses[2].Muted = true;
                FmodRuntime.UpdateBuses();
                for (int f = 11; f <= 13; f++)
                {
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = f * 0.02;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                }
                Assert(!a.Standby && b.Standby, "bus mute keeps A in active slot");
                FmodRuntime.Buses[2].Muted = false;
                FmodRuntime.UpdateBuses();
                for (int f = 14; f <= 16; f++)
                {
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = f * 0.02;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                }
                Assert(!a.Standby && VoicesOf(a).Count == 3, "bus unmute MUST keep nearby A active");
                Assert(b.Standby && VoicesOf(b).Count == 0, "barely audible B stays standby after bus unmute");

                // Part B1 (Finding 2a): Fires at 1..9 (filling active + 8-slot standby queue), then incoming fire at 50:
                // incoming 50 MUST be rejected (not evict 9), so moving listener to 19 promotes 9!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                var lineFires = new FmodInstance[9];
                for (int k = 0; k < 9; k++)
                {
                    UnityEngine.Time.frameCount = 20 + k * 3;
                    UnityEngine.AudioSettings.dspTime = k * 0.06;
                    var fInst = new FmodInstance();
                    fInst.Reset(FmodRuntime.Events[0]);
                    fInst.Position = new UnityEngine.Vector3(1f + k, 0f, 0f); // positions 1..9
                    fInst.Start();
                    FmodRuntime.LateTick();
                    lineFires[k] = fInst;
                }
                Assert(!lineFires[0].Standby && lineFires[8].Standby, "fire at 1 active, fires 2..9 fill 8 standby slots");
                UnityEngine.Time.frameCount = 60;
                UnityEngine.AudioSettings.dspTime = 0.60;
                var fire50 = new FmodInstance();
                fire50.Reset(FmodRuntime.Events[0]);
                fire50.Position = new UnityEngine.Vector3(50f, 0f, 0f);
                fire50.Start();
                FmodRuntime.LateTick();
                Assert(fire50.State == FmodInstance.STOPPED, "worse incoming fire at 50 must be rejected rather than evicting fire at 9");
                Assert(lineFires[8].State == FmodInstance.PLAYING && lineFires[8].Standby, "fire at 9 preserved in standby");
                // Stop active fire 1 and move listener to 19 -> fire 9 (dist=10 <= 11) is the sole audible fire and promotes!
                lineFires[0].Stop(true);
                FmodRuntime.ListenerPosition = new UnityEngine.Vector3(19f, 0f, 0f);
                UnityEngine.Time.frameCount = 62;
                UnityEngine.AudioSettings.dspTime = 0.64;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(!lineFires[8].Standby && VoicesOf(lineFires[8]).Count == 3, "preserved fire at 9 promotes when listener moves to 19");

                // Part B2 (Finding 2b): While bus is paused (and muted), standby queue trimming still uses intrinsic
                // spatial rank so the sole spatially audible standby is preserved!
                for (int mode = 0; mode < 2; mode++)
                {
                    SetupPool(24, data, clips);
                    Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                    FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    var act = new FmodInstance(); act.Reset(FmodRuntime.Events[0]); act.Position = new UnityEngine.Vector3(1f, 0f, 0f); act.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 4;
                    UnityEngine.AudioSettings.dspTime = 0.06;
                    var audibleOne = new FmodInstance(); audibleOne.Reset(FmodRuntime.Events[0]); audibleOne.Position = new UnityEngine.Vector3(2f, 0f, 0f); audibleOne.Start();
                    FmodRuntime.LateTick();
                    if (mode == 0) FmodRuntime.Buses[2].Paused = true;
                    else FmodRuntime.Buses[2].Muted = true;
                    FmodRuntime.UpdateBuses();
                    for (int k = 0; k < 8; k++)
                    {
                        UnityEngine.Time.frameCount = 10 + k * 3;
                        UnityEngine.AudioSettings.dspTime = 0.12 + k * 0.06;
                        var far = new FmodInstance(); far.Reset(FmodRuntime.Events[0]); far.Position = new UnityEngine.Vector3(20f + k, 0f, 0f); far.Start();
                        FmodRuntime.LateTick();
                    }
                    Assert(audibleOne.State == FmodInstance.PLAYING && audibleOne.Standby,
                        "spatially audible standby must NOT be evicted while bus is " + (mode == 0 ? "paused" : "muted"));
                    act.Stop(true);
                    if (mode == 0) FmodRuntime.Buses[2].Paused = false;
                    else FmodRuntime.Buses[2].Muted = false;
                    FmodRuntime.UpdateBuses();
                    UnityEngine.Time.frameCount = 50;
                    UnityEngine.AudioSettings.dspTime = 0.80;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                    Assert(!audibleOne.Standby && VoicesOf(audibleOne).Count == 3,
                        "preserved audible standby promotes once bus " + (mode == 0 ? "resumes" : "unmutes"));
                }

                // Part C (Finding 3): Resuming a paused fade (both instance pause and bus pause) does NOT reclaim cap without voices!
                for (int pauseMode = 0; pauseMode < 2; pauseMode++)
                {
                    SetupPool(24, data, clips);
                    Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                    FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    var fA = new FmodInstance(); fA.Reset(FmodRuntime.Events[0]); fA.Position = new UnityEngine.Vector3(1f, 0f, 0f); fA.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 4;
                    UnityEngine.AudioSettings.dspTime = 0.06;
                    var fB = new FmodInstance(); fB.Reset(FmodRuntime.Events[0]); fB.Position = new UnityEngine.Vector3(1f, 0f, 0f); fB.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 7;
                    UnityEngine.AudioSettings.dspTime = 0.12;
                    var fC = new FmodInstance(); fC.Reset(FmodRuntime.Events[0]); fC.Position = new UnityEngine.Vector3(1f, 0f, 0f); fC.Start();
                    FmodRuntime.LateTick();

                    // Fade out A, then pause A (instance or bus) so its voices are destroyed, then resume!
                    UnityEngine.Time.frameCount = 10;
                    UnityEngine.AudioSettings.dspTime = 0.18;
                    fA.Stop(false);
                    if (pauseMode == 0) fA.SetPaused(true);
                    else { FmodRuntime.Buses[2].Paused = true; FmodRuntime.UpdateBuses(); }
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                    Assert(fA.State == FmodInstance.STOPPING && VoicesOf(fA).Count == 0, "paused fade A holds 0 voices");

                    if (pauseMode == 0) fA.SetPaused(false);
                    else { FmodRuntime.Buses[2].Paused = false; FmodRuntime.UpdateBuses(); }
                    UnityEngine.Time.frameCount = 11;
                    UnityEngine.AudioSettings.dspTime = 0.20;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                    Assert(fA.State == FmodInstance.STOPPING && VoicesOf(fA).Count == 0, "resumed empty fade A still holds 0 voices");
                    // Whichever standby promoted (fB or fC), stop it now: the remaining standby MUST promote immediately!
                    FmodInstance activeOther = !fB.Standby ? fB : fC;
                    FmodInstance waitingOther = activeOther == fB ? fC : fB;
                    Assert(!activeOther.Standby && VoicesOf(activeOther).Count == 3 && waitingOther.Standby,
                        "one standby promoted while empty fade A runs");
                    activeOther.Stop(true);
                    UnityEngine.Time.frameCount = 12;
                    UnityEngine.AudioSettings.dspTime = 0.22;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                    Assert(!waitingOther.Standby && VoicesOf(waitingOther).Count == 3,
                        "remaining standby MUST promote immediately instead of waiting on resumed empty fade A (mode=" + pauseMode + ")");
                }

                // Part D (Finding 4): Listener jitter +-0.1 at +-11 for 50 frames causes ZERO swaps and ZERO stream churn,
                // maintains audible gain, and a clean sustained move to +20 promotes fire +11 within ~0.30s!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
                FmodRuntime.ListenerPosition = new UnityEngine.Vector3(-0.1f, 0f, 0f);
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var fireMinus = new FmodInstance(); fireMinus.Reset(FmodRuntime.Events[0]); fireMinus.Position = new UnityEngine.Vector3(-11f, 0f, 0f); fireMinus.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 4;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var firePlus = new FmodInstance(); firePlus.Reset(FmodRuntime.Events[0]); firePlus.Position = new UnityEngine.Vector3(11f, 0f, 0f); firePlus.Start();
                FmodRuntime.LateTick();
                Assert(!fireMinus.Standby && VoicesOf(fireMinus).Count == 3 && firePlus.Standby, "fireMinus active, firePlus standby");

                var allFree = (List<FmodVoice>)Field(typeof(FmodRuntime), "freeVoices").GetValue(null);
                var allUsed = (List<FmodVoice>)Field(typeof(FmodRuntime), "usedVoices").GetValue(null);
                int playsBeforeJitter = 0;
                for (int i = 0; i < allFree.Count; i++) playsBeforeJitter += allFree[i].Source.playCount;
                for (int i = 0; i < allUsed.Count; i++) playsBeforeJitter += allUsed[i].Source.playCount;

                float maxAudibleSeen = 0f;
                for (int step = 0; step < 50; step++)
                {
                    FmodRuntime.ListenerPosition = new UnityEngine.Vector3((step & 1) == 0 ? 0.1f : -0.1f, 0f, 0f);
                    UnityEngine.Time.frameCount = 10 + step;
                    UnityEngine.AudioSettings.dspTime = 0.08 + step * 0.02;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                    Assert(!fireMinus.Standby && firePlus.Standby, "boundary jitter must NOT swap active fire at step " + step);
                    if ((step & 1) == 1 && VoicesOf(fireMinus).Count > 0)
                    {
                        float v = VoicesOf(fireMinus)[0].AudibleVolume;
                        if (v > maxAudibleSeen) maxAudibleSeen = v;
                    }
                }
                int playsAfterJitter = 0;
                for (int i = 0; i < allFree.Count; i++) playsAfterJitter += allFree[i].Source.playCount;
                for (int i = 0; i < allUsed.Count; i++) playsAfterJitter += allUsed[i].Source.playCount;
                Assert(playsAfterJitter == playsBeforeJitter,
                    "50 frames of boundary jitter must cause ZERO extra stream plays, got " + (playsAfterJitter - playsBeforeJitter));
                Assert(maxAudibleSeen > 0.001f, "active fire must ramp and stay audible during boundary jitter, max=" + maxAudibleSeen);

                // Now move listener cleanly to +20 and hold for 0.34s (17 frames) -> firePlus promotes cleanly!
                FmodRuntime.ListenerPosition = new UnityEngine.Vector3(20f, 0f, 0f);
                for (int step = 0; step < 17; step++)
                {
                    UnityEngine.Time.frameCount = 70 + step;
                    UnityEngine.AudioSettings.dspTime = 1.10 + step * 0.02;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                }
                Assert(fireMinus.Standby && VoicesOf(fireMinus).Count == 0, "fireMinus demoted after sustained move to +20");
                Assert(!firePlus.Standby && VoicesOf(firePlus).Count == 3, "firePlus promoted cleanly after sustained move to +20");
            }
            finally
            {
                FmodRuntime.ListenerSet = false;
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }
        }

        // Scenario 29:
        //   Part A: A silent 3D fire in its 0.25s spatial hysteresis grace period must NOT spawn new voices or steal
        //           audible ambience streams (WindWind + FireCracking) when a timeline transition fires during grace.
        //   Part B: Short (<= 2.0s) non-streaming oneshot with a future-scheduled placement (SummonHammerInHand, 80 ms)
        //           started while bus-muted or Volume=0 and unmuted/restored at 20 ms STILL schedules & plays at 80 ms,
        //           while a genuinely stolen mid-tail short oneshot does NOT revive mid-tail.
        static void TestHysteresisSilentNoAmbienceStealAndShortOneshotFuturePlacement()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":1,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":48000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":14400,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":4,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":5,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/WindWind"",""snapshot"":-1,""length"":4800000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/FireCracking"",""snapshot"":-1,""length"":4800000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":false,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/FireLoopGrace"",""snapshot"":-1,""length"":124800,""bus"":3,""maxInstances"":4,""oneshot"":false,""is3D"":true,""minDistance"":1,""maxDistance"":11,""rolloff"":1,""volume"":0,
                     ""placements"":[
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0},
                        {""instrument"":3,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[{""start"":36480,""end"":36480,""destination"":0,""chance"":100,""fadeOut"":24000,""fadeIn"":24000}]},
                    {""path"":""event:/SummonHammerInHand"",""snapshot"":-1,""length"":51840,""bus"":3,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":4,""start"":3840,""length"":48000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/LoudBlocker"",""snapshot"":-1,""length"":14400,""bus"":3,""oneshot"":true,""volume"":6,
                     ""placements"":[
                        {""instrument"":5,""start"":0,""length"":14400,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/BossB_Summon_Projectile_Collect"",""snapshot"":-1,""length"":41904,""bus"":3,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":4,""start"":1920,""length"":33600,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":17760,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":40800,""async"":false,""volume"":1},
                        {""instrument"":4,""start"":2880,""length"":32640,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/BossB_Summon_Projectile"",""snapshot"":-1,""length"":104286,""bus"":3,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":6,""start"":0,""length"":36000,""async"":false,""volume"":0,""automation"":[0]},
                        {""instrument"":6,""start"":3552,""length"":41904,""async"":false,""volume"":0,""automation"":[1]}
                     ],
                     ""automation"":[
                        {""property"":4,""parameter"":-1,""x"":[0,2880],""y"":[0,1]},
                        {""property"":4,""parameter"":-1,""x"":[3552,5760],""y"":[0,1]}
                     ]}
                ]
            }");
            // Add nested-event instrument[6] -> event 5 (Collect) for BossB_Summon_Projectile.
            var extInsts = new FmodInstrumentData[data.instruments.Length + 1];
            Array.Copy(data.instruments, extInsts, data.instruments.Length);
            extInsts[6] = new FmodInstrumentData { kind = 3, clip = -1, @event = 5, volume = 0f, probability = 100f, children = new int[0], weights = new float[0] };
            data.instruments = extInsts;
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 14400, frequency = 48000 },
            };

            // Part A: 6 ambience streams (WindWind=4, FireCracking=2) + 2 fire streams = 8/8 MaxStreams.
            // Listener moves out of range at t=0.22s; fire timeline transition at 0.76s crosses StreamLookahead (0.5s) at t=0.26s
            // (inside the 0.25s grace period). Existing 2 fire voices stay alive, ZERO new silent streams spawn,
            // and ALL 6 ambience streams survive completely untouched!
            SetupPool(24, data, clips);
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 8);
            FmodRuntime.ListenerSet = true;
            FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
            try
            {
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance wind = StartEvent(0, 0.0);
                FmodInstance crack = StartEvent(1, 0.0);
                FmodInstance fire = StartEvent(2, 0.0);
                Assert(VoicesOf(wind).Count == 4 && VoicesOf(crack).Count == 2 && VoicesOf(fire).Count == 2,
                    "6 ambience + 2 fire streams active (8/8)");
                Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 8, "8/8 streams busy");

                // Step to t=0.20s in range (horizon = 0.70s < 0.76s transition).
                for (int f = 2; f <= 11; f++)
                {
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = (f - 1) * 0.02;
                    FmodRuntime.Update();
                }
                Assert(VoicesOf(wind).Count == 4 && VoicesOf(crack).Count == 2 && VoicesOf(fire).Count == 2,
                    "all 8 streams intact at t=0.20s");

                // Move listener out of range at t=0.22s and step through t=0.34s (crossing t=0.26s transition lookahead!).
                FmodRuntime.ListenerPosition = new UnityEngine.Vector3(25f, 0f, 0f);
                for (int f = 12; f <= 18; f++)
                {
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = (f - 1) * 0.02;
                    FmodRuntime.Update();
                    Assert(VoicesOf(wind).Count == 4 && VoicesOf(crack).Count == 2,
                        "silent fire in spatial grace period MUST NOT steal audible ambience streams at frame " + f);
                    Assert(VoicesOf(fire).Count == 2,
                        "silent fire must keep existing 2 voices during grace without spawning zero-gain transition streams at frame " + f);
                }
            }
            finally
            {
                FmodRuntime.ListenerSet = false;
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }

            // Part B: Short (<= 2.0s) non-streaming oneshot that NEVER started playback MUST still play when restored
            // or unblocked вЂ” even once cursor >= p.start (20 ms, 80 ms, 81 ms)!
            // 1) SummonHammerInHand started bus-muted or Volume=0, restored at 20 ms, 80 ms, AND 81 ms -> plays!
            double[] restoreTimes = { 0.02, 0.08, 0.081 };
            for (int r = 0; r < restoreTimes.Length; r++)
            {
                double restoreAt = restoreTimes[r];
                for (int mode = 0; mode < 2; mode++)
                {
                    SetupPool(8, data, clips);
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    if (mode == 0)
                    {
                        FmodRuntime.Buses[3].Muted = true;
                        FmodRuntime.UpdateBuses();
                    }
                    var hammer = new FmodInstance();
                    hammer.Reset(FmodRuntime.Events[3]);
                    if (mode == 1) hammer.Volume = 0f;
                    hammer.StartAt(0.0, 0);
                    Assert(VoicesOf(hammer).Count == 0, "hammer virtualized at t=0 while silent (mode=" + mode + " restore=" + restoreAt + ")");

                    UnityEngine.Time.frameCount = 2;
                    UnityEngine.AudioSettings.dspTime = restoreAt;
                    if (mode == 0)
                    {
                        FmodRuntime.Buses[3].Muted = false;
                        FmodRuntime.UpdateBuses();
                    }
                    else
                    {
                        hammer.Volume = 1f;
                    }
                    FmodRuntime.Update();
                    Assert(VoicesOf(hammer).Count == 1,
                        "never-played 80 ms placement MUST play when unmuted/restored at " + restoreAt + "s (mode=" + mode + ")");
                    double expectedStart = Math.Max(0.08, restoreAt);
                    Assert(Math.Abs(VoicesOf(hammer)[0].StartDsp - expectedStart) < 0.002,
                        "hammer started cleanly at " + expectedStart + "s, got " + VoicesOf(hammer)[0].StartDsp);

                    UnityEngine.Time.frameCount = 7;
                    UnityEngine.AudioSettings.dspTime = 0.12;
                    FmodRuntime.Update();
                    Assert(VoicesOf(hammer).Count == 1 && VoicesOf(hammer)[0].Source.isPlaying,
                        "hammer playing at 0.12s (mode=" + mode + " restore=" + restoreAt + ")");
                }
            }

            // 2) SummonHammerInHand stolen BEFORE its 80 ms start (t=0.02s), slot frees at 60 ms AND at 80 ms -> plays!
            double[] freeTimes = { 0.06, 0.08 };
            for (int ft = 0; ft < freeTimes.Length; ft++)
            {
                double freeAt = freeTimes[ft];
                SetupPool(1, data, clips);
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance hammerPre = StartEvent(3, 0.0);
                Assert(VoicesOf(hammerPre).Count == 1 && Math.Abs(VoicesOf(hammerPre)[0].StartDsp - 0.08) < 0.002,
                    "hammerPre scheduled at 0.08s");
                // Steal at t=0.02s (BEFORE 0.08s StartDsp!)
                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.02;
                FmodInstance preBlocker = StartEvent(4, 0.02);
                Assert(VoicesOf(hammerPre).Count == 0 && VoicesOf(preBlocker).Count == 1, "hammerPre stolen before start at 0.02s");
                // Free the slot at freeAt (0.06s or 0.08s) -> hammerPre NEVER played so it MUST revive!
                preBlocker.Stop(true);
                UnityEngine.Time.frameCount = 5;
                UnityEngine.AudioSettings.dspTime = freeAt;
                FmodRuntime.Update();
                Assert(VoicesOf(hammerPre).Count == 1,
                    "pre-start stolen SummonHammerInHand MUST revive when slot frees at " + freeAt + "s");
            }

            // 3) BossB_Summon_Projectile (ordinary gameplay, 28 free voices!): parent fade-in starts at 0,
            //    making each child Collect temporarily virtualized at t=start; once fade-in rises, ALL 4 placements
            //    in BOTH first two Collect children MUST play (matching origin/main)!
            SetupPool(28, data, clips);
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance buddies = StartEvent(6, 0.0);
            var childrenField = Field(typeof(FmodInstance), "children");
            int child0MaxVoices = 0, child1MaxVoices = 0;
            for (int f = 2; f <= 15; f++)
            {
                double t = (f - 1) * 0.02;
                UnityEngine.Time.frameCount = f;
                UnityEngine.AudioSettings.dspTime = t;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                var kids = (List<FmodInstance>)childrenField.GetValue(buddies);
                if (kids.Count > 0 && VoicesOf(kids[0]).Count > child0MaxVoices) child0MaxVoices = VoicesOf(kids[0]).Count;
                if (kids.Count > 1 && VoicesOf(kids[1]).Count > child1MaxVoices) child1MaxVoices = VoicesOf(kids[1]).Count;
            }
            Assert(child0MaxVoices == 4, "first Collect child MUST play all 4 placements after parent fade-in, got " + child0MaxVoices);
            Assert(child1MaxVoices == 4, "second Collect child MUST play all 4 placements after parent fade-in, got " + child1MaxVoices);

            // 4) Subcase: Once hammer HAS started playing (at t=0.12s > 0.08s) and is stolen mid-tail in a 1-voice pool,
            //    it MUST NOT revive mid-tail when the blocker ends at t=0.48s!
            SetupPool(1, data, clips);
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance hammerMid = StartEvent(3, 0.0);
            Assert(VoicesOf(hammerMid).Count == 1, "hammerMid scheduled at 0.08s");
            UnityEngine.Time.frameCount = 7;
            UnityEngine.AudioSettings.dspTime = 0.12;
            FmodRuntime.Update();
            FmodInstance blocker = StartEvent(4, 0.12); // ends at 0.42s
            Assert(VoicesOf(hammerMid).Count == 0 && VoicesOf(blocker).Count == 1, "hammerMid stolen mid-tail at 0.12s");
            UnityEngine.Time.frameCount = 25;
            UnityEngine.AudioSettings.dspTime = 0.48;
            FmodRuntime.Update();
            Assert(FmodRuntime.BusyVoices == 0 && VoicesOf(hammerMid).Count == 0,
                "genuinely stolen mid-tail short oneshot MUST NOT revive mid-tail at 0.48s");
        }

        // Scenario 30: Vita-only oneshot burst coalescing (disabled by default on PC) coalesces
        // simultaneous/rapid-fire duplicate non-Music, non-Environment, non-PlayerFeedback oneshots
        // BEFORE allocating voices or stealing, while NEVER allowing an inaudible, out-of-range,
        // paused, stopped, or quieter 3D spatialized instance to suppress an audible/louder sound.
        static void TestOneshotBurstCoalescingAndSameFrameDedup()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":4,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/SkillHit"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Player"",""parent"":5,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":96000,""rate"":48000,""channels"":1,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/MagicSound"",""snapshot"":-1,""length"":96000,""bus"":4,""maxInstances"":3,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ArrowFallDown"",""snapshot"":-1,""length"":31200,""bus"":4,""maxInstances"":5,""cooldown"":0.0001,""oneshot"":true,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":31200,""async"":false,""volume"":0}]},
                    {""path"":""event:/EnvOneShot"",""snapshot"":-1,""length"":48000,""bus"":3,""maxInstances"":4,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/SpatialOneShot"",""snapshot"":-1,""length"":48000,""bus"":4,""maxInstances"":2,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""is3D"":true,""minDistance"":1,""maxDistance"":10,""rolloff"":1,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/SlashHit"",""snapshot"":-1,""length"":48000,""bus"":6,""maxInstances"":3,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/PlayerAction"",""snapshot"":-1,""length"":48000,""bus"":7,""maxInstances"":3,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[] { new UnityEngine.AudioClip { samples = 96000, frequency = 48000 } };

            // Part 0: PC default (BurstCoalesceEnabled == false) does NOT coalesce simultaneous spawns.
            SetupPool(16, data, clips);
            Assert(!FmodRuntime.BurstCoalesceEnabled, "PC default must disable burst coalescing");
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodRuntime.Update();
            var pc0 = new FmodInstance(); pc0.Reset(FmodRuntime.Events[0]); pc0.Start();
            var pc1 = new FmodInstance(); pc1.Reset(FmodRuntime.Events[0]); pc1.Start();
            FmodRuntime.LateTick();
            Assert(FmodRuntime.Events[0].Playing.Count == 2 && FmodRuntime.BusyVoices == 2,
                "PC default must not coalesce same-frame oneshots, got playing=" + FmodRuntime.Events[0].Playing.Count);

            // Enable Vita burst coalescing for Parts A-H.
            SetupPool(16, data, clips);
            FmodRuntime.BurstCoalesceEnabled = true;

            // Part A: 10 simultaneous same-frame MagicSound (cooldown=0, maxInstances=3, oneshot=true) spawns
            // coalesce to 1 live instance with 1 voice (0 steals, 0 wasted Play() calls!).
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodRuntime.Update();
            for (int i = 0; i < 10; i++)
            {
                var m = new FmodInstance();
                m.Reset(FmodRuntime.Events[0]);
                m.Start();
            }
            FmodRuntime.LateTick();
            Assert(FmodRuntime.Events[0].Playing.Count == 1 && FmodRuntime.BusyVoices == 1,
                "10 same-frame MagicSound spawns must coalesce to 1 voice, got playing=" +
                FmodRuntime.Events[0].Playing.Count + " busy=" + FmodRuntime.BusyVoices);

            // Part B: Rapid 20 ms back-to-back ArrowFallDown (cooldown=0.0001, maxInstances=5) spawns while
            // activeLive == 1 < maxInstances are coalesced within OneshotBurstCoalesceWindow (50 ms), then
            // allowed cleanly at 60 ms.
            UnityEngine.Time.frameCount = 5;
            UnityEngine.AudioSettings.dspTime = 0.20;
            FmodRuntime.Update();
            var a0 = new FmodInstance(); a0.Reset(FmodRuntime.Events[1]); a0.Start();
            FmodRuntime.LateTick();
            Assert(a0.State == FmodInstance.PLAYING && FmodRuntime.Events[1].Playing.Count == 1, "first ArrowFallDown plays");

            UnityEngine.Time.frameCount = 6;
            UnityEngine.AudioSettings.dspTime = 0.22; // +20 ms < 50 ms
            FmodRuntime.Update();
            var a1 = new FmodInstance(); a1.Reset(FmodRuntime.Events[1]); a1.Start();
            FmodRuntime.LateTick();
            Assert(a1.State == FmodInstance.STOPPED && FmodRuntime.Events[1].Playing.Count == 1,
                "20 ms rapid ArrowFallDown retrigger coalesced before saturating maxInstances");

            UnityEngine.Time.frameCount = 9;
            UnityEngine.AudioSettings.dspTime = 0.26; // +60 ms >= 50 ms
            FmodRuntime.Update();
            var a2 = new FmodInstance(); a2.Reset(FmodRuntime.Events[1]); a2.Start();
            FmodRuntime.LateTick();
            Assert(a2.State == FmodInstance.PLAYING && FmodRuntime.Events[1].Playing.Count == 2,
                "60 ms ArrowFallDown retrigger allowed cleanly");

            // Part C: Environment, SkillHit (SlashHit), and Player buses are NEVER coalesced even on Vita.
            UnityEngine.Time.frameCount = 20;
            UnityEngine.AudioSettings.dspTime = 1.00;
            FmodRuntime.Update();
            var e0 = new FmodInstance(); e0.Reset(FmodRuntime.Events[2]); e0.Start();
            var e1 = new FmodInstance(); e1.Reset(FmodRuntime.Events[2]); e1.Start();
            var sh0 = new FmodInstance(); sh0.Reset(FmodRuntime.Events[4]); sh0.Start();
            var sh1 = new FmodInstance(); sh1.Reset(FmodRuntime.Events[4]); sh1.Start();
            var pl0 = new FmodInstance(); pl0.Reset(FmodRuntime.Events[5]); pl0.Start();
            var pl1 = new FmodInstance(); pl1.Reset(FmodRuntime.Events[5]); pl1.Start();
            FmodRuntime.LateTick();
            Assert(FmodRuntime.Events[2].Playing.Count == 2,
                "Environment bus oneshot must not be coalesced, got " + FmodRuntime.Events[2].Playing.Count);
            Assert(FmodRuntime.Events[4].Playing.Count == 2,
                "SkillHit (SlashHit) oneshot must not be coalesced, got " + FmodRuntime.Events[4].Playing.Count);
            Assert(FmodRuntime.Events[5].Playing.Count == 2,
                "Player bus oneshot must not be coalesced, got " + FmodRuntime.Events[5].Playing.Count);

            // Part D: Spatialized event (is3D=true, maxDistance=10, maxInstances=2) same-tick
            // out-of-range + nearby in BOTH queuing orders -> nearby MUST play (1 audible voice)!
            for (int order = 0; order < 2; order++)
            {
                SetupPool(16, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                FmodRuntime.ListenerSet = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var far = new FmodInstance(); far.Reset(FmodRuntime.Events[3]); far.Position = new UnityEngine.Vector3(50f, 0f, 0f);
                var near = new FmodInstance(); near.Reset(FmodRuntime.Events[3]); near.Position = UnityEngine.Vector3.zero;
                if (order == 0) { far.Start(); near.Start(); }
                else { near.Start(); far.Start(); }
                FmodRuntime.LateTick();
                Assert(near.State == FmodInstance.PLAYING && VoicesOf(near).Count == 1,
                    "same-tick out-of-range + nearby (order=" + order + ") MUST leave nearby audible, got voices=" + VoicesOf(near).Count);
                Assert(FmodRuntime.BusyVoices == 1,
                    "same-tick out-of-range + nearby (order=" + order + ") must use exactly 1 audible voice, got " + FmodRuntime.BusyVoices);
            }

            // Part E: Out-of-range instance started 10 ms earlier MUST NOT suppress nearby incoming instance!
            {
                SetupPool(16, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                FmodRuntime.ListenerSet = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var far = new FmodInstance(); far.Reset(FmodRuntime.Events[3]); far.Position = new UnityEngine.Vector3(50f, 0f, 0f); far.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(far).Count == 0, "out-of-range far instance allocates 0 voices");

                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.01;
                FmodRuntime.Update();
                var near = new FmodInstance(); near.Reset(FmodRuntime.Events[3]); near.Position = UnityEngine.Vector3.zero; near.Start();
                FmodRuntime.LateTick();
                Assert(near.State == FmodInstance.PLAYING && VoicesOf(near).Count == 1,
                    "out-of-range instance 10 ms earlier must NOT suppress nearby sound, got voices=" + VoicesOf(near).Count);
            }

            // Part F: Paused instance started 10 ms earlier MUST NOT suppress unpaused incoming instance!
            {
                SetupPool(16, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                FmodRuntime.ListenerSet = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var pausedInst = new FmodInstance(); pausedInst.Reset(FmodRuntime.Events[3]); pausedInst.SetPaused(true); pausedInst.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(pausedInst).Count == 0, "paused instance allocates 0 voices");

                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.01;
                FmodRuntime.Update();
                var liveInst = new FmodInstance(); liveInst.Reset(FmodRuntime.Events[3]); liveInst.Start();
                FmodRuntime.LateTick();
                Assert(liveInst.State == FmodInstance.PLAYING && VoicesOf(liveInst).Count == 1,
                    "paused instance 10 ms earlier must NOT suppress unpaused audible sound, got voices=" + VoicesOf(liveInst).Count);
            }

            // Part G: Earlier audible instance stopped immediately MUST NOT suppress replacement 10 ms later!
            {
                SetupPool(16, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                FmodRuntime.ListenerSet = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var first = new FmodInstance(); first.Reset(FmodRuntime.Events[3]); first.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(first).Count == 1, "first audible plays");
                first.Stop(true);

                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.01;
                FmodRuntime.Update();
                var second = new FmodInstance(); second.Reset(FmodRuntime.Events[3]); second.Start();
                FmodRuntime.LateTick();
                Assert(second.State == FmodInstance.PLAYING && VoicesOf(second).Count == 1,
                    "stopped earlier instance must NOT suppress sound 10 ms later, got voices=" + VoicesOf(second).Count);
            }

            // Part H: Quieter/farther audible 3D instance 10 ms earlier MUST NOT suppress closer/louder incoming,
            // whereas a closer/louder audible instance DOES coalesce a quieter/farther incoming 10 ms later.
            {
                SetupPool(16, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                FmodRuntime.ListenerSet = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var mid = new FmodInstance(); mid.Reset(FmodRuntime.Events[3]); mid.Position = new UnityEngine.Vector3(7f, 0f, 0f); mid.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(mid).Count == 1, "mid-distance audible plays");

                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.01;
                FmodRuntime.Update();
                var loud = new FmodInstance(); loud.Reset(FmodRuntime.Events[3]); loud.Position = UnityEngine.Vector3.zero; loud.Start();
                FmodRuntime.LateTick();
                Assert(loud.State == FmodInstance.PLAYING && VoicesOf(loud).Count == 1,
                    "closer/louder 3D instance must NOT be suppressed by quieter 10 ms earlier instance");

                UnityEngine.Time.frameCount = 3;
                UnityEngine.AudioSettings.dspTime = 0.02;
                FmodRuntime.Update();
                var quiet = new FmodInstance(); quiet.Reset(FmodRuntime.Events[3]); quiet.Position = new UnityEngine.Vector3(8f, 0f, 0f); quiet.Start();
                FmodRuntime.LateTick();
                Assert(quiet.State == FmodInstance.STOPPED && VoicesOf(quiet).Count == 0,
                    "quieter 3D instance 10 ms after louder active instance IS coalesced");
            }

            // Part I: Fully stolen short oneshot shell (BossB_Minion_Attack_Bow_ArrowFallDown, 28-voice Vita pool):
            // both original voices stolen mid-tail at 5 ms (MidTailStolen=true, voices.Count==0, LiveChildren()==0),
            // 2 slots freed, replacement requested at 10 ms -> replacement MUST NOT be suppressed and must hold
            // 2 audible voices at 40 ms!
            {
                var arrowData = FmodJson.Deserialize(@"{
                    ""buses"":[
                        {""path"":""bus:/"",""parent"":-1,""volume"":0},
                        {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                        {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                        {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0},
                        {""path"":""bus:/SFX/Gameplay"",""parent"":3,""volume"":0},
                        {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":4,""volume"":0},
                        {""path"":""bus:/SFX/Gameplay/Enemy/BossA"",""parent"":5,""volume"":0}
                    ],
                    ""clips"":[
                        {""samples"":96000,""rate"":48000,""channels"":1,""stream"":false},
                        {""samples"":96000,""rate"":48000,""channels"":1,""stream"":false}
                    ],
                    ""instruments"":[
                        {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                        {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                    ],
                    ""events"":[
                        {""path"":""event:/2D/SoundEvents/Enemy/BossB/Minion/Attack/ArrowFall"",
                         ""snapshot"":-1,""length"":31200,""bus"":6,""maxInstances"":5,""cooldown"":0.0001,""oneshot"":true,""volume"":-6,
                         ""placements"":[
                             {""instrument"":0,""start"":0,""length"":16800,""async"":false,""volume"":0},
                             {""instrument"":1,""start"":0,""length"":31200,""async"":false,""volume"":0}
                         ]},
                        {""path"":""event:/MusicBlocker"",""snapshot"":-1,""length"":96000,""bus"":1,""maxInstances"":0,""cooldown"":0,""oneshot"":false,""volume"":0,
                         ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0}]}
                    ]
                }");
                var arrowClips = new[]
                {
                    new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                    new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                };
                SetupPool(28, arrowData, arrowClips);
                FmodRuntime.BurstCoalesceEnabled = true;

                // t=0.0: start original ArrowFallDown (2 voices).
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var orig = new FmodInstance(); orig.Reset(FmodRuntime.Events[0]); orig.Start();
                FmodRuntime.LateTick();
                Assert(orig.State == FmodInstance.PLAYING && VoicesOf(orig).Count == 2,
                    "original ArrowFallDown starts with 2 voices, got " + VoicesOf(orig).Count);

                // t=0.005 (5 ms): fill all 28 voices with higher-tier Music blockers to steal BOTH ArrowFallDown voices mid-tail.
                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.005;
                FmodRuntime.Update();
                var blockers = new FmodInstance[28];
                for (int b = 0; b < 28; b++) blockers[b] = StartEvent(1, 0.005);
                Assert(orig.State == FmodInstance.PLAYING && VoicesOf(orig).Count == 0,
                    "original ArrowFallDown remains PLAYING shell with 0 voices after mid-tail steal");

                // Free 2 voice slots before requesting replacement at 10 ms.
                blockers[0].Stop(true);
                blockers[1].Stop(true);

                // t=0.010 (10 ms): request replacement ArrowFallDown within 50 ms burst window -> MUST NOT be suppressed!
                UnityEngine.Time.frameCount = 3;
                UnityEngine.AudioSettings.dspTime = 0.010;
                FmodRuntime.Update();
                var repl = new FmodInstance(); repl.Reset(FmodRuntime.Events[0]); repl.Start();
                FmodRuntime.LateTick();
                Assert(repl.State == FmodInstance.PLAYING && VoicesOf(repl).Count == 2,
                    "stolen mid-tail ArrowFallDown shell MUST NOT suppress audible replacement at 10 ms, got state=" +
                    repl.State + " voices=" + VoicesOf(repl).Count);

                // t=0.040 (40 ms): verify replacement stays audible with 2 live voices.
                UnityEngine.Time.frameCount = 5;
                UnityEngine.AudioSettings.dspTime = 0.040;
                FmodRuntime.Update();
                FmodRuntime.LateTick();
                Assert(repl.State == FmodInstance.PLAYING && VoicesOf(repl).Count == 2 &&
                       VoicesOf(repl)[0].Source.isPlaying && VoicesOf(repl)[1].Source.isPlaying,
                    "replacement ArrowFallDown must still have 2 audible playing voices at 40 ms, got " + VoicesOf(repl).Count);
            }
        }

        // Scenario 31: Vita-only universal multi-placement cap (140 ms heavy coalesce window, <=2 active instances
        // for >=4-placement non-Music/non-Env/non-PlayerFeedback oneshots including maxInstances==0) + Fire_Loop_Space
        // standby stability + global 100 ms voice-open-rate budget (soft secondary-placement/revival shedding past 10
        // opens, hard cap at 16, Music/Player/SkillHit/UI completely exempt, PC defaults unchanged).
        static void TestVitaMultiPlacementCapAndVoiceOpenRateBudget()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":4,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Player"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/SkillHit"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/UI"",""parent"":2,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":48000,""rate"":48000,""channels"":1,""stream"":false},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":3561600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":244800,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":-1,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":4,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/ArrowFallDown_Hit"",""snapshot"":-1,""length"":45120,""bus"":6,""maxInstances"":5,""cooldown"":0.0001,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/AppearClothNoise"",""snapshot"":-1,""length"":48000,""bus"":6,""maxInstances"":0,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/FireLoopSpace"",""snapshot"":-1,""length"":124800,""bus"":6,""maxInstances"":4,""cooldown"":0.0001,""oneshot"":false,""is3D"":true,""minDistance"":1,""maxDistance"":11,""rolloff"":1,""volume"":0,""release"":0.5,
                     ""placements"":[
                        {""instrument"":2,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":3,""start"":0,""length"":124800,""async"":false,""volume"":-4},
                        {""instrument"":4,""start"":0,""length"":124800,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":124800,""async"":false,""volume"":-4}
                     ],
                     ""transitions"":[{""start"":110400,""end"":110400,""destination"":0,""chance"":100}]},
                    {""path"":""event:/WindWind"",""snapshot"":-1,""length"":4800000,""bus"":3,""oneshot"":false,""volume"":-6,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":true,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":true,""volume"":0}
                     ]},
                    {""path"":""event:/EnemyBurstSingle"",""snapshot"":-1,""length"":48000,""bus"":6,""maxInstances"":0,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/PlayerSlashHit"",""snapshot"":-1,""length"":48000,""bus"":8,""maxInstances"":5,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/MusicTrack"",""snapshot"":-1,""length"":4800000,""bus"":1,""oneshot"":false,""volume"":0,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":4800000,""async"":true,""volume"":0}]},
                    {""path"":""event:/UiConfirm"",""snapshot"":-1,""length"":48000,""bus"":9,""maxInstances"":4,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/EnemyLongMultiOneshot"",""snapshot"":-1,""length"":144000,""bus"":6,""maxInstances"":0,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":4,""start"":0,""length"":144000,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":144000,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":144000,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":144000,""async"":false,""volume"":0}
                     ]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 48000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 3561600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 244800, frequency = 48000 },
            };

            // Part A: PC default (BurstCoalesceEnabled == false) keeps full authored maxInstances=5 (4*6=24 voices).
            SetupPool(32, data, clips);
            Assert(!FmodRuntime.BurstCoalesceEnabled, "PC default disables Vita burst/open-budget guardrails");
            for (int w = 0; w < 4; w++)
            {
                UnityEngine.Time.frameCount = 1 + w * 4;
                UnityEngine.AudioSettings.dspTime = w * 0.08;
                FmodRuntime.Update();
                var h = new FmodInstance(); h.Reset(FmodRuntime.Events[0]); h.Start();
                FmodRuntime.LateTick();
            }
            Assert(FmodRuntime.Events[0].Playing.Count == 4 && FmodRuntime.BusyVoices == 24,
                "PC default allows 4 overlapping 6-placement ArrowFallDown_Hit (24 voices), got playing=" +
                FmodRuntime.Events[0].Playing.Count + " busy=" + FmodRuntime.BusyVoices);

            // Part B: Vita (24 voices, 6 streams, BurstCoalesceEnabled=true):
            // WindWind (2 streams) + 4x FireLoopSpace (1 active = 4 voices, 3 standby) + Bow Arrow Rain every 220 ms:
            // ArrowFallDown_Hit caps cleanly at 2 active instances and 4 voices/instance (<=8 voices), 80 ms retrigger
            // coalesces under the 140 ms heavy window, AppearClothNoise (maxInstances=0, 5 pl) caps at 2 active
            // instances, and WindWind + FireLoopSpace suffer ZERO voice steals!
            SetupPool(24, data, clips);
            FmodRuntime.BurstCoalesceEnabled = true;
            Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 6);
            FmodRuntime.ListenerSet = true;
            FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
            try
            {
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance wind = StartEvent(3, 0.0);
                var fires = new FmodInstance[4];
                for (int i = 0; i < 4; i++)
                {
                    UnityEngine.Time.frameCount = 2 + i * 3;
                    UnityEngine.AudioSettings.dspTime = 0.02 + i * 0.06;
                    FmodRuntime.Update();
                    fires[i] = new FmodInstance();
                    fires[i].Reset(FmodRuntime.Events[2]);
                    fires[i].Position = new UnityEngine.Vector3(1f + i, 0f, 0f);
                    fires[i].Start();
                    FmodRuntime.LateTick();
                }
                Assert(VoicesOf(wind).Count == 2 && !fires[0].Standby && VoicesOf(fires[0]).Count == 4 &&
                       fires[1].Standby && fires[2].Standby && fires[3].Standby,
                    "WindWind (2v) + 1 active FireLoopSpace (4v) + 3 standbys cleanly active");

                // 80 ms ArrowFallDown_Hit retrigger (inside 140 ms heavy window, outside 50 ms light window) coalesces!
                UnityEngine.Time.frameCount = 20;
                UnityEngine.AudioSettings.dspTime = 0.50;
                FmodRuntime.Update();
                var h0 = new FmodInstance(); h0.Reset(FmodRuntime.Events[0]); h0.Start();
                FmodRuntime.LateTick();
                Assert(h0.State == FmodInstance.PLAYING && VoicesOf(h0).Count == FmodRuntime.VitaMaxVoicesPerSfxInstance,
                    "first ArrowFallDown_Hit caps cleanly at " + FmodRuntime.VitaMaxVoicesPerSfxInstance + " voices on Vita, got " + VoicesOf(h0).Count);

                UnityEngine.Time.frameCount = 24;
                UnityEngine.AudioSettings.dspTime = 0.58; // +80 ms < 140 ms
                FmodRuntime.Update();
                var hCoalesced = new FmodInstance(); hCoalesced.Reset(FmodRuntime.Events[0]); hCoalesced.Start();
                FmodRuntime.LateTick();
                Assert(hCoalesced.State == FmodInstance.STOPPED && FmodRuntime.Events[0].Playing.Count == 1,
                    "80 ms 6-placement ArrowFallDown_Hit coalesced under 140 ms heavy window");

                // 5 waves spaced 220 ms apart (matching dense projectile barrage cadence):
                // active ArrowFallDown_Hit instances MUST stay <= 2 and WindWind + FireLoopSpace keep ALL voices!
                for (int w = 1; w <= 5; w++)
                {
                    double t = 0.50 + w * 0.22;
                    UnityEngine.Time.frameCount = 20 + w * 11;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                    var hw = new FmodInstance(); hw.Reset(FmodRuntime.Events[0]); hw.Start();
                    FmodRuntime.LateTick();
                    Assert(FmodRuntime.Events[0].Playing.Count <= 2,
                        "Vita heavy oneshot cap keeps ArrowFallDown_Hit <= 2 active, got " + FmodRuntime.Events[0].Playing.Count);
                    Assert(VoicesOf(wind).Count == 2 && VoicesOf(fires[0]).Count == 4,
                        "WindWind and FireLoopSpace must suffer ZERO steals during projectile barrage (wave=" + w + ")");
                }

                // AppearClothNoise (maxInstances=0 unlimited, 5 placements) spaced 160 ms apart caps cleanly at 2 active!
                for (int w = 0; w < 4; w++)
                {
                    double t = 2.00 + w * 0.16;
                    UnityEngine.Time.frameCount = 100 + w * 8;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                    var cn = new FmodInstance(); cn.Reset(FmodRuntime.Events[1]); cn.Start();
                    FmodRuntime.LateTick();
                    Assert(FmodRuntime.Events[1].Playing.Count <= 2,
                        "maxInstances=0 heavy (>=4 pl) oneshot must cap at 2 active on Vita, got " + FmodRuntime.Events[1].Playing.Count);
                }

                // Part C: Global 100 ms voice-open-rate budget (Soft=6, Hard=10):
                // Fire 5 rapid 3-placement EnemyBurstSingle events inside 25 ms (15 requested voice opens):
                // - First 2 events open 3+3=6 voices (== SoftBudget),
                // - Events 2..4 each STILL get 1 primary voice (6 + 3 = 9 < HardBudget 10) while secondary layers shed,
                // - Firing longEnemy next gets its 1 primary voice (9 + 1 = 10 == HardBudget),
                // - A subsequent fresh enemy event at HardBudget (10) sheds completely so total enemy opens <= HardBudget (10),
                // - Meanwhile Music, SkillHit (4 pl), and UI MUST play ALL placements with ZERO shedding!
                SetupPool(24, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ResetSfxOpenBudget();
                var enemyInsts = new FmodInstance[5];
                for (int k = 0; k < 5; k++)
                {
                    double t = 5.00 + k * 0.005; // all within 20 ms (< 100 ms window)
                    UnityEngine.Time.frameCount = 200 + k;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                    enemyInsts[k] = new FmodInstance();
                    enemyInsts[k].Reset(FmodRuntime.Events[4]);
                    enemyInsts[k].Start();
                    FmodRuntime.LateTick();
                }
                int totalEnemyVoices = FmodRuntime.BusyVoices;
                Assert(totalEnemyVoices == 9 && totalEnemyVoices < FmodRuntime.VitaVoiceOpenHardBudget,
                    "5x 3-placement bursts open 3+3+1+1+1=9 voices under Soft=6/Hard=10, got " + totalEnemyVoices);
                for (int k = 0; k < 5; k++)
                {
                    Assert(VoicesOf(enemyInsts[k]).Count >= 1,
                        "primary voice of fresh enemy sound #" + k + " must still play under soft-budget shedding, got " + VoicesOf(enemyInsts[k]).Count);
                }
                Assert(VoicesOf(enemyInsts[4]).Count == 1,
                    "secondary placements of enemy sound #4 past soft budget must be shed, got " + VoicesOf(enemyInsts[4]).Count);

                // Also fire a >2s non-streaming multi-placement enemy oneshot (like BodyBroke / MagicSound) while
                // the 100 ms soft budget is saturated (9/10): primary voice plays (10/10), secondary layers shed!
                UnityEngine.Time.frameCount = 208;
                UnityEngine.AudioSettings.dspTime = 5.035;
                FmodRuntime.Update();
                var longEnemy = new FmodInstance(); longEnemy.Reset(FmodRuntime.Events[8]); longEnemy.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(longEnemy).Count == 1,
                    "long (>2s) enemy oneshot gets 1 primary voice under soft budget, got " + VoicesOf(longEnemy).Count);

                // Past HardBudget (10/10): another enemy burst sheds cleanly so enemy opens stay strictly <= HardBudget!
                UnityEngine.Time.frameCount = 209;
                UnityEngine.AudioSettings.dspTime = 5.038;
                FmodRuntime.Update();
                var overHard = new FmodInstance(); overHard.Reset(FmodRuntime.Events[4]); overHard.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(overHard).Count == 0 && FmodRuntime.BusyVoices <= FmodRuntime.VitaVoiceOpenHardBudget,
                    "enemy burst past HardBudget (10) must shed cleanly, got busy=" + FmodRuntime.BusyVoices);

                // Even while the 100 ms enemy budget is saturated at HardBudget (10/10), Music, Player SkillHit (4 pl),
                // and UI play 100% unshed!
                UnityEngine.Time.frameCount = 210;
                UnityEngine.AudioSettings.dspTime = 5.04;
                FmodRuntime.Update();
                var mus = StartEvent(6, 5.04);
                var hit = new FmodInstance(); hit.Reset(FmodRuntime.Events[5]); hit.Start();
                var ui = new FmodInstance(); ui.Reset(FmodRuntime.Events[7]); ui.Start();
                FmodRuntime.LateTick();
                Assert(VoicesOf(mus).Count == 1 && VoicesOf(hit).Count == 4 && VoicesOf(ui).Count == 1,
                    "Music, SkillHit (4 pl), and UI MUST be 100% exempt from Vita open-rate budget");

                // During storm, longEnemy still holds only its primary voice.
                Assert(VoicesOf(longEnemy).Count == 1,
                    "during storm long enemy oneshot still held only its primary voice");
            }
            finally
            {
                FmodRuntime.ListenerSet = false;
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
            }
        }

        // Scenario 32: Regression coverage for Vita audio review fixes:
        // (1) Protected Player / SkillHit async resume (UsePotion, SlashHit) keeps all voices at hard budget;
        // (2) Paused or out-of-range siblings do not saturate cooldown floor (audible hit 20 ms later plays) and are
        //     evicted ahead of audible siblings;
        // (3) Fully stolen heavy event (BossB_Minion_MagicSound) with distant 400 ms future placement allows 80 ms retrigger;
        // (4) Nested child event (BossB_Summon_Projectile_Collect) is exempt from heavy-oneshot cap, preserves
        //     first-audibility after fade-in under 10 recent opens, and plays all 4 voices once the 100 ms window clears.
        static void TestVitaAudioReviewRegressions()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":3,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":4,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Player"",""parent"":4,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/SkillHit"",""parent"":4,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":96000,""rate"":48000,""channels"":1,""stream"":false},
                    {""samples"":96000,""rate"":48000,""channels"":1,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":3,""clip"":-1,""loopCount"":0,""volume"":0,""event"":5,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/2D/SoundEvents/Player/UsePotion"",""snapshot"":-1,""length"":153600,""bus"":6,""maxInstances"":0,""cooldown"":0,""oneshot"":false,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":20496,""async"":true,""volume"":0}]},
                    {""path"":""event:/2D/SoundEvents/Player/Attack/SlashHit"",""snapshot"":-1,""length"":48000,""bus"":7,""maxInstances"":2,""cooldown"":0.0001,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":true,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":48000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/EnemyFiller"",""snapshot"":-1,""length"":48000,""bus"":5,""maxInstances"":0,""cooldown"":0,""oneshot"":true,""volume"":-12,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ArrowFallDown_Hit_3D"",""snapshot"":-1,""length"":45120,""bus"":5,""maxInstances"":5,""cooldown"":0.0001,""oneshot"":true,""is3D"":true,""minDistance"":1,""maxDistance"":11,""rolloff"":1,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":45120,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/BossB_Minion_MagicSound"",""snapshot"":-1,""length"":103200,""bus"":5,""maxInstances"":3,""cooldown"":0,""oneshot"":true,""volume"":-6,
                     ""placements"":[
                        {""instrument"":0,""start"":19200,""length"":36000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":16800,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":19200,""length"":19200,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":64800,""length"":38400,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":64800,""length"":8160,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/BossB_Summon_Projectile_Collect"",""snapshot"":-1,""length"":41886,""bus"":5,""maxInstances"":10,""cooldown"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":1920,""length"":33558,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":17627,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":40798,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":2880,""length"":32800,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/MusicBlocker"",""snapshot"":-1,""length"":96000,""bus"":1,""maxInstances"":0,""cooldown"":0,""oneshot"":false,""volume"":0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0}]},
                    {""path"":""event:/ParentCollector"",""snapshot"":-1,""length"":96000,""bus"":5,""maxInstances"":0,""cooldown"":0,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":2,""start"":0,""length"":48000,""async"":false,""volume"":0}
                     ]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };

            // (1) Protected Player / SkillHit sounds MUST keep all voices on resume even at HardBudget (16 recent opens).
            {
                SetupPool(28, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                var hp = StartEvent(0, 0.0);
                var slash = StartEvent(1, 0.0);
                Assert(VoicesOf(hp).Count == 1 && VoicesOf(slash).Count == 3,
                    "UsePotion (1) and SlashHit (3) start with all voices");

                // Pause both at t=0.05s.
                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.05;
                hp.SetPaused(true);
                slash.SetPaused(true);
                Assert(hp.Update(0.05) && slash.Update(0.05), "paused cleanly");
                Assert(VoicesOf(hp).Count == 0 && VoicesOf(slash).Count == 0, "voices freed on pause");

                // Saturate the 100 ms open-rate budget to HardBudget (16 enemy opens) at t=0.10s.
                UnityEngine.Time.frameCount = 3;
                UnityEngine.AudioSettings.dspTime = 0.10;
                for (int k = 0; k < FmodRuntime.VitaVoiceOpenHardBudget; k++)
                {
                    var f = StartEvent(2, 0.10);
                    f.Stop(true);
                }
                // Resume UsePotion and SlashHit at t=0.12s while HardBudget is saturated -> MUST keep 1/1 and 3/3!
                UnityEngine.Time.frameCount = 4;
                UnityEngine.AudioSettings.dspTime = 0.12;
                hp.SetPaused(false);
                slash.SetPaused(false);
                Assert(hp.Update(0.12) && slash.Update(0.12), "resumed cleanly at hard budget");
                Assert(VoicesOf(hp).Count == 1,
                    "UsePotion MUST keep 1/1 voice on resume at hard budget, got " + VoicesOf(hp).Count);
                Assert(VoicesOf(slash).Count == 3,
                    "SlashHit MUST keep 3/3 voices (async + 2 sync) on resume at hard budget, got " + VoicesOf(slash).Count);
            }

            // (2) Paused or out-of-range siblings MUST NOT trigger the 50 ms saturation floor, and MUST be evicted
            //     ahead of audible siblings.
            {
                SetupPool(28, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerSet = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                try
                {
                    // (2a) 2 paused ArrowFallDown_Hit -> audible hit 20 ms later plays all 6 voices!
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    FmodRuntime.Update();
                    var p1 = new FmodInstance(); p1.Reset(FmodRuntime.Events[3]); p1.SetPaused(true); p1.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 2;
                    UnityEngine.AudioSettings.dspTime = 0.005;
                    FmodRuntime.Update();
                    var p2 = new FmodInstance(); p2.Reset(FmodRuntime.Events[3]); p2.SetPaused(true); p2.Start();
                    FmodRuntime.LateTick();
                    Assert(FmodRuntime.Events[3].Playing.Count == 2, "2 paused ArrowFallDown_Hit registered");

                    UnityEngine.Time.frameCount = 3;
                    UnityEngine.AudioSettings.dspTime = 0.025; // +20 ms < 50 ms saturation floor
                    FmodRuntime.Update();
                    var aud = new FmodInstance(); aud.Reset(FmodRuntime.Events[3]); aud.Position = UnityEngine.Vector3.zero; aud.Start();
                    FmodRuntime.LateTick();
                    Assert(aud.State == FmodInstance.PLAYING && VoicesOf(aud).Count == FmodRuntime.VitaMaxVoicesPerSfxInstance,
                        "2 paused ArrowFallDown_Hit MUST NOT reject audible hit 20 ms later, got state=" +
                        aud.State + " voices=" + VoicesOf(aud).Count);

                    // (2b) Now 1 audible (aud) + 1 paused (p2): a 2nd audible hit past burst window MUST evict p2, NOT aud!
                    UnityEngine.Time.frameCount = 20;
                    UnityEngine.AudioSettings.dspTime = 0.20;
                    FmodRuntime.Update();
                    var aud2 = new FmodInstance(); aud2.Reset(FmodRuntime.Events[3]); aud2.Position = UnityEngine.Vector3.zero; aud2.Start();
                    FmodRuntime.LateTick();
                    Assert(aud.State == FmodInstance.PLAYING && aud2.State == FmodInstance.PLAYING && p2.State == FmodInstance.STOPPED,
                        "maxActive eviction MUST reclaim paused sibling ahead of audible sibling");

                    // (2c) 2 out-of-range 3D ArrowFallDown_Hit -> audible in-range hit 20 ms later plays all 6 voices!
                    SetupPool(28, data, clips);
                    FmodRuntime.BurstCoalesceEnabled = true;
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    FmodRuntime.Update();
                    var far1 = new FmodInstance(); far1.Reset(FmodRuntime.Events[3]); far1.Position = new UnityEngine.Vector3(100f, 0f, 0f); far1.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 2;
                    UnityEngine.AudioSettings.dspTime = 0.005;
                    FmodRuntime.Update();
                    var far2 = new FmodInstance(); far2.Reset(FmodRuntime.Events[3]); far2.Position = new UnityEngine.Vector3(100f, 0f, 0f); far2.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 3;
                    UnityEngine.AudioSettings.dspTime = 0.025; // +20 ms < 50 ms
                    FmodRuntime.Update();
                    var near = new FmodInstance(); near.Reset(FmodRuntime.Events[3]); near.Position = UnityEngine.Vector3.zero; near.Start();
                    FmodRuntime.LateTick();
                    Assert(near.State == FmodInstance.PLAYING && VoicesOf(near).Count == FmodRuntime.VitaMaxVoicesPerSfxInstance,
                        "2 out-of-range ArrowFallDown_Hit MUST NOT reject audible hit 20 ms later, got state=" +
                        near.State + " voices=" + VoicesOf(near).Count);
                }
                finally
                {
                    FmodRuntime.ListenerSet = false;
                }
            }

            // (3) Fully stolen BossB_Minion_MagicSound (with distant 400 ms future placements) MUST allow 80 ms retrigger!
            {
                SetupPool(28, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var m1 = new FmodInstance(); m1.Reset(FmodRuntime.Events[4]); m1.Start();
                FmodRuntime.LateTick();
                Assert(m1.State == FmodInstance.PLAYING && VoicesOf(m1).Count == 1,
                    "BossB_Minion_MagicSound starts with 1 voice (pl 1 @ 0ms), got " + VoicesOf(m1).Count);

                // Steal m1's sole active voice at t=0.02s with 28 higher-tier Music blockers.
                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.02;
                FmodRuntime.Update();
                var blockers = new FmodInstance[28];
                for (int b = 0; b < 28; b++) blockers[b] = StartEvent(6, 0.02);
                Assert(m1.State == FmodInstance.PLAYING && VoicesOf(m1).Count == 0,
                    "m1 has 0 active voices after steal while pl 0/2 remain 400 ms away");

                // Advance to t=0.08s (80 ms < 140 ms heavy window): Update runs while blockers hold slots so m1 stays
                // at 0 voices, then 2 slots free and a fresh retrigger arrives in the same frame!
                UnityEngine.Time.frameCount = 5;
                UnityEngine.AudioSettings.dspTime = 0.08;
                FmodRuntime.Update();
                blockers[0].Stop(true);
                blockers[1].Stop(true);
                var m2 = new FmodInstance(); m2.Reset(FmodRuntime.Events[4]); m2.Start();
                FmodRuntime.LateTick();
                Assert(m2.State == FmodInstance.PLAYING && VoicesOf(m2).Count == 1,
                    "stolen BossB_Minion_MagicSound with distant 400 ms placement MUST allow 80 ms retrigger, got state=" +
                    m2.State + " voices=" + VoicesOf(m2).Count);
            }

            // (4) Nested child event BossB_Summon_Projectile_Collect under 10 recent opens:
            //     - Child #1 starts silent (fade-in) at t=0 and becomes audible at t=0.02 -> gets primary voice immediately!
            //     - Children #2 (30 ms) and #3 (60 ms) MUST NOT stop Child #1 (nested children exempt from heavy cap of 2)!
            //     - Once the 100 ms window clears at t=0.11, Child #1's remaining never-played placements revive -> ALL 4 voices!
            {
                SetupPool(28, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                // Record 10 recent enemy opens (SoftBudget = 10) at t=0.0.
                for (int k = 0; k < FmodRuntime.VitaVoiceOpenSoftBudget; k++)
                {
                    var f = StartEvent(2, 0.0);
                    f.Stop(true);
                }

                // Spawn Parent #1 with Volume=0 (silent fade-in) so nested Child #1 starts silent at t=0.0.
                var parent1 = StartEvent(7, 0.0);
                parent1.Volume = 0f;
                var child1 = FmodNative.CreateChild(FmodRuntime.Events[5], parent1);
                child1.Volume = 0f;
                child1.StartAt(0.0, 0.0);
                Assert(child1.State == FmodInstance.PLAYING && VoicesOf(child1).Count == 0,
                    "child1 starts silent during fade-in");

                // At t=0.02s (still inside 100 ms window with 10 recent opens): child1 fades in -> MUST play primary voice!
                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.02;
                parent1.Volume = 1f;
                child1.Volume = 1f;
                Assert(child1.Update(0.02), "child1 alive at 0.02");
                Assert(VoicesOf(child1).Count == 1,
                    "child1 first-audibility after fade-in under 10 recent opens MUST play primary voice, got " + VoicesOf(child1).Count);

                // Spawn nested Child #2 at t=0.03s and Child #3 at t=0.06s -> MUST NOT stop Child #1!
                UnityEngine.Time.frameCount = 3;
                UnityEngine.AudioSettings.dspTime = 0.03;
                var child2 = FmodNative.CreateChild(FmodRuntime.Events[5], parent1);
                child2.StartAt(0.03, 0.0);
                Assert(child1.State == FmodInstance.PLAYING && child2.State == FmodInstance.PLAYING,
                    "child1 and child2 both active");

                UnityEngine.Time.frameCount = 4;
                UnityEngine.AudioSettings.dspTime = 0.06;
                var child3 = FmodNative.CreateChild(FmodRuntime.Events[5], parent1);
                child3.StartAt(0.06, 0.0);
                Assert(child1.State == FmodInstance.PLAYING && child2.State == FmodInstance.PLAYING && child3.State == FmodInstance.PLAYING,
                    "3rd nested child MUST NOT stop 1st nested child (exempt from heavy cap of 2)");

                // Advance past the 100 ms open-rate window (t=0.11s): child1's remaining never-played placements
                // MUST revive cleanly so child1 plays all 4 voices!
                UnityEngine.Time.frameCount = 8;
                UnityEngine.AudioSettings.dspTime = 0.11;
                Assert(child1.Update(0.11), "child1 alive at 0.11");
                Assert(VoicesOf(child1).Count == 4,
                    "BossB_Summon_Projectile_Collect under 10 recent opens MUST play all 4 voices once window clears, got " +
                    VoicesOf(child1).Count);
            }

            // (5) Fully stolen zero-voice ArrowFallDown_Hit siblings:
            //     (5a) 2 fully stolen ArrowFallDown_Hit instances (0 voices) MUST NOT saturate the 50 ms cooldown floor,
            //          allowing a fresh audible hit 20 ms later;
            //     (5b) PickEvictionVictim MUST evict a fully stolen newer sibling ahead of a genuinely audible older sibling!
            {
                SetupPool(28, data, clips);
                FmodRuntime.BurstCoalesceEnabled = true;
                FmodRuntime.ListenerSet = true;
                FmodRuntime.ListenerPosition = UnityEngine.Vector3.zero;
                try
                {
                    // Start 2 ArrowFallDown_Hit instances spaced past the 140 ms burst window (t=0.0 and t=0.20).
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    FmodRuntime.Update();
                    var s1 = new FmodInstance(); s1.Reset(FmodRuntime.Events[3]); s1.Position = UnityEngine.Vector3.zero; s1.Start();
                    FmodRuntime.LateTick();
                    UnityEngine.Time.frameCount = 10;
                    UnityEngine.AudioSettings.dspTime = 0.20;
                    FmodRuntime.Update();
                    var s2 = new FmodInstance(); s2.Reset(FmodRuntime.Events[3]); s2.Position = UnityEngine.Vector3.zero; s2.Start();
                    FmodRuntime.LateTick();
                    Assert(VoicesOf(s1).Count == 4 && VoicesOf(s2).Count == 4, "both ArrowFallDown_Hit active with 4 voices (Vita cap)");

                    // At t=0.21s, steal ALL 8 voices with 28 Music blockers -> s1 and s2 become 0-voice shells (MidTailStolen=true).
                    UnityEngine.Time.frameCount = 11;
                    UnityEngine.AudioSettings.dspTime = 0.21;
                    FmodRuntime.Update();
                    var blockers = new FmodInstance[28];
                    for (int b = 0; b < 28; b++) blockers[b] = StartEvent(6, 0.21);
                    Assert(s1.State == FmodInstance.PLAYING && VoicesOf(s1).Count == 0 &&
                           s2.State == FmodInstance.PLAYING && VoicesOf(s2).Count == 0,
                        "s1 and s2 are fully stolen 0-voice PLAYING shells");

                    // Free 6 slots, request fresh hit at t=0.22s (+20 ms after s2 < 50 ms saturation floor) -> MUST NOT be
                    // rejected (plays 2 voices up to SoftBudget=6 alongside s2's 4 recent opens, then all 4 once window clears)!
                    for (int b = 0; b < 6; b++) blockers[b].Stop(true);
                    UnityEngine.Time.frameCount = 12;
                    UnityEngine.AudioSettings.dspTime = 0.22;
                    FmodRuntime.Update();
                    var fresh = new FmodInstance(); fresh.Reset(FmodRuntime.Events[3]); fresh.Position = UnityEngine.Vector3.zero; fresh.Start();
                    FmodRuntime.LateTick();
                    Assert(fresh.State == FmodInstance.PLAYING && VoicesOf(fresh).Count == 2,
                        "2 fully stolen 0-voice ArrowFallDown_Hit shells MUST allow audible hit 20 ms later (2v up to SoftBudget=6), got state=" +
                        fresh.State + " voices=" + VoicesOf(fresh).Count);
                    UnityEngine.Time.frameCount = 20;
                    UnityEngine.AudioSettings.dspTime = 0.31;
                    FmodRuntime.Update();
                    FmodRuntime.LateTick();
                    Assert(VoicesOf(fresh).Count == 4,
                        "fresh ArrowFallDown_Hit revives remaining 2 voices to 4/4 once 100 ms window clears, got " + VoicesOf(fresh).Count);

                    // (5b) Audible older (aOld at t=1.0, loud) + fully stolen newer (aNew at t=1.20, quieter so blockers
                    //      steal ONLY aNew's 4 voices!) -> fresh hit at t=1.40 MUST evict stolen aNew and keep audible aOld!
                    SetupPool(24, data, clips);
                    FmodRuntime.BurstCoalesceEnabled = true;
                    UnityEngine.Time.frameCount = 50;
                    UnityEngine.AudioSettings.dspTime = 1.00;
                    FmodRuntime.Update();
                    var aOld = new FmodInstance(); aOld.Reset(FmodRuntime.Events[3]); aOld.Position = UnityEngine.Vector3.zero; aOld.Volume = 1f; aOld.Start();
                    FmodRuntime.LateTick();

                    UnityEngine.Time.frameCount = 60;
                    UnityEngine.AudioSettings.dspTime = 1.20;
                    FmodRuntime.Update();
                    var aNew = new FmodInstance(); aNew.Reset(FmodRuntime.Events[3]); aNew.Position = UnityEngine.Vector3.zero; aNew.Volume = 0.2f; aNew.Start();
                    FmodRuntime.LateTick();
                    Assert(VoicesOf(aOld).Count == 4 && VoicesOf(aNew).Count == 4, "aOld (loud) and aNew (quieter) both playing 4v");

                    // Spawn 20 Music blockers (24 - 4 = 20): steals ALL 4 voices of quieter aNew while leaving all 4 of louder aOld!
                    UnityEngine.Time.frameCount = 61;
                    UnityEngine.AudioSettings.dspTime = 1.21;
                    FmodRuntime.Update();
                    var blockers2 = new FmodInstance[20];
                    for (int b = 0; b < 20; b++) blockers2[b] = StartEvent(6, 1.21);
                    Assert(VoicesOf(aOld).Count == 4 && aNew.State == FmodInstance.PLAYING && VoicesOf(aNew).Count == 0,
                        "blockers stole only quieter aNew (0v) while keeping audible aOld (4v)");

                    for (int b = 0; b < 4; b++) blockers2[b].Stop(true);
                    UnityEngine.Time.frameCount = 70;
                    UnityEngine.AudioSettings.dspTime = 1.40;
                    FmodRuntime.Update();
                    var aFresh = new FmodInstance(); aFresh.Reset(FmodRuntime.Events[3]); aFresh.Position = UnityEngine.Vector3.zero; aFresh.Start();
                    FmodRuntime.LateTick();
                    Assert(aOld.State == FmodInstance.PLAYING && VoicesOf(aOld).Count == 4 &&
                           aFresh.State == FmodInstance.PLAYING && VoicesOf(aFresh).Count == 4 &&
                           aNew.State == FmodInstance.STOPPED,
                        "PickEvictionVictim MUST evict fully stolen newer sibling (aNew) ahead of audible older sibling (aOld)");
                }
                finally
                {
                    FmodRuntime.ListenerSet = false;
                }
            }

            // (6) PC default (BurstCoalesceEnabled == false) MUST retain origin/main's exact CountActivePlaying and
            //     oldest-eviction policy (2 paused SlashHit saturate maxInstances=2 and reject a 20 ms retrigger).
            {
                SetupPool(28, data, clips);
                Assert(!FmodRuntime.BurstCoalesceEnabled, "PC default keeps BurstCoalesceEnabled == false");
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodRuntime.Update();
                var sp1 = new FmodInstance(); sp1.Reset(FmodRuntime.Events[1]); sp1.SetPaused(true); sp1.Start();
                FmodRuntime.LateTick();
                UnityEngine.Time.frameCount = 2;
                UnityEngine.AudioSettings.dspTime = 0.005;
                FmodRuntime.Update();
                var sp2 = new FmodInstance(); sp2.Reset(FmodRuntime.Events[1]); sp2.SetPaused(true); sp2.Start();
                FmodRuntime.LateTick();
                Assert(FmodRuntime.Events[1].Playing.Count == 2, "2 paused SlashHit registered on PC default");

                UnityEngine.Time.frameCount = 3;
                UnityEngine.AudioSettings.dspTime = 0.025; // +20 ms < 50 ms SaturatedRetriggerFloor
                FmodRuntime.Update();
                var sp3 = new FmodInstance(); sp3.Reset(FmodRuntime.Events[1]); sp3.Start();
                FmodRuntime.LateTick();
                Assert(sp3.State == FmodInstance.STOPPED && VoicesOf(sp3).Count == 0,
                    "PC default (BurstCoalesceEnabled==false) MUST retain origin/main behavior: 2 paused SlashHit reject 20 ms retrigger");
            }
        }

        static int TotalPoolPlays()
        {
            var freeVoices = (List<FmodVoice>)Field(typeof(FmodRuntime), "freeVoices").GetValue(null);
            var usedVoices = (List<FmodVoice>)Field(typeof(FmodRuntime), "usedVoices").GetValue(null);
            int total = 0;
            for (int i = 0; i < freeVoices.Count; i++) total += freeVoices[i].Source.playCount;
            for (int i = 0; i < usedVoices.Count; i++) total += usedVoices[i].Source.playCount;
            return total;
        }

        // Scenario 33: IsPlayerFeedback (Player / SkillHit / UI / Focus) gets its own higher steal tier
        // (TierPlayerFeedbackActive) and AudioSource.priority = 64 (above Enemy/Item SFX priority 112 and
        // Environment priority 160, below Music 16/32) so PlayerHero's SlashSwing and FocusItem_start are NEVER stolen
        // by loud enemy/arrow/fire/item spam!
        static void TestPlayerFeedbackStealTierAndSourcePriority()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":4,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Player"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/SkillHit"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy/BossA"",""parent"":8,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Relic"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/UI"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/UI/Focus"",""parent"":11,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":480000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/2D/Music/StageC/BossB_LevelBGM_Part2"",""snapshot"":-1,""length"":480000,""bus"":1,""volume"":-9,""release"":1.0,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false,""volume"":0}]},
                    {""path"":""event:/2D/SoundEvents/Player/Attack/SlashSwing"",""snapshot"":-1,""length"":48000,""bus"":6,""oneshot"":true,""volume"":-6,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/2D/SoundEvents/Player/Focus/FocusItem_start"",""snapshot"":-1,""length"":144000,""bus"":12,""oneshot"":false,""volume"":-6,""release"":0.5,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":144000,""async"":false,""volume"":0},
                        {""instrument"":1,""start"":0,""length"":144000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/2D/SoundEvents/Player/Attack/SlashHit"",""snapshot"":-1,""length"":48000,""bus"":7,""oneshot"":true,""volume"":-6,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":48000,""async"":false,""volume"":0}]},
                    {""path"":""event:/2D/SoundEvents/Enemy/BossB/ArrowSpam"",""snapshot"":-1,""length"":96000,""bus"":9,""oneshot"":true,""volume"":9,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":0}]},
                    {""path"":""event:/2D/SoundEvents/Relic/RelicSpam"",""snapshot"":-1,""length"":96000,""bus"":10,""oneshot"":true,""volume"":9,
                     ""placements"":[{""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":0}]},
                    {""path"":""event:/2D/SoundEvents/Ambience/WindWind"",""snapshot"":-1,""length"":480000,""bus"":3,""oneshot"":false,""volume"":9,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":480000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 480000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };

            // Verify exact StealTier and AudioSource.priority across all 6 tiers.
            SetupPool(8, data, clips);
            UnityEngine.Time.frameCount = 1;
            var bgm = StartEvent(0, 0.0);
            var slash = StartEvent(1, 0.0);
            var focus = StartEvent(2, 0.0);
            var hit = StartEvent(3, 0.0);
            var enemy = StartEvent(4, 0.0);
            var relic = StartEvent(5, 0.0);
            var env = StartEvent(6, 0.0);

            Assert(VoicesOf(bgm)[0].StealTier == FmodRuntime.TierMusicActive && VoicesOf(bgm)[0].Source.priority == 16,
                "Music tier/priority mismatch");
            Assert(VoicesOf(slash)[0].StealTier == FmodRuntime.TierPlayerFeedbackActive && VoicesOf(slash)[0].Source.priority == 64,
                "SlashSwing must be TierPlayerFeedbackActive (prio 64), got tier=" + VoicesOf(slash)[0].StealTier + " prio=" + VoicesOf(slash)[0].Source.priority);
            Assert(VoicesOf(focus).Count == 2 && VoicesOf(focus)[0].StealTier == FmodRuntime.TierPlayerFeedbackActive && VoicesOf(focus)[0].Source.priority == 64,
                "FocusItem_start must be TierPlayerFeedbackActive (prio 64)");
            Assert(VoicesOf(hit)[0].StealTier == FmodRuntime.TierPlayerFeedbackActive && VoicesOf(hit)[0].Source.priority == 64,
                "SlashHit must be TierPlayerFeedbackActive (prio 64)");
            Assert(VoicesOf(enemy)[0].StealTier == FmodRuntime.TierSfxActive && VoicesOf(enemy)[0].Source.priority == 112,
                "Enemy SFX must be TierSfxActive (prio 112), got prio=" + VoicesOf(enemy)[0].Source.priority);
            Assert(VoicesOf(relic)[0].StealTier == FmodRuntime.TierSfxActive && VoicesOf(relic)[0].Source.priority == 112,
                "Relic SFX must be TierSfxActive (prio 112), got prio=" + VoicesOf(relic)[0].Source.priority);
            Assert(VoicesOf(env)[0].StealTier == FmodRuntime.TierEnvActive && VoicesOf(env)[0].Source.priority == 160,
                "Environment must be TierEnvActive (prio 160)");

            // Saturated 4-voice pool: quiet BGM (-9 dB) + quiet SlashSwing (-6 dB) + quiet FocusItem_start (2v, -6 dB).
            // Flood with MUCH LOUDER (+9 dB) Enemy arrow spam, Relic spam, and WindWind: ZERO steals of PlayerHero SFX!
            SetupPool(4, data, clips);
            UnityEngine.Time.frameCount = 10;
            bgm = StartEvent(0, 0.0);
            slash = StartEvent(1, 0.0);
            focus = StartEvent(2, 0.0);
            Assert(FmodRuntime.BusyVoices == 4, "4/4 voices held by BGM + SlashSwing + FocusItem_start");
            for (int i = 0; i < 6; i++)
            {
                var e = StartEvent(4, 0.02 + i * 0.01);
                var t = StartEvent(5, 0.02 + i * 0.01);
                var w = StartEvent(6, 0.02 + i * 0.01);
                Assert(VoicesOf(e).Count == 0 && VoicesOf(t).Count == 0 && VoicesOf(w).Count == 0,
                    "loud enemy/relic/env spam MUST NOT steal PlayerFeedback or Music");
            }
            Assert(VoicesOf(bgm).Count == 1 && VoicesOf(slash).Count == 1 && VoicesOf(focus).Count == 2,
                "BGM, SlashSwing, and FocusItem_start all survived loud enemy/relic/env spam untouched");

            // Stopping FocusItem_start with fade-out immediately demotes it to TierNonMusicFading (prio 224),
            // allowing fresh enemy SFX to reclaim its fading slots while active SlashSwing stays protected!
            UnityEngine.AudioSettings.dspTime = 0.2;
            focus.Stop(false);
            Assert(VoicesOf(focus)[0].StealTier == FmodRuntime.TierNonMusicFading && VoicesOf(focus)[0].Source.priority == 224,
                "fading FocusItem_start demotes to TierNonMusicFading (224)");
            var eAfterFade = StartEvent(4, 0.2);
            Assert(VoicesOf(eAfterFade).Count == 1 && VoicesOf(slash).Count == 1 && VoicesOf(bgm).Count == 1,
                "enemy SFX reclaimed fading focus voice while active SlashSwing and BGM survived");

            // Saturated 2-voice pool: quiet BGM (-9 dB) + loud Enemy (+9 dB).
            // Quiet SlashSwing (-6 dB) MUST steal loud Enemy (+9 dB), and quiet SlashHit (-6 dB) MUST NOT steal BGM!
            SetupPool(2, data, clips);
            UnityEngine.Time.frameCount = 20;
            bgm = StartEvent(0, 0.0);
            enemy = StartEvent(4, 0.0);
            Assert(VoicesOf(bgm).Count == 1 && VoicesOf(enemy).Count == 1, "BGM + loud Enemy fill 2-voice pool");
            slash = StartEvent(1, 0.02);
            Assert(VoicesOf(slash).Count == 1 && VoicesOf(enemy).Count == 0 && VoicesOf(bgm).Count == 1,
                "quiet SlashSwing MUST steal louder Enemy SFX while preserving BGM");
            hit = StartEvent(3, 0.04);
            Assert(VoicesOf(bgm).Count == 1, "PlayerFeedback MUST NEVER steal quiet Music");
        }

        // Scenario 34: Vita platform defaults (MaxVoices=24, MaxStreams=6, MaxEnvStreams=2) vs PC defaults
        // (MaxVoices=32, MaxStreams=12, MaxEnvStreams=0), and Boss Phase 2 streaming mix:
        // WindWind (5 streams in unsorted gain order) + FireCracking (2 streams + 2 non-stream) +
        // BossB_LevelBGM_2_BossBPart (2-track crossfade) + Fire_Loop_Space (3 overlapping streams):
        // - Vita caps concurrent Environment streams strictly <= 2 (selecting the 2 loudest with 0 wasted opens),
        // - Zero BGM track losses and zero WindWind steal/revival thrashing across 100 frames,
        // - PC defaults keep all streams unlimited up to MaxStreams=12!
        static void TestVitaMaxVoicesStreamsAndEnvStreamCap()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/Music"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":4,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":5,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy/BossA"",""parent"":6,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4800000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":-1,""volume"":9,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":10,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":-1,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/2D/Music/StageC/BossB_LevelBGM_Part2"",""snapshot"":-1,""length"":4800000,""bus"":1,""volume"":-7.5,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":4800000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/2D/SoundEvents/Ambience/BossB_Phase2_WindWind"",""snapshot"":-1,""length"":4800000,""bus"":3,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":4800000,""async"":true,""volume"":-9},
                        {""instrument"":2,""start"":0,""length"":4800000,""async"":false,""volume"":3},
                        {""instrument"":2,""start"":0,""length"":4800000,""async"":false,""volume"":-8},
                        {""instrument"":3,""start"":0,""length"":4800000,""async"":false,""volume"":0},
                        {""instrument"":2,""start"":0,""length"":4800000,""async"":false,""volume"":-2}
                     ]},
                    {""path"":""event:/2D/SoundEvents/Ambience/BossB_Phase2_FireCracking"",""snapshot"":-1,""length"":242880,""bus"":3,""volume"":0,
                     ""placements"":[
                        {""instrument"":5,""start"":0,""length"":235680,""async"":false,""volume"":-2.5},
                        {""instrument"":4,""start"":0,""length"":235680,""async"":false,""volume"":-12.5},
                        {""instrument"":4,""start"":0,""length"":235680,""async"":false,""volume"":1.5},
                        {""instrument"":5,""start"":0,""length"":242880,""async"":false,""volume"":-1.5}
                     ]},
                    {""path"":""event:/2D/SoundEvents/Enemy/BossB/BossB_Minion_Item_Fire_Loop_Space"",""snapshot"":-1,""length"":124800,""bus"":7,""maxInstances"":4,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":4,""start"":0,""length"":124800,""async"":false,""volume"":0},
                        {""instrument"":4,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":4,""start"":62400,""length"":62400,""async"":false,""volume"":-3},
                        {""instrument"":5,""start"":0,""length"":124800,""async"":false,""volume"":0}
                     ]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4800000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };

            // Verify PC vs Vita defaults directly.
            SetupPool(32, data, clips);
            Assert(!FmodRuntime.IsVita && FmodRuntime.MaxVoices == 32 && FmodRuntime.MaxStreams == 12 && FmodRuntime.MaxEnvStreams == 0,
                "PC defaults must remain MaxVoices=32, MaxStreams=12, MaxEnvStreams=0");
            Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
            Assert(FmodRuntime.IsVita && FmodRuntime.MaxVoices == 24 && FmodRuntime.MaxStreams == 6 && FmodRuntime.MaxEnvStreams == 2,
                "Vita defaults must be MaxVoices=24, MaxStreams=6, MaxEnvStreams=2, got v=" + FmodRuntime.MaxVoices +
                " s=" + FmodRuntime.MaxStreams + " env=" + FmodRuntime.MaxEnvStreams);

            // Part A: Vita Boss Phase 2 mix (MaxVoices=24, MaxStreams=6, MaxEnvStreams=2, BurstCoalesceEnabled=true).
            SetupPool(24, data, clips);
            Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
            FmodRuntime.BurstCoalesceEnabled = true;

            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance wind = StartEvent(1, 0.0);
            Assert(VoicesOf(wind).Count == 2 && FmodRuntime.ActiveEnvStreams == 2,
                "Vita WindWind MUST open exactly 2 env streams, got voices=" + VoicesOf(wind).Count + " envStreams=" + FmodRuntime.ActiveEnvStreams);
            Assert(TotalPoolPlays() == 2,
                "PlacementOrder MUST pick the 2 loudest WindWind streams FIRST with ZERO wasted opens, got plays=" + TotalPoolPlays());
            // pl[3] (+10 dB) and pl[1] (+3 dB) must be the two chosen streams!
            bool hasPl3 = false, hasPl1 = false;
            for (int i = 0; i < VoicesOf(wind).Count; i++)
            {
                if (VoicesOf(wind)[i].Placement == 3) hasPl3 = true;
                if (VoicesOf(wind)[i].Placement == 1) hasPl1 = true;
            }
            Assert(hasPl3 && hasPl1, "WindWind MUST select pl[3] (+10 dB) and pl[1] (+3 dB) as its 2 streams");

            // Start FireCracking alongside WindWind: non-streaming crackles (2) play, streams stay capped at 2 (0 steals of WindWind)!
            FmodInstance crack = StartEvent(2, 0.0);
            Assert(FmodRuntime.ActiveEnvStreams == 2 && VoicesOf(wind).Count == 2,
                "FireCracking MUST NOT steal WindWind's louder env streams or exceed MaxEnvStreams=2");
            Assert(VoicesOf(crack).Count == 2,
                "FireCracking non-streaming crackle layers still play cleanly, got " + VoicesOf(crack).Count);

            // Start steady-state BGM (1 stream) at t=0.0, then Fire_Loop_Space at t=0.20 (outside initial 100 ms open window):
            // 1 BGM + 2 Env + 2 Fire streams = 5/6 at t=0.20, peaking at 6/6 when Fire's 3rd overlapping stream opens at t=1.50!
            // Also verify 2-stream BGM crossfade keeps BOTH BGM streams untouched!
            FmodInstance bgm = StartEvent(0, 0.0);
            Assert(VoicesOf(bgm).Count == 2, "2-stream BGM crossfade keeps BOTH tracks untouched alongside 2 Env streams");
            bgm.Stop(true);
            // Steady-state 1-stream BGM (using pl[0] via Volume/separate check or keeping 2-stream BGM with 2-stream Fire):
            // Re-start 2-stream BGM (2 streams) + Fire_Loop_Space at t=0.20 (2 streams at start -> 2+2+2 = 6/6 streams!).
            bgm = StartEvent(0, 0.0);
            UnityEngine.Time.frameCount = 12;
            UnityEngine.AudioSettings.dspTime = 0.20;
            FmodRuntime.Update();
            FmodInstance fire = StartEvent(3, 0.20);
            Assert(VoicesOf(bgm).Count == 2, "BGM keeps BOTH crossfading streams untouched");
            Assert(VoicesOf(wind).Count == 2 && FmodRuntime.ActiveEnvStreams == 2, "WindWind keeps both env streams untouched at t=0.20");
            Assert((int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 6,
                "6/6 Vita streams active cleanly (2 BGM + 2 Env + 2 Fire), got " + (int)Field(typeof(FmodRuntime), "streams").GetValue(null));

            // Run 35 frames (t=0.22..0.90s, before Fire's 3rd stream at t=1.50s): ZERO WindWind steals or revival thrashing!
            int playsBefore = TotalPoolPlays();
            for (int f = 13; f <= 47; f++)
            {
                double t = 0.20 + (f - 12) * 0.02;
                UnityEngine.Time.frameCount = f;
                UnityEngine.AudioSettings.dspTime = t;
                FmodRuntime.Update();
                Assert(VoicesOf(bgm).Count == 2, "BGM untouched at frame " + f);
                Assert(VoicesOf(wind).Count == 2 && FmodRuntime.ActiveEnvStreams == 2,
                    "WindWind must never steal/revive thrash at frame " + f);
            }
            Assert(TotalPoolPlays() == playsBefore,
                "ZERO voice reopens/thrashing over steady Boss Phase 2 playback, delta=" + (TotalPoolPlays() - playsBefore));

            // Stop WindWind -> FireCracking's 2 streaming placements cleanly revive into the freed env stream slots!
            wind.Stop(true);
            Assert(FmodRuntime.ActiveEnvStreams == 0, "WindWind stop freed both env stream slots");
            UnityEngine.Time.frameCount = 50;
            UnityEngine.AudioSettings.dspTime = 0.96;
            FmodRuntime.Update();
            Assert(FmodRuntime.ActiveEnvStreams == 2 && VoicesOf(crack).Count == 4,
                "FireCracking cleanly adopts freed env stream slots when WindWind stops, got env=" +
                FmodRuntime.ActiveEnvStreams + " crackVoices=" + VoicesOf(crack).Count);

            // Part B: PC default (isVita=false, BurstCoalesceEnabled=false) keeps ALL 5 WindWind + 2 FireCracking + 2 BGM streams!
            SetupPool(32, data, clips);
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance pcBgm = StartEvent(0, 0.0);
            FmodInstance pcWind = StartEvent(1, 0.0);
            FmodInstance pcCrack = StartEvent(2, 0.0);
            Assert(VoicesOf(pcBgm).Count == 2 && VoicesOf(pcWind).Count == 5 && VoicesOf(pcCrack).Count == 4,
                "PC default MUST preserve all 5 WindWind + 4 FireCracking + 2 BGM voices unchanged, got " +
                VoicesOf(pcWind).Count + "/" + VoicesOf(pcCrack).Count + "/" + VoicesOf(pcBgm).Count);
        }

        // Scenario 35: Vita per-instance voice fan-out cap (<= 4 voices per non-Music, non-PlayerFeedback, non-UI
        // instance) on BodyBroke / Encounter_PhaseOut-style multi-placement events, PC parity, Collect/Player exemption,
        // and zero hot-path managed allocations across budget/tier predicates.
        static void TestVitaPerInstanceVoiceFanOutCapAndZeroHotPathAlloc()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":2,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":3,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Player"",""parent"":3,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/BodyBroke11"",""snapshot"":-1,""length"":96000,""bus"":4,""maxInstances"":5,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-17},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-13},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-9.5},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-8},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-4},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-3},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-1},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-11},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-5}
                     ]},
                    {""path"":""event:/Encounter_PhaseOut"",""snapshot"":-1,""length"":96000,""bus"":4,""maxInstances"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-10},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":1},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":16800,""length"":48000,""async"":false,""volume"":4.5}
                     ]},
                    {""path"":""event:/SlashSwing6"",""snapshot"":-1,""length"":48000,""bus"":5,""maxInstances"":0,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}
                     ]}
                ]
            }");
            var clips = new[] { new UnityEngine.AudioClip { samples = 96000, frequency = 48000 } };

            // Part A: Vita (BurstCoalesceEnabled = true):
            // 11-placement simultaneous BodyBroke MUST open EXACTLY 4 voices (the 4 loudest: pl[7]=0, pl[9]=0, pl[6]=-1, pl[5]=-3)
            // with ZERO wasted opens and ZERO steals, and must NOT revive skipped clutter layers!
            SetupPool(24, data, clips);
            FmodRuntime.BurstCoalesceEnabled = true;
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance body = StartEvent(0, 0.0);
            Assert(VoicesOf(body).Count == 4, "Vita BodyBroke MUST cap at 4 simultaneous voices, got " + VoicesOf(body).Count);
            Assert(TotalPoolPlays() == 4, "BodyBroke MUST open only the top 4 placements with ZERO wasted opens, got " + TotalPoolPlays());
            int[] gotPls = new int[4];
            for (int i = 0; i < 4; i++) gotPls[i] = VoicesOf(body)[i].Placement;
            Array.Sort(gotPls);
            Assert(gotPls[0] == 5 && gotPls[1] == 6 && gotPls[2] == 7 && gotPls[3] == 9,
                "BodyBroke MUST choose the 4 loudest placements (5,6,7,9), got " +
                gotPls[0] + "," + gotPls[1] + "," + gotPls[2] + "," + gotPls[3]);

            // Advance 120 ms past the 100 ms open window: skipped clutter placements MUST NOT revive!
            UnityEngine.Time.frameCount = 7;
            UnityEngine.AudioSettings.dspTime = 0.12;
            FmodRuntime.Update();
            Assert(VoicesOf(body).Count == 4 && TotalPoolPlays() == 4,
                "skipped clutter placements MUST NOT revive-churn later");

            // Encounter_PhaseOut: starts with 4 voices (-10, 0, 0, +1 dB); at t=0.35s louder +4.5 dB placement (pl[4])
            // cleanly replaces the quietest -10 dB voice (pl[0]) while staying strictly <= 4 voices!
            SetupPool(24, data, clips);
            FmodRuntime.BurstCoalesceEnabled = true;
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance ghostOut = StartEvent(1, 0.0);
            Assert(VoicesOf(ghostOut).Count == 4, "ghostOut starts with 4 initial placements");
            UnityEngine.Time.frameCount = 16;
            UnityEngine.AudioSettings.dspTime = 0.30; // lookahead 0.12 -> horizon 0.42 >= 0.35s
            FmodRuntime.Update();
            Assert(VoicesOf(ghostOut).Count == 4, "ghostOut stays capped at 4 voices after pl[4] triggers");
            bool hasLoud4 = false, hasQuiet0 = false;
            for (int i = 0; i < VoicesOf(ghostOut).Count; i++)
            {
                if (VoicesOf(ghostOut)[i].Placement == 4) hasLoud4 = true;
                if (VoicesOf(ghostOut)[i].Placement == 0) hasQuiet0 = true;
            }
            Assert(hasLoud4 && !hasQuiet0, "louder +4.5 dB pl[4] MUST replace quietest -10 dB pl[0] within 4-voice cap");

            // PlayerFeedback (SlashSwing6, 6 placements) is 100% EXEMPT from the Vita 4-voice cap!
            UnityEngine.Time.frameCount = 20;
            UnityEngine.AudioSettings.dspTime = 0.50;
            FmodInstance player6 = StartEvent(2, 0.50);
            Assert(VoicesOf(player6).Count == 6, "PlayerFeedback MUST be exempt from Vita per-instance 4-voice cap, got " + VoicesOf(player6).Count);

            // Part B: PC default (BurstCoalesceEnabled = false) plays ALL 11 BodyBroke placements simultaneously!
            SetupPool(32, data, clips);
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 0.0;
            FmodInstance pcBody = StartEvent(0, 0.0);
            Assert(VoicesOf(pcBody).Count == 11, "PC default MUST play all 11 BodyBroke placements, got " + VoicesOf(pcBody).Count);

            // Part C: Zero managed allocations in hot-path budget/tier/order predicates!
            SetupPool(24, data, clips);
            Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
            FmodRuntime.BurstCoalesceEnabled = true;
            FmodEvent bodyEv = FmodRuntime.Events[0];
            // Warm up JIT + one-time PlacementOrder cache.
            FmodRuntime.GetPlacementOrder(bodyEv);
            FmodRuntime.ShouldShedByOpenBudget(1.0, FmodRuntime.TierSfxActive, false, false, 1, false);
            FmodRuntime.RecordSfxOpen(1.0, FmodRuntime.TierSfxActive, false);
            FmodRuntime.ComputeStealTier(false, false, true, false);
            FmodRuntime.ComputeSourcePriority(FmodRuntime.TierPlayerFeedbackActive);
            FmodRuntime.CanAllocate(true, true, FmodRuntime.TierEnvActive, 0.5f, false);
            FmodRuntime.UsesOneshotBurstCoalesce(bodyEv, false, false);
            FmodRuntime.ComputeEffectiveCooldown(bodyEv, 2, 1, false, false);
            FmodRuntime.EffectiveMaxActiveInstances(bodyEv, false);

            // Heap size can decrease during this loop on Mono. Count allocations
            // on the calling thread where the runtime exposes that counter.
            var counter = typeof(GC).GetMethod("GetAllocatedBytesForCurrentThread", Type.EmptyTypes);
            Func<long> allocated = counter != null
                ? (Func<long>)Delegate.CreateDelegate(typeof(Func<long>), counter)
                : (Func<long>)(() => GC.GetTotalMemory(false));
            allocated();
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            long memBefore = allocated();
            int sink = 0;
            for (int i = 0; i < 1000; i++)
            {
                double t = 2.0 + i * 0.001;
                int[] ord = FmodRuntime.GetPlacementOrder(bodyEv);
                if (ord != null) sink += ord[0];
                if (FmodRuntime.ShouldShedByOpenBudget(t, FmodRuntime.TierSfxActive, false, false, 1, false)) sink++;
                FmodRuntime.RecordSfxOpen(t, FmodRuntime.TierSfxActive, false);
                int tier = FmodRuntime.ComputeStealTier(false, (i & 1) == 0, (i & 2) != 0, false);
                sink += FmodRuntime.ComputeSourcePriority(tier);
                if (FmodRuntime.CanAllocate((i & 1) == 0, (i & 2) != 0, tier, 0.5f, false)) sink++;
                if (FmodRuntime.UsesOneshotBurstCoalesce(bodyEv, false, false)) sink++;
                if (FmodRuntime.ComputeEffectiveCooldown(bodyEv, 2, 1, false, false) > 0.0) sink++;
                sink += FmodRuntime.EffectiveMaxActiveInstances(bodyEv, false);
            }
            long memAfter = allocated();
            Assert(sink > 0, "hot-path loop executed");
            Assert(memAfter == memBefore, "hot-path FMOD predicates MUST allocate 0 bytes, allocated " + (memAfter - memBefore));
        }

        // Scenario 36: Regression tests for Vita InstanceVoiceCap() edge cases:
        // (1A) Equal4HardLoop: 4-placement hard loop wrap during lookahead (EndDsp == dsp) does not block incoming or prematurely kill outgoing;
        // (1B) Shipped BossB_Phase2_FireCracking & BossB_Minion_Item_Fire_Loop_Space crossfade loops during 0.50s StreamLookahead
        //      never prematurely kill outgoing voices or permanently degrade voice/envStream counts across wraps;
        // (1C) Sequential4Then4: 4->4 sequential timeline phases play all 4 phase-2 voices seamlessly;
        // (1D) Sheet6: parameter-sheet switch at voices==4 replaces deactivated non-looping tails (and revives cleanly if budget-shed);
        // (2)  MixedEnv5 & MixedSfx5: at MaxEnvStreams/MaxStreams cap, incoming stream replaces a matching local stream voice
        //      instead of double-evicting a non-stream voice + a local stream voice, and quieter streams do not kill non-streams.
        static void TestVitaInstanceCapLoopsCrossfadesPhasesSheetsAndMixedStreams()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":1,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":3,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":4,""volume"":0}
                ],
                ""parameters"":[
                    {""name"":""Mode"",""minimum"":0,""maximum"":2,""defaultValue"":0,""discrete"":true,""global"":false,""distance"":false}
                ],
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4200000,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":-1,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":3,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/Equal4HardLoop"",""snapshot"":-1,""length"":96000,""bus"":5,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0}
                     ],
                     ""transitions"":[
                        {""start"":96000,""end"":96000,""destination"":0,""chance"":100,""fadeOut"":0,""fadeIn"":0}
                     ]},
                    {""path"":""event:/BossB_Phase2_Fire_Loop"",""snapshot"":-1,""length"":242880,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":235680,""async"":false,""volume"":-5.5},
                        {""instrument"":0,""start"":115200,""length"":120480,""async"":false,""volume"":-18.5},
                        {""instrument"":0,""start"":0,""length"":168000,""async"":false,""volume"":-18.5},
                        {""instrument"":1,""start"":0,""length"":235680,""async"":false,""volume"":-12.5},
                        {""instrument"":2,""start"":0,""length"":235680,""async"":false,""volume"":1.5},
                        {""instrument"":0,""start"":0,""length"":242880,""async"":false,""volume"":-2.5}
                     ],
                     ""transitions"":[
                        {""start"":230400,""end"":230400,""destination"":0,""chance"":100,""fadeOut"":12000,""fadeIn"":12000}
                     ]},
                    {""path"":""event:/BossB_Minion_Fire_Loop_Space"",""snapshot"":-1,""length"":124800,""bus"":5,""maxInstances"":4,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":124800,""async"":false,""volume"":-1},
                        {""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":-3},
                        {""instrument"":1,""start"":62400,""length"":62400,""async"":false,""volume"":-3},
                        {""instrument"":2,""start"":0,""length"":124800,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":-10}
                     ],
                     ""transitions"":[
                        {""start"":120000,""end"":120000,""destination"":0,""chance"":100,""fadeOut"":4800,""fadeIn"":4800}
                     ]},
                    {""path"":""event:/Sequential4Then4"",""snapshot"":-1,""length"":48000,""bus"":5,""oneshot"":true,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":24000,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":24000,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":24000,""length"":24000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":24000,""length"":24000,""async"":false,""volume"":0}
                     ]},
                    {""path"":""event:/Sheet6"",""snapshot"":-1,""length"":96000,""bus"":5,""oneshot"":false,""volume"":0,""parameters"":[0],
                     ""placements"":[
                        {""instrument"":4,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":4,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":4,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":4,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":3,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":-6,""parameters"":[0],""minimum"":[1],""maximum"":[2]},
                        {""instrument"":3,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":-8,""parameters"":[0],""minimum"":[1],""maximum"":[2]}
                     ]},
                    {""path"":""event:/MixedEnv5"",""snapshot"":-1,""length"":96000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-12},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-10},
                        {""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":2,""start"":0,""length"":96000,""async"":false,""volume"":3},
                        {""instrument"":1,""start"":14400,""length"":81600,""async"":false,""volume"":6},
                        {""instrument"":2,""start"":28800,""length"":67200,""async"":false,""volume"":-2}
                     ]},
                    {""path"":""event:/MixedSfx5"",""snapshot"":-1,""length"":96000,""bus"":5,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-12},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-10},
                        {""instrument"":1,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":2,""start"":0,""length"":96000,""async"":false,""volume"":3},
                        {""instrument"":1,""start"":14400,""length"":81600,""async"":false,""volume"":6}
                     ]},
                    {""path"":""event:/EnemyFiller"",""snapshot"":-1,""length"":48000,""bus"":5,""oneshot"":true,""volume"":-12,
                     ""placements"":[{""instrument"":4,""start"":0,""length"":48000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4200000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 96000, frequency = 48000 },
            };

            // (1A) Equal4HardLoop: 4-placement equal-gain hard loop across 2 wraps on Vita.
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance loop = StartEvent(0, 0.0);
                Assert(VoicesOf(loop).Count == 4, "Equal4HardLoop starts with 4 voices");

                // At t=1.90s (lookahead 0.12s -> 2.02s >= 2.00s): outgoing 4 voices MUST stay alive (not prematurely cut)
                // AND all 4 incoming voices MUST be scheduled at 2.00s!
                UnityEngine.Time.frameCount = 96;
                UnityEngine.AudioSettings.dspTime = 1.90;
                FmodRuntime.Update();
                int outgoingAlive = 0, incomingSched = 0;
                for (int i = 0; i < VoicesOf(loop).Count; i++)
                {
                    if (VoicesOf(loop)[i].StartDsp < 1.90) outgoingAlive++;
                    else if (Math.Abs(VoicesOf(loop)[i].StartDsp - 2.0) < 0.002) incomingSched++;
                }
                Assert(outgoingAlive == 4 && incomingSched == 4,
                    "Equal4HardLoop lookahead at 1.90s must keep 4 outgoing + schedule 4 incoming, got out=" + outgoingAlive + " in=" + incomingSched);

                // Past wrap (t=2.02s and t=4.05s): outgoing reaped, all 4 new voices playing seamlessly!
                for (int step = 1; step <= 110; step++)
                {
                    double t = 1.90 + step * 0.02;
                    UnityEngine.Time.frameCount = 96 + step;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                }
                Assert(loop.State == FmodInstance.PLAYING && VoicesOf(loop).Count == 4,
                    "Equal4HardLoop MUST stay at 4 playing voices across multiple wraps, got state=" + loop.State + " voices=" + VoicesOf(loop).Count);
            }

            // (1B-1) Shipped BossB_Phase2_FireCracking crossfade loop across 3 wraps on Vita (MaxEnvStreams=2).
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance fc = StartEvent(1, 0.0);
                Assert(VoicesOf(fc).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                    "FireCracking starts with 4 voices (pl 4,5,0,3) and 2 envStreams, got v=" + VoicesOf(fc).Count + " env=" + FmodRuntime.ActiveEnvStreams);

                // Step to t=4.32s (inside 0.50s StreamLookahead of 4.80s crossfade): outgoing non-stream pl[5], pl[0] and loud pl[4]
                // MUST NOT be prematurely killed before 4.80s!
                for (int f = 2; f <= 217; f++)
                {
                    double t = (f - 1) * 0.02;
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                }
                bool outPl4Alive = false, outPl5Alive = false, outPl0Alive = false;
                for (int i = 0; i < VoicesOf(fc).Count; i++)
                {
                    FmodVoice v = VoicesOf(fc)[i];
                    if (v.StartDsp < 4.0)
                    {
                        if (v.Placement == 4) outPl4Alive = true;
                        if (v.Placement == 5) outPl5Alive = true;
                        if (v.Placement == 0) outPl0Alive = true;
                    }
                }
                Assert(outPl4Alive && outPl5Alive && outPl0Alive,
                    "FireCracking outgoing pl[4], pl[5], pl[0] MUST NOT be killed 0.50s early during StreamLookahead");

                // Step through 3 full crossfade loop wraps (to t=15.40s) and verify after each wrap that FireCracking
                // recovers ALL 4 top voices (pl 4,5,0,3) AND ActiveEnvStreams == 2!
                double[] checkTimes = { 5.30, 10.10, 14.90 };
                int curFrame = 217;
                double curT = 4.32;
                for (int c = 0; c < checkTimes.Length; c++)
                {
                    while (curT < checkTimes[c])
                    {
                        curFrame++;
                        curT += 0.02;
                        UnityEngine.Time.frameCount = curFrame;
                        UnityEngine.AudioSettings.dspTime = curT;
                        FmodRuntime.Update();
                    }
                    Assert(VoicesOf(fc).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                        "FireCracking MUST retain 4 voices & 2 envStreams after wrap #" + (c + 1) + " (t=" + curT.ToString("F2") + "), got v=" +
                        VoicesOf(fc).Count + " env=" + FmodRuntime.ActiveEnvStreams);
                }
            }

            // (1B-2) Shipped BossB_Minion_Item_Fire_Loop_Space crossfade loop across 2 wraps on Vita.
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance fire = StartEvent(2, 0.0);
                Assert(VoicesOf(fire).Count == 4, "Fire_Loop_Space starts with 4 voices");
                for (int f = 2; f <= 302; f++)
                {
                    double t = (f - 1) * 0.02;
                    UnityEngine.Time.frameCount = f;
                    UnityEngine.AudioSettings.dspTime = t;
                    FmodRuntime.Update();
                }
                Assert(fire.State == FmodInstance.PLAYING && VoicesOf(fire).Count == 4,
                    "Fire_Loop_Space stays at 4 active voices across 2+ crossfade wraps, got v=" + VoicesOf(fire).Count);
            }

            // (1C) Sequential4Then4: 4->4 sequential timeline phases ([0..0.5s] -> [0.5..1.0s]).
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance seq = StartEvent(3, 0.0);
                Assert(VoicesOf(seq).Count == 4, "Sequential4Then4 phase 1 has 4 voices");

                // At t=0.40s (lookahead 0.12s -> 0.52s >= 0.50s): all 4 phase-1 voices stay alive AND all 4 phase-2 schedule!
                UnityEngine.Time.frameCount = 21;
                UnityEngine.AudioSettings.dspTime = 0.40;
                FmodRuntime.Update();
                int p1 = 0, p2 = 0;
                for (int i = 0; i < VoicesOf(seq).Count; i++)
                {
                    if (VoicesOf(seq)[i].Placement < 4) p1++;
                    else p2++;
                }
                Assert(p1 == 4 && p2 == 4, "Sequential4Then4 at 0.40s must keep 4 phase-1 + schedule 4 phase-2, got p1=" + p1 + " p2=" + p2);

                // At t=0.52s: phase-1 reaped, ALL 4 phase-2 voices playing!
                UnityEngine.Time.frameCount = 27;
                UnityEngine.AudioSettings.dspTime = 0.52;
                FmodRuntime.Update();
                p1 = 0; p2 = 0;
                for (int i = 0; i < VoicesOf(seq).Count; i++)
                {
                    if (VoicesOf(seq)[i].Placement < 4) p1++;
                    else p2++;
                }
                Assert(p1 == 0 && p2 == 4, "Sequential4Then4 at 0.52s MUST have all 4 phase-2 voices playing, got p1=" + p1 + " p2=" + p2);
            }

            // (1D) Sheet6 parameter-sheet switch at voices==4 (normal + under saturated open-rate budget).
            {
                // Subcase 1: Normal parameter switch from 4 loud non-looping sheet placements (Mode=0) to 2 quieter looping ones (Mode=1).
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance sheet = StartEvent(4, 0.0);
                Assert(VoicesOf(sheet).Count == 4, "Sheet6 Mode=0 starts with 4 non-looping sheet voices");

                // Switch Mode 0 -> 1 at t=0.12s (past open budget window): pl[4] (-6 dB) and pl[5] (-8 dB) MUST immediately
                // replace deactivated tails even though Mode=0 tails were +3 dB!
                UnityEngine.Time.frameCount = 7;
                UnityEngine.AudioSettings.dspTime = 0.12;
                sheet.SetParameter(0, 1f);
                FmodRuntime.Update();
                bool hasPl4 = false, hasPl5 = false;
                for (int i = 0; i < VoicesOf(sheet).Count; i++)
                {
                    if (VoicesOf(sheet)[i].Placement == 4) hasPl4 = true;
                    if (VoicesOf(sheet)[i].Placement == 5) hasPl5 = true;
                }
                Assert(hasPl4 && hasPl5 && VoicesOf(sheet).Count <= 4,
                    "Sheet6 switch to Mode=1 MUST start quieter looping pl[4] & pl[5] over deactivated tails, got v=" + VoicesOf(sheet).Count);

                // Subcase 2: Switch while 100 ms open-rate budget is saturated at HardBudget (10):
                // pl[4] & pl[5] shed at t=0.12s, mark needsRevive, and revive cleanly once 100 ms window clears!
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance sheet2 = StartEvent(4, 0.0);
                Assert(VoicesOf(sheet2).Count == 4, "Sheet6 #2 starts with 4 Mode=0 voices");
                UnityEngine.Time.frameCount = 7;
                UnityEngine.AudioSettings.dspTime = 0.12;
                for (int k = 0; k < FmodRuntime.VitaVoiceOpenHardBudget; k++)
                {
                    var fill = StartEvent(7, 0.12);
                    fill.Stop(true);
                }
                sheet2.SetParameter(0, 1f);
                FmodRuntime.Update();
                // Advance past 100 ms window (t=0.24s): Mode=1 looping placements MUST revive!
                UnityEngine.Time.frameCount = 13;
                UnityEngine.AudioSettings.dspTime = 0.24;
                FmodRuntime.Update();
                hasPl4 = false; hasPl5 = false;
                for (int i = 0; i < VoicesOf(sheet2).Count; i++)
                {
                    if (VoicesOf(sheet2)[i].Placement == 4) hasPl4 = true;
                    if (VoicesOf(sheet2)[i].Placement == 5) hasPl5 = true;
                }
                Assert(hasPl4 && hasPl5,
                    "Sheet6 Mode=1 placements shed during open-rate storm MUST revive cleanly once 100 ms window clears");
            }

            // (2) Mixed stream + non-stream double-eviction guard:
            // (2a) MixedEnv5 at MaxEnvStreams=2: holds 2 non-stream (-12, -10) + 2 EnvStream (0, +3).
            //      At t=0.30s, +6 dB EnvStream (pl[4]) MUST replace ONLY 0 dB EnvStream (pl[2]), keeping 4 voices & 2 envStreams!
            //      At t=0.60s, quieter -2 dB EnvStream (pl[5]) MUST NOT kill any non-stream voice!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance mix = StartEvent(5, 0.0);
                Assert(VoicesOf(mix).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                    "MixedEnv5 starts with 4 voices (2 non-stream + 2 envStream)");

                // Advance to t=0.25s (StreamLookahead 0.50 -> horizon 0.75s crosses BOTH pl[4]@0.30s (+6 dB) and pl[5]@0.60s (-2 dB)!):
                // pl[4] (+6 dB) replaces pl[2] (0 dB stream), keeping pl[0] (-12), pl[1] (-10), pl[3] (+3 stream), pl[4] (+6 stream) = 4 voices!
                // pl[5] (-2 dB stream) is quieter than both +3 and +6 streams -> MUST NOT kill pl[0] or pl[1]!
                UnityEngine.Time.frameCount = 14;
                UnityEngine.AudioSettings.dspTime = 0.25;
                FmodRuntime.Update();
                Assert(VoicesOf(mix).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                    "MixedEnv5 MUST stay at 4 voices & 2 envStreams (ZERO double-eviction!), got v=" +
                    VoicesOf(mix).Count + " env=" + FmodRuntime.ActiveEnvStreams);
                bool has0 = false, has1 = false, has2 = false, has3 = false, has4 = false;
                for (int i = 0; i < VoicesOf(mix).Count; i++)
                {
                    int pl = VoicesOf(mix)[i].Placement;
                    if (pl == 0) has0 = true;
                    if (pl == 1) has1 = true;
                    if (pl == 2) has2 = true;
                    if (pl == 3) has3 = true;
                    if (pl == 4) has4 = true;
                }
                Assert(has0 && has1 && !has2 && has3 && has4,
                    "MixedEnv5 MUST keep pl[0], pl[1], pl[3], pl[4] and replace ONLY pl[2]");
            }

            // (2b) MixedSfx5 at global MaxStreams=2: non-Env SFX holds 2 non-stream (-12, -10) + 2 Stream (0, +3).
            //      Louder +6 dB Stream (pl[4]) replaces ONLY 0 dB Stream (pl[2]) -> 4 voices, 2 streams, ZERO double-eviction!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 2);
                FmodRuntime.BurstCoalesceEnabled = true;
                try
                {
                    UnityEngine.Time.frameCount = 1;
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    FmodInstance sfx = StartEvent(6, 0.0);
                    Assert(VoicesOf(sfx).Count == 4 && (int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2,
                        "MixedSfx5 starts with 4 voices (2 non-stream + 2 stream)");

                    UnityEngine.Time.frameCount = 14;
                    UnityEngine.AudioSettings.dspTime = 0.25;
                    FmodRuntime.Update();
                    Assert(VoicesOf(sfx).Count == 4 && (int)Field(typeof(FmodRuntime), "streams").GetValue(null) == 2,
                        "MixedSfx5 at global MaxStreams MUST stay at 4 voices & 2 streams (ZERO double-eviction!), got v=" +
                        VoicesOf(sfx).Count + " streams=" + (int)Field(typeof(FmodRuntime), "streams").GetValue(null));
                }
                finally
                {
                    Field(typeof(FmodRuntime), "maxStreamsOverride").SetValue(null, 0);
                }
            }
        }

        // Scenario 37: Regression tests for IsVoiceDeactivatedTail sync/epoch safety, needsRevive preservation
        // across transient open-budget / stream-cap blocks, and CanStealExternalStream fallback without self double-eviction.
        static void TestVitaInstanceCapDeactivatedTailReviveAndExternalStreamFallback()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/Environment"",""parent"":1,""volume"":0},
                    {""path"":""bus:/SFX/World"",""parent"":1,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay"",""parent"":3,""volume"":0},
                    {""path"":""bus:/SFX/Gameplay/Enemy"",""parent"":4,""volume"":0}
                ],
                ""parameters"":[
                    {""name"":""Mode"",""minimum"":0,""maximum"":2,""defaultValue"":0,""discrete"":true,""global"":false,""distance"":false}
                ],
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":2,""stream"":false},
                    {""samples"":1521600,""rate"":48000,""channels"":2,""stream"":true},
                    {""samples"":4200000,""rate"":48000,""channels"":2,""stream"":true}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""probability"":100},
                    {""kind"":0,""clip"":2,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/SyncLookaheadProtect"",""snapshot"":-1,""length"":96000,""bus"":5,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":48000,""async"":false,""volume"":6},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":3},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":3},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":3},
                        {""instrument"":0,""start"":28800,""length"":67200,""async"":false,""volume"":-6}
                     ]},
                    {""path"":""event:/SheetRapidToggle"",""snapshot"":-1,""length"":96000,""bus"":5,""oneshot"":false,""volume"":0,""parameters"":[0],
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":0,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":0,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":0,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":3,""parameters"":[0],""minimum"":[0],""maximum"":[1]},
                        {""instrument"":0,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":-6,""parameters"":[0],""minimum"":[1],""maximum"":[2]}
                     ]},
                    {""path"":""event:/ExternalWind2"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":240000,""async"":false,""volume"":10},
                        {""instrument"":2,""start"":0,""length"":240000,""async"":false,""volume"":3}
                     ]},
                    {""path"":""event:/Fire4NonStreamPlus1Stream"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-5},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-6},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-7},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-18},
                        {""instrument"":1,""start"":9600,""length"":230400,""async"":false,""volume"":-2}
                     ]},
                    {""path"":""event:/LouderBudgetShed"",""snapshot"":-1,""length"":96000,""bus"":5,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":1},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":0},
                        {""instrument"":0,""start"":0,""length"":96000,""async"":false,""volume"":-10},
                        {""instrument"":0,""start"":10560,""length"":85440,""async"":false,""volume"":4.5}
                     ]},
                    {""path"":""event:/ReviveMixedSameTick"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":240000,""async"":false,""volume"":6},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-10},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-12},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-1},
                        {""instrument"":2,""start"":0,""length"":240000,""async"":false,""volume"":-2}
                     ]},
                    {""path"":""event:/ExternalWind1Quiet"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":240000,""async"":false,""volume"":-2}
                     ]},
                    {""path"":""event:/ExternalWind1Loud"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":1,""start"":0,""length"":240000,""async"":false,""volume"":10}
                     ]},
                    {""path"":""event:/MainEnvExternalFallback"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":2,""start"":0,""length"":240000,""async"":false,""volume"":6},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-8},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-10},
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":-12},
                        {""instrument"":1,""start"":9600,""length"":230400,""async"":false,""volume"":3}
                     ]},
                    {""path"":""event:/EnemyFiller"",""snapshot"":-1,""length"":48000,""bus"":5,""oneshot"":true,""volume"":-12,
                     ""placements"":[{""instrument"":0,""start"":0,""length"":48000,""async"":false,""volume"":0}]}
                ]
            }");
            var clips = new[]
            {
                new UnityEngine.AudioClip { samples = 240000, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 1521600, frequency = 48000 },
                new UnityEngine.AudioClip { samples = 4200000, frequency = 48000 },
            };

            // (1a) Active loud sync voice ending inside StreamLookahead MUST NOT be misclassified as a deactivated tail
            //      or killed 0.48s early by a quieter (-6 dB) incoming placement!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance ev = StartEvent(0, 0.0);
                Assert(VoicesOf(ev).Count == 4, "SyncLookaheadProtect starts with 4 sync voices");

                // At t=0.52s (StreamLookahead=0.50 -> horizon=1.02s >= 1.00s):
                // EndPlacement(0, 1.00s, 0) sets active[0]=false while pl[0] (+6 dB sync) still plays until 1.00s;
                // pl[4] (-6 dB) triggers at dsp=0.60s overlapping pl[0] -> MUST NOT kill loud pl[0] early!
                UnityEngine.Time.frameCount = 27;
                UnityEngine.AudioSettings.dspTime = 0.52;
                FmodRuntime.Update();
                bool hasLoudSync0 = false, hasQuiet4 = false;
                for (int i = 0; i < VoicesOf(ev).Count; i++)
                {
                    if (VoicesOf(ev)[i].Placement == 0) hasLoudSync0 = true;
                    if (VoicesOf(ev)[i].Placement == 4) hasQuiet4 = true;
                }
                Assert(hasLoudSync0 && !hasQuiet4 && VoicesOf(ev).Count == 4,
                    "loud sync pl[0] ending inside StreamLookahead MUST NOT be killed early by quieter pl[4]");
            }

            // (1b) Rapid Sheet6 Mode 0 -> 1 -> 0 toggle: stale Epoch-1 tails have active[p]==true (Epoch 2)
            //      and MUST be recognized as deactivated tails via Occurrence != Epoch and cleanly replaced by Epoch-2 voices!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance sh = StartEvent(1, 0.0);
                Assert(VoicesOf(sh).Count == 4, "SheetRapidToggle Mode=0 Epoch 1 starts with 4 voices");

                // Switch 0 -> 1 at t=0.12s (leaves 3 Epoch-1 tails + 1 Mode=1 pl[4]).
                UnityEngine.Time.frameCount = 7;
                UnityEngine.AudioSettings.dspTime = 0.12;
                sh.SetParameter(0, 1f);
                FmodRuntime.Update();

                // Rapidly switch 1 -> 0 at t=0.24s (Epoch 2 on pl[0..3]): stale Epoch-1 tails MUST be replaced by Epoch 2!
                UnityEngine.Time.frameCount = 13;
                UnityEngine.AudioSettings.dspTime = 0.24;
                sh.SetParameter(0, 0f);
                FmodRuntime.Update();
                int epoch2Count = 0;
                for (int i = 0; i < VoicesOf(sh).Count; i++)
                {
                    if (VoicesOf(sh)[i].Placement < 4 && VoicesOf(sh)[i].Occurrence == 2) epoch2Count++;
                }
                Assert(VoicesOf(sh).Count == 4 && epoch2Count == 4,
                    "rapid Mode 0->1->0 toggle MUST replace stale Epoch-1 tails with all 4 Epoch-2 voices, got v=" +
                    VoicesOf(sh).Count + " epoch2=" + epoch2Count);
            }

            // (2a) Fire4NonStreamPlus1Stream holding 4 non-stream voices + external MaxEnvStreams cap:
            //      louder -2 dB EnvStream blocked by WindWind MUST set needsRevive=true and revive once WindWind stops!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance wind = StartEvent(2, 0.0);
                Assert(FmodRuntime.ActiveEnvStreams == 2, "ExternalWind2 fills 2/2 MaxEnvStreams");

                UnityEngine.Time.frameCount = 7;
                UnityEngine.AudioSettings.dspTime = 0.12;
                FmodRuntime.Update();
                FmodInstance fc = StartEvent(3, 0.12);
                // Because pl[4] is at 0.20s inside StreamLookahead (0.50s), it triggers at t=0.12s and is blocked by WindWind!
                Assert(VoicesOf(fc).Count == 4, "Fire4NonStreamPlus1Stream holds 4 non-stream voices while WindWind blocks pl[4]");

                // Stop WindWind at t=0.30s -> pl[4] (-2 dB EnvStream) MUST revive and replace pl[3] (-18 dB non-stream)!
                wind.Stop(true);
                Assert(FmodRuntime.ActiveEnvStreams == 0, "WindWind stopped");
                UnityEngine.Time.frameCount = 16;
                UnityEngine.AudioSettings.dspTime = 0.30;
                FmodRuntime.Update();
                bool hasStream4 = false, hasQuiet3 = false;
                for (int i = 0; i < VoicesOf(fc).Count; i++)
                {
                    if (VoicesOf(fc)[i].Placement == 4) hasStream4 = true;
                    if (VoicesOf(fc)[i].Placement == 3) hasQuiet3 = true;
                }
                Assert(hasStream4 && !hasQuiet3 && VoicesOf(fc).Count == 4 && FmodRuntime.ActiveEnvStreams == 1,
                    "blocked louder EnvStream pl[4] MUST revive and replace -18 dB pl[3] once WindWind stops");
            }

            // (2b) Louder replacement (+4.5 dB) shed by 100 ms open-budget storm MUST set needsRevive=true and revive once window clears!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance ev = StartEvent(4, 0.0);
                Assert(VoicesOf(ev).Count == 4, "LouderBudgetShed starts with 4 initial voices");

                // At t=0.12s (lookahead 0.12 -> horizon 0.24 >= 0.22s where pl[4] +4.5 dB triggers):
                // Saturate HardBudget (10) first so pl[4] is shed by open-rate budget!
                UnityEngine.Time.frameCount = 7;
                UnityEngine.AudioSettings.dspTime = 0.12;
                for (int k = 0; k < FmodRuntime.VitaVoiceOpenHardBudget; k++)
                {
                    var fill = StartEvent(9, 0.12);
                    fill.Stop(true);
                }
                FmodRuntime.Update();
                bool hasPl4DuringStorm = false;
                for (int i = 0; i < VoicesOf(ev).Count; i++) if (VoicesOf(ev)[i].Placement == 4) hasPl4DuringStorm = true;
                Assert(!hasPl4DuringStorm && VoicesOf(ev).Count == 4, "pl[4] shed during HardBudget storm without killing pl[3]");

                // Past 100 ms window (t=0.25s): pl[4] (+4.5 dB) MUST revive and replace pl[3] (-10 dB)!
                UnityEngine.Time.frameCount = 14;
                UnityEngine.AudioSettings.dspTime = 0.25;
                FmodRuntime.Update();
                bool hasPl4After = false, hasPl3After = false;
                for (int i = 0; i < VoicesOf(ev).Count; i++)
                {
                    if (VoicesOf(ev)[i].Placement == 4) hasPl4After = true;
                    if (VoicesOf(ev)[i].Placement == 3) hasPl3After = true;
                }
                Assert(hasPl4After && !hasPl3After && VoicesOf(ev).Count == 4,
                    "louder +4.5 dB replacement shed by open-budget storm MUST revive once 100 ms window clears");
            }

            // (2c) Revive() preserves needsRevive for a blockedByStreamCap placement when another placement revives on the same tick!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                // ExternalWind1Loud holds 1/2 env streams at +10 dB.
                FmodInstance extLoud = StartEvent(7, 0.0);
                // Start ReviveMixedSameTick virtualized (Volume=0) so all 5 placements are Triggered & missing.
                var rev = new FmodInstance();
                rev.Reset(FmodRuntime.Events[5]);
                rev.Volume = 0f;
                rev.StartAt(0.0, 0);
                Assert(VoicesOf(rev).Count == 0, "ReviveMixedSameTick starts virtualized");

                // Unmute at t=0.20s (outside initial open window):
                // Revive() spawns pl[0] (+6 stream, filling 2/2 envStreams!), pl[3] (-1 non-stream), pl[1] (-10 non-stream),
                // and pl[2] (-12 non-stream) = 4 voices, while pl[4] (-2 stream) hits blockedByStreamCap on the SAME tick!
                UnityEngine.Time.frameCount = 11;
                UnityEngine.AudioSettings.dspTime = 0.20;
                rev.Volume = 1f;
                FmodRuntime.Update();
                Assert(VoicesOf(rev).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                    "Revive() spawned 4 voices (1 stream + 3 non-stream) while pl[4] hit blockedByStreamCap");

                // Now stop ExternalWind1Loud at t=0.40s -> needsRevive MUST still be true so pl[4] (-2 stream) revives
                // and replaces pl[2] (-12 non-stream)!
                extLoud.Stop(true);
                UnityEngine.Time.frameCount = 21;
                UnityEngine.AudioSettings.dspTime = 0.40;
                FmodRuntime.Update();
                bool hasStream4 = false, hasQuiet2 = false;
                for (int i = 0; i < VoicesOf(rev).Count; i++)
                {
                    if (VoicesOf(rev)[i].Placement == 4) hasStream4 = true;
                    if (VoicesOf(rev)[i].Placement == 2) hasQuiet2 = true;
                }
                Assert(hasStream4 && !hasQuiet2 && VoicesOf(rev).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                    "Revive() MUST preserve needsRevive for blockedByStreamCap pl[4] so it revives once external stream frees");
            }

            // (3) CanStealExternalStream fallback path: MainEnv holds only a louder stream (+6 dB) + 3 non-stream voices
            //     (-8, -10, -12 dB), while ExternalWind1Quiet holds a quieter stealable stream (-2 dB).
            //     When MainEnv triggers +3 dB EnvStream (pl[4]), it MUST replace its own -12 dB non-stream voice and
            //     steal ONLY ExternalWind1Quiet's -2 dB stream (keeping its own +6 dB stream untouched, 4 voices, ZERO self double-eviction)!
            {
                SetupPool(24, data, clips);
                Field(typeof(FmodRuntime), "isVita").SetValue(null, true);
                FmodRuntime.BurstCoalesceEnabled = true;
                UnityEngine.Time.frameCount = 1;
                UnityEngine.AudioSettings.dspTime = 0.0;
                FmodInstance extQuiet = StartEvent(6, 0.0);
                Assert(VoicesOf(extQuiet).Count == 1 && FmodRuntime.ActiveEnvStreams == 1, "ExternalWind1Quiet holds 1 env stream (-2 dB)");

                UnityEngine.Time.frameCount = 7;
                UnityEngine.AudioSettings.dspTime = 0.12;
                FmodRuntime.Update();
                FmodInstance mainEnv = StartEvent(8, 0.12);
                // At t=0.12s, StreamLookahead (0.50s) crosses pl[4] (+3 dB stream at 0.20s) right after pl[0..3] (+6 stream, -8, -10, -12) fill 4 slots!
                Assert(VoicesOf(extQuiet).Count == 0, "ExternalWind1Quiet's -2 dB stream was stolen by MainEnv's +3 dB stream");
                Assert(VoicesOf(mainEnv).Count == 4 && FmodRuntime.ActiveEnvStreams == 2,
                    "MainEnv MUST keep 4 voices & 2 envStreams (ZERO self double-eviction), got v=" +
                    VoicesOf(mainEnv).Count + " env=" + FmodRuntime.ActiveEnvStreams);
                bool hasOwn6 = false, hasNew3 = false, hasQuiet12 = false;
                for (int i = 0; i < VoicesOf(mainEnv).Count; i++)
                {
                    int pl = VoicesOf(mainEnv)[i].Placement;
                    if (pl == 0) hasOwn6 = true;
                    if (pl == 4) hasNew3 = true;
                    if (pl == 3) hasQuiet12 = true;
                }
                Assert(hasOwn6 && hasNew3 && !hasQuiet12,
                    "MainEnv MUST keep +6 dB stream pl[0], gain +3 dB stream pl[4], and replace only -12 dB non-stream pl[3]");
            }
        }

        // Regression: equal-tier, equal-volume voice ties break by oldest StartDsp, and non-reviving triggers
        // (gain >= victim.CompareVolume) steal the oldest equal-gain voice while reviving triggers still keep
        // anti-thrash hysteresis (must strictly exceed victim.CompareVolume * 1.05).
        static void TestEqualVolumeOldestTieBreakSteal()
        {
            var data = FmodJson.Deserialize(@"{
                ""buses"":[
                    {""path"":""bus:/"",""parent"":-1,""volume"":0},
                    {""path"":""bus:/SFX"",""parent"":0,""volume"":0},
                    {""path"":""bus:/SFX/Enemy"",""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""samples"":240000,""rate"":48000,""channels"":1,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""probability"":100}
                ],
                ""events"":[
                    {""path"":""event:/2D/SoundEvents/Enemy/EqualGainSfx"",""snapshot"":-1,""length"":240000,""bus"":2,""oneshot"":false,""volume"":0,
                     ""placements"":[
                        {""instrument"":0,""start"":0,""length"":240000,""async"":false,""volume"":0}
                     ]}
                ]
            }");
            var clips = new[] { new UnityEngine.AudioClip { samples = 240000, frequency = 48000 } };
            SetupPool(2, data, clips);
            Field(typeof(FmodRuntime), "isVita").SetValue(null, false);
            FmodRuntime.BurstCoalesceEnabled = false;

            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 1.0;
            FmodInstance oldest = StartEvent(0, 1.0);

            UnityEngine.Time.frameCount = 2;
            UnityEngine.AudioSettings.dspTime = 2.0;
            FmodInstance newer = StartEvent(0, 2.0);
            Assert(VoicesOf(oldest).Count == 1 && VoicesOf(newer).Count == 1, "pool filled with 2 equal-gain voices");

            // Reviving trigger with equal gain MUST NOT steal (preserves anti-thrash hysteresis).
            int tier = VoicesOf(oldest)[0].StealTier;
            float eqGain = VoicesOf(oldest)[0].CompareVolume;
            Assert(!FmodRuntime.CanAllocate(false, false, tier, eqGain, true),
                "reviving trigger at equal volume must NOT steal");

            // Non-reviving trigger with equal gain MUST steal the OLDEST voice (StartDsp=1.0), leaving newer (StartDsp=2.0) playing!
            Assert(FmodRuntime.CanAllocate(false, false, tier, eqGain, false),
                "non-reviving trigger at equal volume must be allowed to steal");
            UnityEngine.Time.frameCount = 3;
            UnityEngine.AudioSettings.dspTime = 3.0;
            FmodInstance fresh = StartEvent(0, 3.0);
            Assert(VoicesOf(fresh).Count == 1, "fresh equal-gain trigger acquired a voice");
            Assert(VoicesOf(oldest).Count == 0, "oldest equal-gain voice (StartDsp=1.0) was stolen");
            Assert(VoicesOf(newer).Count == 1, "newer equal-gain voice (StartDsp=2.0) remained playing");
        }

        static int Main()
        {
            try
            {
                TestCutsceneAndBgmReviveAfterBurst();
                TestNoPrematureFinishInLookaheadTail();
                TestFutureScheduledPlacementRevive();
                TestPartialPlacementReviveNoDuplicate();
                TestOneShotNoRestartAndHysteresis();
                TestLoopTransitionCrossfadeReviveAtStreamCap();
                TestAttackEnvelopeHysteresisNoPingPong();
                TestMultiInstrumentRevivePreservesLeafRandomsAndOffset();
                TestAsyncOneShotPauseAndResume();
                TestStolenStreamRevivesInLookaheadTail();
                TestPauseBeforeLoopCrossfadePreservesOutgoingGain();
                TestSeekWhilePausedTriggersAsyncOneShotOnResume();
                TestLateTickFlushesNonPendingStartWithoutDoubleDt();
                TestScenePreloadPinsUntilSceneUnloaded();
                TestSeekInLateTickDoesNotDoubleCountDt();
                TestLateTickParentVolumeReachesChildSameFrame();
                TestVitaInactivePreloadBudgetCountsCachedUnpinnedClips();
                TestLateTickCompetingMaxInstances1KeepsNewer();
                TestEmptyTempoQuantizedTransitionAndGridBoundary();
                TestMusicBusProtectionFadingOutStealAndSourcePriority();
                TestFadeInNoSelfStealAndNoNearSilentOrSameFrameReviveThrash();
                TestStreamReviveCooldownAndFreeSlotOnlyNoPingPong();
                TestRapidFireLoopBurstStandbyPromotionAndCooldownOrdering();
                TestStandbyInaudibleAndPausedActiveDemotion();
                TestStopFadeOutBurstRespectsStandbyCapAndMaxInstances();
                TestStoppedLoopingSourcesReleaseSlotsPromptly();
                TestStandbyListenerMovePromotePauseFadeAndTrim();
                TestStandbyBusResumeMuteTrimPausedFadeAndJitter();
                TestHysteresisSilentNoAmbienceStealAndShortOneshotFuturePlacement();
                TestOneshotBurstCoalescingAndSameFrameDedup();
                TestVitaMultiPlacementCapAndVoiceOpenRateBudget();
                TestVitaAudioReviewRegressions();
                TestPlayerFeedbackStealTierAndSourcePriority();
                TestVitaMaxVoicesStreamsAndEnvStreamCap();
                TestVitaPerInstanceVoiceFanOutCapAndZeroHotPathAlloc();
                TestVitaInstanceCapLoopsCrossfadesPhasesSheetsAndMixedStreams();
                TestVitaInstanceCapDeactivatedTailReviveAndExternalStreamFallback();
                TestEqualVolumeOldestTieBreakSteal();
                Console.WriteLine("VOICE_REVIVE_OK");
                return 0;
            }
            catch (Exception e)
            {
                Console.Error.WriteLine(e);
                return 1;
            }
        }
    }
}
