using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;

// Pure-C# minimal Unity stubs so Fmod201Features runs without external Unity DLLs.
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
        public static int TotalPlays;
        public static int TotalStops;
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
        public void Play() { isPlaying = true; TotalPlays++; }
        public void PlayScheduled(double time) { isPlaying = true; TotalPlays++; }
        public void SetScheduledEndTime(double time) { }
        public void Stop() { isPlaying = false; TotalStops++; }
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
    static class Fmod201Features
    {
        static void Assert(bool cond, string msg)
        {
            if (!cond) throw new Exception("ASSERT FAILED: " + msg);
        }

        static string ReadUtf8Z(IntPtr p)
        {
            if (p == IntPtr.Zero) return null;
            int len = 0;
            while (Marshal.ReadByte(p, len) != 0) len++;
            byte[] buf = new byte[len];
            Marshal.Copy(p, buf, 0, len);
            return Encoding.UTF8.GetString(buf);
        }

        static IntPtr Utf8Ptr(string s)
        {
            byte[] b = Encoding.UTF8.GetBytes(s);
            IntPtr p = Marshal.AllocHGlobal(b.Length + 1);
            Marshal.Copy(b, 0, p, b.Length);
            Marshal.WriteByte(p, b.Length, 0);
            return p;
        }

        static void ResetRuntime(string json)
        {
            FmodConfig.LoadEventsJson = delegate { return json; };
            FmodConfig.GetFsb5Key = null;
            FmodRuntime.TestFsb5KeySink = null;
            FmodRuntime.TestBusTapSink = null;
            FmodRuntime.TestBusSpectrumSource = null;
            FmodRuntime.TestClearBusEffectsSink = null;
            FmodRuntime.TestSetBusSink = null;
            FmodRuntime.TestSetSourceBusSink = null;
            FmodRuntime.TestSetBusSendSink = null;

            // Reset runtime and native state so each test runs isolated.
            FmodRuntime.Data = null;
            FieldInfo fNatInit = typeof(FmodNative).GetField("initialized", BindingFlags.NonPublic | BindingFlags.Static);
            if (fNatInit != null) fNatInit.SetValue(null, false);
            FieldInfo fBusTap = typeof(FmodRuntime).GetField("busTapAvailable", BindingFlags.NonPublic | BindingFlags.Static);
            if (fBusTap != null) fBusTap.SetValue(null, true);
            var fSlots = (List<FmodInstance>)typeof(FmodNative).GetField("slots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fSlots.Clear();
            var fGens = (List<int>)typeof(FmodNative).GetField("generations", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fGens.Clear();
            var fFree = (Stack<int>)typeof(FmodNative).GetField("freeSlots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fFree.Clear();
            var fDspSlots = typeof(FmodNative).GetField("dspSlots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fDspSlots.GetType().GetMethod("Clear").Invoke(fDspSlots, null);
            var fDspGens = (List<int>)typeof(FmodNative).GetField("dspGenerations", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fDspGens.Clear();
            var fFreeDsp = (Stack<int>)typeof(FmodNative).GetField("freeDspSlots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fFreeDsp.Clear();
            var fBusDsps = (Dictionary<int, List<int>>)typeof(FmodNative).GetField("busAttachedDsps", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fBusDsps.Clear();
            var fUpdating = (List<FmodInstance>)typeof(FmodRuntime).GetField("updating", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fUpdating.Clear();
            var fFreeVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("freeVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fFreeVoices.Clear();
            var fUsedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fUsedVoices.Clear();
            var fLast = typeof(FmodRuntime).GetField("lastUpdateFrame", BindingFlags.NonPublic | BindingFlags.Static);
            if (fLast != null) fLast.SetValue(null, -1);
            UnityEngine.AudioSource.TotalPlays = 0;
            UnityEngine.AudioSource.TotalStops = 0;
        }

        static void InstallMockClips(int count)
        {
            var clips = new UnityEngine.AudioClip[count];
            for (int i = 0; i < count; i++)
                clips[i] = new UnityEngine.AudioClip { samples = 96000, frequency = 48000 };
            typeof(FmodRuntime).GetField("clips", BindingFlags.NonPublic | BindingFlags.Static).SetValue(null, clips);
            var fFreeVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("freeVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            if (fFreeVoices.Count == 0)
            {
                for (int i = 0; i < 16; i++)
                    fFreeVoices.Add(new FmodVoice { Source = new UnityEngine.AudioSource() });
            }
        }

        // 1. PARAMETER_DESCRIPTION binary layout: 2.01 (no trailing guid) vs 2.03 (with guid) + 2.01 entry points.
        static void TestAbi201Vs203AndEntryPoints()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0}],
                ""parameters"":[{""name"":""Intensity"",""guid"":[10,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":2.5,""global"":true}],
                ""events"":[{
                    ""path"":""event:/Test201"",""guid"":[20,0,0,0],
                    ""snapshot"":-1,""bus"":0,""length"":96000,""minDistance"":2.5,""maxDistance"":35.0,
                    ""is3D"":true
                }]
            }";
            ResetRuntime(json);
            FmodConfig.AbiVersion = FmodAbiVersion.V201;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "System_Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "System_Initialize");

            int size201 = Marshal.SizeOf(typeof(FmodParameterDescription201));
            int size203 = Marshal.SizeOf(typeof(FmodParameterDescription203));
            Assert(size203 == size201 + 16, "2.03 struct must be exactly 16 bytes larger than 2.01 (" + size201 + " vs " + size203 + ")");

            // Write in 2.01 mode with 16 sentinel bytes immediately after the 2.01 struct to prove zero overwrite.
            IntPtr buf201 = Marshal.AllocHGlobal(size201 + 16);
            byte[] pName = Encoding.UTF8.GetBytes("Intensity\0");
            try
            {
                for (int i = 0; i < size201 + 16; i++) Marshal.WriteByte(buf201, i, 0xAB);
                Assert(FmodNative.FMOD_Studio_System_GetParameterDescriptionByName(sys, pName, buf201) == 0, "GetParamDesc 201");
                var d201 = (FmodParameterDescription201)Marshal.PtrToStructure(buf201, typeof(FmodParameterDescription201));
                Assert(ReadUtf8Z(d201.name) == "Intensity", "201 name=" + ReadUtf8Z(d201.name));
                Assert(d201.id.data1 == 1u && d201.id.data2 == 0x52414446u, "201 id");
                Assert(Math.Abs(d201.minimum - 0f) < 1e-5f && Math.Abs(d201.maximum - 10f) < 1e-5f && Math.Abs(d201.defaultvalue - 2.5f) < 1e-5f, "201 range");
                for (int i = 0; i < 16; i++)
                    Assert(Marshal.ReadByte(buf201, size201 + i) == 0xAB, "201 must NOT overwrite trailing byte " + i);

                // Now switch to 2.03 mode and verify trailing 16 guid bytes ARE written (parameter guid [10,0,0,0]).
                FmodConfig.AbiVersion = FmodAbiVersion.V203;
                for (int i = 0; i < size203; i++) Marshal.WriteByte(buf201, i, 0xCD);
                Assert(FmodNative.FMOD_Studio_System_GetParameterDescriptionByName(sys, pName, buf201) == 0, "GetParamDesc 203");
                var d203 = (FmodParameterDescription203)Marshal.PtrToStructure(buf201, typeof(FmodParameterDescription203));
                Assert(d203.guid.Data1 == 10 && d203.guid.Data2 == 0 && d203.guid.Data3 == 0 && d203.guid.Data4 == 0, "203 guid written");
            }
            finally
            {
                Marshal.FreeHGlobal(buf201);
                FmodConfig.AbiVersion = FmodAbiVersion.V201;
            }

            // 2.01 entry points: GetMinimumDistance / GetMaximumDistance / HasCue / TriggerCue
            IntPtr evDesc;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Test201", out evDesc) == 0, "GetEvent");
            float minD, maxD, minPair, maxPair;
            Assert(FmodNative.FMOD_Studio_EventDescription_GetMinimumDistance(evDesc, out minD) == 0, "GetMinimumDistance");
            Assert(FmodNative.FMOD_Studio_EventDescription_GetMaximumDistance(evDesc, out maxD) == 0, "GetMaximumDistance");
            Assert(FmodNative.FMOD_Studio_EventDescription_GetMinMaxDistance(evDesc, out minPair, out maxPair) == 0, "GetMinMaxDistance");
            Assert(Math.Abs(minD - 2.5f) < 1e-5f && Math.Abs(minD - minPair) < 1e-5f, "minD=" + minD);
            Assert(Math.Abs(maxD - 35.0f) < 1e-5f && Math.Abs(maxD - maxPair) < 1e-5f, "maxD=" + maxD);

            bool hasCue, hasSustain;
            Assert(FmodNative.FMOD_Studio_EventDescription_HasCue(evDesc, out hasCue) == 0, "HasCue");
            Assert(FmodNative.FMOD_Studio_EventDescription_HasSustainPoint(evDesc, out hasSustain) == 0, "HasSustainPoint");
            Assert(hasCue == hasSustain, "hasCue matches hasSustain");

            IntPtr inst;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(evDesc, out inst) == 0, "CreateInstance");
            Assert(FmodNative.FMOD_Studio_EventInstance_TriggerCue(inst) == 0, "TriggerCue");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release");
        }

        // 2. EVENT_CALLBACK: TIMELINE_MARKER (ignoring region markers) + TIMELINE_BEAT across tempo changes, loop jump, seek, pause.
        static void TestTimelineMarkerAndBeatCallbacks()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""events"":[{
                    ""path"":""event:/Rhythm"",""guid"":[30,0,0,0],
                    ""snapshot"":-1,""bus"":0,""length"":192000,
                    ""markers"":[
                        {""name"":""intro"",""position"":48000,""region"":false},
                        {""name"":""loopRegion"",""position"":48000,""region"":true},
                        {""name"":""drop"",""position"":96000,""region"":false}
                    ],
                    ""tempos"":[
                        {""position"":0,""bpm"":120,""upper"":4,""lower"":4},
                        {""position"":96000,""bpm"":240,""upper"":3,""lower"":4}
                    ],
                    ""transitions"":[
                        {""start"":144000,""end"":144000,""destination"":48000,""chance"":100}
                    ]
                }]
            }";
            ResetRuntime(json);
            UnityEngine.AudioSettings.dspTime = 0.0;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");

            IntPtr evDesc;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Rhythm", out evDesc) == 0, "GetEvent");

            var markers = new List<string>();
            var beats = new List<string>();
            FmodEventCallback cb = delegate(uint type, IntPtr evPtr, IntPtr paramPtr)
            {
                if (type == FmodNative.CB_TIMELINE_MARKER)
                {
                    var mp = (FmodTimelineMarkerProperties)Marshal.PtrToStructure(paramPtr, typeof(FmodTimelineMarkerProperties));
                    markers.Add(ReadUtf8Z(mp.name) + "@" + mp.position);
                }
                else if (type == FmodNative.CB_TIMELINE_BEAT)
                {
                    var bp = (FmodTimelineBeatProperties)Marshal.PtrToStructure(paramPtr, typeof(FmodTimelineBeatProperties));
                    beats.Add(string.Format("{0}.{1}@{2}:{3}/{4}@{5}",
                        bp.bar, bp.beat, bp.position, bp.timesignatureupper, bp.timesignaturelower, (int)Math.Round(bp.tempo)));
                }
                return 0;
            };

            // Verify EventDescription callback inheritance
            Assert(FmodNative.M_EventDescription_SetCallback(evDesc, cb, FmodNative.CB_TIMELINE_MARKER | FmodNative.CB_TIMELINE_BEAT) == 0, "Desc SetCallback");

            IntPtr inst;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(evDesc, out inst) == 0, "CreateInstance");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start");
            FmodRuntime.LateTick();
            // Beat 1.1 at 0ms fires at start (matching FMOD Studio).
            Assert(beats.Count == 1 && beats[0] == "1.1@0:4/4@120", "start beat: " + string.Join(",", beats.ToArray()));

            // Step 1: 0.0 -> 0.6s (crosses beat 1.2 @ 500ms; no marker yet)
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.6;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(markers.Count == 0, "no markers at 0.6s, got " + string.Join(",", markers.ToArray()));
            Assert(beats.Count == 2 && beats[1] == "1.2@500:4/4@120", "beat at 0.6s: " + string.Join(",", beats.ToArray()));

            // Step 2: 0.6 -> 1.1s (crosses marker 'intro'@1000, ignores region 'loopRegion', crosses beat 1.3@1000)
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 1.1;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(markers.Count == 1 && markers[0] == "intro@1000", "markers at 1.1s: " + string.Join(",", markers.ToArray()));
            Assert(beats.Count == 3 && beats[2] == "1.3@1000:4/4@120", "beats at 1.1s: " + string.Join(",", beats.ToArray()));

            // Step 3: Pause at 1.1s & advance dspTime to 2.0s — no callbacks may fire while paused.
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(inst, true) == 0, "Pause");
            UnityEngine.Time.frameCount++;
            FmodNative.FMOD_Studio_System_Update(sys); // Latch pause at dspTime=1.1
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 2.0;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(markers.Count == 1 && beats.Count == 3, "paused must not fire callbacks");

            // Unpause at dspTime=2.0 (cursor still at 1.1s), advance 1.2s -> cursor 2.3s:
            // crosses beat 1.4@1500, marker 'drop'@2000, tempo-2 beat 2.1@2000 (240 BPM 3/4), beat 2.2@2250.
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(inst, false) == 0, "Unpause");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 2.0;
            FmodNative.FMOD_Studio_System_Update(sys);
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 3.2;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(markers.Count == 2 && markers[1] == "drop@2000", "markers at 2.3s: " + string.Join(",", markers.ToArray()));
            Assert(beats.Contains("1.4@1500:4/4@120"), "beat 1.4@1500 missing: " + string.Join(",", beats.ToArray()));
            Assert(beats.Contains("2.1@2000:3/4@240"), "tempo2 beat 2.1@2000 missing: " + string.Join(",", beats.ToArray()));
            Assert(beats.Contains("2.2@2250:3/4@240"), "tempo2 beat 2.2@2250 missing: " + string.Join(",", beats.ToArray()));

            // Step 4: Advance across loop boundary at 3000ms -> wraps to 1000ms and advances to 1100ms.
            // (2.3s -> 3.0s: beats 2500, 2750, 3000; then wrap to 1000 -> 1100: verify position wrapped!)
            int markersBeforeLoop = markers.Count;
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 4.0;
            FmodNative.FMOD_Studio_System_Update(sys);
            int posAfterLoop;
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out posAfterLoop) == 0, "GetPos after loop");
            Assert(posAfterLoop >= 1050 && posAfterLoop <= 1150, "loop wrapped cursor to ~1100ms, got " + posAfterLoop);
            Assert(beats.Contains("2.3@2500:3/4@240"), "beat 2500 missing: " + string.Join(",", beats.ToArray()));
            Assert(beats.Contains("3.1@2750:3/4@240"), "beat 2750 missing: " + string.Join(",", beats.ToArray()));
            Assert(markers.Count == markersBeforeLoop, "half-open (1000, 1100] must not refire intro@1000");

            // Step 5: Seek forward past 'drop'@2000 via SetTimelinePosition(2100) must NOT fire 'drop'.
            Assert(FmodNative.FMOD_Studio_EventInstance_SetTimelinePosition(inst, 2100) == 0, "Seek 2100");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 4.05;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(markers.Count == markersBeforeLoop, "seek past marker must not fire it");

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release");
        }

        // 3. Core FFT DSP pipeline + on-demand dynamic native bus allocation + C-layout FMOD_DSP_PARAMETER_FFT readback.
        static void TestCoreFftDspAndBusTap()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Radio"",""guid"":[3,0,0,0],""parent"":0,""volume"":0}
                ],
                ""events"":[]
            }";
            ResetRuntime(json);

            var tapCalls = new List<string>();
            int spectrumBusRequested = -1;
            bool inputRequested = false;
            int spectrumWindowRequested = -1;
            FmodRuntime.TestClearBusEffectsSink = delegate(int busId, bool reset) { };
            FmodRuntime.TestSetBusSink = delegate(int busId, int parentId, float gain, float post) { };
            FmodRuntime.TestBusTapSink = delegate(int busId, bool enabled, bool input)
            {
                tapCalls.Add(busId + (input ? ":input:" : ":") + (enabled ? "on" : "off"));
            };
            FmodRuntime.TestBusSpectrumSource = delegate(int busId, float[] dst, int winType, bool input)
            {
                inputRequested = input;
                spectrumBusRequested = busId;
                spectrumWindowRequested = winType;
                for (int i = 0; i < dst.Length; i++) dst[i] = (i == 7) ? 0.75f : 0.01f * (i % 5);
                return dst.Length;
            };

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");

            // bus:/Radio has no dynamics/reverb/sends, so MixerBusId starts at -1 until tapped!
            FmodBus radioBus = FmodRuntime.Buses[1];
            Assert(radioBus.MixerBusId <= 0, "Radio bus initially shares parent (MixerBusId<=0)");

            IntPtr busHandle, cgHandle, dspHandle;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Radio", out busHandle) == 0, "GetBus Radio");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(busHandle, out cgHandle) == 0, "Bus GetChannelGroup");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out dspHandle) == 0, "CreateDSPByType FFT");
            Assert(FmodNative.FMOD5_DSP_SetParameterInt(dspHandle, 0, 512) == 0, "Set FFT windowsize=512");
            Assert(FmodNative.FMOD5_DSP_SetParameterInt(dspHandle, 1, 3) == 0, "Set FFT windowtype=3");

            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(cgHandle, 0, dspHandle) == 0, "ChannelGroup AddDSP");
            Assert(radioBus.MixerBusId > 0, "AddDSP dynamically allocated MixerBusId=" + radioBus.MixerBusId);
            Assert(tapCalls.Count == 1 && tapCalls[0] == radioBus.MixerBusId + ":on", "SetBusTap(on) fired");

            int dspIdx, numDsps;
            Assert(FmodNative.FMOD5_ChannelGroup_GetDSPIndex(cgHandle, dspHandle, out dspIdx) == 0 && dspIdx == 0, "GetDSPIndex=0");
            Assert(FmodNative.FMOD5_ChannelGroup_GetNumDSPs(cgHandle, out numDsps) == 0 && numDsps == 1, "GetNumDSPs=1");

            IntPtr dataPtr;
            uint dataLen;
            Assert(FmodNative.FMOD5_DSP_GetParameterData(dspHandle, 2, out dataPtr, out dataLen, IntPtr.Zero, 0) == 0, "GetParameterData(2)");
            Assert(dataPtr != IntPtr.Zero, "FFT struct ptr non-zero");
            Assert(!inputRequested && spectrumBusRequested == radioBus.MixerBusId && spectrumWindowRequested == 3, "Spectrum queried on Radio bus with window=3");

            // Verify exact C layout of FMOD_DSP_PARAMETER_FFT: int length (0), int numchannels (4), IntPtr[32] spectrum (8)
            int fftLen = Marshal.ReadInt32(dataPtr, 0);
            int fftCh = Marshal.ReadInt32(dataPtr, 4);
            IntPtr ch0Ptr = Marshal.ReadIntPtr(dataPtr, 8);
            IntPtr ch1Ptr = Marshal.ReadIntPtr(dataPtr, 8 + IntPtr.Size);
            Assert(fftLen == 512, "fftLen=" + fftLen);
            Assert(fftCh == 2, "fftCh=" + fftCh);
            Assert(ch0Ptr != IntPtr.Zero && ch1Ptr != IntPtr.Zero, "spectrum[0..1] ptrs non-zero");
            float[] bins = new float[fftLen];
            Marshal.Copy(ch0Ptr, bins, 0, fftLen);
            Assert(Math.Abs(bins[7] - 0.75f) < 1e-6f, "bins[7]=" + bins[7]);
            Assert(Math.Abs(bins[3] - 0.03f) < 1e-6f, "bins[3]=" + bins[3]);

            Assert(FmodNative.FMOD5_ChannelGroup_RemoveDSP(cgHandle, dspHandle) == 0, "RemoveDSP");
            Assert(tapCalls.Count == 2 && tapCalls[1] == radioBus.MixerBusId + ":off", "SetBusTap(off) fired");
            float headroom = FmodRuntime.VoiceHeadroom;
            FmodRuntime.VoiceHeadroom = 4f;
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(cgHandle, -3, dspHandle) == 0, "FFT at input");
            Assert(tapCalls.Count == 3 && tapCalls[2] == radioBus.MixerBusId + ":input:on", "input tap enabled");
            IntPtr other;
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out other) == 0, "create output FFT");
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(cgHandle, 0, other) == 0, "simultaneous output FFT");
            Assert(tapCalls.Count == 4 && tapCalls[3] == radioBus.MixerBusId + ":on", "independent output tap");
            Assert(FmodNative.FMOD5_DSP_GetParameterData(dspHandle, 2, out dataPtr, out dataLen, IntPtr.Zero, 0) == 0,
                   "input spectrum");
            Marshal.Copy(Marshal.ReadIntPtr(dataPtr, 8), bins, 0, fftLen);
            Assert(inputRequested && Math.Abs(bins[7] - 0.75f) < 1e-6f, "input FFT has no output compensation");
            Assert(FmodNative.FMOD5_DSP_Release(other) == 0, "release simultaneous output FFT");
            Assert(tapCalls.Count == 5 && tapCalls[4] == radioBus.MixerBusId + ":off", "only output tap disabled");
            FmodRuntime.VoiceHeadroom = headroom;
            Assert(FmodNative.FMOD5_DSP_Release(dspHandle) == 0, "DSP Release");
            Assert(tapCalls.Count == 6 && tapCalls[5] == radioBus.MixerBusId + ":input:off", "input tap disabled");
            var data = FmodJson.Deserialize(@"{""buses"":[{""dynamics"":[{""kind"":2,""distortion"":0.375}]}]}");
            var fx = data.buses[0].dynamics[0];
            Assert(fx.kind == 2 && fx.distortion == 0.375f, "distortion level read from effect chain");
        }

        // 4. FSB5 key forwarding via FmodConfig.GetFsb5Key and setAdvancedSettings (both managed and C struct paths).
        static void TestFsb5KeyForwarding()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""events"":[]
            }";
            ResetRuntime(json);
            var keys = new List<string>();
            FmodRuntime.TestFsb5KeySink = delegate(string k) { keys.Add(k); };
            FmodConfig.GetFsb5Key = delegate { return "SYNTHETIC_TEST_KEY_1"; };

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(keys.Count == 1 && keys[0] == "SYNTHETIC_TEST_KEY_1", "FmodConfig.GetFsb5Key forwarded");

            // Managed setAdvancedSettings(ref settings, encryptionKey)
            Assert(FmodNative.M_System_SetAdvancedSettings(sys, IntPtr.Zero, "SYNTHETIC_TEST_KEY_2") == 0, "M_SetAdvancedSettings");
            Assert(keys.Count == 2 && keys[1] == "SYNTHETIC_TEST_KEY_2", "M_SetAdvancedSettings forwarded key");

            // C struct FMOD_Studio_System_SetAdvancedSettings(sys, ref ADVANCEDSETTINGS)
            IntPtr keyPtr = Utf8Ptr("SYNTHETIC_TEST_KEY_3");
            IntPtr advPtr = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(FmodStudioAdvancedSettings)));
            try
            {
                var adv = new FmodStudioAdvancedSettings
                {
                    cbsize = Marshal.SizeOf(typeof(FmodStudioAdvancedSettings)),
                    encryptionkey = keyPtr
                };
                Marshal.StructureToPtr(adv, advPtr, false);
                Assert(FmodNative.FMOD_Studio_System_SetAdvancedSettings(sys, advPtr) == 0, "C SetAdvancedSettings");
                Assert(keys.Count == 3 && keys[2] == "SYNTHETIC_TEST_KEY_3", "C SetAdvancedSettings forwarded key");
            }
            finally
            {
                Marshal.FreeHGlobal(advPtr);
                Marshal.FreeHGlobal(keyPtr);
            }
        }

        // 5. Inverted parameter conditions on transitions (continuous) and sheet placements (continuous + discrete).
        static void TestInvertedParameterConditions()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""parameters"":[
                    {""name"":""State"",""guid"":[10,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":0,""global"":false,""discrete"":false},
                    {""name"":""DiscreteMode"",""guid"":[11,0,0,0],""minimum"":0,""maximum"":3,""defaultValue"":0,""global"":false,""discrete"":true}
                ],
                ""clips"":[
                    {""path"":""Master/0000_a"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""a"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""path"":""Master/0001_b"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":1,""name"":""b"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100},
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/OpposingRegions"",""guid"":[40,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":48000,""async"":false,""sheet"":false,""volume"":0},
                            {""instrument"":1,""start"":48000,""length"":48000,""async"":false,""sheet"":false,""volume"":0}
                        ],
                        ""transitions"":[
                            {""start"":0,""end"":48000,""destination"":48000,""parameters"":[0],""minimum"":[0],""maximum"":[0],""invert"":[true],""chance"":100},
                            {""start"":48000,""end"":96000,""destination"":0,""parameters"":[0],""minimum"":[0],""maximum"":[0],""chance"":100}
                        ]
                    },
                    {
                        ""path"":""event:/InvertedSheets"",""guid"":[41,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""parameters"":[0,1],
                        ""placements"":[
                            {""instrument"":2,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":0,""parameters"":[0],""minimum"":[2],""maximum"":[5],""invert"":[true]},
                            {""instrument"":2,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":0,""parameters"":[1],""minimum"":[1],""maximum"":[3],""invert"":[true]}
                        ]
                    }
                ]
            }";
            ResetRuntime(json);
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(2);

            // Part A: Opposing transition regions ([0,0] inverted vs [0,0] normal) must NOT ping-pong!
            IntPtr evDesc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/OpposingRegions", out evDesc) == 0, "GetEvent OpposingRegions");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(evDesc, out inst) == 0, "CreateInstance");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start");
            FmodRuntime.LateTick();

            int pos;
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos 0");
            Assert(pos == 0, "State=0 must stay at 0 (not jump to 48000), got " + pos);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "State=0 must spawn exactly 1 voice, got " + UnityEngine.AudioSource.TotalPlays);

            // Advance 0.2s with State=0: timeline stays in [0, 1000ms), no extra voice spawns.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.2;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos 200");
            Assert(pos >= 190 && pos <= 210, "State=0 advances cleanly to ~200ms, got " + pos);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "No ping-pong voice spawns while State=0, got " + UnityEngine.AudioSource.TotalPlays);

            // Flip State to 1: inverted region [0,0] now holds -> jumps once to 1000ms at planDsp; normal region [0,0] does NOT hold!
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "State", 1f, false) == 0, "Set State=1");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.25;
            FmodNative.FMOD_Studio_System_Update(sys);
            // Advance past the 0.12s lookahead window so Cursor(dspTime) enters the scheduled jump segment.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.40;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos after State=1");
            Assert(pos >= 1000 && pos < 1200, "State=1 must jump to 1000ms region B, got " + pos);
            int playsAfterJump = UnityEngine.AudioSource.TotalPlays;
            Assert(playsAfterJump == 2, "Single jump to region B must spawn 1 new voice (total 2), got " + playsAfterJump);

            // Advance further while State=1: stays in region B without bouncing back.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.55;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos B+150");
            Assert(pos >= 1150 && pos <= 1350, "State=1 advances cleanly in region B, got " + pos);
            Assert(UnityEngine.AudioSource.TotalPlays == playsAfterJump, "No ping-pong while State=1");

            // Flip State back to 0: normal region [0,0] jumps once back to 0ms; inverted region does NOT bounce back.
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "State", 0f, false) == 0, "Set State=0");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.60;
            FmodNative.FMOD_Studio_System_Update(sys);
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.75;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos back to A");
            Assert(pos >= 0 && pos < 200, "State=0 returns to region A, got " + pos);
            Assert(UnityEngine.AudioSource.TotalPlays == playsAfterJump + 1, "Single return jump spawns 1 voice, got " + UnityEngine.AudioSource.TotalPlays);

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop OpposingRegions");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release OpposingRegions");

            // Part B: Continuous [2,5] inverted (val < 2 || val > 5) & discrete [1,3] inverted (val == 0 || val == 3)
            IntPtr sheetDesc, sheetInst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/InvertedSheets", out sheetDesc) == 0, "GetEvent InvertedSheets");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(sheetDesc, out sheetInst) == 0, "CreateInstance sheets");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(sheetInst) == 0, "Start sheets");
            FmodRuntime.LateTick();

            var slots = (List<FmodInstance>)typeof(FmodNative).GetField("slots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            FmodInstance managed = null;
            for (int i = 0; i < slots.Count; i++)
                if (slots[i] != null && slots[i].Event != null && slots[i].Event.Data.path == "event:/InvertedSheets")
                    managed = slots[i];
            Assert(managed != null, "managed InvertedSheets instance found");
            var activeField = typeof(FmodInstance).GetField("active", BindingFlags.NonPublic | BindingFlags.Instance);

            // Default: State=0 (<2 -> active), DiscreteMode=0 (outside [1,3) -> active)
            bool[] act = (bool[])activeField.GetValue(managed);
            Assert(act[0] && act[1], "default State=0, DiscreteMode=0 both inverted sheets active");

            // State=2 (boundary inside [2,5] -> inactive), DiscreteMode=1 (inside [1,3) -> inactive)
            Assert(FmodNative.M_EventInstance_SetParameterByName(sheetInst, "State", 2f, false) == 0, "State=2");
            Assert(FmodNative.M_EventInstance_SetParameterByName(sheetInst, "DiscreteMode", 1f, false) == 0, "DiscreteMode=1");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.60;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(!act[0] && !act[1], "State=2, DiscreteMode=1 both inverted sheets inactive");

            // State=5 (upper boundary inside [2,5] -> inactive), DiscreteMode=2 (inside [1,3) -> inactive)
            Assert(FmodNative.M_EventInstance_SetParameterByName(sheetInst, "State", 5f, false) == 0, "State=5");
            Assert(FmodNative.M_EventInstance_SetParameterByName(sheetInst, "DiscreteMode", 2f, false) == 0, "DiscreteMode=2");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.70;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(!act[0] && !act[1], "State=5, DiscreteMode=2 both inverted sheets inactive");

            // State=5.1 (>5 -> active), DiscreteMode=3 (outside [1,3) -> active)
            Assert(FmodNative.M_EventInstance_SetParameterByName(sheetInst, "State", 5.1f, false) == 0, "State=5.1");
            Assert(FmodNative.M_EventInstance_SetParameterByName(sheetInst, "DiscreteMode", 3f, false) == 0, "DiscreteMode=3");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.80;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(act[0] && act[1], "State=5.1, DiscreteMode=3 both inverted sheets active again");

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(sheetInst, 1) == 0, "Stop InvertedSheets");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(sheetInst) == 0, "Release InvertedSheets");
        }

        // 6. Scheduled child events (future startDsp) must NOT evaluate conditions prematurely at parent start time.
        static void TestScheduledChildDoesNotEvaluateEarly()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""parameters"":[
                    {""name"":""Gate"",""guid"":[20,0,0,0],""minimum"":0,""maximum"":1,""defaultValue"":0,""global"":false,""discrete"":false}
                ],
                ""clips"":[
                    {""path"":""Master/0000_child"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""child"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100},
                    {""kind"":3,""clip"":-1,""event"":0,""loopCount"":0,""volume"":0,""pitch"":0,""delayMin"":2.0,""delayMax"":2.0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/ChildGuarded"",""guid"":[60,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":48000,""oneshot"":true,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":48000,""async"":false,""sheet"":false,""volume"":0,""parameters"":[0],""minimum"":[0],""maximum"":[0]}
                        ]
                    },
                    {
                        ""path"":""event:/ParentDelayedChild"",""guid"":[61,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":192000,""oneshot"":false,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":1,""start"":0,""length"":192000,""async"":false,""sheet"":false,""volume"":0}
                        ]
                    }
                ]
            }";
            ResetRuntime(json);
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);

            // Case A: Child scheduled for t+2.0s; Gate changes from 0 -> 1 at t+0.5s -> child voice must be suppressed cleanly.
            IntPtr desc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/ParentDelayedChild", out desc) == 0, "GetEvent ParentDelayedChild");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance ParentDelayedChild A");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start ParentDelayedChild A");
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == 0, "Scheduled child at t+2.0s must not play at t=0.0s, got " + UnityEngine.AudioSource.TotalPlays);

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.5;
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "Gate", 1f, false) == 0, "Set Gate=1 at t=0.5s");
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 0, "Scheduled child must still have 0 plays at t=0.5s, got " + UnityEngine.AudioSource.TotalPlays);

            double[] checkTimes = new double[] { 1.95, 2.05, 2.50 };
            for (int i = 0; i < checkTimes.Length; i++)
            {
                UnityEngine.Time.frameCount++;
                UnityEngine.AudioSettings.dspTime = checkTimes[i];
                FmodNative.FMOD_Studio_System_Update(sys);
                Assert(UnityEngine.AudioSource.TotalPlays == 0,
                    "Child voice must be suppressed after Gate=1 at 0.5s (t=" + checkTimes[i] + "), got " + UnityEngine.AudioSource.TotalPlays);
            }
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop ParentDelayedChild A");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release ParentDelayedChild A");

            // Case B (positive control): Gate stays 0 -> 0 plays before lookahead of t+2.0s, then plays 1 voice when t+2.0s arrives.
            UnityEngine.AudioSettings.dspTime = 10.0;
            UnityEngine.Time.frameCount++;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance ParentDelayedChild B");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start ParentDelayedChild B");
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == 0, "Positive control must not play early at t=10.0s, got " + UnityEngine.AudioSource.TotalPlays);

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 10.5;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 0, "Positive control must not play early at t=10.5s, got " + UnityEngine.AudioSource.TotalPlays);

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 12.05;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "Positive control must play 1 voice when t+2.0s arrives, got " + UnityEngine.AudioSource.TotalPlays);
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop ParentDelayedChild B");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release ParentDelayedChild B");
        }

        // 7. Timeline scatter instruments guarded by inverted parameter conditions must respect Holds() in Trigger() and Scatter().
        static void TestTimelineScatterInvertedCondition()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""parameters"":[
                    {""name"":""State"",""guid"":[30,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":0,""global"":false,""discrete"":false}
                ],
                ""clips"":[
                    {""path"":""Master/0000_grain"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""grain"",""samples"":48000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100},
                    {""kind"":2,""clip"":-1,""children"":[0],""loopCount"":0,""volume"":0,""pitch"":0,""spawnRate"":100,""intervalMin"":0.05,""intervalMax"":0.05,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/TimelineScatterInverted"",""guid"":[70,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":1,""start"":0,""length"":96000,""async"":false,""sheet"":false,""volume"":0,""parameters"":[0],""minimum"":[0],""maximum"":[0],""invert"":[true]}
                        ]
                    }
                ]
            }";
            ResetRuntime(json);
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);

            IntPtr desc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/TimelineScatterInverted", out desc) == 0, "GetEvent TimelineScatterInverted");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance TimelineScatterInverted A");
            UnityEngine.AudioSource.TotalPlays = 0;

            // Default State=0 -> inverted [0,0] condition is FALSE: 0 voices must spawn across multiple ticks!
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start TimelineScatterInverted A");
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == 0, "Timeline scatterer with false inverted condition must spawn 0 voices at t=0, got " + UnityEngine.AudioSource.TotalPlays);

            double[] falseTimes = new double[] { 0.06, 0.12, 0.20 };
            for (int i = 0; i < falseTimes.Length; i++)
            {
                UnityEngine.Time.frameCount++;
                UnityEngine.AudioSettings.dspTime = falseTimes[i];
                FmodNative.FMOD_Studio_System_Update(sys);
                Assert(UnityEngine.AudioSource.TotalPlays == 0,
                    "Timeline scatterer with false inverted condition must spawn 0 voices at t=" + falseTimes[i] + ", got " + UnityEngine.AudioSource.TotalPlays);
            }

            // Flip State=1 -> inverted [0,0] condition becomes TRUE while inside [0,96000): voices must spawn cleanly!
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "State", 1f, false) == 0, "Set State=1");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.30;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays >= 1, "Timeline scatterer must spawn when inverted condition becomes true, got " + UnityEngine.AudioSource.TotalPlays);
            int playsAfterFirst = UnityEngine.AudioSource.TotalPlays;

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.40;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays > playsAfterFirst, "Timeline scatterer must continue spawning while condition remains true");

            // Flip State=0 -> inverted condition becomes FALSE again: spawning must stop immediately!
            int playsBeforeSuppress = UnityEngine.AudioSource.TotalPlays;
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "State", 0f, false) == 0, "Set State=0");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.50;
            FmodNative.FMOD_Studio_System_Update(sys);
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.60;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == playsBeforeSuppress,
                "Timeline scatterer must stop spawning when inverted condition turns false again, got " + UnityEngine.AudioSource.TotalPlays + " vs " + playsBeforeSuppress);

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop TimelineScatterInverted A");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release TimelineScatterInverted A");

            // Fresh start with State=1 already true on entry -> spawns immediately!
            UnityEngine.AudioSettings.dspTime = 1.0;
            UnityEngine.Time.frameCount++;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance TimelineScatterInverted B");
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "State", 1f, false) == 0, "Set State=1 before start");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start TimelineScatterInverted B");
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "Fresh start with true inverted condition must spawn 1 voice immediately, got " + UnityEngine.AudioSource.TotalPlays);
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop TimelineScatterInverted B");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release TimelineScatterInverted B");
        }

        // 8. Sheet scatterer pause/resume: 5s scatter interval + 100ms pause restores the existing grain (1 play, no duplicate)
        //    and continues scattering on schedule after the shifted interval elapses.
        static void TestSheetScatterPauseResume()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""parameters"":[
                    {""name"":""State"",""guid"":[31,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":1,""global"":false,""discrete"":false}
                ],
                ""clips"":[
                    {""path"":""Master/0000_grain"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""grain"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100},
                    {""kind"":2,""clip"":-1,""children"":[0],""loopCount"":0,""volume"":0,""pitch"":0,""spawnRate"":100,""intervalMin"":5.0,""intervalMax"":5.0,""probability"":100},
                    {""kind"":2,""clip"":-1,""children"":[0],""loopCount"":0,""volume"":0,""pitch"":0,""spawnRate"":100,""intervalMin"":5.0,""intervalMax"":5.0,""probability"":50},
                    {""kind"":2,""clip"":-1,""children"":[0],""loopCount"":-1,""volume"":0,""pitch"":0,""spawnRate"":100,""intervalMin"":5.0,""intervalMax"":5.0,""probability"":50}
                ],
                ""events"":[
                    {
                        ""path"":""event:/SheetScatterPause"",""guid"":[71,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":20,""oneshot"":false,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":1,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":0,""parameters"":[0],""minimum"":[0],""maximum"":[0],""invert"":[true]}
                        ]
                    },
                    {
                        ""path"":""event:/SheetScatterProb"",""guid"":[72,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":20,""oneshot"":false,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":2,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":0,""parameters"":[0],""minimum"":[0],""maximum"":[0],""invert"":[true]}
                        ]
                    },
                    {
                        ""path"":""event:/SheetScatterProbLoop"",""guid"":[73,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":20,""oneshot"":false,
                        ""parameters"":[0],
                        ""placements"":[
                            {""instrument"":3,""start"":0,""length"":0,""async"":true,""sheet"":true,""volume"":0,""parameters"":[0],""minimum"":[0],""maximum"":[0],""invert"":[true]}
                        ]
                    }
                ]
            }";
            ResetRuntime(json);
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);

            IntPtr desc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/SheetScatterPause", out desc) == 0, "GetEvent SheetScatterPause");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance SheetScatterPause");
            UnityEngine.AudioSource.TotalPlays = 0;

            // t=0.0: State=1 satisfies inverted [0,0] -> spawns 1 grain; next scatter scheduled at t=5.0s.
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start SheetScatterPause");
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "Initial sheet scatter must spawn 1 grain, got " + UnityEngine.AudioSource.TotalPlays);

            // t=0.05: Pause while grain #1 is playing.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.05;
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(inst, true) == 0, "Pause SheetScatterPause");
            FmodNative.FMOD_Studio_System_Update(sys);

            // t=0.15 (100ms pause): Resume -> RestorePausedAsyncVoices restores grain #1 (exactly 1 play, no duplicate grain!).
            UnityEngine.AudioSource.TotalPlays = 0;
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.15;
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(inst, false) == 0, "Resume SheetScatterPause");
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "Resuming paused sheet scatterer must produce exactly 1 voice play (no duplicate grain), got " + UnityEngine.AudioSource.TotalPlays);

            // t=1.0: Still well before the shifted 5.10s scatter interval -> no extra grain yet.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 1.0;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "Sheet scatterer must not spawn early before interval elapses, got " + UnityEngine.AudioSource.TotalPlays);

            // t=5.15: After shifted 5.10s scatter interval -> scatterer must still spawn grain #2 cleanly!
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 5.15;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 2, "Resumed sheet scatterer must spawn next grain after interval elapses, got " + UnityEngine.AudioSource.TotalPlays);

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop SheetScatterPause");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release SheetScatterPause");

            // Second scenario: sheet scatterer starts ineligible (State=0), pauses, condition becomes
            // true while paused (State=1), then resumes -> must trigger immediately on resume and keep scattering!
            IntPtr inst2;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst2) == 0, "CreateInstance SheetScatterPause2");
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst2, "State", 0f, false) == 0, "Set State=0");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst2) == 0, "Start SheetScatterPause2");
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == 0, "Ineligible sheet scatterer must start silent, got " + UnityEngine.AudioSource.TotalPlays);

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.05;
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(inst2, true) == 0, "Pause SheetScatterPause2");
            FmodNative.FMOD_Studio_System_Update(sys);

            // Flip condition true while paused.
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst2, "State", 1f, false) == 0, "Set State=1 while paused");

            // Resume at 0.15s -> newly eligible scatterer must trigger immediately (1 play) and keep scattering at 5.15s & 10.15s.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.15;
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(inst2, false) == 0, "Resume SheetScatterPause2");
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "Newly eligible sheet scatterer must spawn on resume, got " + UnityEngine.AudioSource.TotalPlays);

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 5.20;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 2, "Newly eligible sheet scatterer must spawn grain #2 at 5.20s, got " + UnityEngine.AudioSource.TotalPlays);

            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 10.30;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(UnityEngine.AudioSource.TotalPlays == 3, "Newly eligible sheet scatterer must spawn grain #3 at 10.30s, got " + UnityEngine.AudioSource.TotalPlays);

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst2, 1) == 0, "Stop SheetScatterPause2");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst2) == 0, "Release SheetScatterPause2");

            // Third scenario: eligible sheet scatterer (both loopCount=0 and loopCount=-1) fails a 50%
            // probability roll before pause; pausing and resuming must NOT reroll probability!
            string[] probEvents = new string[] { "event:/SheetScatterProb", "event:/SheetScatterProbLoop" };
            for (int pe = 0; pe < probEvents.Length; pe++)
            {
                IntPtr descProb;
                Assert(FmodNative.M_System_GetEvent(sys, probEvents[pe], out descProb) == 0, "GetEvent " + probEvents[pe]);
                int rejectedCount = 0;
                for (int attempt = 0; attempt < 32; attempt++)
                {
                    IntPtr instP;
                    Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descProb, out instP) == 0, "CreateInstance " + probEvents[pe]);
                    UnityEngine.AudioSettings.dspTime = 0.0;
                    UnityEngine.Time.frameCount++;
                    UnityEngine.AudioSource.TotalPlays = 0;
                    Assert(FmodNative.FMOD_Studio_EventInstance_Start(instP) == 0, "Start " + probEvents[pe]);
                    FmodRuntime.LateTick();
                    if (UnityEngine.AudioSource.TotalPlays == 0)
                    {
                        rejectedCount++;
                        // Pause and resume 8 times — must never reroll probability and play a grain!
                        for (int r = 0; r < 8; r++)
                        {
                            UnityEngine.Time.frameCount++;
                            UnityEngine.AudioSettings.dspTime += 0.05;
                            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(instP, true) == 0, "Pause " + probEvents[pe]);
                            FmodNative.FMOD_Studio_System_Update(sys);
                            UnityEngine.Time.frameCount++;
                            UnityEngine.AudioSettings.dspTime += 0.05;
                            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(instP, false) == 0, "Resume " + probEvents[pe]);
                            FmodNative.FMOD_Studio_System_Update(sys);
                        }
                        Assert(UnityEngine.AudioSource.TotalPlays == 0,
                            probEvents[pe] + " rejected by probability must stay silent across pause/resume, got " + UnityEngine.AudioSource.TotalPlays);
                    }
                    Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instP, 1) == 0, "Stop " + probEvents[pe]);
                    Assert(FmodNative.FMOD_Studio_EventInstance_Release(instP) == 0, "Release " + probEvents[pe]);
                    if (rejectedCount >= 4) break;
                }
                Assert(rejectedCount >= 4, "Expected at least 4 probability-rejected 50% trials for " + probEvents[pe] + ", got " + rejectedCount);
            }
        }

        static void TestInterruptedBusUpdate()
        {
            ResetRuntime(@"{""buses"":[
                {""path"":""bus:/"",""parent"":-1,""volume"":0},
                {""path"":""bus:/Child"",""parent"":0,""volume"":0}]}");
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            IntPtr sys, master;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.M_System_GetBus(sys, "bus:/", out master) == 0, "master");
            Assert(FmodRuntime.AcquireBusTap(FmodRuntime.Buses[0], false), "master tap");
            var previous = FmodConfig.SkipCleanBusUpdates;
            try
            {
                FmodConfig.SkipCleanBusUpdates = delegate { return true; };
                FmodRuntime.Update();
                var failure = new InvalidOperationException();
                FmodRuntime.TestSetBusSink = delegate { throw failure; };
                try
                {
                    FmodNative.FMOD_Studio_Bus_SetVolume(master, 0.5f);
                    Assert(false, "mixer failure swallowed");
                }
                catch (InvalidOperationException ex) { Assert(ex == failure, "same mixer failure"); }
                Assert(FmodRuntime.Buses[0].Gain == 1f && FmodRuntime.Buses[1].Gain == 1f, "rebuild interrupted before committing master or child");
                int retriedBusId = -1;
                float retriedPre = -1f;
                int retryCalls = 0;
                FmodRuntime.TestSetBusSink = delegate(int busId, int parentId, float pre, float post)
                {
                    retryCalls++;
                    retriedBusId = busId;
                    retriedPre = pre;
                };
                FmodRuntime.LateTick();
                Assert(retryCalls == 1 && retriedBusId == FmodRuntime.Buses[0].MixerBusId && Math.Abs(retriedPre - 0.5f) < 1e-4f,
                       "late retry must re-apply native bus gain after failed write");
                Assert(FmodRuntime.Buses[0].Gain == 0.5f && FmodRuntime.Buses[1].Gain == 0.5f && !FmodRuntime.BusesDirty, "late retry");
            }
            finally
            {
                FmodConfig.SkipCleanBusUpdates = previous;
                FmodRuntime.ReleaseBusTap(FmodRuntime.Buses[0], false);
                FmodRuntime.TestSetBusSink = null;
                FmodRuntime.TestClearBusEffectsSink = null;
                FmodRuntime.TestBusTapSink = null;
            }
        }

        // Regression for P1: muted tapped buses (input tap on muted bus, ancestor input tap, output tap on
        // unmuted child of muted parent) must NOT virtualize/free managed voices; detaching the tap restores virtualization.
        static void TestTappedBusPreventsVirtualization()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Radio"",""guid"":[2,0,0,0],""parent"":0,""volume"":0},
                    {""path"":""bus:/Radio/Sub"",""guid"":[3,0,0,0],""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_loop"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""loop"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/RadioLoop"",""guid"":[10,0,0,0],
                        ""snapshot"":-1,""bus"":1,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    },
                    {
                        ""path"":""event:/SubRadioLoop"",""guid"":[11,0,0,0],
                        ""snapshot"":-1,""bus"":2,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            var busParent = new Dictionary<int, int>();
            var busPre = new Dictionary<int, float>();
            var busPost = new Dictionary<int, float>();
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate(int busId, int parentId, float pre, float post)
            {
                busParent[busId] = parentId;
                busPre[busId] = pre;
                busPost[busId] = post;
            };
            FmodRuntime.TestBusTapSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");
            InstallMockClips(1);

            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);

            IntPtr masterBusH, radioBusH, radioCg, fftIn, fftOut;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/", out masterBusH) == 0, "GetBus Master");
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Radio", out radioBusH) == 0, "GetBus Radio");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(radioBusH, out radioCg) == 0, "Radio CG");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out fftIn) == 0, "Create input FFT");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out fftOut) == 0, "Create output FFT");

            // Attach input FFT tap on bus:/Radio and start events on bus:/Radio and child bus:/Radio/Sub.
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, -3, fftIn) == 0, "Add input FFT");
            IntPtr descRadio, instRadio, descSub, instSub;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/RadioLoop", out descRadio) == 0, "GetEvent RadioLoop");
            Assert(FmodNative.M_System_GetEvent(sys, "event:/SubRadioLoop", out descSub) == 0, "GetEvent SubRadioLoop");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descRadio, out instRadio) == 0, "Create RadioLoop");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descSub, out instSub) == 0, "Create SubRadioLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instRadio) == 0, "Start RadioLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instSub) == 0, "Start SubRadioLoop");
            FmodRuntime.LateTick();
            Assert(usedVoices.Count == 2, "Both tapped-bus voices started, got " + usedVoices.Count);

            // Mute bus:/Radio (gain == 0): both Radio and descendant Sub voices MUST stay unvirtualized
            // with non-zero source volume so samples reach Radio's input FFT tap.
            Assert(FmodNative.FMOD_Studio_Bus_SetMute(radioBusH, true) == 0, "Mute Radio");
            for (int step = 0; step < 5; step++)
            {
                UnityEngine.Time.frameCount++;
                UnityEngine.AudioSettings.dspTime += 0.1;
                FmodNative.FMOD_Studio_System_Update(sys);
            }
            Assert(usedVoices.Count == 2, "Input-tapped muted bus must keep both voices alive, got " + usedVoices.Count);
            Assert(usedVoices[0].Source.volume > 0.1f && usedVoices[1].Source.volume > 0.1f,
                   "Input-tapped voices must feed non-zero samples into native bus");

            // Detach input FFT tap while bus:/Radio is still muted -> voices MUST now virtualize and free.
            Assert(FmodNative.FMOD5_ChannelGroup_RemoveDSP(radioCg, fftIn) == 0, "Remove input FFT");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.1;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(usedVoices.Count == 0, "Muted bus without taps must virtualize voices, got " + usedVoices.Count);

            // Re-attach input FFT tap while still muted -> virtualized voices must revive cleanly!
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, -3, fftIn) == 0, "Re-add input FFT");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.1;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(usedVoices.Count == 2, "Re-attaching input FFT tap must revive muted-bus voices, got " + usedVoices.Count);

            // Output tap on unmuted bus:/Radio while ancestor bus:/ is muted must preserve voices AND
            // allocate a native bus on bus:/ so bus:/Radio keeps postGain=1 into bus:/ (feeding output_tap)
            // while bus:/ applies preGain=0 downstream (keeping speakers silent).
            Assert(FmodNative.FMOD5_ChannelGroup_RemoveDSP(radioCg, fftIn) == 0, "Remove input FFT 2");
            Assert(FmodNative.FMOD_Studio_Bus_SetMute(radioBusH, false) == 0, "Unmute Radio");
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, 0, fftOut) == 0, "Add output FFT");
            Assert(FmodNative.FMOD_Studio_Bus_SetMute(masterBusH, true) == 0, "Mute Master");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.1;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(usedVoices.Count == 2, "Output-tapped child of muted ancestor must keep voices alive, got " + usedVoices.Count);
            FmodBus masterBus = FmodRuntime.Buses[0];
            FmodBus radioBus = FmodRuntime.Buses[1];
            Assert(masterBus.MixerBusId > 0 && radioBus.MixerBusId > 0 && radioBus.ParentNativeBus == masterBus,
                   "Output tap on child bus must route through native parent bus");
            Assert(busParent[radioBus.MixerBusId] == masterBus.MixerBusId &&
                   Math.Abs(busPre[radioBus.MixerBusId] - 1f) < 1e-4f &&
                   Math.Abs(busPost[radioBus.MixerBusId] - 1f) < 1e-4f,
                   "Output-tapped child bus must keep pre=1, post=1 into native parent so output FFT tap stays non-silent");
            Assert(busParent[masterBus.MixerBusId] == 0 && Math.Abs(busPre[masterBus.MixerBusId]) < 1e-4f,
                   "Muted ancestor native bus must carry pre=0 downstream so speaker output stays silent");

            Assert(FmodNative.FMOD5_DSP_Release(fftIn) == 0, "Release fftIn");
            Assert(FmodNative.FMOD5_DSP_Release(fftOut) == 0, "Release fftOut");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instRadio, 1) == 0, "Stop RadioLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instRadio) == 0, "Release RadioLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instSub, 1) == 0, "Stop SubRadioLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instSub) == 0, "Release SubRadioLoop");
        }

        // Regression for P1: dynamically allocating a tapped native bus must re-route already-playing voices
        // to the newly allocated native bus (via SetSourceBus) instead of leaving them unrouted until respawn.
        static void TestDynamicTapReroutesLiveVoices()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Radio"",""guid"":[2,0,0,0],""parent"":0,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_loop"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""loop"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/RadioLoop"",""guid"":[10,0,0,0],
                        ""snapshot"":-1,""bus"":1,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            var routeEvents = new List<string>();
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate(UnityEngine.AudioSource src, int busId, float scale)
            {
                routeEvents.Add(busId + ":" + scale.ToString("0.##", System.Globalization.CultureInfo.InvariantCulture));
            };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");
            InstallMockClips(1);

            FmodBus radioBus = FmodRuntime.Buses[1];
            Assert(radioBus.MixerBusId <= 0, "Radio starts without dedicated native bus");

            // Start loop BEFORE attaching FFT DSP.
            IntPtr desc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/RadioLoop", out desc) == 0, "GetEvent");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start");
            FmodRuntime.LateTick();

            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            Assert(usedVoices.Count == 1 && usedVoices[0].BusId == 0, "Initial playing voice is unrouted (bus 0)");
            int playsBeforeTap = UnityEngine.AudioSource.TotalPlays;
            routeEvents.Clear();

            // Attach FFT DSP mid-playback: allocates radioBus.MixerBusId dynamically.
            IntPtr radioBusH, radioCg, dspH;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Radio", out radioBusH) == 0, "GetBus Radio");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(radioBusH, out radioCg) == 0, "GetChannelGroup");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out dspH) == 0, "Create FFT");
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, -3, dspH) == 0, "AddDSP input FFT");
            Assert(radioBus.MixerBusId > 0, "Dynamic native bus allocated");

            // Next LateTick must re-route the ALREADY-PLAYING voice without respawning it!
            FmodRuntime.LateTick();
            Assert(UnityEngine.AudioSource.TotalPlays == playsBeforeTap, "Existing loop voice must not respawn");
            Assert(usedVoices.Count == 1 && usedVoices[0].BusId == radioBus.MixerBusId,
                   "Existing playing voice must be re-routed to new MixerBusId=" + radioBus.MixerBusId + ", got " + usedVoices[0].BusId);
            Assert(routeEvents.Count == 1 && routeEvents[0].StartsWith(radioBus.MixerBusId + ":"),
                   "SetSourceBus must be called for the live voice, got " + string.Join(",", routeEvents.ToArray()));

            Assert(FmodNative.FMOD5_DSP_Release(dspH) == 0, "Release FFT");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release");
        }

        // Regression for P2: LateTick must flush previously-clean sibling instances that get dirtied
        // mid-pass by another instance's timeline callback (no 1-frame pause/volume slip).
        static void TestLateTickDrainsCallbackDirtiedSiblings()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0}],
                ""clips"":[
                    {""path"":""Master/0000_tone"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""tone"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/Driver"",""guid"":[20,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""markers"":[{""name"":""cue"",""position"":24000,""region"":false}]
                    },
                    {
                        ""path"":""event:/Sibling"",""guid"":[21,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);

            IntPtr descDriver, descSib, instDriver, instPauseSib, instVolSib;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Driver", out descDriver) == 0, "GetEvent Driver");
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Sibling", out descSib) == 0, "GetEvent Sibling");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descDriver, out instDriver) == 0, "Create Driver");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descSib, out instPauseSib) == 0, "Create PauseSib");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descSib, out instVolSib) == 0, "Create VolSib");

            bool callbackFired = false;
            FmodEventCallback cb = delegate(uint type, IntPtr evPtr, IntPtr paramPtr)
            {
                if (type == FmodNative.CB_TIMELINE_MARKER)
                {
                    callbackFired = true;
                    FmodNative.FMOD_Studio_EventInstance_SetPaused(instPauseSib, true);
                    FmodNative.FMOD_Studio_EventInstance_SetVolume(instVolSib, 0.25f);
                }
                return 0;
            };
            Assert(FmodNative.M_EventInstance_SetCallback(instDriver, cb, FmodNative.CB_TIMELINE_MARKER) == 0, "SetCallback");

            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instDriver) == 0, "Start Driver");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instPauseSib) == 0, "Start PauseSib");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instVolSib) == 0, "Start VolSib");
            FmodRuntime.LateTick();

            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            Assert(usedVoices.Count == 2, "Both sibling voices active, got " + usedVoices.Count);

            // Advance frame & run Update() at t=0.2s so all 3 instances are completely CLEAN on this frame.
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.2;
            FmodRuntime.Update();
            Assert(!callbackFired, "Marker at 0.5s has not fired at t=0.2s");

            // Now advance dspTime past 0.5s within the SAME frame and dirty ONLY instDriver (both siblings are clean!).
            UnityEngine.AudioSettings.dspTime = 0.6;
            Assert(FmodNative.FMOD_Studio_EventInstance_SetVolume(instDriver, 0.9f) == 0, "Dirty Driver only");
            FmodRuntime.LateTick();

            Assert(callbackFired, "Driver marker callback must fire during LateTick");
            // Both previously clean siblings MUST have been flushed in the SAME LateTick:
            // instPauseSib stopped its voice (only 1 voice left) and instVolSib updated its source volume to 0.25.
            Assert(usedVoices.Count == 1, "Paused sibling voice must stop in same LateTick, got " + usedVoices.Count);
            Assert(Math.Abs(usedVoices[0].Source.volume - 0.25f) < 0.01f,
                   "Volume-changed sibling must apply 0.25 in same LateTick, got " + usedVoices[0].Source.volume);

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instDriver, 1) == 0, "Stop Driver");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instDriver) == 0, "Release Driver");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instPauseSib, 1) == 0, "Stop PauseSib");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instPauseSib) == 0, "Release PauseSib");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instVolSib, 1) == 0, "Stop VolSib");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instVolSib) == 0, "Release VolSib");
        }

        // Regression for P2: failed tap acquisition (e.g. dynamic bus pool exhausted) must not decrement
        // another successful attachment's tap refcount when the failed attachment is later detached.
        static void TestFailedTapAcquisitionDoesNotLeakRelease()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Radio"",""guid"":[2,0,0,0],""parent"":0,""volume"":0}
                ],
                ""events"":[]
            }";
            ResetRuntime(json);
            var tapCalls = new List<string>();
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate(int busId, bool enabled, bool input)
            {
                tapCalls.Add(busId + (input ? ":input:" : ":") + (enabled ? "on" : "off"));
            };

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");

            var freePool = (Stack<int>)typeof(FmodRuntime).GetField("freeDynamicBuses", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            var savedIds = new List<int>(freePool);
            freePool.Clear();

            IntPtr radioBusH, radioCg, dspFailed, dspGood;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Radio", out radioBusH) == 0, "GetBus Radio");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(radioBusH, out radioCg) == 0, "GetChannelGroup");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out dspFailed) == 0, "Create dspFailed");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out dspGood) == 0, "Create dspGood");

            // Attach dspFailed while dynamic bus pool is empty -> tap acquisition fails.
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, -3, dspFailed) == 0, "AddDSP dspFailed");
            FmodBus radioBus = FmodRuntime.Buses[1];
            Assert(radioBus.MixerBusId <= 0 && radioBus.InputTapRefCount == 0 && tapCalls.Count == 0,
                   "Exhausted pool must fail tap acquisition cleanly");

            // Restore pool capacity, then attach dspGood -> succeeds and enables input tap.
            for (int i = savedIds.Count - 1; i >= 0; i--) freePool.Push(savedIds[i]);
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, -3, dspGood) == 0, "AddDSP dspGood");
            Assert(radioBus.MixerBusId > 0 && radioBus.InputTapRefCount == 1,
                   "dspGood must acquire bus and set InputTapRefCount=1");
            Assert(tapCalls.Count == 1 && tapCalls[0] == radioBus.MixerBusId + ":input:on", "input tap turned on");

            // Detaching/releasing dspFailed MUST NOT decrement dspGood's refcount or disable the tap!
            Assert(FmodNative.FMOD5_ChannelGroup_RemoveDSP(radioCg, dspFailed) == 0, "RemoveDSP dspFailed");
            Assert(FmodNative.FMOD5_DSP_Release(dspFailed) == 0, "Release dspFailed");
            Assert(radioBus.InputTapRefCount == 1 && tapCalls.Count == 1,
                   "Detaching failed tap attachment must preserve active tap refcount=1");

            // Releasing dspGood now cleanly turns the tap off.
            Assert(FmodNative.FMOD5_DSP_Release(dspGood) == 0, "Release dspGood");
            Assert(radioBus.InputTapRefCount == 0 && tapCalls.Count == 2 && tapCalls[1] == radioBus.MixerBusId + ":input:off",
                   "Releasing successful tap attachment disables native tap");
        }

        // Regression for P2: muted tapped voice must maintain tap-aware CompareVolume consistent with
        // VoiceRequestMetrics so weaker same-tier requests cannot steal it and trigger revival churn.
        static void TestMutedTappedVoiceCompareVolumeConsistency()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Radio"",""guid"":[2,0,0,0],""parent"":0,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_tone"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""tone"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/LoudTapped"",""guid"":[30,0,0,0],
                        ""snapshot"":-1,""bus"":1,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    },
                    {
                        ""path"":""event:/QuietUnmuted"",""guid"":[31,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");
            InstallMockClips(1);

            // Restrict the voice pool to a single voice so any steal attempt directly competes with LoudTapped.
            var freeVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("freeVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            while (freeVoices.Count > 1) freeVoices.RemoveAt(freeVoices.Count - 1);
            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);

            IntPtr radioBusH, radioCg, fftIn;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Radio", out radioBusH) == 0, "GetBus Radio");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(radioBusH, out radioCg) == 0, "Radio CG");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out fftIn) == 0, "Create FFT");
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, -3, fftIn) == 0, "Attach input FFT");
            Assert(FmodNative.FMOD_Studio_Bus_SetMute(radioBusH, true) == 0, "Mute Radio");

            IntPtr descLoud, descQuiet, instLoud, instQuiet;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/LoudTapped", out descLoud) == 0, "GetEvent LoudTapped");
            Assert(FmodNative.M_System_GetEvent(sys, "event:/QuietUnmuted", out descQuiet) == 0, "GetEvent QuietUnmuted");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descLoud, out instLoud) == 0, "Create LoudTapped");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descQuiet, out instQuiet) == 0, "Create QuietUnmuted");

            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instLoud) == 0, "Start LoudTapped");
            FmodRuntime.LateTick();
            Assert(usedVoices.Count == 1, "LoudTapped acquired the single pool voice");
            Assert(usedVoices[0].CompareVolume > 0.9f / FmodRuntime.VoiceHeadroom,
                   "Muted input-tapped voice must keep tap-aware CompareVolume, got " + usedVoices[0].CompareVolume);
            int playsBeforeQuiet = UnityEngine.AudioSource.TotalPlays;

            // Start a weaker same-tier voice (volume 0.3) on the unmuted bus: must NOT steal LoudTapped.
            Assert(FmodNative.FMOD_Studio_EventInstance_SetVolume(instQuiet, 0.3f) == 0, "Set QuietUnmuted vol=0.3");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instQuiet) == 0, "Start QuietUnmuted");
            for (int step = 0; step < 3; step++)
            {
                UnityEngine.Time.frameCount++;
                UnityEngine.AudioSettings.dspTime += 0.05;
                FmodNative.FMOD_Studio_System_Update(sys);
            }
            Assert(usedVoices.Count == 1 && usedVoices[0].Owner.Event.Data.path == "event:/LoudTapped",
                   "Weaker same-tier voice must not steal muted tapped voice");
            Assert(UnityEngine.AudioSource.TotalPlays == playsBeforeQuiet,
                   "No steal/revive churn should occur, plays=" + UnityEngine.AudioSource.TotalPlays);

            Assert(FmodNative.FMOD5_DSP_Release(fftIn) == 0, "Release FFT");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instQuiet, 1) == 0, "Stop QuietUnmuted");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instQuiet) == 0, "Release QuietUnmuted");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instLoud, 1) == 0, "Stop LoudTapped");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instLoud) == 0, "Release LoudTapped");
        }

        // Regression for P2: an exception during initial dynamic-bus allocation must return the pool ID
        // and leave eventBusTried false so the next update retries cleanly without leaking bus IDs.
        static void TestDynamicBusAllocationRollbackOnFailure()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_tone"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""tone"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/SendEvent"",""guid"":[40,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""sends"":[0,0],
                        ""placements"":[{""instrument"":0,""start"":48000,""length"":48000,""async"":true,""sheet"":false,""volume"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            FmodRuntime.TestSetBusSendSink = delegate { return true; };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);

            FmodRuntime.EventSends = true;
            var freePool = (Stack<int>)typeof(FmodRuntime).GetField("freeDynamicBuses", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            int poolBefore = freePool.Count;
            Assert(poolBefore > 10, "Dynamic bus pool available");

            IntPtr desc, instH;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/SendEvent", out desc) == 0, "GetEvent SendEvent");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instH) == 0, "Create SendEvent");

            var slots = (List<FmodInstance>)typeof(FmodNative).GetField("slots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            FmodInstance managed = slots[slots.Count - 1];
            FieldInfo fEventBusId = typeof(FmodInstance).GetField("eventBusId", BindingFlags.NonPublic | BindingFlags.Instance);
            FieldInfo fEventBusTried = typeof(FmodInstance).GetField("eventBusTried", BindingFlags.NonPublic | BindingFlags.Instance);

            // 1) Inject a failure on the initial dynamic-bus SetBus call.
            var failure = new InvalidOperationException("injected bus failure");
            bool threw = false;
            FmodRuntime.TestSetBusSink = delegate { throw failure; };
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instH) == 0, "Start SendEvent");
            try
            {
                FmodRuntime.LateTick();
            }
            catch (InvalidOperationException ex)
            {
                threw = (ex == failure);
            }
            Assert(threw, "Injected dynamic-bus allocation failure must propagate");
            Assert(freePool.Count == poolBefore, "Failed dynamic-bus allocation must not leak pool ID (" + freePool.Count + " vs " + poolBefore + ")");
            Assert((int)fEventBusId.GetValue(managed) == 0 && !(bool)fEventBusTried.GetValue(managed),
                   "Failed dynamic-bus allocation must leave eventBusId=0 and eventBusTried=false");

            // 2) SetBus succeeds, but ApplyInstanceSends returns false -> must roll back pool ID and NOT commit.
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetBusSendSink = delegate { return false; };
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.05;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(freePool.Count == poolBefore, "Refused send setup must return pool ID (" + freePool.Count + " vs " + poolBefore + ")");
            Assert((int)fEventBusId.GetValue(managed) == 0 && !(bool)fEventBusTried.GetValue(managed),
                   "Refused send setup must leave eventBusId=0 and eventBusTried=false");

            // 3) ApplyInstanceSends throws -> must roll back pool ID and NOT commit.
            var sendFail = new InvalidOperationException("injected send failure");
            FmodRuntime.TestSetBusSendSink = delegate { throw sendFail; };
            threw = false;
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.05;
            try
            {
                FmodNative.FMOD_Studio_System_Update(sys);
            }
            catch (InvalidOperationException ex)
            {
                threw = (ex == sendFail);
            }
            Assert(threw, "Injected send exception must propagate");
            Assert(freePool.Count == poolBefore, "Throwing send setup must return pool ID");
            Assert((int)fEventBusId.GetValue(managed) == 0 && !(bool)fEventBusTried.GetValue(managed),
                   "Throwing send setup must leave eventBusId=0 and eventBusTried=false");

            // 4) Restore send sink -> retry must allocate cleanly now.
            FmodRuntime.TestSetBusSendSink = delegate { return true; };
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.05;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert((int)fEventBusId.GetValue(managed) > 0 && (bool)fEventBusTried.GetValue(managed),
                   "Retry after transient failure must allocate dynamic event bus cleanly");
            Assert(freePool.Count == poolBefore - 1, "Retry must consume exactly 1 dynamic bus ID");

            // 5) Exception during ReleaseDynamicBuses must clear ownership fields and never double-return ID on retry.
            var releaseFail = new InvalidOperationException("injected release failure");
            FmodRuntime.TestSetBusSink = delegate { throw releaseFail; };
            threw = false;
            try
            {
                FmodNative.FMOD_Studio_EventInstance_Stop(instH, 1);
            }
            catch (InvalidOperationException ex)
            {
                threw = (ex == releaseFail);
            }
            Assert(threw, "Injected release failure must propagate");
            Assert((int)fEventBusId.GetValue(managed) == 0, "Ownership field eventBusId must be cleared before ReleaseDynamicBus throws");
            Assert(freePool.Count == poolBefore, "ReleaseDynamicBus finally must return ID once (" + freePool.Count + " vs " + poolBefore + ")");

            // Retry stop & release after restoring sink -> must NOT double-return the bus ID!
            FmodRuntime.TestSetBusSink = delegate { };
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instH, 1) == 0, "Retry Stop SendEvent");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instH) == 0, "Release SendEvent");
            Assert(freePool.Count == poolBefore, "Retry teardown must not double-return dynamic bus ID (" + freePool.Count + " vs " + poolBefore + ")");
        }

        // Regression for P1: under pool exhaustion, a muted native grandparent -> unmuted non-native parent ->
        // output-tapped child keeps positive parent GainBelowNativeBus (and positive child postGain into grandparent),
        // so managed virtualization must NOT free the child's voice despite parent.Gain == 0.
        static void TestOutputTapUnderMutedNativeGrandparentWithExhaustedPool()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Mid"",""guid"":[2,0,0,0],""parent"":0,""volume"":0},
                    {""path"":""bus:/Mid/Leaf"",""guid"":[3,0,0,0],""parent"":1,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_loop"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""loop"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/LeafLoop"",""guid"":[50,0,0,0],
                        ""snapshot"":-1,""bus"":2,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            var busPost = new Dictionary<int, float>();
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate(int busId, int parentId, float pre, float post) { busPost[busId] = post; };
            FmodRuntime.TestBusTapSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");
            InstallMockClips(1);

            // Give grandparent bus:/ a native bus first, then drain the dynamic pool to ONLY 1 ID
            // (enough for Leaf, NOT enough for Mid).
            IntPtr masterBusH, leafBusH, masterCg, leafCg, masterFft, leafFft;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/", out masterBusH) == 0, "GetBus Master");
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Mid/Leaf", out leafBusH) == 0, "GetBus Leaf");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(masterBusH, out masterCg) == 0, "Master CG");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(leafBusH, out leafCg) == 0, "Leaf CG");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out masterFft) == 0, "Create masterFft");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out leafFft) == 0, "Create leafFft");
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(masterCg, 0, masterFft) == 0, "Allocate Master native bus");
            Assert(FmodNative.FMOD5_DSP_Release(masterFft) == 0, "Release masterFft (Master keeps MixerBusId)");

            var freePool = (Stack<int>)typeof(FmodRuntime).GetField("freeDynamicBuses", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            while (freePool.Count > 1) freePool.Pop();
            Assert(freePool.Count == 1, "Pool reduced to 1 ID");

            // Attach output FFT tap to bus:/Mid/Leaf: consumes the last ID for Leaf; Mid stays non-native.
            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(leafCg, 0, leafFft) == 0, "Add output FFT on Leaf");
            FmodBus masterBus = FmodRuntime.Buses[0];
            FmodBus midBus = FmodRuntime.Buses[1];
            FmodBus leafBus = FmodRuntime.Buses[2];
            Assert(masterBus.MixerBusId > 0 && midBus.MixerBusId <= 0 && leafBus.MixerBusId > 0,
                   "Expected native Master, non-native Mid, native Leaf");
            Assert(leafBus.ParentNativeBus == masterBus, "Leaf routes to native Master through non-native Mid");

            // Mute native grandparent bus:/ (Mid.Gain becomes 0, Mid.GainBelowNativeBus remains 1, Leaf postGain remains 1).
            Assert(FmodNative.FMOD_Studio_Bus_SetMute(masterBusH, true) == 0, "Mute native grandparent Master");
            Assert(midBus.Gain == 0f && Math.Abs(midBus.GainBelowNativeBus - 1f) < 1e-4f,
                   "Mid.Gain=0 while Mid.GainBelowNativeBus=1");
            Assert(Math.Abs(busPost[leafBus.MixerBusId] - 1f) < 1e-4f,
                   "Leaf native postGain stays 1 into muted native grandparent");

            // Start event on Leaf: voice MUST stay alive (not virtualized)!
            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            IntPtr desc, instH;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/LeafLoop", out desc) == 0, "GetEvent LeafLoop");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instH) == 0, "Create LeafLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instH) == 0, "Start LeafLoop");
            FmodRuntime.LateTick();
            for (int step = 0; step < 3; step++)
            {
                UnityEngine.Time.frameCount++;
                UnityEngine.AudioSettings.dspTime += 0.1;
                FmodNative.FMOD_Studio_System_Update(sys);
            }
            Assert(usedVoices.Count == 1, "Output-tapped Leaf under muted native grandparent must stay unvirtualized, got " + usedVoices.Count);

            Assert(FmodNative.FMOD5_DSP_Release(leafFft) == 0, "Release leafFft");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instH, 1) == 0, "Stop LeafLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instH) == 0, "Release LeafLoop");
        }

        // Regression for P2: if ApplyNativeBusTap throws inside AcquireBusTap, newly allocated child AND parent
        // dynamic bus IDs must both be rolled back to freeDynamicBuses.
        static void TestAcquireBusTapRollsBackChildAndParentOnTapFailure()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0},
                    {""path"":""bus:/Radio"",""guid"":[2,0,0,0],""parent"":0,""volume"":0}
                ],
                ""events"":[]
            }";
            ResetRuntime(json);
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestBusTapSink = delegate { throw new InvalidOperationException("tap icall failed"); };

            IntPtr sys, core;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            Assert(FmodNative.FMOD_Studio_System_GetCoreSystem(sys, out core) == 0, "GetCoreSystem");

            var freePool = (Stack<int>)typeof(FmodRuntime).GetField("freeDynamicBuses", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            int poolBefore = freePool.Count;

            IntPtr radioBusH, radioCg, fftOut;
            Assert(FmodNative.M_System_GetBus(sys, "bus:/Radio", out radioBusH) == 0, "GetBus Radio");
            Assert(FmodNative.FMOD_Studio_Bus_GetChannelGroup(radioBusH, out radioCg) == 0, "Radio CG");
            Assert(FmodNative.FMOD5_System_CreateDSPByType(core, 29, out fftOut) == 0, "Create fftOut");

            Assert(FmodNative.FMOD5_ChannelGroup_AddDSP(radioCg, 0, fftOut) == 0, "AddDSP with failing tap icall");
            Assert(FmodRuntime.Buses[0].MixerBusId <= 0 && FmodRuntime.Buses[1].MixerBusId <= 0,
                   "Both parent and child dynamic bus IDs must roll back when ApplyNativeBusTap fails");
            Assert(FmodRuntime.Buses[1].TapRefCount == 0, "TapRefCount must remain 0 on failure");
            Assert(freePool.Count == poolBefore, "Dynamic bus pool must not leak child or parent ID (" + freePool.Count + " vs " + poolBefore + ")");

            Assert(FmodNative.FMOD5_DSP_Release(fftOut) == 0, "Release fftOut");
        }

        // Regression for P2: throwing EnsureTrackBus or RouteVoice during Spawn() or RestorePausedAsyncVoices()
        // must not strand an allocated voice in usedVoices.
        static void TestTrackBusFailureDoesNotStrandAllocatedVoice()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_async"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""async"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/TrackSend"",""guid"":[60,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""trackDynamics"":[{""dynamics"":[],""sends"":[0,0]}],
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0,""trackDynamics"":0}]
                    }
                ]
            }";
            ResetRuntime(json);
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            FmodRuntime.TestSetBusSendSink = delegate { return true; };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);
            FmodRuntime.EventSends = true;

            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            var freePool = (Stack<int>)typeof(FmodRuntime).GetField("freeDynamicBuses", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            int poolBefore = freePool.Count;

            IntPtr desc, instH;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/TrackSend", out desc) == 0, "GetEvent TrackSend");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instH) == 0, "Create TrackSend");

            // Case A: EnsureTrackBus throws during Spawn() -> 0 voices stranded in usedVoices, 0 bus IDs leaked.
            var trackFail = new InvalidOperationException("track bus failure");
            FmodRuntime.TestSetBusSink = delegate { throw trackFail; };
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instH) == 0, "Start TrackSend");
            bool threw = false;
            try { FmodRuntime.LateTick(); }
            catch (InvalidOperationException ex) { threw = (ex == trackFail); }
            Assert(threw, "EnsureTrackBus failure in Spawn must propagate");
            Assert(usedVoices.Count == 0, "Throwing EnsureTrackBus in Spawn must not strand voice in usedVoices, got " + usedVoices.Count);
            Assert(freePool.Count == poolBefore, "Throwing EnsureTrackBus in Spawn must not leak dynamic bus ID");

            // Case B: Fresh instance spawns cleanly, pauses (saving async voice), then RouteVoice throws
            // during RestorePausedAsyncVoices -> voice must be freed cleanly (0 stranded in usedVoices).
            FmodRuntime.TestSetBusSink = delegate { };
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instH, 1) == 0, "Stop TrackSend A");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instH) == 0, "Release TrackSend A");

            IntPtr instH2;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instH2) == 0, "Create TrackSend B");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instH2) == 0, "Start TrackSend B");
            FmodRuntime.LateTick();
            Assert(usedVoices.Count == 1, "TrackSend B spawned cleanly, got " + usedVoices.Count);

            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(instH2, true) == 0, "Pause TrackSend B");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.05;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(usedVoices.Count == 0, "Paused TrackSend B freed its voice");

            var routeFail = new InvalidOperationException("resume route failure");
            FmodRuntime.TestSetSourceBusSink = delegate { throw routeFail; };
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPaused(instH2, false) == 0, "Resume TrackSend B");
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime += 0.05;
            threw = false;
            try { FmodNative.FMOD_Studio_System_Update(sys); }
            catch (InvalidOperationException ex) { threw = (ex == routeFail); }
            Assert(threw, "RouteVoice failure in RestorePausedAsyncVoices must propagate");
            Assert(usedVoices.Count == 0, "Throwing during RestorePausedAsyncVoices must not strand voice in usedVoices, got " + usedVoices.Count);

            FmodRuntime.TestSetSourceBusSink = delegate { };
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instH2, 1) == 0, "Stop TrackSend B");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instH2) == 0, "Release TrackSend B");
            Assert(freePool.Count == poolBefore, "Track bus ID returned cleanly on release");

            // Case C: Allocate() succeeds, EnsureTrackBus() creates a brand-new track bus, and RouteVoice() throws ->
            // BOTH the voice and the newly created track bus must be rolled back (zero pool leak).
            IntPtr instH3;
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out instH3) == 0, "Create TrackSend C");
            FmodRuntime.TestSetSourceBusSink = delegate { throw routeFail; };
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instH3) == 0, "Start TrackSend C");
            threw = false;
            try { FmodRuntime.LateTick(); }
            catch (InvalidOperationException ex) { threw = (ex == routeFail); }
            Assert(threw, "RouteVoice failure after new track bus must propagate");
            Assert(usedVoices.Count == 0, "Case C must not strand voice, got " + usedVoices.Count);
            Assert(freePool.Count == poolBefore, "Case C must roll back newly allocated track bus (" + freePool.Count + " vs " + poolBefore + ")");
            FmodRuntime.TestSetSourceBusSink = delegate { };
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instH3, 1) == 0, "Stop TrackSend C");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instH3) == 0, "Release TrackSend C");
        }

        // Regression for P2: when Allocate() rejects a voice (voice pool / budget refusal), no new dynamic
        // track bus may be reserved, while a pre-existing shared track bus must remain intact.
        static void TestVoiceRejectionDoesNotReserveTrackBus()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0}
                ],
                ""clips"":[
                    {""path"":""Master/0000_tone"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""tone"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":-1,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/Blocker"",""guid"":[70,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0}]
                    },
                    {
                        ""path"":""event:/TrackRejected"",""guid"":[71,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""trackDynamics"":[{""dynamics"":[],""sends"":[0,0]}],
                        ""placements"":[{""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0,""trackDynamics"":0}]
                    },
                    {
                        ""path"":""event:/SharedTrackTwoPlacements"",""guid"":[72,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""trackDynamics"":[{""dynamics"":[],""sends"":[0,0]}],
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":0,""trackDynamics"":0},
                            {""instrument"":0,""start"":0,""length"":96000,""async"":true,""sheet"":false,""volume"":-12,""trackDynamics"":0}
                        ]
                    }
                ]
            }";
            ResetRuntime(json);
            FmodRuntime.TestClearBusEffectsSink = delegate { };
            FmodRuntime.TestSetBusSink = delegate { };
            FmodRuntime.TestSetSourceBusSink = delegate { };
            FmodRuntime.TestSetBusSendSink = delegate { return true; };
            UnityEngine.AudioSettings.dspTime = 0.0;
            UnityEngine.Time.frameCount = 1;

            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);
            FmodRuntime.EventSends = true;

            // Restrict voice pool to 1 voice.
            var freeVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("freeVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            while (freeVoices.Count > 1) freeVoices.RemoveAt(freeVoices.Count - 1);
            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            var freePool = (Stack<int>)typeof(FmodRuntime).GetField("freeDynamicBuses", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            int poolBefore = freePool.Count;

            // Part A: Blocker holds the sole voice at full volume -> weaker TrackRejected is rejected by Allocate()
            // and must NOT consume a dynamic bus ID from freeDynamicBuses!
            IntPtr descBlock, descRej, instBlock, instRej;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Blocker", out descBlock) == 0, "GetEvent Blocker");
            Assert(FmodNative.M_System_GetEvent(sys, "event:/TrackRejected", out descRej) == 0, "GetEvent TrackRejected");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descBlock, out instBlock) == 0, "Create Blocker");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descRej, out instRej) == 0, "Create TrackRejected");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instBlock) == 0, "Start Blocker");
            FmodRuntime.LateTick();
            Assert(usedVoices.Count == 1, "Blocker acquired sole voice");

            Assert(FmodNative.FMOD_Studio_EventInstance_SetVolume(instRej, 0.25f) == 0, "Set TrackRejected vol=0.25");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instRej) == 0, "Start TrackRejected");
            FmodRuntime.LateTick();
            Assert(usedVoices.Count == 1 && usedVoices[0].Owner.Event.Data.path == "event:/Blocker",
                   "TrackRejected voice was rejected by Allocate()");
            Assert(freePool.Count == poolBefore,
                   "Rejected voice must NOT reserve a dynamic track bus (" + freePool.Count + " vs " + poolBefore + ")");

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instRej, 1) == 0, "Stop TrackRejected");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instRej) == 0, "Release TrackRejected");
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instBlock, 1) == 0, "Stop Blocker");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instBlock) == 0, "Release Blocker");

            // Part B: Shared track bus with 2 placements and only 1 voice available: placement 0 allocates the
            // shared track bus and voice; placement 1 is rejected by Allocate() -> shared track bus stays intact!
            IntPtr descShared, instShared;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/SharedTrackTwoPlacements", out descShared) == 0, "GetEvent Shared");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(descShared, out instShared) == 0, "Create Shared");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(instShared) == 0, "Start Shared");
            FmodRuntime.LateTick();
            Assert(usedVoices.Count == 1, "Placement 0 acquired the single voice");
            Assert(freePool.Count == poolBefore - 1, "Shared track bus allocated once and remains intact after placement 1 rejection");
            Assert(usedVoices[0].BusId > 0, "Placement 0 remains routed to shared track bus");

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(instShared, 1) == 0, "Stop Shared");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(instShared) == 0, "Release Shared");
            Assert(freePool.Count == poolBefore, "Shared track bus returned cleanly on teardown");
        }

        static unsafe void TestHotpathCachingAndEdgeInvariants()
        {
            string json = @"{
                ""banks"":[""Master""],
                ""buses"":[
                    {""path"":""bus:/"",""guid"":[1,0,0,0],""parent"":-1,""volume"":0}
                ],
                ""snapshots"":[
                    {""guid"":[2,0,0,0],""priority"":0,""intensity"":100,""buses"":[0],""properties"":[0],""values"":[-12]}
                ],
                ""parameters"":[
                    {""name"":""VolDb"",""guid"":[10,0,0,0],""minimum"":-20,""maximum"":0,""defaultValue"":0,""global"":false,""discrete"":false},
                    {""name"":""PitchSt"",""guid"":[11,0,0,0],""minimum"":-12,""maximum"":12,""defaultValue"":0,""global"":false,""discrete"":false},
                    {""name"":""SnapAmt"",""guid"":[12,0,0,0],""minimum"":0,""maximum"":1,""defaultValue"":1,""global"":false,""discrete"":false},
                    {""name"":""ExtraA"",""guid"":[13,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":1,""global"":false,""discrete"":false},
                    {""name"":""ExtraB"",""guid"":[14,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":2,""global"":false,""discrete"":false},
                    {""name"":""ExtraC"",""guid"":[15,0,0,0],""minimum"":0,""maximum"":10,""defaultValue"":3,""global"":false,""discrete"":false}
                ],
                ""clips"":[
                    {""path"":""Master/0000_a"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""a"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""volume"":0,""pitch"":0,""probability"":100,""loopCount"":0},
                    {""kind"":4,""snapshot"":0,""intensity"":100,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/Test/SpatialAndMix"",
                        ""guid"":[100,0,0,0],
                        ""bus"":0,""snapshot"":-1,""is3D"":true,""oneshot"":false,""length"":144000,
                        ""minDistance"":1,""maxDistance"":10,""rolloff"":1,""volume"":0,""pitch"":0,
                        ""parameters"":[0,1,2,3,4,5],
                        ""automation"":[
                            {""parameter"":0,""property"":0,""x"":[-20,0],""y"":[-20,0]},
                            {""parameter"":1,""property"":1,""x"":[-12,12],""y"":[-12,12]},
                            {""parameter"":2,""property"":3,""x"":[0,1],""y"":[0,1]}
                        ],
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":96000,""async"":false,""sheet"":false,""volume"":0,""automation"":[0,1]},
                            {""instrument"":1,""start"":0,""length"":48000,""async"":false,""sheet"":false,""volume"":0,""automation"":[2]}
                        ]
                    },
                    {
                        ""path"":""event:/Test/StaggeredEdges"",
                        ""guid"":[101,0,0,0],
                        ""bus"":0,""snapshot"":-1,""is3D"":false,""oneshot"":false,""length"":144000,
                        ""minDistance"":1,""maxDistance"":20,""rolloff"":0,""volume"":0,""pitch"":0,
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":24000,""async"":false,""sheet"":false,""volume"":0},
                            {""instrument"":0,""start"":48000,""length"":24000,""async"":false,""sheet"":false,""volume"":0},
                            {""instrument"":0,""start"":96000,""length"":24000,""async"":false,""sheet"":false,""volume"":0}
                        ],
                        ""transitions"":[
                            {""start"":132000,""end"":132000,""destination"":0,""chance"":100}
                        ]
                    }
                ]
            }";

            ResetRuntime(json);
            IntPtr sys;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "Create");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "Init");
            InstallMockClips(1);

            // 1) 3D spatialization cache invalidation + Mix() cached dB/pitch + Snapshot count + >4 param lookup
            FmodRuntime.ListenerSet = true;
            FmodRuntime.ListenerPosition = new UnityEngine.Vector3(0f, 0f, 0f);
            IntPtr desc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Test/SpatialAndMix", out desc) == 0, "GetEvent SpatialAndMix");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance SpatialAndMix");

            // >4 parameter dictionary lookup (case-insensitive + miss)
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "extrac", 7.5f, false) == 0, "SetParameter >4 case-insensitive");
            float pVal, pFinal;
            Assert(FmodNative.M_EventInstance_GetParameterByName(inst, "ExtraC", out pVal, out pFinal) == 0 && Math.Abs(pVal - 7.5f) < 1e-4f, "GetParameter >4");
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "NoSuchParam", 1f, false) != 0, "Missing param returns error");

            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start SpatialAndMix");
            UnityEngine.Time.frameCount = 1;
            UnityEngine.AudioSettings.dspTime = 1.0;
            FmodNative.FMOD_Studio_System_Update(sys);

            // Snapshot placement [0..1s] must be active and updating intensity
            Assert(FmodRuntime.Snapshots.Count == 1, "Snapshot active at t=1.0");
            Assert(Math.Abs(FmodRuntime.Snapshots[0].Intensity - 1f) < 1e-4f, "Snapshot intensity=1");

            // Advance with identical position -> cache hit; gain at dist=0 should be 1.0
            UnityEngine.Time.frameCount = 2;
            UnityEngine.AudioSettings.dspTime = 1.02;
            FmodNative.FMOD_Studio_System_Update(sys);
            float v, fv;
            Assert(FmodNative.FMOD_Studio_EventInstance_GetVolume(inst, out v, out fv) == 0, "GetVolume 0");
            float busGainAtSnap1 = FmodRuntime.Buses[0].Gain;
            Assert(Math.Abs(fv - busGainAtSnap1) < 1e-3f, "Spatial gain=1 at dist=0");

            // Move emitter to x=5.5 (midpoint of linear rolloff [1..10] -> gain = 0.5)
            FmodAttributes attrs = new FmodAttributes();
            attrs.position = new FmodVector { x = 5.5f, y = 0f, z = 0f };
            attrs.forward = new FmodVector { z = 1f };
            attrs.up = new FmodVector { y = 1f };
            Assert(FmodNative.FMOD_Studio_EventInstance_Set3DAttributes(inst, (IntPtr)(&attrs)) == 0, "Set3DAttributes");
            UnityEngine.Time.frameCount = 3;
            UnityEngine.AudioSettings.dspTime = 1.04;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetVolume(inst, out v, out fv) == 0, "GetVolume 5.5");
            Assert(Math.Abs(fv - 0.5f * FmodRuntime.Buses[0].Gain) < 1e-3f, "Spatial cache invalidated on Position change");

            // Mutate FmodRuntime.ListenerPosition directly (no SetListenerAttributes) -> must invalidate cache
            FmodRuntime.ListenerPosition = new UnityEngine.Vector3(5.5f, 0f, 0f);
            UnityEngine.Time.frameCount = 4;
            UnityEngine.AudioSettings.dspTime = 1.06;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetVolume(inst, out v, out fv) == 0, "GetVolume listener moved");
            Assert(Math.Abs(fv - FmodRuntime.Buses[0].Gain) < 1e-3f, "Spatial cache invalidated on direct ListenerPosition write");

            // Move emitter back to (0,0,0), listener at (5.5,0,0), then change MinDistance/MaxDistance
            FmodRuntime.ListenerPosition = new UnityEngine.Vector3(0f, 0f, 0f);
            Assert(FmodNative.FMOD_Studio_EventInstance_SetProperty(inst, 4, 20f) == 0, "SetProperty MaxDistance=20");
            UnityEngine.Time.frameCount = 5;
            UnityEngine.AudioSettings.dspTime = 1.08;
            FmodNative.FMOD_Studio_System_Update(sys);
            float expectedLinear = 1f - (5.5f - 1f) / (20f - 1f);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetVolume(inst, out v, out fv) == 0, "GetVolume maxDist=20");
            Assert(Math.Abs(fv - expectedLinear * FmodRuntime.Buses[0].Gain) < 1e-3f, "Spatial cache invalidated on MaxDistance change");

            // Update automated snapshot intensity (SnapAmt = 0.5) and automated Mix() dB (-6 dB) and pitch (+12 st)
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "SnapAmt", 0.5f, false) == 0, "SnapAmt=0.5");
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "VolDb", -6f, false) == 0, "VolDb=-6");
            Assert(FmodNative.M_EventInstance_SetParameterByName(inst, "PitchSt", 12f, false) == 0, "PitchSt=+12");
            Assert(FmodNative.FMOD_Studio_EventInstance_SetPitch(inst, 1.5f) == 0, "SetPitch=1.5");
            UnityEngine.Time.frameCount = 6;
            UnityEngine.AudioSettings.dspTime = 1.10;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(Math.Abs(FmodRuntime.Snapshots[0].Intensity - 0.5f) < 1e-4f, "Snapshot intensity updated to 0.5");

            var usedVoices = (List<FmodVoice>)typeof(FmodRuntime).GetField("usedVoices", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            Assert(usedVoices.Count == 1, "Expected 1 voice for SpatialAndMix");
            Assert(Math.Abs(usedVoices[0].Ratio - 3.0f) < 1e-3f, "Mix cached pitch updated to 2^(12/12)*1.5=3.0, got " + usedVoices[0].Ratio);
            float expectedVol = FmodRuntime.Decibels(-6f) * expectedLinear * FmodRuntime.Buses[0].Gain;
            Assert(Math.Abs(usedVoices[0].Volume - expectedVol) < 0.01f, "Mix cached dB updated for -6 dB");

            // Advance past snapshot end (t=2.1s, sample 52800 > 48000): snapshot must deactivate cleanly
            UnityEngine.Time.frameCount = 7;
            UnityEngine.AudioSettings.dspTime = 2.10;
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodRuntime.Snapshots.Count == 0, "Snapshot deactivated after placement end");

            // Stop & free voice, then verify voice reuse resets CachedDb / CachedPitchKey
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop SpatialAndMix");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release SpatialAndMix");
            Assert(usedVoices.Count == 0, "Voice freed back to pool");

            // 2) TimelineEdges + nextEdgeIndex across staggered placements, loop transition, and Seek()
            UnityEngine.AudioSource.TotalPlays = 0;
            IntPtr desc2, inst2;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/Test/StaggeredEdges", out desc2) == 0, "GetEvent StaggeredEdges");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc2, out inst2) == 0, "CreateInstance StaggeredEdges");
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst2) == 0, "Start StaggeredEdges");

            double t = 10.0;
            int fr = 100;
            // Step from t=10.0 to t=13.0 in 0.02s increments (150 frames):
            //   pl0 at 0.0s, pl1 at 1.0s, pl2 at 2.0s, loop transition at 2.75s -> pl0 re-triggers!
            for (int step = 0; step < 150; step++)
            {
                UnityEngine.Time.frameCount = fr++;
                UnityEngine.AudioSettings.dspTime = t;
                FmodNative.FMOD_Studio_System_Update(sys);
                if (step == 0)
                {
                    Assert(UnityEngine.AudioSource.TotalPlays == 1, "pl0 triggered at start, got " + UnityEngine.AudioSource.TotalPlays);
                    Assert(usedVoices.Count == 1 && Math.Abs(usedVoices[0].Ratio - 1.0f) < 1e-3f, "Reused voice pitch cache reset to 1.0");
                }
                t += 0.02;
            }
            Assert(UnityEngine.AudioSource.TotalPlays == 4, "Expected 4 triggers (pl0, pl1, pl2, loop->pl0), got " + UnityEngine.AudioSource.TotalPlays);

            // Seek backwards to 700ms (outside 120ms lookahead of pl1 at 1000ms) -> must trigger pl1 on advance!
            int playsBeforeSeek = UnityEngine.AudioSource.TotalPlays;
            Assert(FmodNative.FMOD_Studio_EventInstance_SetTimelinePosition(inst2, 700) == 0, "Seek to 700ms");
            Assert(UnityEngine.AudioSource.TotalPlays == playsBeforeSeek, "No trigger yet at 700ms");
            for (int step = 0; step < 15; step++)
            {
                UnityEngine.Time.frameCount = fr++;
                UnityEngine.AudioSettings.dspTime = t;
                FmodNative.FMOD_Studio_System_Update(sys);
                t += 0.02;
            }
            Assert(UnityEngine.AudioSource.TotalPlays == playsBeforeSeek + 1, "Seek reset nextEdgeIndex and triggered pl1");

            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst2, 1) == 0, "Stop StaggeredEdges");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst2) == 0, "Release StaggeredEdges");
        }

        static unsafe void TestEventDescriptions()
        {
            ResetRuntime(@"{
                ""buses"":[{""path"":""bus:/"",""parent"":-1}],
                ""clips"":[{""stream"":true}],
                ""instruments"":[{""kind"":0,""clip"":0}],
                ""events"":[
                    {""path"":""event:/Conditional"",""snapshot"":-1,""descriptionLength"":96047,
                     ""descriptionOneshot"":false,""length"":48000,""oneshot"":true,""descriptionStream"":true},
                    {""path"":""event:/Bounded"",""snapshot"":-1,""length"":24000,""oneshot"":false,
                     ""descriptionOneshot"":true,""descriptionStream"":false,""placements"":[{""instrument"":0}]},
                    {""path"":""event:/Legacy"",""snapshot"":-1,""length"":72000,""oneshot"":true,
                     ""placements"":[{""instrument"":0}]},
                    {""path"":""snapshot:/Test"",""snapshot"":0,""oneshot"":true},
                    {""guid"":[42,0,0,0],""snapshot"":-1}
                ],""snapshots"":[{""path"":""snapshot:/Test""}]
            }");
            IntPtr sys, desc;
            Assert(FmodNative.FMOD_Studio_System_Create(out sys, 0x00020109u) == 0, "system");
            Assert(FmodNative.FMOD_Studio_System_Initialize(sys, 32, 0u, 0u, IntPtr.Zero) == 0, "initialize");
            string[] paths = { "event:/Conditional", "event:/Bounded", "event:/Legacy", "snapshot:/Test" };
            int[] expectedMs = { 2000, 500, 1500, 0 };
            bool[] expectedOne = { false, true, true, false };
            bool[] expectedStream = { true, false, true, false };
            string path;
            for (int i = 0; i < paths.Length; i++)
            {
                int ms;
                bool one, stream;
                Assert(FmodNative.M_System_GetEvent(sys, paths[i], out desc) == 0, paths[i]);
                Assert(FmodNative.M_EventDescription_GetPath(desc, out path) == 0 && path == paths[i], "named path");
                Assert(FmodNative.FMOD_Studio_EventDescription_GetLength(desc, out ms) == 0 &&
                       ms == expectedMs[i], paths[i] + " length");
                Assert(FmodNative.FMOD_Studio_EventDescription_IsOneshot(desc, out one) == 0 &&
                       one == expectedOne[i], paths[i] + " one-shot");
                Assert(FmodNative.FMOD_Studio_EventDescription_IsStream(desc, out stream) == 0 &&
                       stream == expectedStream[i], paths[i] + " stream");
            }
            var data = FmodRuntime.Events[0].Data;
            Assert(data.length == 48000 && data.oneshot, "scheduler retains playable timing");
            FmodRuntime.EventClips(FmodRuntime.Events[1]);
            Assert(FmodRuntime.Events[1].Streams, "stream budget still follows clip policy");

            var guid = new FmodGuidData { Data1 = 42 };
            Assert(FmodNative.FMOD_Studio_System_GetEventByID(sys, (IntPtr)(&guid), out desc) == 0, "GUID-only event");
            Assert(FmodNative.M_EventDescription_GetPath(desc, out path) == 74 && path == "", "no managed path");
            int retrieved;
            Assert(FmodNative.FMOD_Studio_EventDescription_GetPath(desc, IntPtr.Zero, 0, out retrieved) == 74 &&
                   retrieved == 0, "no native path");
        }

        static int Main()
        {
            try
            {
                TestAbi201Vs203AndEntryPoints();
                TestTimelineMarkerAndBeatCallbacks();
                TestCoreFftDspAndBusTap();
                TestFsb5KeyForwarding();
                TestInvertedParameterConditions();
                TestScheduledChildDoesNotEvaluateEarly();
                TestTimelineScatterInvertedCondition();
                TestSheetScatterPauseResume();
                TestInterruptedBusUpdate();
                TestTappedBusPreventsVirtualization();
                TestDynamicTapReroutesLiveVoices();
                TestLateTickDrainsCallbackDirtiedSiblings();
                TestFailedTapAcquisitionDoesNotLeakRelease();
                TestMutedTappedVoiceCompareVolumeConsistency();
                TestDynamicBusAllocationRollbackOnFailure();
                TestOutputTapUnderMutedNativeGrandparentWithExhaustedPool();
                TestAcquireBusTapRollsBackChildAndParentOnTapFailure();
                TestTrackBusFailureDoesNotStrandAllocatedVoice();
                TestVoiceRejectionDoesNotReserveTrackBus();
                TestHotpathCachingAndEdgeInvariants();
                TestEventDescriptions();
                Console.WriteLine("FMOD_201_FEATURES_OK");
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
