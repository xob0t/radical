// Shared FMOD Studio event runtime on Radical's zero-transcode multi-subsound FSB5 audio + Unity AudioSources (C# 5).
// Adapted from xob0t/rubinite-radical / xob0t/rubinite-vita (MIT, (c) 2026 xob0t).
//
// Copyright (c) 2026 xob0t (MIT License).

using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.CompilerServices;
using UnityEngine;
using UnityEngine.SceneManagement;

namespace Radical
{
    public static partial class Audio
    {
        // Creates an AudioClip backed directly by a subsound inside an FMOD .bank RIFF/FSB5 file (zero WAV transcode).
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern AudioClip CreateFsb5Clip(string bankPath, int subsoundIndex, bool stream);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void ReleaseFsb5Clip(AudioClip clip);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void ClearFsb5BankCache();

        // Sets or clears (when null/empty) the optional FSB5 XOR+bit-reverse decryption key. Never logs the key.
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetFsb5Key(string key);

        // Generic audio bus routing & dynamics icalls (busId 1..63; 0 = direct to master).
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetBus(int busId, int parentBusId, float gain, float postGain);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void ClearBusEffects(int busId, bool resetState);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void AddBusCompressor(
            int busId, float thresholdDb, float ratio, float attackMs, float releaseMs,
            float makeupDb, bool linked, bool useSidechain, int sidechainBusId);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void AddBusDistortion(int busId, float level);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void AddBusLimiter(
            int busId, float releaseMs, float ceilingDb, float maximizerGainDb, bool linked);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetSourceBus(AudioSource source, int busId, float inputScale);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetSourceFilters(AudioSource source, float lowHz, float lowQ, float highHz, float highQ);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetSourceThreeBandEq(
            AudioSource source, float lowDb, float midDb, float highDb, float lowHz, float highHz, int slope);

        // FMOD's SFX Reverb on a bus: its 13 parameters in FMOD's order and units.
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void AddBusReverb(
            int busId, float decayMs, float earlyDelayMs, float lateDelayMs, float hfReferenceHz, float hfDecayRatio,
            float diffusion, float density, float lowShelfHz, float lowShelfGainDb, float highCutHz, float earlyLateMix,
            float wetDb, float dryDb);

        // The bus's signal after its effects, times gain, into the target bus too (0 turns it off).
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern bool SetBusSend(int busId, int targetBusId, float gain);

        // Enables/disables an audio ring-buffer tap on a mixer bus for real-time spectrum analysis.
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetBusTap(int busId, bool enabled);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void SetBusInputTap(int busId, bool enabled);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern int GetBusInputSpectrum(int busId, float[] outMagnitudes, int windowType);

        // Computes windowed FFT magnitudes from a tapped mixer bus (returns number of bins written).
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern int GetBusSpectrum(int busId, float[] outMagnitudes, int windowType);
    }

    public static partial class Runtime
    {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern string Target();
    }
}

namespace Radical.Fmod
{
    // Each source has one filter of each kind. Keep the stricter cutoff and
    // its resonance when combining event filters with the mixer hierarchy.
    struct FmodFilters
    {
        internal float LowHz, LowQ, HighHz, HighQ;

        internal void IncludeLow(float hz, float q)
        {
            if (hz > 0f && (LowHz == 0f || hz < LowHz)) { LowHz = hz; LowQ = q; }
        }

        internal void IncludeHigh(float hz, float q)
        {
            if (hz > HighHz) { HighHz = hz; HighQ = q; }
        }
    }

    sealed class FmodBus
    {
        internal FmodBusData Data;
        internal int Index;
        internal FmodBus Parent;
        internal float Fader = 1f;
        internal float Vca = 1f;
        internal bool Paused, Muted;
        internal float SnapshotDb;
        internal float SnapshotLowHz, SnapshotHighHz;
        internal FmodFilters Filters;
        internal float OwnGain = 1f;
        internal float Gain;
        internal bool ChainPaused;
        internal int MixerBusId;
        internal int PostFaderBusId;
        internal int ActiveSidechainTap;
        internal bool DynamicNativeBus;
        internal int TapRefCount, InputTapRefCount;
        internal FmodBus EffectiveMixerBus;
        internal FmodBus ParentNativeBus;
        internal float GainBelowNativeBus = 1f;
        internal float GainToParentNative = 1f;
        internal float LastNativeGain = -1f;
        internal float LastNativePostGain = -1f;
        internal float[] Reverb = new float[0], ReverbApplied = new float[0];
        internal float[] SendDb = new float[0];
        internal float[] SendApplied = new float[0];
        internal bool SendTarget;
        internal bool EffectsLive;
        internal bool FaderAfterEffects;
        internal FmodBusCategory Category;
        internal bool IsMusic;
        internal bool IsEnvironment;
        internal bool IsPlayerFeedback;
    }

    sealed class FmodEvent
    {
        internal FmodEventData Data;
        internal int Index;
        internal FmodBus Bus;
        internal bool IsMusic;
        internal bool IsEnvironment;
        internal bool IsPlayerFeedback;
        internal float Gain;
        // Placement gates only control a trigger. Continuing the timeline on
        // Stop(false) requires a transition that can change the playback path.
        internal bool HasStoppingTransition;
        internal bool HasActiveDynamics;
        internal bool HasSends;
        internal bool CapabilitiesReady;
        internal bool HasSheets;
        internal bool HasScatter;
        internal bool HasSnapshots;
        internal bool HasDistanceParam;
        internal bool HasTimelinePlacements;
        internal bool AllPlacementsStream;
        internal double[] TimelineEdges;
        internal Dictionary<string, int> ParameterByName;
        internal bool Streams;
        internal int StreamPlacements;
        internal int SampleRefs;
        internal int[] Clips;
        internal int[] PlacementOrder;
        internal double LastStart = -1e9;
        internal double LastAudibilitySwapDsp = -1e9;
        internal FmodEventCallback Callback;
        internal uint CallbackMask;
        internal readonly List<FmodInstance> Playing = new List<FmodInstance>();
    }

    sealed class FmodVoice
    {
        internal AudioSource Source;
        internal FmodInstance Owner;
        internal int Placement;
        internal int Occurrence;
        internal int LeafInstrument = -1;
        internal int LoopCount;
        internal double OriginOffset;
        internal int Trim;
        internal float StartOffset;
        internal int TrackDynamics = -1;
        internal int BusId;
        internal float BusInputScale = 1f;
        internal float LowHz, HighHz, LowQ = 1f, HighQ = 1f;
        internal FmodThreeBandEqData ThreeBandEq;
        internal bool Stream;
        internal bool EnvStream;
        internal bool Sync;
        internal bool Loop;
        internal bool NeedPlayingPoll;
        internal double NextPlayingCheckDsp;
        internal float InitialRatio;
        internal double StartDsp, EndDsp, AttackStartDsp, PlayOffset;
        internal double FadeInEnd, FadeOutStart, FadeOutEnd;
        internal float Db;
        internal float Pitch;
        internal float Attack;
        internal float CachedDb = float.NaN;
        internal float CachedLinearDb = 1f;
        internal float CachedPitchKey = float.NaN;
        internal float CachedPitchFactor = 1f;
        internal float Volume, AudibleVolume, CompareVolume, Pan, Ratio;
        internal int Clip;
        internal int StealTier = FmodRuntime.TierSfxActive;
        internal int SourcePriority = -1;
    }

    sealed class FmodSnapshotUse
    {
        internal FmodSnapshotData Data;
        internal float Intensity;
    }

    public static class FmodRuntime
    {
        internal const double Lookahead = 0.12;
        internal const double StreamLookahead = 0.5;
        const float PanWidth = 0.75f;
        internal static float VoiceHeadroom = 1f;

        internal static bool IsVita { get { return isVita; } }
        internal static int MaxVoices { get { return isVita ? 24 : 32; } }
        static int maxStreamsOverride;
        internal static int MaxStreams { get { return maxStreamsOverride > 0 ? maxStreamsOverride : (isVita ? 6 : 12); } }
        internal const int VitaMaxEnvStreams = 2;
        static int maxEnvStreamsOverride = -1;
        internal static int MaxEnvStreams { get { return maxEnvStreamsOverride >= 0 ? maxEnvStreamsOverride : (isVita ? VitaMaxEnvStreams : 0); } }
        internal static int ActiveEnvStreams { get { return envStreams; } }
        internal static bool IsStreamCapReached { get { return streams >= MaxStreams; } }
        internal static bool IsEnvStreamCapReached { get { int cap = MaxEnvStreams; return cap > 0 && envStreams >= cap; } }
        internal const int VitaMaxVoicesPerSfxInstance = 4;

        internal const double SfxStreamReviveCooldown = 0.50;
        internal const double EnvStreamReviveCooldown = 0.85;
        internal const double SaturatedRetriggerFloor = 0.05;
        internal const double OneshotBurstCoalesceWindow = 0.05;
        internal const int HeavyPlacementThreshold = 4;
        internal const double HeavyOneshotBurstCoalesceWindow = 0.14;
        internal const int HeavyOneshotMaxActive = 2;
        internal const double VitaVoiceOpenWindow = 0.10;
        internal const int VitaVoiceOpenSoftBudget = 6;
        internal const int VitaVoiceOpenHardBudget = 10;
        internal static bool BurstCoalesceEnabled;
        static readonly double[] recentSfxOpens = new double[VitaVoiceOpenHardBudget];
        static int recentSfxOpenCursor;
        static int recentSfxOpenCount;
        static double lastSfxOpenDsp = -1e9;

        internal static void ResetSfxOpenBudget()
        {
            for (int i = 0; i < recentSfxOpens.Length; i++) recentSfxOpens[i] = -1e9;
            recentSfxOpenCursor = 0;
            recentSfxOpenCount = 0;
            lastSfxOpenDsp = -1e9;
        }

        internal static double OneshotBurstWindowFor(FmodEvent ev)
        {
            if (ev != null && ev.Data != null && ev.Data.placements != null &&
                ev.Data.placements.Length >= HeavyPlacementThreshold)
                return HeavyOneshotBurstCoalesceWindow;
            return OneshotBurstCoalesceWindow;
        }

        internal static bool UsesOneshotBurstCoalesce(FmodEvent ev, bool standbyCap, bool isChild)
        {
            if (!BurstCoalesceEnabled || isChild || standbyCap || ev == null || ev.Data == null) return false;
            if (ev.IsMusic || ev.IsEnvironment || ev.IsPlayerFeedback || !ev.Data.oneshot) return false;
            return ev.Data.maxInstances >= 2 ||
                   (ev.Data.maxInstances == 0 && ev.Data.placements != null &&
                    ev.Data.placements.Length >= HeavyPlacementThreshold);
        }

        internal static bool ShouldShedByOpenBudget(
            double now, int tier, bool isPlayerFeedback, bool reviving, int ownerVoiceCount, bool firstAudibility)
        {
            if (!BurstCoalesceEnabled || tier < TierSfxActive || isPlayerFeedback) return false;
            if (now < lastSfxOpenDsp) ResetSfxOpenBudget();
            int recent = 0;
            for (int i = 0; i < recentSfxOpenCount; i++)
            {
                double age = now - recentSfxOpens[i];
                if (age >= 0.0 && age < VitaVoiceOpenWindow) recent++;
            }
            if (recent >= VitaVoiceOpenHardBudget) return true;
            if (recent >= VitaVoiceOpenSoftBudget && ((reviving && !firstAudibility) || ownerVoiceCount >= 1)) return true;
            return false;
        }

