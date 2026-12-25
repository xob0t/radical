using System;
using System.Collections.Generic;
using FMOD.Studio;
using FMODUnity;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.SceneManagement;
using UnityEngine.Timeline;

// Minimal pure-C# stubs of UnityEngine / Unity.Timeline / FMODUnity / Radical.Fmod so we can compile and run
// the real recovered/compat/TimelineFmod.cs without a Unity player.

namespace Radical
{
    public static class Runtime
    {
        public static string Target() { return "pc"; }
    }
}

namespace Radical.Fmod
{
    static class FmodRuntime
    {
        public static bool Quitting = false;
        public static object Data = new object();
        public static Action OnTick;
    }

    static class FmodNative
    {
        public static readonly List<string> PreloadedEvents = new List<string>();
        public static readonly List<int> PreloadedScenes = new List<int>();
        public static readonly List<bool> PreloadBudgets = new List<bool>();
        public static readonly Dictionary<IntPtr, string> HandleToPath = new Dictionary<IntPtr, string>();

        public static void PreloadEventDescription(IntPtr eventdescription, int sceneHandle, bool respectBudget)
        {
            string path;
            if (HandleToPath.TryGetValue(eventdescription, out path))
            {
                PreloadedEvents.Add(path);
                PreloadedScenes.Add(sceneHandle);
                PreloadBudgets.Add(respectBudget);
            }
        }
    }
}

namespace UnityEngine
{
    public struct Vector3
    {
        public static readonly Vector3 zero = new Vector3();
    }

    public static class Mathf
    {
        public static float Abs(float f) { return f < 0f ? -f : f; }
    }

    public enum FindObjectsInactive { Exclude, Include }
    public enum FindObjectsSortMode { None, InstanceID }

    public class Object
    {
        static int nextId = 1;
        public int instanceId = nextId++;
        public static readonly List<PlayableDirector> AllDirectors = new List<PlayableDirector>();
        public static int FindCalls;

        public int GetInstanceID() { return instanceId; }

        public static T[] FindObjectsOfType<T>(bool includeInactive) where T : Object
        {
            return FindObjectsByType<T>(includeInactive ? FindObjectsInactive.Include : FindObjectsInactive.Exclude, FindObjectsSortMode.None);
        }

        public static T[] FindObjectsByType<T>(FindObjectsInactive inactive, FindObjectsSortMode sort) where T : Object
        {
            FindCalls++;
            if (typeof(T) == typeof(PlayableDirector))
            {
                var arr = new T[AllDirectors.Count];
                for (int i = 0; i < AllDirectors.Count; i++) arr[i] = (T)(object)AllDirectors[i];
                return arr;
            }
            return new T[0];
        }
    }

    public class Component : Object
    {
        public GameObject gameObject;

        public T GetComponent<T>() where T : class
        {
            return gameObject != null ? gameObject.GetComponent<T>() : null;
        }
    }

    public class GameObject : Object
    {
        public Scene scene;
        public bool activeSelf = true;
        public readonly List<object> Components = new List<object>();
        public readonly List<GameObject> Children = new List<GameObject>();

        public T GetComponent<T>() where T : class
        {
            for (int i = 0; i < Components.Count; i++)
                if (Components[i] is T) return (T)Components[i];
            return null;
        }

        public T[] GetComponentsInChildren<T>(bool includeInactive) where T : class
        {
            var found = new List<T>();
            CollectComponentsInChildren(this, includeInactive, found);
            return found.ToArray();
        }

        static void CollectComponentsInChildren<T>(GameObject go, bool includeInactive, List<T> found) where T : class
        {
            if (go == null) return;
            if (!includeInactive && !go.activeSelf) return;
            for (int i = 0; i < go.Components.Count; i++)
                if (go.Components[i] is T) found.Add((T)go.Components[i]);
            for (int i = 0; i < go.Children.Count; i++)
                CollectComponentsInChildren(go.Children[i], includeInactive, found);
        }
    }

    public class Animator : Component { }

    public class Rigidbody2D { }

    public static class AudioSettings
    {
        public static double dspTime = 1.0;
    }

    public static class Time
    {
        public static int frameCount = 1;
        public static float deltaTime = 1f / 60f;
        public static float unscaledDeltaTime = 1f / 60f;
        public static float timeScale = 1f;
    }
}

namespace UnityEngine.LowLevel
{
    public struct PlayerLoopSystem
    {
        public Type type;
        public Action updateDelegate;
        public PlayerLoopSystem[] subSystemList;
    }

    public static class PlayerLoop
    {
        public static PlayerLoopSystem Current;
        public static PlayerLoopSystem GetCurrentPlayerLoop() { return Current; }
        public static void SetPlayerLoop(PlayerLoopSystem sys) { Current = sys; }
    }
}

namespace UnityEngine.PlayerLoop
{
    public struct Update
    {
        public struct DirectorUpdate { }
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

        public static void FireLoaded(int handle = 1, string name = "TestScene")
        {
            if (sceneLoaded != null) sceneLoaded(new Scene { handle = handle, name = name }, LoadSceneMode.Single);
        }

        public static void FireUnloaded(int handle = 1, string name = "TestScene")
        {
            if (sceneUnloaded != null) sceneUnloaded(new Scene { handle = handle, name = name });
        }
    }
}

namespace UnityEngine.Playables
{
    public enum PlayState { Paused = 0, Playing = 1 }
    public enum DirectorUpdateMode { DSPClock = 0, GameTime = 1, UnscaledGameTime = 2, Manual = 3 }
    public enum DirectorWrapMode { Hold = 0, Loop = 1, None = 2 }

    public class PlayableDirector : UnityEngine.Component
    {
        public bool isActiveAndEnabled = true;
        public bool playOnAwake = false;
        public PlayState state = PlayState.Playing;
        public DirectorUpdateMode timeUpdateMode = DirectorUpdateMode.GameTime;
        public DirectorWrapMode extrapolationMode = DirectorWrapMode.None;
        public object playableAsset;
        public double initialTime;
        public double duration;
        public double time;
        public bool graphValid = true;
        public int rootCount = 1;
        public bool rootValid = true;
        public double rootSpeed = 1.0;
        public PlayState rootPlayState = PlayState.Playing;
        public readonly Dictionary<object, UnityEngine.Object> Bindings = new Dictionary<object, UnityEngine.Object>();
        public event Action<PlayableDirector> played;

        public PlayableGraph playableGraph { get { return new PlayableGraph { Director = this }; } }

