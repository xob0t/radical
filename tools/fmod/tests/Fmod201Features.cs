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

            // Reset runtime and native state so each test runs isolated.
            FmodRuntime.Data = null;
            FieldInfo fNatInit = typeof(FmodNative).GetField("initialized", BindingFlags.NonPublic | BindingFlags.Static);
            if (fNatInit != null) fNatInit.SetValue(null, false);
            var fSlots = (List<FmodInstance>)typeof(FmodNative).GetField("slots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fSlots.Clear();
            var fGens = (List<int>)typeof(FmodNative).GetField("generations", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fGens.Clear();
            var fFree = (Stack<int>)typeof(FmodNative).GetField("freeSlots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);
            fFree.Clear();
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
            int spectrumWindowRequested = -1;
            FmodRuntime.TestClearBusEffectsSink = delegate(int busId, bool reset) { };
            FmodRuntime.TestSetBusSink = delegate(int busId, int parentId, float gain, float post) { };
            FmodRuntime.TestBusTapSink = delegate(int busId, bool enabled)
            {
                tapCalls.Add(busId + ":" + (enabled ? "on" : "off"));
            };
            FmodRuntime.TestBusSpectrumSource = delegate(int busId, float[] dst, int winType)
            {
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
            Assert(spectrumBusRequested == radioBus.MixerBusId && spectrumWindowRequested == 3, "Spectrum queried on Radio bus with window=3");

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
            Assert(FmodNative.FMOD5_DSP_Release(dspHandle) == 0, "DSP Release");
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

        // 6. Zero-time transition cycle guard in FmodInstance.Plan() (ping-pong, self-loop, delayed cycle, valid chain).
        static void TestZeroTimeTransitionCycleGuard()
        {
            const string json = @"{
                ""banks"":[""Master""],
                ""buses"":[{""path"":""bus:/"",""guid"":[2,0,0,0],""parent"":-1,""volume"":0}],
                ""clips"":[
                    {""path"":""Master/0000_a"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":0,""name"":""a"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false},
                    {""path"":""Master/0001_b"",""bank"":""Master"",""bankFile"":""Master.bank"",""subsound"":1,""name"":""b"",""samples"":96000,""rate"":48000,""channels"":2,""stream"":false}
                ],
                ""instruments"":[
                    {""kind"":0,""clip"":0,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100},
                    {""kind"":0,""clip"":1,""loopCount"":0,""volume"":0,""pitch"":0,""probability"":100}
                ],
                ""events"":[
                    {
                        ""path"":""event:/PingPong"",""guid"":[50,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":48000,""async"":false,""sheet"":false,""volume"":0},
                            {""instrument"":1,""start"":48000,""length"":48000,""async"":false,""sheet"":false,""volume"":0}
                        ],
                        ""transitions"":[
                            {""start"":0,""end"":48000,""destination"":48000,""chance"":100},
                            {""start"":48000,""end"":96000,""destination"":0,""chance"":100}
                        ]
                    },
                    {
                        ""path"":""event:/SelfLoop"",""guid"":[51,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":48000,""async"":false,""sheet"":false,""volume"":0}
                        ],
                        ""transitions"":[
                            {""start"":0,""end"":48000,""destination"":0,""chance"":100}
                        ]
                    },
                    {
                        ""path"":""event:/ValidChain"",""guid"":[52,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":144000,""oneshot"":false,
                        ""placements"":[
                            {""instrument"":1,""start"":96000,""length"":48000,""async"":false,""sheet"":false,""volume"":0}
                        ],
                        ""transitions"":[
                            {""start"":0,""end"":48000,""destination"":48000,""chance"":100},
                            {""start"":48000,""end"":96000,""destination"":96000,""chance"":100}
                        ]
                    },
                    {
                        ""path"":""event:/DelayedCycle"",""guid"":[53,0,0,0],
                        ""snapshot"":-1,""bus"":0,""length"":96000,""oneshot"":false,
                        ""placements"":[
                            {""instrument"":0,""start"":0,""length"":24000,""async"":false,""sheet"":false,""volume"":0},
                            {""instrument"":1,""start"":48000,""length"":48000,""async"":false,""sheet"":false,""volume"":0}
                        ],
                        ""transitions"":[
                            {""start"":24000,""end"":24000,""destination"":48000,""chance"":100},
                            {""start"":48000,""end"":96000,""destination"":24000,""chance"":100}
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

            var segField = typeof(FmodInstance).GetField("segments", BindingFlags.NonPublic | BindingFlags.Instance);
            var planDspField = typeof(FmodInstance).GetField("planDsp", BindingFlags.NonPublic | BindingFlags.Instance);
            var slots = (List<FmodInstance>)typeof(FmodNative).GetField("slots", BindingFlags.NonPublic | BindingFlags.Static).GetValue(null);

            // 1. Unconditional ping-pong [0,48000)->48000 <-> [48000,96000)->0 must break after 1 jump, not spin 8x!
            IntPtr desc, inst;
            Assert(FmodNative.M_System_GetEvent(sys, "event:/PingPong", out desc) == 0, "GetEvent PingPong");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance PingPong");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start PingPong");
            FmodRuntime.LateTick();
            FmodInstance managed = slots[slots.Count - 1];
            int segs = (int)segField.GetValue(managed);
            double planDsp = (double)planDspField.GetValue(managed);
            int pos;
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos PingPong");
            Assert(pos == 1000, "PingPong must land at 48000 (1000ms) after breaking cycle, got " + pos);
            Assert(segs == 1, "PingPong must drain cleanly to 1 segment after breaking cycle, got " + segs);
            Assert(UnityEngine.AudioSource.TotalPlays <= 2, "PingPong must not spin 8x spawning voices, got " + UnityEngine.AudioSource.TotalPlays);
            Assert(planDsp > 0.0, "PingPong must advance planDsp to horizon instead of stalling at 0, got " + planDsp);
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop PingPong");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release PingPong");

            // 2. Self-loop [0,48000)->0 must skip zero-time self-jump and play placement 0 cleanly!
            Assert(FmodNative.M_System_GetEvent(sys, "event:/SelfLoop", out desc) == 0, "GetEvent SelfLoop");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance SelfLoop");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start SelfLoop");
            FmodRuntime.LateTick();
            managed = slots[slots.Count - 1];
            Assert((int)segField.GetValue(managed) == 1, "SelfLoop must not emit self-jump segments");
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "SelfLoop plays placement once, got " + UnityEngine.AudioSource.TotalPlays);
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop SelfLoop");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release SelfLoop");

            // 3. Valid non-cyclic 2-hop zero-time chain (0 -> 48000 -> 96000) must still complete both hops!
            Assert(FmodNative.M_System_GetEvent(sys, "event:/ValidChain", out desc) == 0, "GetEvent ValidChain");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance ValidChain");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start ValidChain");
            FmodRuntime.LateTick();
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos ValidChain");
            Assert(pos == 2000, "ValidChain must follow 0->48000->96000 (2000ms), got " + pos);
            Assert(UnityEngine.AudioSource.TotalPlays == 1, "ValidChain spawns placement at 96000, got " + UnityEngine.AudioSource.TotalPlays);
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop ValidChain");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release ValidChain");

            // 4. Delayed cycle: advance to 24000 -> jumps to 48000 -> region [48000,96000)->24000 must NOT bounce back at same dsp!
            Assert(FmodNative.M_System_GetEvent(sys, "event:/DelayedCycle", out desc) == 0, "GetEvent DelayedCycle");
            Assert(FmodNative.FMOD_Studio_EventDescription_CreateInstance(desc, out inst) == 0, "CreateInstance DelayedCycle");
            UnityEngine.AudioSource.TotalPlays = 0;
            Assert(FmodNative.FMOD_Studio_EventInstance_Start(inst) == 0, "Start DelayedCycle");
            FmodRuntime.LateTick();
            UnityEngine.Time.frameCount++;
            UnityEngine.AudioSettings.dspTime = 0.55; // crosses 0.5s (24000 samples)
            FmodNative.FMOD_Studio_System_Update(sys);
            Assert(FmodNative.FMOD_Studio_EventInstance_GetTimelinePosition(inst, out pos) == 0, "GetPos DelayedCycle");
            Assert(pos >= 1000 && pos < 1200, "DelayedCycle must land at 48000 (1000ms) and not bounce back to 24000, got " + pos);
            Assert(UnityEngine.AudioSource.TotalPlays == 2, "DelayedCycle must play 2 voices (0 and 48000), got " + UnityEngine.AudioSource.TotalPlays);
            Assert(FmodNative.FMOD_Studio_EventInstance_Stop(inst, 1) == 0, "Stop DelayedCycle");
            Assert(FmodNative.FMOD_Studio_EventInstance_Release(inst) == 0, "Release DelayedCycle");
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
                TestZeroTimeTransitionCycleGuard();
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