        internal static void RecordSfxOpen(double now, int tier, bool isPlayerFeedback)
        {
            if (!BurstCoalesceEnabled || tier < TierSfxActive || isPlayerFeedback) return;
            if (now < lastSfxOpenDsp) ResetSfxOpenBudget();
            lastSfxOpenDsp = now;
            recentSfxOpens[recentSfxOpenCursor] = now;
            recentSfxOpenCursor++;
            if (recentSfxOpenCursor >= recentSfxOpens.Length) recentSfxOpenCursor = 0;
            if (recentSfxOpenCount < recentSfxOpens.Length) recentSfxOpenCount++;
        }

        internal static double ComputeEffectiveCooldown(FmodEvent ev, int maxActive, int activeLive, bool standbyCap, bool isChild)
        {
            if (ev == null || ev.Data == null) return 0.0;
            double cd = ev.Data.cooldown;
            if (!standbyCap && cd > 0.0 && maxActive > 0 && activeLive >= maxActive && cd < SaturatedRetriggerFloor)
                return SaturatedRetriggerFloor;
            return cd;
        }

        internal const double PlayingHealthCheckInterval = 0.50;
        internal const double StandbyAudibilityHysteresis = 0.25;

        // Voice steal tiers (lower = higher protection from stealing / Mixer virtualization):
        //   0: Active Music
        //   1: Fading-out Music
        //   2: Active Player feedback / UI
        //   3: Active non-Music SFX
        //   4: Active Environment ambience
        //   5: Fading-out non-Music
        internal const int TierMusicActive = 0;
        internal const int TierMusicFading = 1;
        internal const int TierPlayerFeedbackActive = 2;
        internal const int TierSfxActive = 3;
        internal const int TierEnvActive = 4;
        internal const int TierNonMusicFading = 5;

        internal static void ClassifyBus(FmodBus bus)
        {
            if (bus == null) return;
            string path = bus.Data != null ? bus.Data.path : null;
            FmodBusCategory parentCat = bus.Parent != null ? bus.Parent.Category : FmodBusCategory.None;
            FmodBusCategory cat = FmodConfig.ClassifyBus != null
                ? FmodConfig.ClassifyBus(path, parentCat)
                : FmodConfig.DefaultClassifyBus(path, parentCat);
            bus.Category = cat;
            bus.IsMusic = (cat & FmodBusCategory.Music) != 0;
            bus.IsEnvironment = !bus.IsMusic && (cat & FmodBusCategory.Environment) != 0;
            bus.IsPlayerFeedback = !bus.IsMusic && !bus.IsEnvironment && (cat & FmodBusCategory.PlayerFeedback) != 0;
        }

        internal static int ComputeStealTier(bool isMusic, bool isEnvironment, bool fadingOut)
        {
            return ComputeStealTier(isMusic, isEnvironment, false, fadingOut);
        }

        internal static int ComputeStealTier(bool isMusic, bool isEnvironment, bool isPlayerFeedback, bool fadingOut)
        {
            if (isMusic) return fadingOut ? TierMusicFading : TierMusicActive;
            if (fadingOut) return TierNonMusicFading;
            if (isPlayerFeedback) return TierPlayerFeedbackActive;
            return isEnvironment ? TierEnvActive : TierSfxActive;
        }

        internal static int ComputeSourcePriority(int tier)
        {
            switch (tier)
            {
                case TierMusicActive: return 16;
                case TierMusicFading: return 32;
                case TierPlayerFeedbackActive: return 64;
                case TierSfxActive: return 112;
                case TierEnvActive: return 160;
                default: return 224;
            }
        }

        internal static FmodData Data;
        internal static FmodEvent[] Events = new FmodEvent[0];
        internal static FmodBus[] Buses = new FmodBus[0];
        internal static float[] Globals = new float[0];
        static float[] publishedGlobals = new float[0];
        internal static bool GlobalsDirty;
        internal static int ParameterUpdate;
        internal static bool[] MixerParameters = new bool[0];
        internal static float[] VcaVolumes = new float[0];
        static AudioClip[] clips = new AudioClip[0];
        static readonly List<FmodInstance> updating = new List<FmodInstance>();
        static readonly List<FmodInstance> lateSnapshot = new List<FmodInstance>();
        static readonly List<FmodEvent> standbyEvents = new List<FmodEvent>();
        static readonly List<FmodVoice> freeVoices = new List<FmodVoice>(), usedVoices = new List<FmodVoice>();
        internal static readonly List<FmodSnapshotUse> Snapshots = new List<FmodSnapshotUse>();
        static readonly Dictionary<FmodInstrumentData, int> sequence = new Dictionary<FmodInstrumentData, int>();
        static readonly Dictionary<FmodInstrumentData, int> lastPick = new Dictionary<FmodInstrumentData, int>();
        internal static readonly System.Random Rng = new System.Random();
        internal static Vector3 ListenerPosition;
        internal static bool ListenerSet;
        static int streams;
        static int envStreams;
        static GameObject host;
        static AudioListener ownListener;
        static int lastUpdateFrame = -1;
        internal static int TickSerial;
        internal static bool BusesDirty = true;
        internal static int StateRevision;
        public static Action OnTick;
        static bool isVita;
        const long VitaScenePreloadSampleBudget = 180L * 48000L;
        const int VitaScenePreloadStreamBudget = 16;
        static readonly Dictionary<int, HashSet<int>> scenePinnedClips = new Dictionary<int, HashSet<int>>();
        static long scenePreloadedSamples;
        static int scenePreloadedStreams;
        static bool busDspAvailable;
        static bool busTapAvailable = true;
        static bool dynamicBusPoolExhaustedLogged;
        const int MaxNativeBusId = 63;
        static readonly Stack<int> freeDynamicBuses = new Stack<int>();
        internal static bool BusDspAvailable { get { return busDspAvailable; } }
        internal static bool Quitting;

        static string Tag { get { return string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag; } }

        static bool SkipCleanBusUpdates()
        {
            return FmodConfig.SkipCleanBusUpdates != null && FmodConfig.SkipCleanBusUpdates();
        }

        static bool IgnoreScene(string name)
        {
            return FmodConfig.IgnoreSceneName != null && FmodConfig.IgnoreSceneName(name);
        }

        // Optional internal test hooks (null in production) for pure-C# unit tests without native icalls.
        internal static Action<string> TestFsb5KeySink = null;
        internal static Action<int, bool, bool> TestBusTapSink = null;
        internal static Func<int, float[], int, bool, int> TestBusSpectrumSource = null;
        internal static Action<int, bool> TestClearBusEffectsSink = null;
        internal static Action<int, int, float, float> TestSetBusSink = null;
        internal static Action<AudioSource, int, float> TestSetSourceBusSink = null;
        internal static Action<AudioSource, float, float, float, float> TestSetSourceFiltersSink = null;
        internal static Action<AudioSource, FmodThreeBandEqData> TestSetSourceThreeBandEqSink = null;
        internal static Func<int, int, float, bool> TestSetBusSendSink = null;