        public void Play()
        {
            state = PlayState.Playing;
            graphValid = true;
            time = initialTime;
            if (played != null) played(this);
        }

        public void Stop()
        {
            state = PlayState.Paused;
            graphValid = false;
            time = 0.0;
        }

        public UnityEngine.Object GetGenericBinding(UnityEngine.Object key)
        {
            UnityEngine.Object val;
            return Bindings.TryGetValue(key, out val) ? val : null;
        }
    }

    public struct PlayableGraph
    {
        public PlayableDirector Director;
        public bool IsValid() { return Director != null && Director.graphValid; }
        public int GetRootPlayableCount() { return Director != null && Director.graphValid ? Director.rootCount : 0; }
        public Playable GetRootPlayable(int index) { return new Playable { Director = index == 0 ? Director : null }; }
    }

    public struct Playable
    {
        public PlayableDirector Director;
    }

    public static class PlayableExtensions
    {
        public static bool IsValid(this Playable p) { return p.Director != null && p.Director.graphValid && p.Director.rootValid; }
        public static double GetSpeed(this Playable p) { return p.Director != null ? p.Director.rootSpeed : 0.0; }
        public static PlayState GetPlayState(this Playable p) { return p.Director != null ? p.Director.rootPlayState : PlayState.Paused; }
    }
}

namespace UnityEngine.Timeline
{
    public class TimelineClip
    {
        public double start;
        public double end;
        public object asset;
    }

    public class TrackAsset : UnityEngine.Object
    {
        public TrackAsset parent;
        public bool muted;
        public readonly List<TimelineClip> Clips = new List<TimelineClip>();
        public IEnumerable<TimelineClip> GetClips() { return Clips; }
    }

    public class ActivationTrack : TrackAsset { }
    public class AnimationTrack : TrackAsset { }

    public class TimelineAsset : UnityEngine.Object
    {
        public readonly List<TrackAsset> Tracks = new List<TrackAsset>();
        public IEnumerable<TrackAsset> GetOutputTracks() { return Tracks; }
    }
}

namespace FMOD
{
    public enum RESULT { OK = 0, ERR_INVALID_HANDLE = 30 }
}

namespace FMOD.Studio
{
    public enum STOP_MODE { ALLOWFADEOUT = 0, IMMEDIATE = 1 }

    public class MockInstanceState
    {
        public string EventPath;
        public bool Started;
        public bool Paused;
        public bool Released;
        public bool Stopped;
        public STOP_MODE StopMode;
        public float Volume = 1f;
        public int TimelinePosMs;
        public int SetPausedCount;
        public int SeekCount;
    }

    public struct EventDescription
    {
        public IntPtr handle;
        public int LengthMs;

        public bool isValid() { return handle != IntPtr.Zero; }
        public FMOD.RESULT getLength(out int length) { length = LengthMs; return FMOD.RESULT.OK; }
    }

    public struct EventInstance
    {
        public MockInstanceState State;

        public bool isValid() { return State != null; }
        public void clearHandle() { State = null; }
        public void set3DAttributes(object attrs) { }
        public void setParameterByID(int id, float value) { }
        public void setVolume(float v) { if (State != null) State.Volume = v; }
        public FMOD.RESULT getTimelinePosition(out int pos)
        {
            if (State == null) { pos = 0; return FMOD.RESULT.ERR_INVALID_HANDLE; }
            pos = State.TimelinePosMs;
            return FMOD.RESULT.OK;
        }
        public void setTimelinePosition(int ms) { if (State != null) { State.TimelinePosMs = ms; State.SeekCount++; } }
        public void setPaused(bool p) { if (State != null) { State.Paused = p; State.SetPausedCount++; } }
        public void start() { if (State != null) State.Started = true; }
        public void stop(STOP_MODE mode) { if (State != null) { State.Stopped = true; State.StopMode = mode; } }
        public void release() { if (State != null) State.Released = true; }
    }
}

namespace FMODUnity
{
    public enum STOP_MODE { AllowFadeout, Immediate, None }

    public struct EventReference
    {
        public string Path;
        public bool IsNull { get { return string.IsNullOrEmpty(Path); } }
    }

    public struct ParamRef
    {
        public int ID;
        public float Value;
    }

    public class ParameterAutomationLink
    {
        public int Slot;
        public int ID;
    }

    public class AutomatableSlots
    {
        public float GetValue(int slot) { return 0f; }
    }

    public class FMODEventPlayableBehavior
    {
        public List<ParameterAutomationLink> ParameterLinks;
        public AutomatableSlots ParameterAutomation = new AutomatableSlots();
    }

    public class FMODEventPlayable
    {
        public EventReference EventReference;
        public STOP_MODE StopType = STOP_MODE.AllowFadeout;
        public ParamRef[] Parameters;
        public FMODEventPlayableBehavior Template;
        public void LinkParameters(EventDescription desc) { }
    }

    public class FMODEventMixerBehaviour
    {
        public float volume = 1f;
    }

    public class FMODEventTrack : UnityEngine.Timeline.TrackAsset
    {
        public FMODEventMixerBehaviour template = new FMODEventMixerBehaviour();
    }

    public class StudioEventEmitter : UnityEngine.Component
    {
        public EventReference EventReference;
    }

    public static class RuntimeUtils
    {
        public static object To3DAttributes(Vector3 v) { return null; }
    }

    public static class RuntimeManager
    {
        public static readonly List<MockInstanceState> Created = new List<MockInstanceState>();
        public static readonly Dictionary<string, int> EventLengthsMs = new Dictionary<string, int>();
        static int nextDescHandle = 1;
        static readonly Dictionary<string, IntPtr> pathToHandle = new Dictionary<string, IntPtr>();

        public static void Reset()
        {
            Created.Clear();
            EventLengthsMs.Clear();
            pathToHandle.Clear();
            Radical.Fmod.FmodNative.PreloadedEvents.Clear();
            Radical.Fmod.FmodNative.PreloadedScenes.Clear();
            Radical.Fmod.FmodNative.PreloadBudgets.Clear();
            Radical.Fmod.FmodNative.HandleToPath.Clear();
        }

        public static EventDescription GetEventDescription(EventReference r)
        {
            IntPtr h;
            if (!pathToHandle.TryGetValue(r.Path, out h))
            {
                h = new IntPtr(nextDescHandle++);
                pathToHandle[r.Path] = h;
                Radical.Fmod.FmodNative.HandleToPath[h] = r.Path;
            }
            int len;
            EventLengthsMs.TryGetValue(r.Path, out len);
            return new EventDescription { handle = h, LengthMs = len };
        }

        public static EventInstance CreateInstance(EventReference r)
        {
            var st = new MockInstanceState { EventPath = r.Path };
            Created.Add(st);
            return new EventInstance { State = st };
        }

        public static void AttachInstanceToGameObject(EventInstance inst, GameObject go) { }
        public static void AttachInstanceToGameObject(EventInstance inst, GameObject go, Rigidbody2D rb) { }
    }
}

namespace Radical.Fmod
{
    static class TimelineFmodPauseTest
    {
        static void Assert(bool cond, string msg)
        {
            if (!cond) throw new Exception("ASSERT FAILED: " + msg);
        }

        static void ResetWorld()
        {
            FmodConfig.IgnoreSceneName = null;
            TimelineFmod.ResetForTests();
            UnityEngine.Object.AllDirectors.Clear();
            RuntimeManager.Reset();
            Time.frameCount = 1;
            Time.deltaTime = 1f / 60f;
            Time.unscaledDeltaTime = 1f / 60f;
            Time.timeScale = 1f;
            AudioSettings.dspTime = 1.0;
        }

        static PlayableDirector MakeDirector(out TimelineClip clip1, out TimelineClip clip2, FMODUnity.STOP_MODE stopMode)
        {
            ResetWorld();
            var p1 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/CutsceneA" }, StopType = stopMode };
            var p2 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/CutsceneB" }, StopType = stopMode };
            clip1 = new TimelineClip { start = 0.0, end = 30.0, asset = p1 };
            clip2 = new TimelineClip { start = 10.0, end = 25.0, asset = p2 };
            var track = new FMODEventTrack();
            track.Clips.Add(clip1);
            track.Clips.Add(clip2);
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 7 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0, rootSpeed = 1.0 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(7);
            RuntimeManager.Created.Clear();
            return dir;
        }

        // Matches real FMODUnity: WaitForDialogueSystem / WaitForInput sets root.SetSpeed(0) while state stays Playing.
        // Active clips MUST keep playing (e.g. Memory08_int_Glitch_DiaHoldLoop) and clips at the held timestamp
        // (e.g. Memory07-2_int_Shout_Name) MUST start!
        static void TestRootSpeedZeroParityWithFmodUnity()
        {
            TimelineClip c1, c2;
            PlayableDirector dir = MakeDirector(out c1, out c2, FMODUnity.STOP_MODE.AllowFadeout);

            // Frame 1: clip1 starts mid-clip at t=2.0.
            dir.time = 2.0;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1, "clip1 started");
            MockInstanceState inst1 = RuntimeManager.Created[0];
            Assert(inst1.Started && !inst1.Paused && !inst1.Stopped && !inst1.Released, "inst1 playing");
            Assert(inst1.TimelinePosMs == 2000, "inst1 started at 2000ms");

            // WaitForDialogueSystem holds timeline via SetSpeed(0) at t=10.0 (start of clip2).
            Time.frameCount++;
            AudioSettings.dspTime += 0.016;
            dir.time = 10.0;
            dir.rootSpeed = 0.0;
            TimelineFmod.Update();
            Assert(!inst1.Paused && !inst1.Stopped && !inst1.Released,
                "SetSpeed(0) must NOT pause active FMOD clip (FMODUnity parity)");
            Assert(RuntimeManager.Created.Count == 2,
                "SetSpeed(0) must NOT block clip2 at dialogue timestamp from starting (FMODUnity parity)");
            MockInstanceState inst2 = RuntimeManager.Created[1];
            Assert(inst2.Started && !inst2.Paused, "inst2 playing during dialogue hold");

            // Multiple frames held at speed 0 stay unpaused and do not re-trigger.
            Time.frameCount++;
            AudioSettings.dspTime += 0.016;
            TimelineFmod.Update();
            Assert(!inst1.Paused && !inst2.Paused && RuntimeManager.Created.Count == 2, "stable during dialogue hold");

            // Resume speed 1.0 and exit clips normally.
            Time.frameCount++;
            AudioSettings.dspTime += 0.016;
            dir.rootSpeed = 1.0;
            dir.time = 26.0;
            TimelineFmod.Update();
            Assert(inst2.Stopped && inst2.Released && inst2.StopMode == FMOD.Studio.STOP_MODE.ALLOWFADEOUT, "inst2 stopped cleanly");
            Assert(!inst1.Stopped, "inst1 still playing at 26.0");

            Time.frameCount++;
            dir.time = 31.0;
            TimelineFmod.Update();
            Assert(inst1.Stopped && inst1.Released, "inst1 stopped cleanly at 31.0");
        }

        static void TestDirectorAndRootPlayStatePauseResume()
        {
            TimelineClip c1, c2;
            PlayableDirector dir = MakeDirector(out c1, out c2, FMODUnity.STOP_MODE.AllowFadeout);
            dir.time = 2.0;
            TimelineFmod.Update();
            MockInstanceState inst1 = RuntimeManager.Created[0];

            // Pause via rootPlayState = Paused.
            Time.frameCount++;
            dir.time = 10.0;
            dir.rootPlayState = PlayState.Paused;
            TimelineFmod.Update();
            Assert(inst1.Paused && !inst1.Stopped && !inst1.Released, "paused on rootPlayState=Paused");
            Assert(RuntimeManager.Created.Count == 1, "clip2 does not start while PlayState.Paused");

            // Resume after time jump: seeks & unpauses inst1, starts clip2.
            Time.frameCount++;
            dir.rootPlayState = PlayState.Playing;
            TimelineFmod.Update();
            Assert(!inst1.Paused && inst1.TimelinePosMs == 10000, "resumed & sought after pause jump");
            Assert(RuntimeManager.Created.Count == 2, "clip2 started on resume");

            // Normal pause/resume without time jump: no redundant seek.
            int seeksBefore = inst1.SeekCount;
            Time.frameCount++;
            dir.time = 12.0;
            TimelineFmod.Update();
            Time.frameCount++;
            dir.rootPlayState = PlayState.Paused;
            TimelineFmod.Update();
            Time.frameCount++;
            dir.rootPlayState = PlayState.Playing;
            dir.time = 12.02;
            TimelineFmod.Update();
            Assert(!inst1.Paused && inst1.SeekCount == seeksBefore, "no redundant seek on normal PlayState pause/resume");

            // Director.Stop() while paused stops & releases immediately.
            Time.frameCount++;
            dir.rootPlayState = PlayState.Paused;
            TimelineFmod.Update();
            Time.frameCount++;
            dir.state = PlayState.Paused;
            dir.graphValid = false;
            TimelineFmod.Update();
            Assert(inst1.Stopped && inst1.Released && inst1.StopMode == FMOD.Studio.STOP_MODE.IMMEDIATE,
                "director.Stop() while paused must stop & release immediately");

            // Disabling director while paused stops & releases immediately.
            dir = MakeDirector(out c1, out c2, FMODUnity.STOP_MODE.AllowFadeout);
            dir.time = 1.0;
            TimelineFmod.Update();
            MockInstanceState instD = RuntimeManager.Created[0];
            dir.rootPlayState = PlayState.Paused;
            TimelineFmod.Update();
            dir.isActiveAndEnabled = false;
            TimelineFmod.Update();
            Assert(instD.Stopped && instD.Released && instD.StopMode == FMOD.Studio.STOP_MODE.IMMEDIATE,
                "disabling director while paused stops immediately");

            // Director.Pause() + seek past clip.end with StopType.None must unpause before release.
            dir = MakeDirector(out c1, out c2, FMODUnity.STOP_MODE.None);
            dir.time = 1.0;
            TimelineFmod.Update();
            MockInstanceState instN = RuntimeManager.Created[0];
            dir.state = PlayState.Paused;
            dir.graphValid = true;
            TimelineFmod.Update();
            Assert(instN.Paused && !instN.Stopped && !instN.Released, "director.Pause() pauses without stopping");
            dir.state = PlayState.Playing;
            dir.time = 35.0;
            TimelineFmod.Update();
            Assert(!instN.Paused && !instN.Stopped && instN.Released, "StopType.None unpauses before release");
        }