        static bool DetectBusDsp()
        {
            if (TestClearBusEffectsSink != null) return true;
            try { ClearNativeBusEffects(0, false); return true; }
            catch { return false; }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void ClearNativeBusEffectsIcall(int busId, bool resetState)
        {
            Radical.Audio.ClearBusEffects(busId, resetState);
        }

        static void ClearNativeBusEffects(int busId, bool resetState)
        {
            if (TestClearBusEffectsSink != null) { TestClearBusEffectsSink(busId, resetState); return; }
            ClearNativeBusEffectsIcall(busId, resetState);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void SetNativeFsb5KeyIcall(string key)
        {
            Radical.Audio.SetFsb5Key(key);
        }

        static void SetNativeFsb5Key(string key)
        {
            if (TestFsb5KeySink != null) { TestFsb5KeySink(key); return; }
            SetNativeFsb5KeyIcall(key);
        }

        // Passes an optional FSB5 decryption key to Radical's audio loader without ever logging it.
        internal static void ApplyFsb5Key(string key)
        {
            if (string.IsNullOrEmpty(key)) return;
            try { SetNativeFsb5Key(key); }
            catch (Exception) { /* Older Radical builds without SetFsb5Key stay compatible for plaintext banks. */ }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static bool ApplyNativeBusSendIcall(int busId, int targetBusId, float gain)
        {
            return Radical.Audio.SetBusSend(busId, targetBusId, gain);
        }

        static bool ApplyNativeBusSend(int busId, int targetBusId, float gain)
        {
            if (TestSetBusSendSink != null) return TestSetBusSendSink(busId, targetBusId, gain);
            return ApplyNativeBusSendIcall(busId, targetBusId, gain);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void ApplyNativeBusTapIcall(int busId, bool enabled, bool input)
        {
            if (input) Radical.Audio.SetBusInputTap(busId, enabled);
            else Radical.Audio.SetBusTap(busId, enabled);
        }

        static void ApplyNativeBusTap(int busId, bool enabled, bool input)
        {
            if (TestBusTapSink != null) { TestBusTapSink(busId, enabled, input); return; }
            ApplyNativeBusTapIcall(busId, enabled, input);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static int ReadNativeBusSpectrumIcall(int busId, float[] outMagnitudes, int windowType, bool input)
        {
            if (input) return Radical.Audio.GetBusInputSpectrum(busId, outMagnitudes, windowType);
            return Radical.Audio.GetBusSpectrum(busId, outMagnitudes, windowType);
        }

        static int ReadNativeBusSpectrum(int busId, float[] outMagnitudes, int windowType, bool input)
        {
            if (TestBusSpectrumSource != null) return TestBusSpectrumSource(busId, outMagnitudes, windowType, input);
            return ReadNativeBusSpectrumIcall(busId, outMagnitudes, windowType, input);
        }

        static void RecomputeBusHierarchy()
        {
            for (int i = 0; i < Buses.Length; i++)
            {
                FmodBus b = Buses[i];
                if (b.Parent != null)
                {
                    b.ParentNativeBus = b.Parent.EffectiveMixerBus;
                    b.EffectiveMixerBus = b.MixerBusId > 0 ? b : b.Parent.EffectiveMixerBus;
                }
                else
                {
                    b.ParentNativeBus = null;
                    b.EffectiveMixerBus = b.MixerBusId > 0 ? b : null;
                }
                b.LastNativeGain = -1f;
                b.LastNativePostGain = -1f;
            }
        }

        static void MarkLiveInstancesDirty()
        {
            List<FmodInstance> live = FmodNative.LiveInstances();
            for (int i = 0; i < live.Count; i++) live[i].MarkDirty();
        }

        static bool AllocateDynamicBusFor(FmodBus bus)
        {
            if (bus == null || bus.MixerBusId > 0) return false;
            if (freeDynamicBuses.Count == 0)
            {
                if (!dynamicBusPoolExhaustedLogged)
                {
                    dynamicBusPoolExhaustedLogged = true;
                    Debug.LogWarning(Tag + " dynamic bus pool exhausted; cannot tap bus " + bus.Data.path);
                }
                return false;
            }
            int id = freeDynamicBuses.Pop();
            try
            {
                ClearNativeBusEffects(id, true);
                bus.MixerBusId = id;
                bus.DynamicNativeBus = true;
                return true;
            }
            catch
            {
                bus.MixerBusId = 0;
                bus.DynamicNativeBus = false;
                freeDynamicBuses.Push(id);
                throw;
            }
        }

        static void RollbackDynamicBus(FmodBus bus)
        {
            if (bus == null || bus.MixerBusId <= 0) return;
            int id = bus.MixerBusId;
            bus.MixerBusId = 0;
            bus.DynamicNativeBus = false;
            try { ClearNativeBusEffects(id, true); } catch { }
            try { ApplyNativeBus(id, 0, 1f, 0f); } catch { }
            freeDynamicBuses.Push(id);
        }

        internal static bool AcquireBusTap(FmodBus bus, bool input)
        {
            if (bus == null || !busDspAvailable || !busTapAvailable) return false;
            bool allocatedBus = false;
            bool allocatedParent = false;
            if (bus.MixerBusId <= 0)
            {
                if (!AllocateDynamicBusFor(bus)) return false;
                allocatedBus = true;
            }
            // An output tap reads post_gain on `bus`. If `bus.Parent` is non-native, ancestor attenuation/mute
            // collapses into `bus`'s post_gain and would silence the output tap. Give `bus.Parent` a native bus
            // so `bus` keeps post_gain = 1 into its parent while the parent carries ancestor gain downstream.
            if (!input && bus.Parent != null && bus.Parent.MixerBusId <= 0 && freeDynamicBuses.Count > 0)
            {
                try
                {
                    allocatedParent = AllocateDynamicBusFor(bus.Parent);
                }
                catch
                {
                    if (allocatedBus)
                    {
                        RollbackDynamicBus(bus);
                        RecomputeBusHierarchy();
                        BusesDirty = true;
                    }
                    throw;
                }
            }
            if (allocatedBus || allocatedParent)
            {
                try
                {
                    RecomputeBusHierarchy();
                    BusesDirty = true;
                    UpdateBuses();
                }
                catch
                {
                    if (allocatedParent) RollbackDynamicBus(bus.Parent);
                    if (allocatedBus) RollbackDynamicBus(bus);
                    RecomputeBusHierarchy();
                    BusesDirty = true;
                    throw;
                }
            }
            int current = input ? bus.InputTapRefCount : bus.TapRefCount;
            if (current == 0)
            {
                try { ApplyNativeBusTap(bus.MixerBusId, true, input); }
                catch (Exception)
                {
                    busTapAvailable = false;
                    if (allocatedParent) RollbackDynamicBus(bus.Parent);
                    if (allocatedBus) RollbackDynamicBus(bus);
                    if (allocatedBus || allocatedParent)
                    {
                        RecomputeBusHierarchy();
                        BusesDirty = true;
                        try { UpdateBuses(); } catch { }
                        MarkLiveInstancesDirty();
                    }
                    return false;
                }
            }
            if (input) bus.InputTapRefCount++;
            else bus.TapRefCount++;
            if (allocatedBus || allocatedParent || current == 0) MarkLiveInstancesDirty();
            return true;
        }

        internal static void ReleaseBusTap(FmodBus bus, bool input)
        {
            if (bus == null || (input ? bus.InputTapRefCount : bus.TapRefCount) <= 0) return;
            int count = input ? --bus.InputTapRefCount : --bus.TapRefCount;
            if (count == 0)
            {
                if (busDspAvailable && busTapAvailable && bus.MixerBusId > 0)
                {
                    try { ApplyNativeBusTap(bus.MixerBusId, false, input); }
                    catch (Exception) { busTapAvailable = false; }
                }
                MarkLiveInstancesDirty();
            }
        }

        internal static int ReadBusSpectrum(FmodBus bus, float[] outMagnitudes, int windowType, bool input)
        {
            if (outMagnitudes == null || outMagnitudes.Length == 0) return 0;
            if (!busDspAvailable || !busTapAvailable || bus == null || bus.MixerBusId <= 0)
            {
                Array.Clear(outMagnitudes, 0, outMagnitudes.Length);
                return 0;
            }
            try
            {
                int written = ReadNativeBusSpectrum(bus.MixerBusId, outMagnitudes, windowType, input);
                if (written < 0) written = 0;
                if (written < outMagnitudes.Length)
                    Array.Clear(outMagnitudes, written, outMagnitudes.Length - written);
                return written;
            }
            catch (Exception)
            {
                busTapAvailable = false;
                Array.Clear(outMagnitudes, 0, outMagnitudes.Length);
                return 0;
            }
        }

        internal static bool HasActiveDynamics(FmodDynamicsData[] dynamics)
        {
            if (dynamics == null) return false;
            for (int i = 0; i < dynamics.Length; i++)
                if (dynamics[i] != null && !dynamics[i].bypass) return true;
            return false;
        }

        static void ApplyDynamicsToBus(int busId, FmodDynamicsData[] dynamics)
        {
            if (!busDspAvailable || busId <= 0 || dynamics == null) return;
            for (int i = 0; i < dynamics.Length; i++)
            {
                FmodDynamicsData d = dynamics[i];
                if (d == null || d.bypass) continue;
                if (d.kind == 0)
                {
                    int scBus = 0;
                    if (d.useSidechain && d.sidechainBus >= 0 && d.sidechainBus < Buses.Length)
                    {
                        FmodBus sender = Buses[d.sidechainBus];
                        scBus = sender.PostFaderBusId > 0 ? sender.PostFaderBusId : sender.MixerBusId;
                        // Only retain voices for a bound compressor with a realized tap.
                        // Older metadata and the bus-pool fallback keep legacy virtualization.
                        if (scBus > 0 && sender.Data.sidechainSender &&
                            (sender.Data.sidechainTap == 1 || !sender.FaderAfterEffects || sender.PostFaderBusId > 0))
                            sender.ActiveSidechainTap = sender.Data.sidechainTap;
                    }
                    Radical.Audio.AddBusCompressor(
                        busId, d.threshold, d.ratio, d.attack, d.release, d.makeup, d.linked, d.useSidechain, scBus);
                }
                else if (d.kind == 1)
                {
                    Radical.Audio.AddBusLimiter(busId, d.release, d.ceiling, d.makeup, d.linked);
                }
                else if (d.kind == 2)
                {
                    Radical.Audio.AddBusDistortion(busId, d.distortion);
                }
            }
        }

        static void ConfigureMixerBuses()
        {
            freeDynamicBuses.Clear();
            dynamicBusPoolExhaustedLogged = false;
            busDspAvailable = DetectBusDsp();
            busTapAvailable = busDspAvailable;
            if (!busDspAvailable) return;
            reverbAvailable = true;
            string reverbMode = Environment.GetEnvironmentVariable("RADICAL_AUDIO_REVERB");
            ReverbsOff = reverbMode == "off" || (isVita && FmodConfig.DefaultReverbsOffOnVita && reverbMode != "full");
            string leanRaw = FmodConfig.EnvGet("LEAN");
            Lean = !string.IsNullOrEmpty(leanRaw) ? FmodConfig.ParseBool(leanRaw, FmodConfig.DefaultLean) : FmodConfig.DefaultLean;
            bool noSends = ReverbsOff && Lean;
            EventSends = !noSends;
            for (int i = 0; i < Buses.Length; i++)
            {
                FmodBusData d = Buses[i].Data;
                Buses[i].Reverb = new float[d.reverbs.Length];
                Array.Copy(d.reverbs, Buses[i].Reverb, d.reverbs.Length);
                Buses[i].ReverbApplied = new float[d.reverbs.Length];
                int sends = noSends ? 0 : d.sends.Length / FmodBusData.SendStride;
                Buses[i].SendDb = new float[sends];
                Buses[i].SendApplied = new float[sends];
                for (int k = 0; k < sends; k++)
                {
                    Buses[i].SendApplied[k] = -1f;
                    int target = (int)d.sends[k * FmodBusData.SendStride + 1];
                    if (target >= 0 && target < Buses.Length) Buses[target].SendTarget = true;
                }
                Buses[i].FaderAfterEffects = d.fader > 0 && (HasActiveDynamics(d.dynamics) || HasActiveReverb(d) || sends > 0);
            }
            if (EventSends)
                for (int e = 0; e < Data.events.Length; e++)
                {
                    FmodEventData ed = Data.events[e];
                    MarkSendTargets(ed.sends);
                    if (ed.trackDynamics != null)
                        foreach (FmodTrackDynamicsData td in ed.trackDynamics) MarkSendTargets(td.sends);
                }
            var reached = new bool[Buses.Length];
            for (int e = 0; e < Data.events.Length; e++)
                for (int b = Data.events[e].bus; b >= 0 && b < Buses.Length && !reached[b]; b = Buses[b].Data.parent)
                    reached[b] = true;
            int nextId = 1;
            for (int i = 0; i < Buses.Length; i++)
            {
                FmodBus b = Buses[i];
                bool needsNative = HasActiveDynamics(b.Data.dynamics) || b.Data.sidechainSender ||
                                   (HasActiveReverb(b.Data) && (reached[i] || b.SendTarget)) ||
                                   (b.SendDb.Length > 0 && reached[i]) || b.SendTarget;
                if (needsNative && nextId <= MaxNativeBusId) b.MixerBusId = nextId++;
                else if (needsNative) Debug.LogWarning(Tag + " no mixer bus left for " + b.Data.path);
                if (b.Parent != null)
                {
                    b.ParentNativeBus = b.Parent.EffectiveMixerBus;
                    b.EffectiveMixerBus = b.MixerBusId > 0 ? b : b.Parent.EffectiveMixerBus;
                }
                else
                {
                    b.ParentNativeBus = null;
                    b.EffectiveMixerBus = b.MixerBusId > 0 ? b : null;
                }
            }
            // A compressor reads its key bus after effects but before native post gain.
            // Reserve ordinary mixer buses first, and leave the dynamic bus reserve intact.
            foreach (FmodBus b in Buses)
            {
                if (b.MixerBusId <= 0 || !b.Data.sidechainSender) continue;
                if (b.Data.sidechainTap == 1)
                    b.FaderAfterEffects = true;
                else if (b.Data.sidechainTap == 2 && b.FaderAfterEffects)
                {
                    if (nextId > MaxNativeBusId - SendBusReserve)
                    {
                        Debug.LogWarning(Tag + " no post-fader bus left for " + b.Data.path + ", using pre-fader sidechain");
                        continue;
                    }
                    b.PostFaderBusId = nextId++;
                    ClearNativeBusEffects(b.PostFaderBusId, true);
                }
            }
            for (int id = MaxNativeBusId; id >= nextId; id--) freeDynamicBuses.Push(id);
            var fx = new List<FmodBus>();
            for (int i = 0; i < Buses.Length; i++)
            {
                FmodBus b = Buses[i];
                if (b.MixerBusId <= 0)
                {
                    b.Reverb = b.ReverbApplied = new float[0];
                    continue;
                }
                if (b.Reverb.Length > 0 || b.SendDb.Length > 0) fx.Add(b);
                if (b.SendTarget && HasActiveReverb(b.Data) && !HasActiveDynamics(b.Data.dynamics))
                    ClearNativeBusEffects(b.MixerBusId, true);
                else ApplyBusEffects(b, false);
            }
            fxBuses = fx.ToArray();
        }

        static void MarkSendTargets(float[] sends)
        {
            if (sends == null) return;
            for (int k = 0; k + FmodTrackDynamicsData.SendStride <= sends.Length; k += FmodTrackDynamicsData.SendStride)
            {
                int t = (int)sends[k];
                if (t >= 0 && t < Buses.Length) Buses[t].SendTarget = true;
            }
        }

        internal static bool ApplyInstanceSends(int busId, float[] sends)
        {
            if (!busDspAvailable || !EventSends || !reverbAvailable || busId <= 0 || sends == null) return true;
            for (int k = 0; k + FmodTrackDynamicsData.SendStride <= sends.Length; k += FmodTrackDynamicsData.SendStride)
            {
                int t = (int)sends[k];
                FmodBus target = t >= 0 && t < Buses.Length ? Buses[t] : null;
                if (target == null || target.MixerBusId <= 0) continue;
                if (!target.EffectsLive) ApplyBusEffects(target, false);
                if (!ApplyNativeBusSend(busId, target.MixerBusId, Decibels(sends[k + 1])))
                    return false;
            }
            return true;
        }

        static bool reverbAvailable;
        internal static bool ReverbsOff, Lean = true;
        internal static bool EventSends;
        static FmodBus[] fxBuses = new FmodBus[0];

        static bool HasActiveReverb(FmodBusData d)
        {
            for (int k = 0; k + FmodBusData.ReverbStride <= d.reverbs.Length; k += FmodBusData.ReverbStride)
                if (d.reverbs[k + 1] == 0f) return true;
            return false;
        }

        static void ApplyBusEffects(FmodBus b, bool preserve)
        {
            ClearNativeBusEffects(b.MixerBusId, !preserve);
            if (!preserve)
                for (int k = 0; k < b.SendApplied.Length; k++) b.SendApplied[k] = -1f;
            FmodDynamicsData[] dynamics = b.Data.dynamics;
            float[] reverbs = b.Reverb;
            int di = 0, ri = 0;
            while (true)
            {
                while (di < dynamics.Length && (dynamics[di] == null || dynamics[di].bypass)) di++;
                while (ri + FmodBusData.ReverbStride <= reverbs.Length && reverbs[ri + 1] != 0f) ri += FmodBusData.ReverbStride;
                bool haveD = di < dynamics.Length, haveR = ri + FmodBusData.ReverbStride <= reverbs.Length;
                if (!haveD && !haveR) break;
                if (haveR && (!haveD || reverbs[ri] < dynamics[di].order))
                {
                    AddReverb(b.MixerBusId, reverbs, ri + 2);
                    ri += FmodBusData.ReverbStride;
                }
                else
                {
                    ApplyDynamicsToBus(b.MixerBusId, new[] { dynamics[di] });
                    di++;
                }
            }
            Array.Copy(b.Reverb, b.ReverbApplied, b.Reverb.Length);
            b.EffectsLive = true;
        }

        static void AddReverb(int busId, float[] v, int at)
        {
            if (!reverbAvailable) return;
            try
            {
                Radical.Audio.AddBusReverb(busId, v[at], v[at + 1], v[at + 2], v[at + 3], v[at + 4], v[at + 5], v[at + 6],
                                           v[at + 7], v[at + 8], v[at + 9], v[at + 10], v[at + 11], v[at + 12]);
            }
            catch (Exception e)
            {
                reverbAvailable = false;
                Debug.LogWarning(Tag + " no bus reverb in this Radical (" + e.GetType().Name + "): reverbs left out");
            }
        }

        static void UpdateEffects()
        {
            if (!busDspAvailable) return;
            for (int i = 0; i < fxBuses.Length; i++)
            {
                FmodBus b = fxBuses[i];
                if (b.EffectsLive && b.Reverb.Length > 0)
                {
                    bool changed = false;
                    for (int k = 0; k < b.Reverb.Length && !changed; k++)
                        changed = Math.Abs(b.Reverb[k] - b.ReverbApplied[k]) > 1e-3f;
                    if (changed) ApplyBusEffects(b, true);
                }
                float[] sends = b.Data.sends;
                for (int k = 0; k < b.SendDb.Length; k++)
                {
                    int t = (int)sends[k * FmodBusData.SendStride + 1];
                    FmodBus target = t >= 0 && t < Buses.Length ? Buses[t] : null;
                    float gain = target != null && target.MixerBusId > 0 && target.OwnGain > 1e-4f ? Decibels(b.SendDb[k]) : 0f;
                    if (gain > 0f && !target.EffectsLive) ApplyBusEffects(target, false);
                    if (Math.Abs(gain - b.SendApplied[k]) <= 1e-5f) continue;
                    if (!reverbAvailable && gain > 0f) continue;
                    bool taken;
                    try { taken = ApplyNativeBusSend(b.MixerBusId, target != null ? target.MixerBusId : 0, gain); }
                    catch (Exception) { reverbAvailable = false; continue; }
                    if (taken) b.SendApplied[k] = gain;
                    else BusesDirty = true;
                }
            }
        }

        const int SendBusReserve = 8;

        internal static int AcquireDynamicBus(int parentBusId, float gain, float postGain, FmodDynamicsData[] dynamics)
        {
            if (!busDspAvailable) return 0;
            if (!HasActiveDynamics(dynamics) && freeDynamicBuses.Count <= SendBusReserve) return 0;
            if (freeDynamicBuses.Count == 0)
            {
                if (!dynamicBusPoolExhaustedLogged)
                {
                    dynamicBusPoolExhaustedLogged = true;
                    Debug.LogWarning(Tag + " dynamic bus pool exhausted; falling back to shared mixer bus");
                }
                return 0;
            }
            int id = freeDynamicBuses.Pop();
            try
            {
                ClearNativeBusEffects(id, true);
                ApplyNativeBus(id, parentBusId, gain, postGain);
                if (HasActiveDynamics(dynamics)) ApplyDynamicsToBus(id, dynamics);
                return id;
            }
            catch
            {
                try { ClearNativeBusEffects(id, true); } catch { }
                try { ApplyNativeBus(id, 0, 1f, 0f); } catch { }
                freeDynamicBuses.Push(id);
                throw;
            }
        }

        internal static void UpdateDynamicBus(int busId, int parentBusId, float gain, float postGain)
        {
            if (!busDspAvailable || busId <= 0) return;
            ApplyNativeBus(busId, parentBusId, gain, postGain);
        }

        internal static void ReleaseDynamicBus(int busId)
        {
            if (!busDspAvailable || busId <= 0) return;
            try
            {
                ClearNativeBusEffects(busId, true);
                ApplyNativeBus(busId, 0, 1f, 0f);
            }
            finally
            {
                freeDynamicBuses.Push(busId);
            }
        }

        // Placement EQ is immutable. Only write it when a pooled source changes tracks.
        internal static void EqualizeVoice(FmodVoice voice, FmodThreeBandEqData eq)
        {
            if (voice.ThreeBandEq == eq || voice.Source == null) return;
            if (TestSetSourceThreeBandEqSink != null) TestSetSourceThreeBandEqSink(voice.Source, eq);
            else ApplyVoiceEq(voice.Source, eq);
            voice.ThreeBandEq = eq;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void ApplyVoiceEq(AudioSource source, FmodThreeBandEqData eq)
        {
            if (eq == null) Radical.Audio.SetSourceThreeBandEq(source, 0f, 0f, 0f, 0f, 0f, 0);
            else Radical.Audio.SetSourceThreeBandEq(source, eq.lowDb, eq.midDb, eq.highDb, eq.lowHz, eq.highHz, eq.slope);
        }

        internal static void FilterVoice(FmodVoice voice, float lowHz, float lowQ, float highHz, float highQ)
        {
            if (voice.LowHz == lowHz && voice.HighHz == highHz && voice.LowQ == lowQ && voice.HighQ == highQ) return;
            if (voice.Source != null)
            {
                if (TestSetSourceFiltersSink != null) TestSetSourceFiltersSink(voice.Source, lowHz, lowQ, highHz, highQ);
                else ApplyVoiceFilters(voice.Source, lowHz, lowQ, highHz, highQ);
            }
            voice.LowHz = lowHz;
            voice.HighHz = highHz;
            voice.LowQ = lowQ;
            voice.HighQ = highQ;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void ApplyVoiceFilters(AudioSource source, float lowHz, float lowQ, float highHz, float highQ)
        {
            Radical.Audio.SetSourceFilters(source, lowHz, lowQ, highHz, highQ);
        }

        internal static void RouteVoice(FmodVoice voice, int busId, float inputScale)
        {
            if (!busDspAvailable || voice == null || voice.Source == null) return;
            if (voice.BusId == busId && Math.Abs(voice.BusInputScale - inputScale) <= 1e-4f) return;
            ApplyVoiceRoute(voice.Source, busId, inputScale);
            voice.BusId = busId;
            voice.BusInputScale = inputScale;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void ApplyNativeBusIcall(int busId, int parentBusId, float preGain, float postGain)
        {
            Radical.Audio.SetBus(busId, parentBusId, preGain, postGain);
        }

        static void ApplyNativeBus(int busId, int parentBusId, float preGain, float postGain)
        {
            if (TestSetBusSink != null) { TestSetBusSink(busId, parentBusId, preGain, postGain); return; }
            ApplyNativeBusIcall(busId, parentBusId, preGain, postGain);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void ApplyVoiceRouteIcall(AudioSource source, int busId, float inputScale)
        {
            Radical.Audio.SetSourceBus(source, busId, inputScale);
        }

        static void ApplyVoiceRoute(AudioSource source, int busId, float inputScale)
        {
            if (TestSetSourceBusSink != null) { TestSetSourceBusSink(source, busId, inputScale); return; }
            ApplyVoiceRouteIcall(source, busId, inputScale);
        }

        static string LoadEventsJsonText()
        {
            if (FmodConfig.LoadEventsJson != null)
            {
                string custom = FmodConfig.LoadEventsJson();
                if (!string.IsNullOrEmpty(custom)) return custom;
            }
            string envPath = FmodConfig.EnvGet("EVENTS");
            if (!string.IsNullOrEmpty(envPath) && File.Exists(envPath))
                return File.ReadAllText(envPath);
            string streamingPath = System.IO.Path.Combine(Application.streamingAssetsPath, "FmodData/events.json");
            if (File.Exists(streamingPath))
                return File.ReadAllText(streamingPath);
            string altPath = System.IO.Path.Combine(Application.streamingAssetsPath, "events.json");
            if (File.Exists(altPath))
                return File.ReadAllText(altPath);
            string dataPath = System.IO.Path.Combine(Application.dataPath, "FmodData/events.json");
            if (File.Exists(dataPath))
                return File.ReadAllText(dataPath);
            TextAsset asset = Resources.Load<TextAsset>("FmodData/events");
            if (asset != null)
            {
                string text = asset.text;
                Resources.UnloadAsset(asset);
                return text;
            }
            return null;
        }

        internal static bool Initialize()
        {
            if (Data != null) return Data.events.Length > 0;
            isVita = FmodConfig.IsVita();
            string burstRaw = FmodConfig.EnvGet("BURST_COALESCE");
            BurstCoalesceEnabled = !string.IsNullOrEmpty(burstRaw) ? FmodConfig.ParseBool(burstRaw, isVita) : isVita;
            string maxStreamsRaw = FmodConfig.EnvGet("MAX_STREAMS");
            maxStreamsOverride = !string.IsNullOrEmpty(maxStreamsRaw) ? FmodConfig.ParseInt(maxStreamsRaw, 0, 1, 32) : 0;
            string maxEnvStreamsRaw = FmodConfig.EnvGet("MAX_ENV_STREAMS");
            maxEnvStreamsOverride = !string.IsNullOrEmpty(maxEnvStreamsRaw) ? FmodConfig.ParseInt(maxEnvStreamsRaw, -1, 0, 32) : -1;
            envStreams = 0;
            if (FmodConfig.GetFsb5Key != null)
            {
                string key = FmodConfig.GetFsb5Key();
                if (!string.IsNullOrEmpty(key)) ApplyFsb5Key(key);
            }
            string json = LoadEventsJsonText();
            FmodData parsed;
            if (!string.IsNullOrEmpty(json))
            {
                parsed = FmodJson.Deserialize(json);
            }
            else
            {
                Debug.Log(Tag + " no event data (FmodData/events.json): playing silently");
                parsed = FmodJson.EmptyData();
            }
            parsed = FmodJson.Normalize(parsed);
            AudioClip[] newClips = new AudioClip[parsed.clips.Length];
            FmodBus[] newBuses = new FmodBus[parsed.buses.Length];
            MixerParameters = new bool[parsed.parameters.Length];
            for (int i = 0; i < newBuses.Length; i++)
            {
                var bus = new FmodBus { Data = parsed.buses[i], Index = i };
                foreach (FmodAutomationData curve in bus.Data.automation)
                    if (curve != null && curve.parameter >= 0 && curve.parameter < MixerParameters.Length &&
                        parsed.parameters[curve.parameter].global)
                        MixerParameters[curve.parameter] = true;
                if (bus.Data.parent >= 0 && bus.Data.parent < i) bus.Parent = newBuses[bus.Data.parent];
                ClassifyBus(bus);
                newBuses[i] = bus;
            }
            float[] newVcaVolumes = new float[parsed.vcas.Length];
            for (int i = 0; i < newVcaVolumes.Length; i++) newVcaVolumes[i] = 1f;
            float[] newGlobals = new float[parsed.parameters.Length];
            for (int i = 0; i < newGlobals.Length; i++) newGlobals[i] = parsed.parameters[i].defaultValue;
            Data = parsed;
            clips = newClips;
            Buses = newBuses;
            VcaVolumes = newVcaVolumes;
            Globals = newGlobals;
            publishedGlobals = new float[newGlobals.Length];
            Array.Copy(newGlobals, publishedGlobals, newGlobals.Length);
            GlobalsDirty = false;
            ParameterUpdate = 0;
            Events = new FmodEvent[Data.events.Length];
            for (int i = 0; i < Events.Length; i++) Events[i] = MakeEvent(Data.events[i], i);
            standbyEvents.Clear();
            ResetSfxOpenBudget();
            scenePinnedClips.Clear();
            scenePreloadedSamples = 0;
            scenePreloadedStreams = 0;
            lastUpdateFrame = -1;
            TickSerial = 0;
            Application.quitting += () => Quitting = true;
            SceneManager.sceneUnloaded += scene => OnSceneUnloaded(scene);
            SceneManager.sceneLoaded += (scene, mode) =>
            {
                if (!IgnoreScene(scene.name))
                    KeepOneListener();
            };
            BuildPool();
            ConfigureOutputGain();
            ConfigureMixerBuses();
            UpdateBuses();
            Debug.Log(Tag + " " + Data.events.Length + " events, " + Data.snapshots.Length + " snapshots, " +
                      Data.clips.Length + " clips, " + MaxVoices + " voices, " + MaxStreams + " streams" +
                      (MaxEnvStreams > 0 ? " (env<=" + MaxEnvStreams + ")" : "") +
                      " (zero-transcode FSB5, gain " +
                      (AudioListener.volume / VoiceHeadroom).ToString("F2", System.Globalization.CultureInfo.InvariantCulture) +
                      "x, headroom " + VoiceHeadroom.ToString("F1", System.Globalization.CultureInfo.InvariantCulture) + "x)");
            return Data.events.Length > 0;
        }

        static float ComputeVoiceHeadroom(FmodData data)
        {
            if (data == null || data.events == null || data.instruments == null) return 1f;
            float maxDb = 0f;
            for (int e = 0; e < data.events.Length; e++)
            {
                FmodEventData ev = data.events[e];
                if (ev == null || ev.placements == null) continue;
                for (int p = 0; p < ev.placements.Length; p++)
                {
                    FmodPlacementData pl = ev.placements[p];
                    if (pl == null || pl.instrument < 0 || pl.instrument >= data.instruments.Length) continue;
                    bool allStream;
                    float instrumentDb = EstimateInstrumentDb(data, pl.instrument, out allStream);
                    float autoDb = 0f;
                    if (pl.automation != null && ev.automation != null)
                    {
                        for (int a = 0; a < pl.automation.Length; a++)
                        {
                            int ai = pl.automation[a];
                            if (ai < 0 || ai >= ev.automation.Length) continue;
                            FmodAutomationData curve = ev.automation[ai];
                            if (curve == null || curve.property != 0 || curve.y == null) continue;
                            float curveMax = 0f;
                            for (int y = 0; y < curve.y.Length; y++)
                                if (curve.y[y] > curveMax) curveMax = curve.y[y];
                            autoDb += curveMax;
                        }
                    }
                    float db = ev.volume + pl.volume + instrumentDb + autoDb;
                    if (db > maxDb) maxDb = db;
                }
            }
            if (maxDb <= 0f) return 1f;
            return Mathf.Min(32f, Mathf.Ceil(Decibels(Mathf.Min(maxDb, 24f))));
        }

        static void ConfigureOutputGain()
        {
            float makeup = isVita ? FmodConfig.VitaDefaultMakeupGain : FmodConfig.PcDefaultMakeupGain;
            string envGain = FmodConfig.EnvGet("GAIN");
            if (!string.IsNullOrEmpty(envGain))
            {
                float parsed;
                if (float.TryParse(envGain, System.Globalization.NumberStyles.Float,
                                   System.Globalization.CultureInfo.InvariantCulture, out parsed) && parsed >= 0f)
                    makeup = parsed;
            }
            if (makeup <= 0f)
            {
                AudioListener.volume = 0f;
                VoiceHeadroom = 1f;
                return;
            }
            float headroom = ComputeVoiceHeadroom(Data);
            float target = makeup * headroom;
            AudioListener.volume = target;
            if (Mathf.Abs(AudioListener.volume - target) < 0.01f)
            {
                VoiceHeadroom = headroom;
            }
            else
            {
                VoiceHeadroom = 1f;
                AudioListener.volume = 1f;
            }
        }

        static FmodEvent MakeEvent(FmodEventData data, int index)
        {
            if (data.parameters == null) data.parameters = new int[0];
            if (data.placements == null) data.placements = new FmodPlacementData[0];
            if (data.markers == null) data.markers = new FmodMarkerData[0];
            if (data.transitions == null) data.transitions = new FmodTransitionData[0];
            if (data.tempos == null) data.tempos = new FmodTempoData[0];
            if (data.automation == null) data.automation = new FmodAutomationData[0];
            var ev = new FmodEvent { Data = data, Index = index, Gain = Decibels(data.volume) };
            ev.Bus = data.bus >= 0 && data.bus < Buses.Length ? Buses[data.bus] : null;
            if (ev.Bus != null)
            {
                ev.IsMusic = ev.Bus.IsMusic;
                ev.IsEnvironment = ev.Bus.IsEnvironment;
                ev.IsPlayerFeedback = ev.Bus.IsPlayerFeedback;
            }
            ev.HasActiveDynamics = HasActiveDynamics(data.dynamics);
            if (data.sends == null) data.sends = new float[0];
            ev.HasSends = data.sends.Length > 0;
            foreach (FmodTransitionData t in data.transitions) ev.HasStoppingTransition |= t.stopping;
            EnsureEventCapabilities(ev);
            return ev;
        }

        internal static void EnsureEventCapabilities(FmodEvent ev)
        {
            if (ev == null || ev.CapabilitiesReady) return;
            ev.CapabilitiesReady = true;
            FmodEventData data = ev.Data;
            if (data == null) return;
            FmodInstrumentData[] insts = Data != null ? Data.instruments : null;
            int timelineCount = 0;
            bool hasRevivable = false;
            bool allStream = true;
            if (data.placements != null)
            {
                for (int i = 0; i < data.placements.Length; i++)
                {
                    FmodPlacementData p = data.placements[i];
                    if (p.sheet) ev.HasSheets = true;
                    else timelineCount++;
                    if (insts != null && p.instrument >= 0 && p.instrument < insts.Length && insts[p.instrument] != null)
                    {
                        FmodInstrumentData inst = insts[p.instrument];
                        int kind = inst.kind;
                        if (kind == 2) ev.HasScatter = true;
                        else if (kind == 4) ev.HasSnapshots = true;
                        else if (kind <= 1)
                        {
                            hasRevivable = true;
                            if (allStream) EstimateInstrumentDb(Data, p.instrument, out allStream);
                        }
                    }
                    else allStream = false;
                }
            }
            ev.HasTimelinePlacements = timelineCount > 0;
            ev.AllPlacementsStream = hasRevivable && allStream;
            if (timelineCount > 0) ev.TimelineEdges = BuildTimelineEdges(data.placements, timelineCount);
            FmodParameterData[] allParams = Data != null ? Data.parameters : null;
            if (allParams != null && data.parameters != null)
            {
                for (int i = 0; i < data.parameters.Length; i++)
                {
                    int pi = data.parameters[i];
                    if (pi >= 0 && pi < allParams.Length && allParams[pi].distance)
                    {
                        ev.HasDistanceParam = true;
                        break;
                    }
                }
            }
        }

        // Scheduler scratch. Track only ancestors so a shared leaf counts under every
        // parent, without allocating a visited set or advancing Pick's sequence/RNG.
        static readonly int[] estimatePath = new int[MaxSelectorDepth];

        internal static float EstimateInstrumentDb(FmodData data, int index, out bool allStream, int depth = 0)
        {
            allStream = false;
            if (index < 0 || index >= data.instruments.Length) return float.NegativeInfinity;
            FmodInstrumentData inst = data.instruments[index];
            if (inst == null) return float.NegativeInfinity;
            if (inst.children == null || inst.children.Length == 0)
            {
                // Event and snapshot placements have their own gain but no clip.
                if (depth == 0 && inst.kind >= 3) return inst.volume;
                if (inst.clip < 0 || data.clips == null || inst.clip >= data.clips.Length)
                    return float.NegativeInfinity;
                FmodClipData clip = data.clips[inst.clip];
                if (clip == null) return float.NegativeInfinity;
                allStream = clip.stream;
                return inst.volume - (clip.channels == 1 ? 3.0103f : 0f);
            }
            if (depth >= MaxSelectorDepth) return float.NegativeInfinity;
            for (int i = 0; i < depth; i++)
                if (estimatePath[i] == index) return float.NegativeInfinity;
            estimatePath[depth] = index;
            float best = float.NegativeInfinity;
            allStream = true;
            for (int c = 0; c < inst.children.Length; c++)
            {
                bool childStreams;
                float db = EstimateInstrumentDb(data, inst.children[c], out childStreams, depth + 1);
                allStream &= childStreams;
                if (db > best) best = db;
            }
            return inst.volume + best;
        }

        static double[] BuildTimelineEdges(FmodPlacementData[] placements, int timelineCount)
        {
            double[] edges = new double[timelineCount * 2];
            int n = 0;
            for (int i = 0; i < placements.Length; i++)
            {
                FmodPlacementData p = placements[i];
                if (p.sheet) continue;
                edges[n++] = p.start;
                edges[n++] = p.start + (double)p.length;
            }
            Array.Sort(edges, 0, n);
            int unique = 0;
            for (int i = 0; i < n; i++)
            {
                if (unique == 0 || edges[i] != edges[unique - 1])
                    edges[unique++] = edges[i];
            }
            if (unique == edges.Length) return edges;
            double[] trimmed = new double[unique];
            Array.Copy(edges, 0, trimmed, 0, unique);
            return trimmed;
        }

        static void BuildPool()
        {
            string hostName = string.IsNullOrEmpty(FmodConfig.HostObjectName) ? "RadicalFmod" : FmodConfig.HostObjectName;
            host = new GameObject(hostName);
            UnityEngine.Object.DontDestroyOnLoad(host);
            ownListener = host.AddComponent<AudioListener>();
            host.AddComponent<FmodHost>();
            for (int i = 0; i < MaxVoices; i++)
            {
                var voiceObject = new GameObject("Voice");
                voiceObject.transform.SetParent(host.transform, false);
                var source = voiceObject.AddComponent<AudioSource>();
                source.playOnAwake = false;
                source.spatialBlend = 0f;
                source.dopplerLevel = 0f;
                freeVoices.Add(new FmodVoice { Source = source });
            }
            KeepOneListener();
        }

        static void KeepOneListener()
        {
            if (ownListener == null) return;
#pragma warning disable 0618
            foreach (AudioListener listener in UnityEngine.Object.FindObjectsOfType<AudioListener>())
#pragma warning restore 0618
                if (listener != ownListener) listener.enabled = false;
        }

        internal static void PoolLost()
        {
            for (int i = usedVoices.Count - 1; i >= 0; i--)
                if (usedVoices[i].Owner != null) usedVoices[i].Owner.Lose(usedVoices[i]);
            usedVoices.Clear();
            freeVoices.Clear();
            streams = 0;
            envStreams = 0;
            ResetSfxOpenBudget();
            host = null;
            if (!Quitting) Debug.Log(Tag + " voice pool destroyed: will recreate on next sound");
        }

        internal static float Decibels(float db) { return db <= -80f ? 0f : (db == 0f ? 1f : Mathf.Pow(10f, db / 20f)); }

        // ------------------------------------------------------------ clips (zero-transcode FSB5)

        internal static int[] EventClips(FmodEvent ev)
        {
            if (ev.Clips != null) return ev.Clips;
            var found = new List<int>();
            var seen = new HashSet<int>();
            int streamPlacements = 0;
            FmodPlacementData[] placements = ev.Data.placements;
            for (int i = 0; i < placements.Length; i++)
                if (CollectInstrument(Data.instruments[placements[i].instrument], found, seen, 0))
                    streamPlacements++;
            ev.Clips = found.ToArray();
            ev.StreamPlacements = streamPlacements;
            ev.Streams = streamPlacements > 0;
            ev.PlacementOrder = BuildPlacementOrder(ev);
            return ev.Clips;
        }

        internal static int[] GetPlacementOrder(FmodEvent ev)
        {
            if (ev == null || ev.Data == null || ev.Data.placements == null || ev.Data.placements.Length <= 1)
                return null;
            if (ev.PlacementOrder == null)
                ev.PlacementOrder = BuildPlacementOrder(ev);
            return ev.PlacementOrder;
        }

        static float ComputePlacementStaticDb(FmodPlacementData pl)
        {
            if (pl == null || Data == null || Data.instruments == null ||
                pl.instrument < 0 || pl.instrument >= Data.instruments.Length)
                return float.NegativeInfinity;
            bool allStream;
            return pl.volume + EstimateInstrumentDb(Data, pl.instrument, out allStream);
        }

        static int[] BuildPlacementOrder(FmodEvent ev)
        {
            if (ev == null || ev.Data == null || ev.Data.placements == null || ev.Data.placements.Length <= 1)
                return null;
            FmodPlacementData[] placements = ev.Data.placements;
            int n = placements.Length;
            int[] order = new int[n];
            float[] dbs = new float[n];
            for (int i = 0; i < n; i++)
            {
                order[i] = i;
                dbs[i] = ComputePlacementStaticDb(placements[i]);
            }
            for (int i = 1; i < n; i++)
            {
                int key = order[i];
                int keyStart = placements[key].start;
                float keyDb = dbs[key];
                int j = i - 1;
                while (j >= 0)
                {
                    int cur = order[j];
                    int curStart = placements[cur].start;
                    bool move = keyStart < curStart ||
                                (keyStart == curStart && (keyDb > dbs[cur] || (keyDb == dbs[cur] && key < cur)));
                    if (!move) break;
                    order[j + 1] = cur;
                    j--;
                }
                order[j + 1] = key;
            }
            return order;
        }

        internal static int EffectiveMaxActiveInstances(FmodEvent ev)
        {
            return EffectiveMaxActiveInstances(ev, false);
        }

        internal static int EffectiveMaxActiveInstances(FmodEvent ev, bool isChild)
        {
            if (ev == null || ev.Data == null) return 0;
            if (ev.Clips == null && Data != null) EventClips(ev);
            int maxInst = ev.Data.maxInstances;
            if (ev.Streams && !ev.IsMusic && !ev.Data.oneshot && ev.StreamPlacements >= 2 && maxInst > 1)
                return Math.Min(maxInst, MaxStreams <= 8 ? 1 : 2);
            if (!isChild && BurstCoalesceEnabled && !ev.IsMusic && !ev.IsEnvironment && !ev.IsPlayerFeedback &&
                ev.Data.placements != null && ev.Data.placements.Length >= HeavyPlacementThreshold)
            {
                if (ev.Data.oneshot)
                {
                    if (maxInst == 0 || maxInst > HeavyOneshotMaxActive)
                        return HeavyOneshotMaxActive;
                }
                else
                {
                    int loopCap = (ev.Streams && MaxStreams <= 8) ? 1 : HeavyOneshotMaxActive;
                    if (maxInst == 0 || maxInst > loopCap)
                        return loopCap;
                }
            }
            return maxInst > 0 ? maxInst : 0;
        }

        internal const int MaxSelectorDepth = 32;

        static bool CollectClips(FmodEvent ev, List<int> found, HashSet<int> seen, int depth)
        {
            if (depth > 4) return false;
            bool anyStream = false;
            foreach (FmodPlacementData placement in ev.Data.placements)
                anyStream |= CollectInstrument(Data.instruments[placement.instrument], found, seen, depth);
            return anyStream;
        }

        static bool CollectInstrument(FmodInstrumentData instrument, List<int> found, HashSet<int> seen, int depth,
                                      int selectorDepth = 0, HashSet<int> visited = null)
        {
            if (instrument == null) return false;
            bool anyStream = false;
            if (instrument.clip >= 0 && Data != null && Data.clips != null && instrument.clip < Data.clips.Length)
            {
                if (seen.Add(instrument.clip)) found.Add(instrument.clip);
                anyStream |= Data.clips[instrument.clip].stream;
            }
            if (instrument.children != null && instrument.children.Length > 0 && selectorDepth < MaxSelectorDepth)
            {
                // Keep the visited set local to one placement. Sharing it between
                // placements would undercount their independent stream demand.
                if (visited == null) visited = new HashSet<int>();
                foreach (int child in instrument.children)
                    if (child >= 0 && child < Data.instruments.Length && visited.Add(child))
                        anyStream |= CollectInstrument(Data.instruments[child], found, seen, depth, selectorDepth + 1, visited);
            }
            if (instrument.kind == 3 && instrument.@event >= 0 && instrument.@event < Events.Length)
                anyStream |= CollectClips(Events[instrument.@event], found, seen, depth + 1);
            return anyStream;
        }

        internal static void LoadClips(FmodEvent ev)
        {
            foreach (int c in EventClips(ev)) Clip(c);
        }

        static bool IsClipPinnedAnywhere(int clipIndex)
        {
            foreach (HashSet<int> set in scenePinnedClips.Values)
                if (set.Contains(clipIndex)) return true;
            return false;
        }

        internal static void PreloadClips(FmodEvent ev, int sceneHandle, bool respectBudget)
        {
            if (ev == null || Data == null || Quitting) return;
            int[] evClips = EventClips(ev);
            for (int i = 0; i < evClips.Length; i++)
            {
                int c = evClips[i];
                if (c < 0 || c >= clips.Length) continue;
                FmodClipData meta = Data.clips[c];
                bool alreadyPinned = IsClipPinnedAnywhere(c);
                bool wasNull = clips[c] == null;
                bool chargeBudget = !alreadyPinned;
                if (chargeBudget && respectBudget && isVita)
                {
                    if (meta.stream)
                    {
                        if (scenePreloadedStreams >= VitaScenePreloadStreamBudget) continue;
                    }
                    else if (scenePreloadedSamples + meta.samples > VitaScenePreloadSampleBudget)
                    {
                        continue;
                    }
                }
                AudioClip clip = Clip(c);
                if (clip == null) continue;
                PrewarmClipData(clip);
                bool newlyPinned = sceneHandle != 0 && PinSceneClip(sceneHandle, c);
                if (chargeBudget && (newlyPinned || (sceneHandle == 0 && wasNull)))
                {
                    if (meta.stream) scenePreloadedStreams++;
                    else scenePreloadedSamples += meta.samples;
                }
            }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void PrewarmClipData(AudioClip clip)
        {
            if (clip != null) clip.LoadAudioData();
        }

        static bool PinSceneClip(int sceneHandle, int clipIndex)
        {
            HashSet<int> set;
            if (!scenePinnedClips.TryGetValue(sceneHandle, out set))
            {
                set = new HashSet<int>();
                scenePinnedClips[sceneHandle] = set;
            }
            return set.Add(clipIndex);
        }

        internal static void OnSceneUnloaded(Scene scene)
        {
            if (scenePinnedClips.Remove((int)scene.handle))
                RecomputePreloadTotals();
            SweepClips();
        }

        static void RecomputePreloadTotals()
        {
            scenePreloadedSamples = 0;
            scenePreloadedStreams = 0;
            if (Data == null || scenePinnedClips.Count == 0) return;
            var counted = new HashSet<int>();
            foreach (HashSet<int> set in scenePinnedClips.Values)
            {
                foreach (int c in set)
                {
                    if (c < 0 || c >= Data.clips.Length || !counted.Add(c)) continue;
                    if (Data.clips[c].stream) scenePreloadedStreams++;
                    else scenePreloadedSamples += Data.clips[c].samples;
                }
            }
        }

        internal static AudioClip Clip(int index)
        {
            if (clips[index] == null) clips[index] = LoadClip(index);
            return clips[index];
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static AudioClip LoadClip(int index)
        {
            FmodClipData meta = Data.clips[index];
            string fileName = !string.IsNullOrEmpty(meta.bankFile) ? meta.bankFile : (meta.bank + ".bank");
            string bankPath = System.IO.Path.Combine(Application.streamingAssetsPath, fileName);
            AudioClip loaded;
            try
            {
                loaded = Radical.Audio.CreateFsb5Clip(bankPath, meta.subsound, meta.stream);
            }
            catch (Exception e)
            {
                Debug.LogWarning(Tag + " CreateFsb5Clip failed for " + fileName + "#" + meta.subsound + ": " + e.Message);
                return null;
            }
            if (loaded == null)
                Debug.LogWarning(Tag + " CreateFsb5Clip returned null for " + fileName + "#" + meta.subsound);
            return loaded;
        }

        internal static bool ClipsLoaded(FmodEvent ev)
        {
            foreach (int c in EventClips(ev))
                if (clips[c] == null || clips[c].loadState == AudioDataLoadState.Loading) return false;
            return true;
        }

        internal static void SweepClips()
        {
            if (Data == null || Quitting) return;
            var needed = new bool[clips.Length];
            foreach (FmodEvent ev in Events)
            {
                if (ev.SampleRefs <= 0 && ev.Playing.Count == 0) continue;
                foreach (int c in EventClips(ev)) needed[c] = true;
            }
            foreach (FmodInstance instance in FmodNative.LiveInstances())
                foreach (int c in EventClips(instance.Event)) needed[c] = true;
            foreach (HashSet<int> pinned in scenePinnedClips.Values)
                foreach (int c in pinned)
                    if (c >= 0 && c < needed.Length) needed[c] = true;
            for (int i = 0; i < clips.Length; i++)
            {
                if (clips[i] == null || needed[i]) continue;
                UnityEngine.Object.Destroy(clips[i]);
                clips[i] = null;
            }
        }

        internal static int Pick(FmodInstrumentData instrument)
        {
            int count = instrument.children.Length;
            int index;
            if (!instrument.shuffle)
            {
                sequence.TryGetValue(instrument, out index);
                sequence[instrument] = (index + 1) % count;
            }
            else
            {
                int last;
                if (!lastPick.TryGetValue(instrument, out last)) last = -1;
                index = Weighted(instrument, last);
                lastPick[instrument] = index;
            }
            return instrument.children[index];
        }

        static int Weighted(FmodInstrumentData instrument, int exclude)
        {
            int count = instrument.children.Length;
            float total = 0f;
            for (int i = 0; i < count; i++)
                if (i != exclude || count == 1) total += Weight(instrument, i);
            double roll = Rng.NextDouble() * total;
            for (int i = 0; i < count; i++)
            {
                if (i == exclude && count > 1) continue;
                roll -= Weight(instrument, i);
                if (roll <= 0) return i;
            }
            return count - 1;
        }

        static float Weight(FmodInstrumentData instrument, int i)
        {
            return instrument.weights != null && i < instrument.weights.Length && instrument.weights[i] > 0f ? instrument.weights[i] : 1f;
        }

        // ------------------------------------------------------------ instances and voices

        internal static void Track(FmodInstance instance)
        {
            if (!updating.Contains(instance)) updating.Add(instance);
        }

        internal static void Untrack(FmodInstance instance) { updating.Remove(instance); }

        internal static void TrackStandbyEvent(FmodEvent ev)
        {
            if (ev != null && !standbyEvents.Contains(ev)) standbyEvents.Add(ev);
        }

        internal static void ReconcileStandbyEvents()
        {
            if (Quitting || standbyEvents.Count == 0) return;
            ReconcileStandbyEvents(AudioSettings.dspTime);
        }

        internal static void ReconcileStandbyEvents(double now)
        {
            if (Quitting || standbyEvents.Count == 0) return;
            for (int i = standbyEvents.Count - 1; i >= 0; i--)
            {
                if (i >= standbyEvents.Count) continue;
                FmodEvent ev = standbyEvents[i];
                if (!FmodInstance.ReconcileStandby(ev, now))
                    standbyEvents.RemoveAt(i);
            }
        }

        internal static int BusyVoices { get { return usedVoices.Count; } }

        static bool RevivalRequiresFreeSlot(bool stream, int tier)
        {
            if (tier <= TierMusicFading) return false;
            return stream || tier >= TierEnvActive;
        }

        internal static bool IsRevivalBlockedByPool(bool stream, bool isEnvironment, int tier)
        {
            if (Quitting) return true;
            if (!RevivalRequiresFreeSlot(stream, tier)) return false;
            bool envStream = stream && isEnvironment;
            int envCap = MaxEnvStreams;
            bool envStreamFull = envStream && envCap > 0 && envStreams >= envCap;
            bool streamFull = stream && streams >= MaxStreams;
            if (host == null && freeVoices.Count == 0 && usedVoices.Count == 0) return envStreamFull;
            return envStreamFull || streamFull || freeVoices.Count == 0;
        }

        internal static bool CanStealExternalStream(
            FmodInstance excludeOwner, bool stream, bool isEnvironment, int tier, float gain, bool reviving)
        {
            if (Quitting || !stream) return false;
            bool envStream = isEnvironment;
            int envCap = MaxEnvStreams;
            bool envStreamFull = envStream && envCap > 0 && envStreams >= envCap;
            bool streamFull = streams >= MaxStreams;
            if (!envStreamFull && !streamFull) return true;
            if (reviving && RevivalRequiresFreeSlot(true, tier)) return false;
            FmodVoice victim = FindVictim(streamFull, envStreamFull, excludeOwner, AudioSettings.dspTime);
            return victim != null && victim.Owner != excludeOwner && CanSteal(victim, tier, gain, reviving, excludeOwner);
        }

        internal static FmodVoice Allocate(bool stream, int tier, float gain, bool reviving)
        {
            bool shed;
            return Allocate(stream, false, tier, gain, reviving, false, 0, false, out shed, null);
        }

        internal static FmodVoice Allocate(
            bool stream, bool isEnvironment, int tier, float gain, bool reviving, bool isPlayerFeedback, int ownerVoiceCount, bool firstAudibility, out bool shedByBudget, FmodInstance caller = null)
        {
            shedByBudget = false;
            if (Quitting) return null;
            double now = AudioSettings.dspTime;
            if (ShouldShedByOpenBudget(now, tier, isPlayerFeedback, reviving, ownerVoiceCount, firstAudibility))
            {
                shedByBudget = true;
                if (!reviving && FmodNative.Tracing)
                    Debug.Log(Tag + "_EV f=" + Time.frameCount + " voice open-budget shed (t=" + tier + " gain " + gain.ToString("0.0000") + ", " + usedVoices.Count + " busy)");
                return null;
            }
            if (host == null && freeVoices.Count == 0 && usedVoices.Count == 0) BuildPool();
            bool envStream = stream && isEnvironment;
            int envCap = MaxEnvStreams;
            bool envStreamFull = envStream && envCap > 0 && envStreams >= envCap;
            bool streamFull = stream && streams >= MaxStreams;
            FmodVoice voice = null;
            if (!envStreamFull && !streamFull && freeVoices.Count > 0)
            {
                voice = freeVoices[freeVoices.Count - 1];
                freeVoices.RemoveAt(freeVoices.Count - 1);
            }
            else
            {
                if (reviving && RevivalRequiresFreeSlot(stream, tier)) return null;
                FmodVoice victim = FindVictim(streamFull, envStreamFull, caller, now);
                if (!CanSteal(victim, tier, gain, reviving, caller))
                {
                    if (!reviving && FmodNative.Tracing) Debug.Log(Tag + "_EV f=" + Time.frameCount + " voice dropped (t=" + tier + " gain " + gain.ToString("0.0000") + ", " + usedVoices.Count + " busy)");
                    return null;
                }
                if (FmodNative.Tracing) Debug.Log(Tag + "_EV f=" + Time.frameCount + " voice stolen from " + (victim.Owner != null ? victim.Owner.Event.Data.path : "?") + " (t=" + victim.StealTier + " " + victim.CompareVolume.ToString("0.0000") + " < t=" + tier + " " + gain.ToString("0.0000") + ")");
                if (victim.Owner != null) victim.Owner.Lose(victim);
                Free(victim);
                freeVoices.Remove(victim);
                voice = victim;
            }
            voice.Stream = stream;
            voice.EnvStream = envStream;
            usedVoices.Add(voice);
            if (stream) streams++;
            if (envStream) envStreams++;
            RecordSfxOpen(now, tier, isPlayerFeedback);
            return voice;
        }

        static bool IsMoreStealable(FmodVoice candidate, FmodVoice current, FmodInstance caller)
        {
            if (current == null) return true;
            if (candidate.StealTier != current.StealTier) return candidate.StealTier > current.StealTier;
            if (candidate.CompareVolume != current.CompareVolume) return candidate.CompareVolume < current.CompareVolume;
            if (caller != null)
            {
                bool candSelf = candidate.Owner == caller;
                bool curSelf = current.Owner == caller;
                if (candSelf != curSelf) return !candSelf;
            }
            return candidate.StartDsp < current.StartDsp;
        }

        static FmodVoice FindVictim(bool requireStream, bool requireEnvStream, FmodInstance caller, double now)
        {
            FmodVoice victim = null;
            for (int i = 0; i < usedVoices.Count; i++)
            {
                FmodVoice candidate = usedVoices[i];
                if (candidate.Owner != null &&
                    (candidate.Owner.IsFadingOut || (candidate.FadeOutEnd > 0 && now >= candidate.FadeOutStart)))
                    candidate.Owner.ApplyVoicePriority(candidate, true);
                if (requireEnvStream)
                {
                    if (!candidate.EnvStream) continue;
                }
                else if (requireStream && !candidate.Stream)
                {
                    continue;
                }
                if (IsMoreStealable(candidate, victim, caller)) victim = candidate;
            }
            return victim;
        }

        static bool CanSteal(FmodVoice victim, int tier, float gain, bool reviving, FmodInstance caller = null)
        {
            if (victim == null) return false;
            if (tier != victim.StealTier) return tier < victim.StealTier;
            if (reviving) return gain > victim.CompareVolume * 1.05f && gain > victim.CompareVolume + 1e-4f;
            if (caller != null && victim.Owner == caller) return gain > victim.CompareVolume;
            return gain >= victim.CompareVolume;
        }

        internal static bool CanAllocate(bool stream, int tier, float gain, bool reviving)
        {
            return CanAllocate(stream, false, tier, gain, reviving, null, AudioSettings.dspTime);
        }

        internal static bool CanAllocate(bool stream, bool isEnvironment, int tier, float gain, bool reviving, FmodInstance caller = null)
        {
            return CanAllocate(stream, isEnvironment, tier, gain, reviving, caller, AudioSettings.dspTime);
        }

        internal static bool CanAllocate(bool stream, bool isEnvironment, int tier, float gain, bool reviving, FmodInstance caller, double now)
        {
            if (Quitting) return false;
            bool envStream = stream && isEnvironment;
            int envCap = MaxEnvStreams;
            bool envStreamFull = envStream && envCap > 0 && envStreams >= envCap;
            bool streamFull = stream && streams >= MaxStreams;
            if (host == null && freeVoices.Count == 0 && usedVoices.Count == 0) return !envStreamFull;
            if (!envStreamFull && !streamFull && freeVoices.Count > 0) return true;
            if (reviving && RevivalRequiresFreeSlot(stream, tier)) return false;
            return CanSteal(FindVictim(streamFull, envStreamFull, caller, now), tier, gain, reviving, caller);
        }

        internal static void Free(FmodVoice voice)
        {
            if (!usedVoices.Remove(voice)) return;
            if (voice.Source != null) voice.Source.Stop();
            FilterVoice(voice, 0f, 1f, 0f, 1f);
            EqualizeVoice(voice, null);
            RouteVoice(voice, 0, 1f);
            voice.TrackDynamics = -1;
            voice.Occurrence = 0;
            voice.LeafInstrument = -1;
            voice.Trim = 0;
            voice.StartOffset = 0f;
            voice.AttackStartDsp = 0;
            voice.PlayOffset = 0;
            voice.Loop = false;
            voice.NeedPlayingPoll = false;
            voice.NextPlayingCheckDsp = 0.0;
            voice.InitialRatio = 0f;
            voice.CachedDb = float.NaN;
            voice.CachedLinearDb = 1f;
            voice.CachedPitchKey = float.NaN;
            voice.CachedPitchFactor = 1f;
            voice.CompareVolume = 0f;
            voice.StealTier = TierNonMusicFading;
            voice.SourcePriority = -1;
            if (voice.Stream) streams--;
            if (voice.EnvStream) envStreams--;
            voice.Stream = false;
            voice.EnvStream = false;
            voice.Owner = null;
            freeVoices.Add(voice);
        }

        // ------------------------------------------------------------ mixer

        static readonly List<FmodSnapshotUse> sortedSnapshots = new List<FmodSnapshotUse>();

        internal static void UpdateBuses()
        {
            // A partially applied mix must not look clean to the next Update or LateTick.
            try { RebuildBuses(); }
            catch
            {
                BusesDirty = true;
                throw;
            }
        }

        static void RebuildBuses()
        {
            BusesDirty = false;
            for (int i = 0; i < Buses.Length; i++)
            {
                FmodBus b = Buses[i];
                b.SnapshotDb = b.Data.volume;
                b.SnapshotLowHz = b.Data.lowPass == null ? 0f : b.Data.lowPass.cutoff;
                b.SnapshotHighHz = b.Data.highPass == null ? 0f : b.Data.highPass.cutoff;
                b.Vca = 1f;
                if (b.Data.automation == null) continue;
                foreach (FmodAutomationData curve in b.Data.automation)
                {
                    if (curve == null || curve.parameter < 0 || curve.parameter >= Globals.Length || !MixerParameters[curve.parameter] ||
                        curve.x == null || curve.y == null || curve.x.Length == 0 || curve.x.Length != curve.y.Length) continue;
                    float value = FmodInstance.Evaluate(curve, Globals[curve.parameter]);
                    if (curve.property == 0) b.SnapshotDb = value;
                    else if (curve.property == MixLowPass) b.SnapshotLowHz = value;
                    else if (curve.property == MixHighPass) b.SnapshotHighHz = value;
                }
            }
            for (int i = 0; i < fxBuses.Length; i++)
            {
                FmodBus b = fxBuses[i];
                if (b.Reverb.Length == b.Data.reverbs.Length) Array.Copy(b.Data.reverbs, b.Reverb, b.Reverb.Length);
                for (int k = 0; k < b.SendDb.Length; k++) b.SendDb[k] = b.Data.sends[k * FmodBusData.SendStride + 2];
            }
            sortedSnapshots.Clear();
            for (int s = 0; s < Snapshots.Count; s++)
            {
                FmodSnapshotUse use = Snapshots[s];
                int at = sortedSnapshots.Count;
                while (at > 0 && sortedSnapshots[at - 1].Data.priority > use.Data.priority) at--;
                sortedSnapshots.Insert(at, use);
            }
            for (int s = 0; s < sortedSnapshots.Count; s++)
            {
                FmodSnapshotUse use = sortedSnapshots[s];
                float t = Mathf.Clamp01(use.Intensity);
                for (int i = 0; i < use.Data.buses.Length; i++)
                {
                    int prop = use.Data.properties[i];
                    FmodBus bus = Buses[use.Data.buses[i]];
                    float value = use.Data.values[i];
                    if (prop == 0) bus.SnapshotDb += (value - bus.SnapshotDb) * t;
                    else if (prop == MixLowPass) bus.SnapshotLowHz += (value - bus.SnapshotLowHz) * t;
                    else if (prop == MixHighPass) bus.SnapshotHighHz += (value - bus.SnapshotHighHz) * t;
                    else if (prop >= SnapSend)
                    {
                        float[] sends = bus.Data.sends;
                        for (int k = 0; k < bus.SendDb.Length; k++)
                            if ((int)sends[k * FmodBusData.SendStride + 1] == prop - SnapSend)
                                bus.SendDb[k] += (value - bus.SendDb[k]) * t;
                    }
                    else if (prop >= SnapReverb && prop < SnapReverb + 13 && bus.Reverb.Length >= FmodBusData.ReverbStride)
                    {
                        int at = 2 + prop - SnapReverb;
                        bus.Reverb[at] += (value - bus.Reverb[at]) * t;
                    }
                }
            }
            for (int v = 0; v < Data.vcas.Length; v++)
            {
                float gain = VcaVolumes[v] * Decibels(Data.vcas[v].volume);
                foreach (int b in Data.vcas[v].buses) Buses[b].Vca *= gain;
            }
            bool stateChanged = false;
            for (int i = 0; i < Buses.Length; i++)
            {
                FmodBus bus = Buses[i];
                float own = bus.Muted ? 0f : Decibels(bus.SnapshotDb) * bus.Fader * bus.Vca;
                float newGain = (bus.Parent != null ? bus.Parent.Gain : 1f) * own;
                bool newPaused = bus.Paused || (bus.Parent != null && bus.Parent.ChainPaused);
                FmodFilters filters = bus.Parent != null ? bus.Parent.Filters : new FmodFilters();
                // The fully open, unresonant mixer low-pass is the normal bypass state.
                if (bus.Data.lowPass != null && (bus.SnapshotLowHz < 22000f || bus.Data.lowPass.resonance > 1f))
                    filters.IncludeLow(bus.SnapshotLowHz, bus.Data.lowPass.resonance);
                if (bus.Data.highPass != null) filters.IncludeHigh(bus.SnapshotHighHz, bus.Data.highPass.resonance);
                if (filters.LowHz != bus.Filters.LowHz || filters.HighHz != bus.Filters.HighHz ||
                    filters.LowQ != bus.Filters.LowQ || filters.HighQ != bus.Filters.HighQ)
                {
                    bus.Filters = filters;
                    stateChanged = true;
                }
                if (bus.MixerBusId > 0)
                {
                    float gainToParent = bus.Parent != null
                        ? (bus.ParentNativeBus != null ? bus.Parent.GainBelowNativeBus : bus.Parent.Gain)
                        : 1f;
                    if (busDspAvailable)
                    {
                        float postGain = bus.ParentNativeBus != null
                            ? gainToParent
                            : (VoiceHeadroom > 0f ? gainToParent / VoiceHeadroom : 0f);
                        float busGain = own;
                        if (bus.FaderAfterEffects && bus.PostFaderBusId == 0)
                        {
                            busGain = 1f;
                            postGain *= own;
                        }
                        bool gainChanged = Math.Abs(busGain - bus.LastNativeGain) > 1e-4f;
                        bool postChanged = Math.Abs(postGain - bus.LastNativePostGain) > 1e-4f;
                        if (gainChanged || postChanged)
                        {
                            int parent = bus.ParentNativeBus != null ? bus.ParentNativeBus.MixerBusId : 0;
                            if (bus.PostFaderBusId > 0)
                            {
                                // Keep input FFT, DSP and sends on the original bus. The key receives
                                // own gain only. Ancestor gain and listener headroom belong downstream.
                                if (postChanged) ApplyNativeBus(bus.PostFaderBusId, parent, 1f, postGain);
                                if (gainChanged) ApplyNativeBus(bus.MixerBusId, bus.PostFaderBusId, 1f, busGain);
                            }
                            else ApplyNativeBus(bus.MixerBusId, parent, busGain, postGain);
                            if (gainChanged || bus.PostFaderBusId == 0) bus.LastNativeGain = busGain;
                            if (postChanged || bus.PostFaderBusId == 0) bus.LastNativePostGain = postGain;
                        }
                    }
                    bus.GainBelowNativeBus = 1f;
                    bus.GainToParentNative = gainToParent;
                }
                else
                {
                    bus.GainBelowNativeBus = bus.Parent != null && bus.Parent.EffectiveMixerBus != null
                        ? bus.Parent.GainBelowNativeBus * own
                        : (bus.Parent != null ? bus.Parent.Gain * own : own);
                }
                if (Math.Abs(newGain - bus.Gain) > 1e-5f || newPaused != bus.ChainPaused)
                    stateChanged = true;
                bus.OwnGain = own;
                bus.Gain = newGain;
                bus.ChainPaused = newPaused;
            }
            if (stateChanged)
            {
                StateRevision++;
                ReconcileStandbyEvents();
            }
            if (busDspAvailable) UpdateEffects();
        }

        const int MixLowPass = 2, MixHighPass = 3, SnapReverb = 1000, SnapSend = 2000;

        internal static bool BusContains(FmodBus outer, FmodBus bus)
        {
            for (FmodBus b = bus; b != null; b = b.Parent)
                if (b == outer) return true;
            return false;
        }

        internal static float Spatialize(float min, float max, int rolloff, Vector3 position, out float pan, out float distance)
        {
            pan = 0f;
            Vector3 listener = ListenerPosition;
            if (!ListenerSet)
            {
                Camera camera = Camera.main;
                if (camera == null)
                {
                    distance = 0f;
                    return 1f;
                }
                listener = camera.transform.position;
            }
            Vector3 offset = position - listener;
            offset.z = 0f;
            distance = offset.magnitude;
            min = Mathf.Max(0.0001f, min);
            max = Mathf.Max(min, max);
            pan = Mathf.Clamp(offset.x / Mathf.Max(distance, min), -1f, 1f) * PanWidth;
            if (distance <= min) return 1f;
            if (distance >= max && rolloff != 2) return 0f;
            float linear = 1f - (distance - min) / (max - min);
            switch (rolloff)
            {
                case 1:
                case 4: return linear;
                case 2: return min / Mathf.Min(distance, max);
                case 3: return Mathf.Min(min / distance, linear * linear);
                case 0:
                default: return linear * linear;
            }
        }

        // ------------------------------------------------------------ frame update

        // Studio keeps fractional user values even for discrete parameters.
        internal static float FinalParameterValue(int index, float published)
        {
            return Data.parameters[index].discrete ? (int)published : published;
        }

        internal static float FinalGlobal(int index)
        {
            return FinalParameterValue(index, publishedGlobals[index]);
        }

        internal static void Update()
        {
            if (Data == null || Quitting) return;
            // Every Studio update publishes parameter writes, even when playback
            // has already been ticked for this Unity frame.
            ParameterUpdate++;
            if (GlobalsDirty)
            {
                Array.Copy(Globals, publishedGlobals, Globals.Length);
                GlobalsDirty = false;
            }
            int frame = Time.frameCount;
            if (lastUpdateFrame == frame) return;
            lastUpdateFrame = frame;
            TickSerial++;
            if (!SkipCleanBusUpdates() || BusesDirty || (Snapshots.Count > 0 && !Lean))
                UpdateBuses();
            if (standbyEvents.Count == 0 && updating.Count == 0) return;
            double now = AudioSettings.dspTime;
            ReconcileStandbyEvents(now);
            if (updating.Count == 0) return;
            float dt = Time.unscaledDeltaTime;
            for (int i = updating.Count - 1; i >= 0; i--)
            {
                if (i >= updating.Count) continue;
                FmodInstance instance = updating[i];
                bool alive = instance.Update(now, dt, frame);
                instance.LastTickFrame = frame;
                if (alive) continue;
                if (i < updating.Count && updating[i] == instance) updating.RemoveAt(i);
                else updating.Remove(instance);
                if (instance.Released && instance.State == FmodInstance.STOPPED) FmodNative.Recycle(instance);
            }
            ReconcileStandbyEvents(now);
        }

        static void FlushLateInstance(FmodInstance instance, double now, float unscaledDt, int frame)
        {
            if (instance == null || !instance.NeedsLateUpdate) return;
            if (instance.Parent != null && instance.Parent.NeedsLateUpdate)
                FlushLateInstance(instance.Parent, now, unscaledDt, frame);
            if (!instance.NeedsLateUpdate) return;
            float dt = instance.LastTickFrame == frame ? 0f : unscaledDt;
            bool alive = instance.Update(now, dt, frame);
            instance.LastTickFrame = frame;
            if (!alive)
            {
                updating.Remove(instance);
                if (instance.Released && instance.State == FmodInstance.STOPPED) FmodNative.Recycle(instance);
            }
        }

        internal static void LateTick()
        {
            if (Data == null || Quitting) return;
            int frame = Time.frameCount;
            if (lastUpdateFrame != frame) Update();
            if (!SkipCleanBusUpdates() || BusesDirty || (Snapshots.Count > 0 && !Lean))
                UpdateBuses();
            if (OnTick != null) OnTick();
            bool hasNow = false;
            double now = 0.0;
            if (standbyEvents.Count > 0)
            {
                now = AudioSettings.dspTime;
                hasNow = true;
                ReconcileStandbyEvents(now);
            }
            float unscaledDt = 0f;
            bool hasDt = false;
            const int MaxLatePasses = 4;
            for (int pass = 0; pass < MaxLatePasses; pass++)
            {
                lateSnapshot.Clear();
                for (int i = 0; i < updating.Count; i++)
                {
                    FmodInstance inst = updating[i];
                    if (inst.NeedsLateUpdate) lateSnapshot.Add(inst);
                }
                if (lateSnapshot.Count == 0) break;
                if (!hasNow)
                {
                    now = AudioSettings.dspTime;
                    hasNow = true;
                }
                if (!hasDt)
                {
                    unscaledDt = Time.unscaledDeltaTime;
                    hasDt = true;
                }
                for (int i = lateSnapshot.Count - 1; i >= 0; i--)
                    FlushLateInstance(lateSnapshot[i], now, unscaledDt, frame);
                lateSnapshot.Clear();
                if (BusesDirty) UpdateBuses();
                if (standbyEvents.Count > 0) ReconcileStandbyEvents(now);
            }
        }
    }

    [DefaultExecutionOrder(30000)]
    sealed class FmodHost : MonoBehaviour
    {
        void LateUpdate() { FmodRuntime.LateTick(); }

        void OnDestroy() { FmodRuntime.PoolLost(); }
    }
}