        static void TestHoldPassDeferralAlignsStartZeroWithFirstVisualFrame()
        {
            ResetWorld();
            var p0 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/IntroZero" } };
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 0.0, end = 5.0, asset = p0 });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Paused, graphValid = false };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);

            // Case 1: PlayDirector called DURING/AFTER DirectorUpdate (e.g. chained from another director's stopped event).
            Time.frameCount = 10;
            TimelineFmod.NoteDirectorPassStarting();
            TimelineFmod.PlayDirector(dir);
            // Same frame LateTick: director has hold_pass = g_director_pass + 1, NOT visually evaluated yet -> MUST NOT fire!
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 0,
                "Play() during/after DirectorUpdate must defer t==0 clip to next frame (first visual frame)");

            // Frame 11: DirectorUpdate evaluates director at t==0.0, then LateTick runs -> fires on Frame 11!
            Time.frameCount = 11;
            TimelineFmod.NoteDirectorPassStarting();
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1 && RuntimeManager.Created[0].TimelinePosMs == 0,
                "deferred t==0 clip fires cleanly on Frame 11 at offset 0");

            // Case 2: PlayDirector called BEFORE DirectorUpdate (e.g. from Update()) -> fires on SAME frame!
            ResetWorld();
            var dir2 = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Paused, graphValid = false };
            UnityEngine.Object.AllDirectors.Add(dir2);
            Time.frameCount = 20;
            TimelineFmod.PlayDirector(dir2);
            TimelineFmod.NoteDirectorPassStarting();
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1 && RuntimeManager.Created[0].TimelinePosMs == 0,
                "Play() before DirectorUpdate fires on same frame after DirectorUpdate");
        }

        static void TestSlowFrameDoesNotSkipShortClipAndHoldsDuration()
        {
            ResetWorld();
            var pShort = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/ShortHit" }, StopType = FMODUnity.STOP_MODE.AllowFadeout };
            var pFar = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/FarHit" }, StopType = FMODUnity.STOP_MODE.AllowFadeout };
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 0.05, end = 0.20, asset = pShort });
            track.Clips.Add(new TimelineClip { start = 2.00, end = 2.15, asset = pFar });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            // Frame 1: playing at t=0.0.
            Time.frameCount = 1;
            Time.deltaTime = 0.016f;
            Time.unscaledDeltaTime = 0.016f;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 0, "not at short clip yet");

            // Frame 2: slow 250ms frame jumps completely across [0.05, 0.20) to t=0.25!
            Time.frameCount = 2;
            Time.deltaTime = 0.25f;
            Time.unscaledDeltaTime = 0.25f;
            dir.time = 0.25;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1, "slow frame MUST still trigger crossed short clip");
            MockInstanceState shortInst = RuntimeManager.Created[0];
            Assert(shortInst.Started && shortInst.TimelinePosMs == 0 && shortInst.SeekCount == 0 && !shortInst.Stopped,
                "crossed short clip started at offset 0 and stays alive");

            // Next frame (dt=0.05): still within authored 0.15s hold duration, not prematurely cut off.
            Time.frameCount = 3;
            Time.deltaTime = 0.05f;
            Time.unscaledDeltaTime = 0.05f;
            dir.time = 0.30;
            TimelineFmod.Update();
            Assert(!shortInst.Stopped, "crossed short clip still playing during its authored duration");

            // After authored duration elapses (+0.12s -> total 0.17s > 0.15s): stops & releases cleanly (no loop leak).
            Time.frameCount = 4;
            Time.deltaTime = 0.12f;
            Time.unscaledDeltaTime = 0.12f;
            dir.time = 0.42;
            TimelineFmod.Update();
            Assert(shortInst.Stopped && shortInst.Released, "crossed short clip stops cleanly after its authored duration");

            // Deliberate SkipCheck jump from t=0.42 to t=5.0 on a normal 16ms frame MUST NOT trigger pFar [2.0, 2.15)!
            Time.frameCount = 5;
            Time.deltaTime = 0.016f;
            Time.unscaledDeltaTime = 0.016f;
            dir.time = 5.0;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1, "deliberate SkipCheck jump must NOT trigger skipped-over short clips");
        }

        static void TestNormalEntryDoesNotChopAttackTransient()
        {
            ResetWorld();
            var pShort = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/ShortSfx" } };
            var pLong = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/LongBed" } };
            var pLongSlow = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/LongSlow" } };
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 1.0, end = 1.6, asset = pShort });
            track.Clips.Add(new TimelineClip { start = 2.0, end = 12.0, asset = pLong });
            track.Clips.Add(new TimelineClip { start = 20.0, end = 30.0, asset = pLongSlow });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.99 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            Time.deltaTime = 0.03f;
            TimelineFmod.Update(); // prevTime = 0.99

            // Normal crossing into short clip at t=1.02 (offset 20ms): MUST start at 0ms without chopping transient!
            Time.frameCount++;
            dir.time = 1.02;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1 && RuntimeManager.Created[0].SeekCount == 0 && RuntimeManager.Created[0].TimelinePosMs == 0,
                "normal crossing into short clip must NOT seek/chop attack transient");

            // Normal crossing into long clip at t=2.03 (offset 30ms < 0.25s): MUST start at 0ms!
            Time.frameCount++;
            dir.time = 1.99;
            TimelineFmod.Update();
            Time.frameCount++;
            Time.deltaTime = 0.04f;
            dir.time = 2.03;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 2 && RuntimeManager.Created[1].SeekCount == 0 && RuntimeManager.Created[1].TimelinePosMs == 0,
                "normal crossing into long clip (<0.25s) must NOT chop attack transient");

            // Huge hitch (0.40s) crossing into long clip at t=20.35 (offset 350ms >= 0.25s): seeks to 350ms to stay synced!
            Time.frameCount++;
            dir.time = 19.95;
            TimelineFmod.Update();
            Time.frameCount++;
            Time.deltaTime = 0.40f;
            dir.time = 20.35;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 3 && RuntimeManager.Created[2].TimelinePosMs == 350,
                "large hitch into long clip seeks to 350ms, got " + RuntimeManager.Created[2].TimelinePosMs);
        }

        static void TestLongClipHitchResyncPreservesChangeCutSceneSpeed()
        {
            // Part A: Unintended maximumDeltaTime clamp hitch on a long clip -> soft-resyncs!
            ResetWorld();
            var pLong = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/CutsceneMusic" } };
            RuntimeManager.EventLengthsMs["event:/CutsceneMusic"] = 15000;
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 0.0, end = 15.0, asset = pLong });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0, rootSpeed = 1.0 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            Time.frameCount = 1;
            AudioSettings.dspTime = 10.0;
            TimelineFmod.Update();
            MockInstanceState inst = RuntimeManager.Created[0];
            Assert(inst.SeekCount == 0, "started at 0 without seek");

            // Frame 2: 0.40s wall hitch clamped to deltaTime = 0.10s; audio clock advanced 400ms while director moved 100ms.
            Time.frameCount = 2;
            Time.deltaTime = 0.10f;
            Time.unscaledDeltaTime = 0.40f;
            AudioSettings.dspTime = 10.40;
            dir.time = 0.10;
            inst.TimelinePosMs = 400; // simulated FMOD real-time clock position
            TimelineFmod.Update();
            Assert(inst.SeekCount == 1 && inst.TimelinePosMs == 100,
                "unintended dt-clamp hitch on long clip must soft-resync to 100ms, got " + inst.TimelinePosMs);

            // Part B: Intentional ChangeCutSceneSpeed (rootSpeed = 0.5) must NEVER resync, even after returning to 1.0!
            ResetWorld();
            RuntimeManager.EventLengthsMs["event:/CutsceneMusic"] = 15000;
            dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0, rootSpeed = 1.0 };
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            Time.frameCount = 1;
            AudioSettings.dspTime = 10.0;
            TimelineFmod.Update();
            MockInstanceState slowInst = RuntimeManager.Created[0];

            // Slow-motion frame (rootSpeed = 0.5)
            Time.frameCount = 2;
            Time.deltaTime = 0.10f;
            Time.unscaledDeltaTime = 0.40f;
            AudioSettings.dspTime = 10.40;
            dir.rootSpeed = 0.5;
            dir.time = 0.05;
            slowInst.TimelinePosMs = 400;
            TimelineFmod.Update();
            Assert(slowInst.SeekCount == 0, "ChangeCutSceneSpeed slow-mo must NEVER resync");

            // Return to rootSpeed = 1.0: still must NOT snap away the intentional offset!
            Time.frameCount = 3;
            Time.deltaTime = 0.10f;
            Time.unscaledDeltaTime = 0.40f;
            AudioSettings.dspTime = 10.80;
            dir.rootSpeed = 1.0;
            dir.time = 0.15;
            slowInst.TimelinePosMs = 800;
            TimelineFmod.Update();
            Assert(slowInst.SeekCount == 0, "after ChangeCutSceneSpeed returns to 1.0, must NOT snap intentional offset");

            // Part C: Short looping event (2000ms) inside a 15s clip at t=5.0 must NEVER seek past event length
            // on entry OR on drift resync!
            ResetWorld();
            RuntimeManager.EventLengthsMs["event:/CutsceneMusic"] = 2000;
            dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 5.0, rootSpeed = 1.0 };
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();
            AudioSettings.dspTime = 10.0;
            TimelineFmod.Update();
            MockInstanceState loopInst = RuntimeManager.Created[0];
            Assert(loopInst.SeekCount == 0 && loopInst.TimelinePosMs == 0,
                "mid-clip entry must NOT seek a 2000ms looping event to 5000ms, got seekCount=" + loopInst.SeekCount + " pos=" + loopInst.TimelinePosMs);
            Time.frameCount = 2;
            Time.deltaTime = 0.10f;
            Time.unscaledDeltaTime = 0.40f;
            AudioSettings.dspTime = 10.40;
            dir.time = 5.10;
            loopInst.TimelinePosMs = 1100;
            TimelineFmod.Update();
            Assert(loopInst.SeekCount == 0, "drift resync must NOT seek past a shorter looping event's length");
        }

        static void TestHeldCrossedClipUnpausesOnDirectorResume()
        {
            ResetWorld();
            var pShort = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/HeldShort" } };
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 0.05, end = 0.20, asset = pShort });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            // Frame 1: t=0.0, Frame 2: slow frame crosses [0.05, 0.20) -> enters Crossed/HoldRemaining state (0.15s).
            Time.frameCount = 1;
            TimelineFmod.Update();
            Time.frameCount = 2;
            Time.deltaTime = 0.25f;
            Time.unscaledDeltaTime = 0.25f;
            dir.time = 0.25;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1, "crossed short clip started");
            MockInstanceState inst = RuntimeManager.Created[0];
            Assert(!inst.Paused && !inst.Stopped, "held clip playing");

            // Frame 3: director pauses -> held clip pauses!
            Time.frameCount = 3;
            dir.rootPlayState = PlayState.Paused;
            TimelineFmod.Update();
            Assert(inst.Paused && !inst.Stopped, "held clip paused while director paused");

            // Frame 4: director resumes (dt=0.05s < 0.15s hold) -> held clip MUST unpause before decrementing HoldRemaining!
            Time.frameCount = 4;
            Time.deltaTime = 0.05f;
            Time.unscaledDeltaTime = 0.05f;
            dir.rootPlayState = PlayState.Playing;
            dir.time = 0.30;
            TimelineFmod.Update();
            Assert(!inst.Paused && !inst.Stopped, "held clip MUST unpause immediately when director resumes");

            // Frame 5: remaining hold elapses (+0.12s) -> stops cleanly.
            Time.frameCount = 5;
            Time.deltaTime = 0.12f;
            Time.unscaledDeltaTime = 0.12f;
            dir.time = 0.42;
            TimelineFmod.Update();
            Assert(inst.Stopped && inst.Released, "held clip stops cleanly after HoldRemaining expires");
        }

        static void TestSameFrameStopAndRestartCreatesFreshInstance()
        {
            ResetWorld();
            var p0 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/RestartClip" } };
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 0.0, end = 10.0, asset = p0 });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            // Frame 1: clip starts.
            Time.frameCount = 1;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1, "first play created inst1");
            MockInstanceState inst1 = RuntimeManager.Created[0];
            Assert(inst1.Started && !inst1.Stopped, "inst1 playing");

            // Frame 2: Stop() and PlayDirector() happen before TimelineFmod.Update() runs!
            Time.frameCount = 2;
            dir.Stop();
            TimelineFmod.PlayDirector(dir);
            Assert(inst1.Stopped && inst1.Released && inst1.StopMode == FMOD.Studio.STOP_MODE.IMMEDIATE,
                "same-frame restart must stop & release stale inst1 immediately");

            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 2, "restarted director must create fresh inst2");
            MockInstanceState inst2 = RuntimeManager.Created[1];
            Assert(inst2.Started && !inst2.Stopped && inst2.TimelinePosMs == 0, "inst2 playing fresh from 0");
        }

        static void TestLoopWrapTriggersCrossedTailAndHeadClips()
        {
            ResetWorld();
            var pTail = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/LoopTailHit" } };
            var pHead = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/LoopHeadHit" } };
            var pMid = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/LoopMidIgnored" } };
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 4.90, end = 4.98, asset = pTail });
            track.Clips.Add(new TimelineClip { start = 0.01, end = 0.08, asset = pHead });
            track.Clips.Add(new TimelineClip { start = 2.00, end = 2.10, asset = pMid });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector
            {
                gameObject = go,
                playableAsset = asset,
                state = PlayState.Playing,
                extrapolationMode = DirectorWrapMode.Loop,
                duration = 5.0,
                time = 4.85,
            };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            // Frame 1: t=4.85.
            Time.frameCount = 1;
            Time.deltaTime = 0.016f;
            Time.unscaledDeltaTime = 0.016f;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 0, "before wrap nothing triggered");

            // Frame 2: slow 250ms frame wraps 4.85 -> 0.10 across duration 5.0, crossing BOTH tail [4.90, 4.98) and head [0.01, 0.08)!
            Time.frameCount = 2;
            Time.deltaTime = 0.25f;
            Time.unscaledDeltaTime = 0.25f;
            dir.time = 0.10;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 2,
                "loop wrap must trigger BOTH crossed tail and head clips, got " + RuntimeManager.Created.Count);
            Assert(RuntimeManager.Created[0].EventPath == "event:/LoopTailHit" && RuntimeManager.Created[0].TimelinePosMs == 0,
                "tail clip triggered at 0");
            Assert(RuntimeManager.Created[1].EventPath == "event:/LoopHeadHit" && RuntimeManager.Created[1].TimelinePosMs == 0,
                "head clip triggered at 0");
        }

        static void TestEntryDuringNonUnitSpeedPreventsFalseResyncOnResume()
        {
            ResetWorld();
            var pLong = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/DiaHoldMusic" } };
            RuntimeManager.EventLengthsMs["event:/DiaHoldMusic"] = 15000;
            var track = new FMODEventTrack();
            track.Clips.Add(new TimelineClip { start = 0.0, end = 15.0, asset = pLong });
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 1 } };
            var dir = new PlayableDirector
            {
                gameObject = go,
                playableAsset = asset,
                state = PlayState.Playing,
                time = 0.0,
                rootSpeed = 0.0, // enters during SetSpeed(0) dialogue hold!
            };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(1);
            RuntimeManager.Created.Clear();

            // Frame 1: enters while rootSpeed == 0.0!
            Time.frameCount = 1;
            AudioSettings.dspTime = 10.0;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1, "clip started during SetSpeed(0) hold");
            MockInstanceState inst = RuntimeManager.Created[0];

            // Frame 2: immediately resumes to rootSpeed = 1.0 on a clamped hitch frame!
            Time.frameCount = 2;
            Time.deltaTime = 0.10f;
            Time.unscaledDeltaTime = 0.40f;
            AudioSettings.dspTime = 10.40;
            dir.rootSpeed = 1.0;
            dir.time = 0.10;
            inst.TimelinePosMs = 500;
            TimelineFmod.Update();
            Assert(inst.SeekCount == 0,
                "clip entered during non-unit rootSpeed must NOT false-resync on first resumed frame");
        }

        static void TestImmediateRegistrationAndPreloadOfDynamicPrefab()
        {
            ResetWorld();
            // Prime initial empty scene scan on frame 1 so RescanFrames (60) would normally hide new directors until frame 61!
            Time.frameCount = 1;
            SceneManager.FireLoaded(5);
            TimelineFmod.Update();

            // Dynamically instantiate a prefab director on frame 2 (e.g. GoToTutorialCutscene) with BOTH an FMODEventTrack
            // and an ActivationTrack-bound StudioEventEmitter!
            Time.frameCount = 2;
            var fmodTrack = new FMODEventTrack();
            fmodTrack.Clips.Add(new TimelineClip
            {
                start = 0.0,
                end = 2.0,
                asset = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/PrefabTrackSfx" } },
            });
            var actTrack = new ActivationTrack();
            var emitterGo = new GameObject { scene = new Scene { handle = 5 } };
            emitterGo.Components.Add(new StudioEventEmitter
            {
                gameObject = emitterGo,
                EventReference = new EventReference { Path = "event:/PrefabEmitterSfx" },
            });
            var timeline = new TimelineAsset();
            timeline.Tracks.Add(fmodTrack);
            timeline.Tracks.Add(actTrack);
            var prefabGo = new GameObject { scene = new Scene { handle = 5 } };
            var prefabDir = new PlayableDirector
            {
                gameObject = prefabGo,
                playableAsset = timeline,
                state = PlayState.Paused,
                graphValid = false,
                time = 0.0,
            };
            prefabDir.Bindings[actTrack] = emitterGo;
            prefabGo.Components.Add(prefabDir);

            // Hooked CutSceneController.StartCutScene -> PrepareCutScene preloads BOTH events immediately!
            TimelineFmod.PrepareCutScene(prefabDir);
            Assert(Radical.Fmod.FmodNative.PreloadedEvents.Contains("event:/PrefabTrackSfx"),
                "PrepareCutScene must preload FMODEventTrack clips");
            Assert(Radical.Fmod.FmodNative.PreloadedEvents.Contains("event:/PrefabEmitterSfx"),
                "PrepareCutScene must preload ActivationTrack StudioEventEmitter clips");

            // PlayDirector starts it on frame 2 (BEFORE frame 61 rescan!) and TimelineFmod.Update() drives it immediately!
            TimelineFmod.PlayDirector(prefabDir);
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1 && RuntimeManager.Created[0].EventPath == "event:/PrefabTrackSfx",
                "dynamically instantiated prefab director must play on frame 2 without waiting 60 frames!");
        }

        static void TestAnimationTrackPreloadsInactiveChildEmittersAndRespectsMuteAndBudget()
        {
            ResetWorld();
            TimelineFmod.Install();

            // 1. AnimationTrack bound to an Animator whose inactive child holds a StudioEventEmitter
            //    (matches Sound_Guardian_CutScenes in ExecutionCutScene2 & 43+ Rubinite directors).
            var animTrackAnimator = new AnimationTrack();
            var soundRoot = new GameObject { scene = new Scene { handle = 25 } };
            var animator = new Animator { gameObject = soundRoot };
            soundRoot.Components.Add(animator);
            var inactiveChild = new GameObject { scene = new Scene { handle = 25 }, activeSelf = false };
            inactiveChild.Components.Add(new StudioEventEmitter
            {
                gameObject = inactiveChild,
                EventReference = new EventReference { Path = "event:/Execution_Cut" },
            });
            soundRoot.Children.Add(inactiveChild);

            // 2. AnimationTrack bound directly to a GameObject with an inactive child StudioEventEmitter.
            var animTrackGo = new AnimationTrack();
            var directGo = new GameObject { scene = new Scene { handle = 25 } };
            var inactiveChild2 = new GameObject { scene = new Scene { handle = 25 }, activeSelf = false };
            inactiveChild2.Components.Add(new StudioEventEmitter
            {
                gameObject = inactiveChild2,
                EventReference = new EventReference { Path = "event:/Execution_FallDown" },
            });
            directGo.Children.Add(inactiveChild2);

            // 3. Muted AnimationTrack (and track under a muted parent) MUST be skipped.
            var mutedTrack = new AnimationTrack { muted = true };
            var mutedGo = new GameObject { scene = new Scene { handle = 25 } };
            mutedGo.Components.Add(new StudioEventEmitter
            {
                gameObject = mutedGo,
                EventReference = new EventReference { Path = "event:/MutedTrackSfx" },
            });
            var mutedParent = new TrackAsset { muted = true };
            var mutedChildTrack = new AnimationTrack { parent = mutedParent };
            var mutedChildGo = new GameObject { scene = new Scene { handle = 25 } };
            mutedChildGo.Components.Add(new StudioEventEmitter
            {
                gameObject = mutedChildGo,
                EventReference = new EventReference { Path = "event:/MutedParentTrackSfx" },
            });

            var timeline = new TimelineAsset();
            timeline.Tracks.Add(animTrackAnimator);
            timeline.Tracks.Add(animTrackGo);
            timeline.Tracks.Add(mutedTrack);
            timeline.Tracks.Add(mutedChildTrack);

            var dirGo = new GameObject { scene = new Scene { handle = 25 } };
            var dir = new PlayableDirector
            {
                gameObject = dirGo,
                playableAsset = timeline,
                isActiveAndEnabled = false,
                playOnAwake = false,
                state = PlayState.Paused,
                graphValid = false,
            };
            dir.Bindings[animTrackAnimator] = animator;
            dir.Bindings[animTrackGo] = directGo;
            dir.Bindings[mutedTrack] = mutedGo;
            dir.Bindings[mutedChildTrack] = mutedChildGo;
            dirGo.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);

            // Scene load preloads inactive directors with respectBudget = true.
            SceneManager.FireLoaded(25);
            Assert(Radical.Fmod.FmodNative.PreloadedEvents.Count == 2,
                "scene load must preload both unmuted AnimationTrack emitters and skip muted tracks, got " +
                Radical.Fmod.FmodNative.PreloadedEvents.Count);
            Assert(Radical.Fmod.FmodNative.PreloadedEvents[0] == "event:/Execution_Cut" &&
                Radical.Fmod.FmodNative.PreloadedScenes[0] == 25 &&
                Radical.Fmod.FmodNative.PreloadBudgets[0] == true,
                "Animator-bound AnimationTrack preloaded at scene load with respectBudget=true");
            Assert(Radical.Fmod.FmodNative.PreloadedEvents[1] == "event:/Execution_FallDown" &&
                Radical.Fmod.FmodNative.PreloadedScenes[1] == 25 &&
                Radical.Fmod.FmodNative.PreloadBudgets[1] == true,
                "GameObject-bound AnimationTrack preloaded at scene load with respectBudget=true");
            Assert(!Radical.Fmod.FmodNative.PreloadedEvents.Contains("event:/MutedTrackSfx") &&
                !Radical.Fmod.FmodNative.PreloadedEvents.Contains("event:/MutedParentTrackSfx"),
                "muted AnimationTracks must not be preloaded");

            // Second scene-load rescan while still inactive must NOT repeat budgeted preload (PreloadedInactive guard).
            Time.frameCount += 100;
            TimelineFmod.Update();
            Assert(Radical.Fmod.FmodNative.PreloadedEvents.Count == 2,
                "PreloadedInactive guard prevents duplicate budgeted preloads");

            // Cutscene start (PrepareCutScene / PlayDirector) runs with respectBudget = false so any clips skipped
            // by Vita's inactive scene budget preload immediately before playback!
            Radical.Fmod.FmodNative.PreloadedEvents.Clear();
            Radical.Fmod.FmodNative.PreloadedScenes.Clear();
            Radical.Fmod.FmodNative.PreloadBudgets.Clear();
            TimelineFmod.PrepareCutScene(dir);
            Assert(Radical.Fmod.FmodNative.PreloadedEvents.Count == 2,
                "PrepareCutScene must preload both AnimationTrack emitters with respectBudget=false, got " +
                Radical.Fmod.FmodNative.PreloadedEvents.Count);
            Assert(Radical.Fmod.FmodNative.PreloadedEvents[0] == "event:/Execution_Cut" &&
                Radical.Fmod.FmodNative.PreloadBudgets[0] == false,
                "Animator-bound AnimationTrack preloaded at cutscene start with respectBudget=false");
            Assert(Radical.Fmod.FmodNative.PreloadedEvents[1] == "event:/Execution_FallDown" &&
                Radical.Fmod.FmodNative.PreloadBudgets[1] == false,
                "GameObject-bound AnimationTrack preloaded at cutscene start with respectBudget=false");

            // Subsequent PlayDirector after PrepareCutScene hits st.Preloaded guard (no redundant work).
            Radical.Fmod.FmodNative.PreloadedEvents.Clear();
            TimelineFmod.PlayDirector(dir);
            Assert(Radical.Fmod.FmodNative.PreloadedEvents.Count == 0,
                "st.Preloaded guard prevents redundant unbudgeted preload on PlayDirector");
        }

        static void TestDiscreteTimeClipBounds()
        {
            ResetWorld();
            const double epsStart = 1.7763568394002505e-15;
            var p1 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/EpsStart" }, StopType = FMODUnity.STOP_MODE.Immediate };
            var p2 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/MicroStart" }, StopType = FMODUnity.STOP_MODE.Immediate };
            var p3 = new FMODEventPlayable { EventReference = new EventReference { Path = "event:/ZeroLen" }, StopType = FMODUnity.STOP_MODE.Immediate };
            var clipEps = new TimelineClip { start = epsStart, end = 7.6, asset = p1 };
            var clipMicro = new TimelineClip { start = 1e-6, end = 7.6, asset = p2 };
            var clipZero = new TimelineClip { start = 0.0, end = 0.0, asset = p3 };
            var track = new FMODEventTrack();
            track.Clips.Add(clipEps);
            track.Clips.Add(clipMicro);
            track.Clips.Add(clipZero);
            var asset = new TimelineAsset();
            asset.Tracks.Add(track);
            var go = new GameObject { scene = new Scene { handle = 29 } };
            var dir = new PlayableDirector { gameObject = go, playableAsset = asset, state = PlayState.Playing, time = 0.0, rootSpeed = 1.0 };
            go.Components.Add(dir);
            UnityEngine.Object.AllDirectors.Add(dir);
            SceneManager.FireLoaded(29);
            RuntimeManager.Created.Clear();

            // At t=0.0, clipEps (1.776e-15 -> tick 0) starts with offset 0; clipMicro (1e-6) and clipZero do not.
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 1,
                "expected only clipEps to start at t=0.0, got " + RuntimeManager.Created.Count);
            MockInstanceState instEps = RuntimeManager.Created[0];
            Assert(instEps.EventPath == "event:/EpsStart" && instEps.Started && !instEps.Stopped, "clipEps playing at t=0.0");
            Assert(instEps.TimelinePosMs == 0, "clipEps offset clamped to 0ms");

            // At end - 1e-6, clipEps is still active.
            Time.frameCount++;
            dir.time = 7.6 - 1e-6;
            TimelineFmod.Update();
            Assert(!instEps.Stopped, "clipEps still active at end - 1e-6");

            // At end - 1e-15 (quantizes to endTick), clipEps stops (exclusive end bound).
            Time.frameCount++;
            dir.time = 7.6 - 1e-15;
            TimelineFmod.Update();
            Assert(instEps.Stopped && instEps.Released, "clipEps stops at end - 1e-15 (endTick exclusive)");

            // NaN and Infinity times must not throw or activate clips.
            RuntimeManager.Created.Clear();
            Time.frameCount++;
            dir.time = double.NaN;
            TimelineFmod.Update();
            Time.frameCount++;
            dir.time = double.PositiveInfinity;
            TimelineFmod.Update();
            Time.frameCount++;
            dir.time = 1e20;
            TimelineFmod.Update();
            Assert(RuntimeManager.Created.Count == 0, "NaN/Infinity/overflow times must not start clips");
        }

        static void TestSceneTransitionSkipped()
        {
            ResetWorld();
            FmodConfig.IgnoreSceneName = delegate(string name) { return name == "SceneTransition"; };
            Time.frameCount = 10;
            SceneManager.FireLoaded(50, "NamelessChurch");
            int findsBefore = UnityEngine.Object.FindCalls;

            // Loading and unloading the empty 0-GO SceneTransition holding scene must NOT trigger
            // FindObjectsByType<PlayableDirector> rescans (neither immediately nor on the next Update).
            SceneManager.FireLoaded(51, "SceneTransition");
            Assert(UnityEngine.Object.FindCalls == findsBefore,
                "SceneTransition sceneLoaded must not rescan PlayableDirectors");
            Time.frameCount++;
            TimelineFmod.Update();
            Assert(UnityEngine.Object.FindCalls == findsBefore,
                "SceneTransition sceneLoaded must not mark directors dirty for Update");

            SceneManager.FireUnloaded(51, "SceneTransition");
            Time.frameCount++;
            TimelineFmod.Update();
            Assert(UnityEngine.Object.FindCalls == findsBefore,
                "SceneTransition sceneUnloaded must not mark directors dirty for Update");

            // A real destination scene still triggers an immediate Rescan().
            SceneManager.FireLoaded(52, "BeastLevel");
            Assert(UnityEngine.Object.FindCalls == findsBefore + 1,
                "Real sceneLoaded must still rescan PlayableDirectors");
        }

        static int Main()
        {
            try
            {
                TestRootSpeedZeroParityWithFmodUnity();
                TestDirectorAndRootPlayStatePauseResume();
                TestHoldPassDeferralAlignsStartZeroWithFirstVisualFrame();
                TestSlowFrameDoesNotSkipShortClipAndHoldsDuration();
                TestNormalEntryDoesNotChopAttackTransient();
                TestLongClipHitchResyncPreservesChangeCutSceneSpeed();
                TestHeldCrossedClipUnpausesOnDirectorResume();
                TestSameFrameStopAndRestartCreatesFreshInstance();
                TestLoopWrapTriggersCrossedTailAndHeadClips();
                TestEntryDuringNonUnitSpeedPreventsFalseResyncOnResume();
                TestImmediateRegistrationAndPreloadOfDynamicPrefab();
                TestAnimationTrackPreloadsInactiveChildEmittersAndRespectsMuteAndBudget();
                TestDiscreteTimeClipBounds();
                TestSceneTransitionSkipped();
                Console.WriteLine("TIMELINE_FMOD_PAUSE_OK");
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
