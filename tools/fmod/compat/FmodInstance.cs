// FMOD Studio event instance playback on Unity AudioSources (timelines, parameters, transitions, snapshots).
// Adapted from xob0t/rubinite-radical / xob0t/rubinite-vita (MIT, (c) 2026 xob0t).
// Shared opt-in FMOD Studio instance state machine with TIMELINE_MARKER / TIMELINE_BEAT callbacks.

using System;
using System.Collections.Generic;
using UnityEngine;

namespace Radical.Fmod
{
    sealed class FmodInstance
    {
        // FMOD.Studio.PLAYBACK_STATE
        internal const int PLAYING = 0, STOPPED = 2, STARTING = 3, STOPPING = 4;
        const double Rate = 48000.0;
        const double MinVoice = Rate / 50; // 20 ms
        const float MinRelease = 0.03f;
        const float StoppingLimit = 120f;
        const float MonoCentreDb = 3.0103f;
        const float MinAudibleGain = 0.0005f;

        internal FmodEvent Event;
        internal int Generation, Slot = -1;
        internal int State = STOPPED;
        internal Vector3 Position;
        internal float Volume = 1f, Pitch = 1f;
        internal float MinDistance = -1f, MaxDistance = -1f;
        internal FmodInstance Parent;
        internal int ParentPlacement = -1;
        internal IntPtr UserData;
        internal FmodEventCallback Callback;
        internal uint CallbackMask;

        struct PlacementState
        {
            public int Epoch;
            public int Leaf;
            public int LoopCount;
            public float Db;
            public float Pitch;
            public float StartOffset;
            public float Attack;
            public int Trim;
            public double AttackStartDsp;
            public double TriggerOffset;
            public double StreamDelay;
            public double OriginOffset;
            public double LoopEndDsp;
            public double FadeInEnd;
            public double EndDsp;
            public bool Triggered;
            public bool StreamSkipped;
            public bool MidTailStolen;
            public bool WasActiveBeforePause;
        }

        struct StreamOccurrence
        {
            public int Placement;
            public PlacementState State;
            public double OriginDsp, FadeOutStart, FadeOutEnd;
        }

        struct PausedSelection
        {
            public int Placement;
            public double Delay;
            public PlacementState Choice;
        }

        struct PausedAsyncVoice
        {
            public int Placement;
            public int LeafInstrument;
            public float Db;
            public float Pitch;
            public float StartOffset;
            public float Attack;
            public int Trim;
            public double ElapsedOffset;
            public double RemainingDelay;
            public double AttackElapsed;
        }

        bool released, paused, effectivePaused, started, pendingStart, standby, skipCooldown, everAudible, hasPlayedAnyVoice, hasRunPlayback, soughtWhilePaused, virtualVoices, needsRevive, stopping, fading, resuming, dirty;
        internal int LastTickFrame = -1;
        int lastStateRevision = -1;
        int stolenTick = -1;
        int stolenFrame = -1;
        double stolenDsp = -1.0;
        double streamStolenDsp = -1.0;
        double inaudibleSinceDsp = -1.0;
        float gain = 1f, audibleGain = 1f, compareGain = 1f, pan, distance;
        float localGain = 1f, routedLocalGain = 1f, routedLocalGainBase = 1f, effectiveBusGain = 1f, effectiveBelowBusGain = 1f;
        int effectiveMixerBusId, eventBusId;
        FmodBus routedBus;
        bool eventBusTried;
        int[] trackBusIds;
        int lastEventBusParent = -1;
        float lastEventBusGain = -1f, lastEventBusPost = -1f;
        int[] lastTrackBusParent;
        float[] lastTrackBusPost;
        float[] parameters = new float[0];
        float[] previousParameters;
        int createdAtUpdate, savedAtUpdate;
        bool everStarted;
        bool[] active = new bool[0];
        bool[] reviveTried = new bool[0];
        double[] spawnAt = new double[0];
        FmodSnapshotUse[] snapshotUses = new FmodSnapshotUse[0];
        PlacementState[] placementState = new PlacementState[0];
        List<StreamOccurrence> streamOccurrences;
        bool HasStreamOccurrences { get { return streamOccurrences != null && streamOccurrences.Count > 0; } }
        readonly List<FmodVoice> voices = new List<FmodVoice>();
        readonly List<PausedAsyncVoice> pausedAsyncVoices = new List<PausedAsyncVoice>();
        List<PausedSelection> pausedSelections;
        readonly List<FmodInstance> children = new List<FmodInstance>();
        readonly List<int> childGenerations = new List<int>(), childPlacements = new List<int>();
        FmodSnapshotUse ownSnapshot;
        int activeSnapshotCount;
        float randomDb, randomGain = 1f, randomPitch;
        float cachedMetricDb = float.NaN, cachedMetricLinearDb = 1f;
        bool spatialValid;
        Vector3 spatialListenerPos, spatialPos;
        float spatialMin, spatialMax, spatialGain, spatialPan, spatialDist;
        double startDsp, fadeStart, fadeEnd, pendingStartPos, lastEnvDsp, pausedAtDsp;
        float silentFor, stoppingFor, attackElapsed;

        readonly double[] segmentDsp = new double[8], segmentPos = new double[8];
        bool lastSegmentIsStreamReturn;
        int segments;
        double planDsp, planPos;
        int nextEdgeIndex = -1;
        double lastCallbackPos = -1.0;
        bool hasCallbackPos;
        double jumpTo = -1;
        bool landed, includeStart, timelineDone;
        int jumpFadeIn;

        internal float ChildGain { get { return gain; } }
        internal float ChildAudibleGain { get { return audibleGain; } }
        internal int ChildBusId { get { return eventBusId > 0 ? eventBusId : effectiveMixerBusId; } }
        internal float ChildRoutedGain { get { return eventBusId > 0 ? 1f : routedLocalGain; } }
        internal float ChildBusGain { get { return effectiveBusGain; } }
        internal void MarkInternal() { released = true; }
        internal float ChildPan { get { return pan; } }
        internal bool Released { get { return released; } }
        internal bool PendingStart { get { return pendingStart; } }
        internal bool Standby { get { return standby; } }
        internal bool EffectivePaused { get { return effectivePaused; } }
        internal bool Paused { get { return paused; } }
        internal float FinalVolume { get { return gain; } }
        internal bool IsMusic { get { return (Event != null && Event.IsMusic) || (Parent != null && Parent.IsMusic); } }
        internal bool IsEnvironment { get { return !IsMusic && ((Event != null && Event.IsEnvironment) || (Parent != null && Parent.IsEnvironment)); } }
        internal bool IsPlayerFeedback { get { return !IsMusic && !IsEnvironment && ((Event != null && Event.IsPlayerFeedback) || (Parent != null && Parent.IsPlayerFeedback)); } }
        internal bool IsFadingOut { get { return fading || (Parent != null && Parent.IsFadingOut); } }
        int InstanceVoiceCap()
        {
            if (!FmodRuntime.BurstCoalesceEnabled || IsMusic || IsPlayerFeedback) return 0;
            return FmodRuntime.VitaMaxVoicesPerSfxInstance;
        }

        bool IsVoiceNonOverlappingAt(FmodVoice v, double refDsp)
        {
            return (v.EndDsp > 0 && v.EndDsp <= refDsp) ||
                   (v.FadeOutEnd > 0 && v.FadeOutEnd <= refDsp);
        }

        bool IsVoiceOutgoingFadeAt(FmodVoice v, double refDsp)
        {
            return v.FadeOutEnd > 0 && v.FadeOutStart <= refDsp;
        }

        bool IsVoiceDeactivatedTail(FmodVoice v)
        {
            return !v.Sync && v.Placement >= 0 && v.Placement < active.Length &&
                   (!active[v.Placement] || v.Occurrence != placementState[v.Placement].Epoch) && !v.Loop;
        }

        int CountConcurrentActiveVoices(double now, double atDsp)
        {
            double refDsp = Math.Max(now, atDsp);
            int count = 0;
            for (int v = 0; v < voices.Count; v++)
            {
                FmodVoice cand = voices[v];
                if (IsVoiceNonOverlappingAt(cand, refDsp) || IsVoiceOutgoingFadeAt(cand, refDsp))
                    continue;
                count++;
            }
            return count;
        }

        static bool IsStrictlyStrongerForLocalReplace(float requestGain, float candCompare, bool reviving)
        {
            if (reviving) return requestGain > candCompare * 1.05f && requestGain > candCompare + 1e-4f;
            return requestGain > candCompare;
        }

        bool TryPickLocalReplacement(
            double now, double atDsp, float requestGain, bool fadingOut, bool stream, int tier, bool reviving,
            out FmodVoice replaceLocal, out bool replaceFading, out bool blockedByStreamCap)
        {
            replaceLocal = null;
            replaceFading = false;
            blockedByStreamCap = false;
            double refDsp = Math.Max(now, atDsp);

            // When at the env-stream or global stream cap and this instance already holds matching concurrent
            // stream voice(s), prefer replacing a matching local stream voice so Allocate() does not double-evict
            // both a local non-stream voice and one of our own streaming voices.
            bool needEnvStream = stream && IsEnvironment && FmodRuntime.IsEnvStreamCapReached;
            bool needAnyStream = stream && !needEnvStream && FmodRuntime.IsStreamCapReached;
            if (needEnvStream || needAnyStream)
            {
                FmodVoice streamCand = null;
                bool streamCandFading = false;
                for (int v = 0; v < voices.Count; v++)
                {
                    FmodVoice cand = voices[v];
                    if (IsVoiceNonOverlappingAt(cand, refDsp) || IsVoiceOutgoingFadeAt(cand, refDsp))
                        continue;
                    if (needEnvStream ? !cand.EnvStream : !cand.Stream) continue;
                    bool candFading = IsVoiceDeactivatedTail(cand);
                    if (streamCand == null || (candFading && !streamCandFading) ||
                        (candFading == streamCandFading && cand.CompareVolume < streamCand.CompareVolume))
                    {
                        streamCand = cand;
                        streamCandFading = candFading;
                    }
                }
                if (streamCand != null)
                {
                    if (streamCandFading || (!fadingOut && IsStrictlyStrongerForLocalReplace(requestGain, streamCand.CompareVolume, reviving)))
                    {
                        replaceLocal = streamCand;
                        replaceFading = streamCandFading;
                        return true;
                    }
                    // None of our own concurrent streams are weaker; only fall back to replacing a local non-stream
                    // voice if FmodRuntime can satisfy the stream from a DIFFERENT instance's weaker stream.
                    if (!FmodRuntime.CanStealExternalStream(this, stream, IsEnvironment, tier, requestGain, reviving))
                    {
                        blockedByStreamCap = true;
                        return false;
                    }
                }
            }

            for (int v = 0; v < voices.Count; v++)
            {
                FmodVoice cand = voices[v];
                if (IsVoiceNonOverlappingAt(cand, refDsp) || IsVoiceOutgoingFadeAt(cand, refDsp))
                    continue;
                bool candFading = IsVoiceDeactivatedTail(cand);
                if (replaceLocal == null || (candFading && !replaceFading) ||
                    (candFading == replaceFading && cand.CompareVolume < replaceLocal.CompareVolume))
                {
                    replaceLocal = cand;
                    replaceFading = candFading;
                }
            }
            if (replaceLocal == null) return false;
            if (!replaceFading && (fadingOut || !IsStrictlyStrongerForLocalReplace(requestGain, replaceLocal.CompareVolume, reviving)))
            {
                replaceLocal = null;
                return false;
            }
            return true;
        }

        void ReapEndedVoices(double now)
        {
            for (int i = voices.Count - 1; i >= 0; i--)
            {
                if (now >= voices[i].EndDsp)
                {
                    FmodVoice ended = voices[i];
                    voices.RemoveAt(i);
                    FmodRuntime.Free(ended);
                }
            }
        }
        internal void MarkDirty()
        {
            dirty = true;
            MarkChildrenDirty();
        }

        void MarkChildrenDirty()
        {
            for (int c = 0; c < children.Count; c++)
                if (ChildAlive(c)) children[c].MarkDirty();
        }

        internal bool NeedsLateUpdate
        {
            get
            {
                if (standby) return false;
                return pendingStart || dirty || State == STOPPED || WantsPause() != effectivePaused ||
                       lastStateRevision != FmodRuntime.StateRevision ||
                       (Parent != null && Parent.NeedsLateUpdate);
            }
        }

        internal float OwnEnvAt(double at)
        {
            float e = 1f;
            if (Event.Data.attack > 0f)
            {
                float elapsed = at > lastEnvDsp ? attackElapsed + (float)(at - lastEnvDsp) : attackElapsed;
                e *= Mathf.Clamp01(elapsed / Event.Data.attack);
            }
            if (fading) e *= Mathf.Clamp01((float)((fadeEnd - at) / Math.Max(1e-4, fadeEnd - fadeStart)));
            return e;
        }

        internal float ChildEnvelopeAt(double at)
        {
            float e = OwnEnvAt(at);
            return Parent != null ? e * Parent.ChildEnvelopeAt(at) : e;
        }

        internal float OwnFadeOutAt(double at)
        {
            return fading ? Mathf.Clamp01((float)((fadeEnd - at) / Math.Max(1e-4, fadeEnd - fadeStart))) : 1f;
        }

        internal float ChildFadeOutAt(double at)
        {
            float e = OwnFadeOutAt(at);
            return Parent != null ? e * Parent.ChildFadeOutAt(at) : e;
        }

        internal float ChildRoutedGainAt(double at)
        {
            return eventBusId > 0 ? 1f : routedLocalGainBase * OwnEnvAt(at);
        }

        internal void Reset(FmodEvent ev)
        {
            ClearStreamOccurrences();
            if (ev != null && !ev.CapabilitiesReady) FmodRuntime.EnsureEventCapabilities(ev);
            Event = ev;
            State = STOPPED;
            Position = Vector3.zero;
            Volume = Pitch = 1f;
            MinDistance = MaxDistance = -1f;
            Parent = null;
            ParentPlacement = -1;
            UserData = IntPtr.Zero;
            Callback = ev != null ? ev.Callback : null;
            CallbackMask = ev != null ? ev.CallbackMask : 0u;
            hasCallbackPos = false;
            lastCallbackPos = -1.0;
            released = paused = effectivePaused = started = pendingStart = standby = skipCooldown = everAudible = hasPlayedAnyVoice = hasRunPlayback = soughtWhilePaused = stopping = fading = resuming = virtualVoices = needsRevive = dirty = false;
            LastTickFrame = -1;
            lastStateRevision = -1;
            stolenTick = -1;
            stolenFrame = -1;
            stolenDsp = -1.0;
            streamStolenDsp = -1.0;
            inaudibleSinceDsp = -1.0;
            pendingStartPos = 0;
            lastEnvDsp = 0;
            pausedAtDsp = 0;
            attackElapsed = 0f;
            compareGain = 1f;
            int count = ev.Data.parameters.Length;
            everStarted = false;
            createdAtUpdate = savedAtUpdate = FmodRuntime.ParameterUpdate;
            if (parameters.Length != count) parameters = new float[count];
            for (int i = 0; i < count; i++) parameters[i] = FmodRuntime.Data.parameters[ev.Data.parameters[i]].defaultValue;
            int placements = ev.Data.placements.Length;
            if (active.Length != placements)
            {
                active = new bool[placements];
                reviveTried = new bool[placements];
                spawnAt = new double[placements];
                snapshotUses = new FmodSnapshotUse[placements];
                placementState = new PlacementState[placements];
            }
            for (int i = 0; i < placements; i++)
            {
                active[i] = false;
                spawnAt[i] = double.PositiveInfinity;
                snapshotUses[i] = null;
                placementState[i] = new PlacementState { Leaf = -1 };
            }
            pausedAsyncVoices.Clear();
            children.Clear();
            childGenerations.Clear();
            childPlacements.Clear();
            ownSnapshot = null;
            activeSnapshotCount = 0;
            randomDb = 0f;
            randomGain = 1f;
            randomPitch = 0f;
            cachedMetricDb = float.NaN;
            cachedMetricLinearDb = 1f;
            spatialValid = false;
            nextEdgeIndex = -1;
            ReleaseDynamicBuses();
            effectiveMixerBusId = 0;
            localGain = routedLocalGain = routedLocalGainBase = effectiveBusGain = effectiveBelowBusGain = 1f;
        }

        void ClearStreamOccurrences()
        {
            if (streamOccurrences != null) streamOccurrences.Clear();
            lastSegmentIsStreamReturn = false;
        }

        void ClearPlacementState()
        {
            ClearStreamOccurrences();
            for (int i = 0; i < placementState.Length; i++)
            {
                spawnAt[i] = double.PositiveInfinity;
                placementState[i].Leaf = -1;
                placementState[i].OriginOffset = 0;
                placementState[i].FadeInEnd = 0;
                placementState[i].AttackStartDsp = 0;
                placementState[i].StreamDelay = 0;
                placementState[i].StreamSkipped = false;
                placementState[i].EndDsp = 0;
                placementState[i].Triggered = false;
                placementState[i].MidTailStolen = false;
            }
        }

        void ReleaseDynamicBuses()
        {
            Exception firstError = null;
            if (trackBusIds != null)
            {
                for (int i = 0; i < trackBusIds.Length; i++)
                {
                    int id = trackBusIds[i];
                    trackBusIds[i] = 0;
                    if (lastTrackBusPost != null && i < lastTrackBusPost.Length) lastTrackBusPost[i] = -1f;
                    if (lastTrackBusParent != null && i < lastTrackBusParent.Length) lastTrackBusParent[i] = -1;
                    if (id > 0)
                    {
                        try { FmodRuntime.ReleaseDynamicBus(id); }
                        catch (Exception ex) { if (firstError == null) firstError = ex; }
                    }
                }
            }
            int evId = eventBusId;
            eventBusId = 0;
            eventBusTried = false;
            lastEventBusParent = -1;
            lastEventBusGain = lastEventBusPost = -1f;
            if (evId > 0)
            {
                try { FmodRuntime.ReleaseDynamicBus(evId); }
                catch (Exception ex) { if (firstError == null) firstError = ex; }
            }
            if (firstError != null) throw firstError;
        }

        // ------------------------------------------------------------ parameters

        internal int SlotOf(int parameter)
        {
            int[] slots = Event.Data.parameters;
            for (int i = 0; i < slots.Length; i++)
                if (slots[i] == parameter) return i;
            return -1;
        }

        // Studio exposes the raw user slot before first start. Playback (including
        // linked parameters) still evaluates against live globals via Parameter().
        internal void ReadParameter(int slot, out float value, out float finalValue)
        {
            if (everStarted)
            {
                value = finalValue = Parameter(slot);
                return;
            }
            value = parameters[slot];
            int index = Event.Data.parameters[slot];
            if (createdAtUpdate == FmodRuntime.ParameterUpdate) finalValue = 0f;
            else if (FmodRuntime.Data.parameters[index].global) finalValue = FmodRuntime.FinalGlobal(index);
            else
            {
                float published = savedAtUpdate == FmodRuntime.ParameterUpdate ? previousParameters[slot] : value;
                finalValue = FmodRuntime.FinalParameterValue(index, published);
            }
        }

        internal float Parameter(int slot)
        {
            int index = Event.Data.parameters[slot];
            if (FmodRuntime.Data.parameters[index].global) return FmodRuntime.Globals[index];
            FmodParameterLinkData[] links = Event.Data.parameterLinks;
            if (links == null || links.Length == 0) return parameters[slot];
            float value;
            return TryLinkedParameter(slot, links, Math.Min(links.Length, 32), out value) ? value : parameters[slot];
        }

        // Evaluate against the current source, including global changes made after child creation.
        // Bad input (including a cycle) leaves the original local value intact.
        bool TryLinkedParameter(int slot, FmodParameterLinkData[] links, int remaining, out float value)
        {
            int index = Event.Data.parameters[slot];
            FmodParameterData parameter = FmodRuntime.Data.parameters[index];
            value = parameter.global ? FmodRuntime.Globals[index] : parameters[slot];
            if (parameter.global) return true;
            for (int i = 0; i < links.Length; i++)
            {
                FmodParameterLinkData link = links[i];
                if (link == null || link.target != slot) continue;
                float input;
                if (remaining == 0 || link.source < 0 || link.source >= Event.Data.parameters.Length ||
                    link.x == null || link.y == null || link.x.Length == 0 || link.x.Length != link.y.Length ||
                    !TryLinkedParameter(link.source, links, remaining - 1, out input)) return false;
                float mapped = Evaluate(link.x, link.y, link.step, input);
                if (parameter.discrete) mapped = (float)Math.Round(mapped, MidpointRounding.AwayFromZero);
                value = Mathf.Clamp(mapped, parameter.minimum, parameter.maximum);
                return true;
            }
            return true;
        }

        internal void SetParameter(int slot, float value)
        {
            FmodParameterData data = FmodRuntime.Data.parameters[Event.Data.parameters[slot]];
            float clamped = Mathf.Clamp(value, data.minimum, data.maximum);
            if (parameters[slot] != clamped)
            {
                // Save the published locals only on the first write between updates.
                // New handles report zero until their first update and need no copy.
                if (!everStarted && savedAtUpdate != FmodRuntime.ParameterUpdate)
                {
                    if (previousParameters == null || previousParameters.Length < parameters.Length)
                        previousParameters = new float[parameters.Length];
                    Array.Copy(parameters, previousParameters, parameters.Length);
                    savedAtUpdate = FmodRuntime.ParameterUpdate;
                }
                parameters[slot] = clamped;
                dirty = true;
            }
            for (int c = 0; c < children.Count; c++)
            {
                if (!ChildAlive(c)) continue;
                int childSlot = children[c].SlotOf(Event.Data.parameters[slot]);
                if (childSlot >= 0) children[c].SetParameter(childSlot, value);
            }
        }

        bool Holds(int[] slots, float[] minimum, float[] maximum, bool[] invert, bool[] exclusiveMaximum)
        {
            for (int c = 0; c < slots.Length; c++)
            {
                float value = Parameter(slots[c]);
                float low = minimum[c], high = maximum[c];
                bool inside;
                if (exclusiveMaximum != null && c < exclusiveMaximum.Length)
                    inside = value >= low && (exclusiveMaximum[c] ? value < high : value <= high);
                else
                {
                    // Legacy exports didn't record the bound. Keep their discrete single-value gates.
                    bool discrete = FmodRuntime.Data.parameters[Event.Data.parameters[slots[c]]].discrete;
                    inside = discrete
                        ? value >= low && (value < high || (high <= low && value == low))
                        : value >= low && value <= high;
                }
                if (invert != null && c < invert.Length && invert[c]) inside = !inside;
                if (!inside) return false;
            }
            return true;
        }

        // ------------------------------------------------------------ control

        internal int TimelineMilliseconds
        {
            get
            {
                if (!started || pendingStart || standby) return (int)(pendingStartPos / 48.0);
                return (int)((effectivePaused ? planPos : Cursor(AudioSettings.dspTime)) / 48.0);
            }
        }

        double Cursor(double dsp)
        {
            int i = segments - 1;
            while (i > 0 && segmentDsp[i] > dsp) i--;
            return segments == 0 ? 0 : segmentPos[i] + Math.Max(0, dsp - segmentDsp[i]) * Rate;
        }

        internal void Start()
        {
            everStarted = true;
            FmodEventData data = Event.Data;
            if (data.snapshot >= 0)
            {
                StartAt(AudioSettings.dspTime, 0);
                return;
            }
            if (started) Finish();
            started = true;
            pendingStart = true;
            stopping = fading = false;
            stoppingFor = 0f;
            State = PLAYING;
            if (!Event.Playing.Contains(this)) Event.Playing.Add(this);
            FmodRuntime.Track(this);
        }

        static bool UseStandbyCap(FmodEvent ev)
        {
            if (ev == null || ev.Data == null || ev.IsMusic || ev.Data.oneshot) return false;
            bool eligibleMax = ev.Data.maxInstances > 1 ||
                               (ev.Data.maxInstances == 0 && FmodRuntime.BurstCoalesceEnabled &&
                                ev.Data.placements != null && ev.Data.placements.Length >= FmodRuntime.HeavyPlacementThreshold);
            if (!eligibleMax) return false;
            if (ev.Clips == null && FmodRuntime.Data != null) FmodRuntime.EventClips(ev);
            return ev.Streams;
        }

        static int CountActivePlaying(FmodEvent ev, FmodInstance exclude)
        {
            int activeCount = 0;
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance inst = ev.Playing[i];
                if (inst == exclude || inst.standby) continue;
                if (inst.State == PLAYING)
                {
                    if (inst.pendingStart && !inst.skipCooldown) continue;
                    activeCount++;
                }
                else if (inst.State == STOPPING)
                {
                    // Count fading-out instances only while they actually hold voices/children;
                    // once paused (or all fading voices freed), an empty fade holds zero streams and must not block standbys.
                    if (inst.voices.Count > 0 || inst.LiveChildren() > 0)
                        activeCount++;
                }
            }
            return activeCount;
        }

        static int CountAudibleActivePlaying(FmodEvent ev, FmodInstance exclude, double now)
        {
            int activeCount = 0;
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance inst = ev.Playing[i];
                if (inst == exclude || inst.standby) continue;
                if (inst.WantsPause() || inst.virtualVoices) continue;
                if (inst.State == PLAYING)
                {
                    if (inst.pendingStart && !inst.skipCooldown) continue;
                    if (inst.ComputeBurstAudibleGain(false) <= MinAudibleGain) continue;
                    if (!inst.pendingStart && !inst.HasActiveOrUpcomingBurstAudio(now)) continue;
                    activeCount++;
                }
                else if (inst.State == STOPPING)
                {
                    if ((inst.voices.Count > 0 || inst.LiveChildren() > 0) && inst.audibleGain > MinAudibleGain)
                        activeCount++;
                }
            }
            return activeCount;
        }

        static FmodInstance PickEvictionVictim(FmodEvent ev, FmodInstance exclude, double now)
        {
            FmodInstance oldestAny = null;
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance inst = ev.Playing[i];
                if (inst == exclude || inst.standby) continue;
                if (oldestAny == null) oldestAny = inst;
                if (inst.WantsPause() || inst.virtualVoices ||
                    inst.ComputeBurstAudibleGain(true) <= MinAudibleGain ||
                    (!inst.pendingStart && !inst.HasActiveOrUpcomingBurstAudio(now)))
                    return inst;
            }
            return oldestAny;
        }

        static bool EvaluateStandbyCandidate(FmodInstance inst, out bool audible, out float distSq)
        {
            audible = false;
            distSq = float.PositiveInfinity;
            if (inst == null || inst.Event == null || inst.WantsPause()) return false;
            FmodEventData data = inst.Event.Data;
            float g = inst.Event.Gain * inst.Volume;
            if (inst.Event.Bus != null) g *= inst.Event.Bus.Gain;
            if (float.IsNaN(g) || float.IsInfinity(g)) return false;
            if (data.is3D)
            {
                Vector3 listener = FmodRuntime.ListenerPosition;
                bool hasListener = FmodRuntime.ListenerSet;
                if (!hasListener)
                {
                    Camera camera = Camera.main;
                    if (camera != null)
                    {
                        listener = camera.transform.position;
                        hasListener = true;
                    }
                }
                if (hasListener)
                {
                    float dx = inst.Position.x - listener.x;
                    float dy = inst.Position.y - listener.y;
                    float d2 = dx * dx + dy * dy;
                    if (float.IsNaN(d2) || float.IsInfinity(d2)) return false;
                    distSq = d2;
                    float min = inst.MinDistance >= 0 ? inst.MinDistance : data.minDistance;
                    float max = inst.MaxDistance >= 0 ? inst.MaxDistance : data.maxDistance;
                    float panTmp, distTmp;
                    g *= FmodRuntime.Spatialize(min, max, data.rolloff, inst.Position, out panTmp, out distTmp);
                    if (float.IsNaN(g) || float.IsInfinity(g)) return false;
                }
                else
                {
                    distSq = 0f;
                }
            }
            else
            {
                distSq = 0f;
            }
            audible = g > MinAudibleGain;
            return true;
        }

        static bool IsEligibleForActiveSlot(FmodInstance inst)
        {
            bool audible;
            float distSq;
            return EvaluateStandbyCandidate(inst, out audible, out distSq) && audible;
        }

        static bool HasEligibleStandby(FmodEvent ev)
        {
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance candidate = ev.Playing[i];
                if (candidate.standby && candidate.State == PLAYING && IsEligibleForActiveSlot(candidate))
                    return true;
            }
            return false;
        }

        static bool IsInactiveActiveSlot(FmodInstance inst, double now)
        {
            if (inst.standby || inst.State != PLAYING) return false;
            if (inst.pendingStart && !inst.skipCooldown) return false;
            // Always evaluate live pause/eligibility rather than stale previous-tick effectivePaused/virtualVoices,
            // so bus resume or bus unmute never demotes a healthy nearby occupant before its next Update().
            if (inst.WantsPause()) return true;
            if (IsEligibleForActiveSlot(inst))
            {
                inst.inaudibleSinceDsp = -1.0;
                return false;
            }
            // A never-audible 0-voice occupant (e.g. spawned out of range) yields immediately with zero stream churn.
            if (!inst.everAudible && inst.voices.Count == 0) return true;
            // For a previously audible active fire, require continuous inaudibility past the hysteresis window
            // (and a brief per-event swap hold) so listener jitter at maxDistance never thrashes streams.
            if (inst.inaudibleSinceDsp < 0.0)
            {
                inst.inaudibleSinceDsp = now;
                return false;
            }
            return now - inst.inaudibleSinceDsp >= FmodRuntime.StandbyAudibilityHysteresis &&
                   now - inst.Event.LastAudibilitySwapDsp >= FmodRuntime.StandbyAudibilityHysteresis;
        }

        static FmodInstance FindInactiveActiveSlot(FmodEvent ev, FmodInstance exclude, double now)
        {
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance victim = ev.Playing[i];
                if (victim == exclude || !IsInactiveActiveSlot(victim, now)) continue;
                return victim;
            }
            return null;
        }

        static bool TryReclaimInactiveActiveSlot(FmodEvent ev, FmodInstance requester, double now)
        {
            if (!IsEligibleForActiveSlot(requester)) return false;
            FmodInstance victim = FindInactiveActiveSlot(ev, requester, now);
            if (victim == null) return false;
            bool wasAudibilitySwap = !victim.WantsPause();
            victim.DemoteToStandby();
            if (wasAudibilitySwap) ev.LastAudibilitySwapDsp = now;
            return true;
        }

        static FmodInstance PickBestStandby(FmodEvent ev, bool requireAudible)
        {
            FmodInstance bestAudible = null;
            float bestAudibleDistSq = float.PositiveInfinity;
            FmodInstance bestInaudible = null;
            float bestInaudibleDistSq = float.PositiveInfinity;
            for (int i = ev.Playing.Count - 1; i >= 0; i--)
            {
                FmodInstance candidate = ev.Playing[i];
                if (!candidate.standby || candidate.State != PLAYING) continue;
                bool audible;
                float distSq;
                if (!EvaluateStandbyCandidate(candidate, out audible, out distSq)) continue;
                if (audible)
                {
                    if (bestAudible == null || distSq < bestAudibleDistSq)
                    {
                        bestAudible = candidate;
                        bestAudibleDistSq = distSq;
                    }
                }
                else if (!requireAudible && bestAudible == null)
                {
                    if (bestInaudible == null || distSq < bestInaudibleDistSq)
                    {
                        bestInaudible = candidate;
                        bestInaudibleDistSq = distSq;
                    }
                }
            }
            return bestAudible != null ? bestAudible : (requireAudible ? null : bestInaudible);
        }

        static void ActivateStandby(FmodInstance best)
        {
            best.standby = false;
            best.pendingStart = true;
            best.skipCooldown = true;
            best.everAudible = false;
            best.inaudibleSinceDsp = -1.0;
            best.dirty = true;
            FmodRuntime.Track(best);
        }

        static void EvaluateStandbyIntrinsicRank(FmodInstance inst, out int rank, out float distSq)
        {
            // Intrinsic eviction ranking ignores transient bus pause/mute so spatially closer/audible standbys
            // always outrank distant/inaudible ones even while the bus is temporarily paused or muted.
            // Lower rank = evicted first:
            //   0: invalid (NaN/Inf position or gain)
            //   1: instance-paused (farther evicted first)
            //   2: unpaused spatially inaudible (farther evicted first)
            //   3: unpaused spatially audible (farther evicted first)
            distSq = float.PositiveInfinity;
            if (inst == null || inst.Event == null) { rank = 0; return; }
            FmodEventData data = inst.Event.Data;
            float g = inst.Event.Gain * inst.Volume;
            if (float.IsNaN(g) || float.IsInfinity(g)) { rank = 0; return; }
            if (data.is3D)
            {
                Vector3 listener = FmodRuntime.ListenerPosition;
                bool hasListener = FmodRuntime.ListenerSet;
                if (!hasListener)
                {
                    Camera camera = Camera.main;
                    if (camera != null)
                    {
                        listener = camera.transform.position;
                        hasListener = true;
                    }
                }
                if (hasListener)
                {
                    float dx = inst.Position.x - listener.x;
                    float dy = inst.Position.y - listener.y;
                    float d2 = dx * dx + dy * dy;
                    if (float.IsNaN(d2) || float.IsInfinity(d2)) { rank = 0; return; }
                    distSq = d2;
                    float min = inst.MinDistance >= 0 ? inst.MinDistance : data.minDistance;
                    float max = inst.MaxDistance >= 0 ? inst.MaxDistance : data.maxDistance;
                    float panTmp, distTmp;
                    g *= FmodRuntime.Spatialize(min, max, data.rolloff, inst.Position, out panTmp, out distTmp);
                    if (float.IsNaN(g) || float.IsInfinity(g)) { rank = 0; return; }
                }
                else
                {
                    distSq = 0f;
                }
            }
            else
            {
                distSq = 0f;
            }
            bool ownPaused = inst.paused || (inst.Parent != null && inst.Parent.effectivePaused);
            if (ownPaused) { rank = 1; return; }
            rank = g > MinAudibleGain ? 3 : 2;
        }

        static FmodInstance FindWorstStandby(FmodEvent ev)
        {
            FmodInstance worst = null;
            int worstRank = int.MaxValue;
            float worstDistSq = -1f;
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance candidate = ev.Playing[i];
                if (!candidate.standby) continue;
                int rank;
                float distSq;
                EvaluateStandbyIntrinsicRank(candidate, out rank, out distSq);
                if (worst == null || rank < worstRank || (rank == worstRank && distSq > worstDistSq))
                {
                    worst = candidate;
                    worstRank = rank;
                    worstDistSq = distSq;
                    if (rank == 0) break;
                }
            }
            return worst;
        }

        void DemoteToStandby()
        {
            double cur = hasRunPlayback ? (effectivePaused ? planPos : Cursor(AudioSettings.dspTime)) : pendingStartPos;
            StopEverything();
            effectivePaused = false;
            everAudible = false;
            inaudibleSinceDsp = -1.0;
            hasRunPlayback = false;
            soughtWhilePaused = false;
            virtualVoices = false;
            needsRevive = false;
            stolenTick = -1;
            stolenFrame = -1;
            stolenDsp = -1.0;
            streamStolenDsp = -1.0;
            pausedAsyncVoices.Clear();
            ClearPlacementState();
            EnterStandby(cur);
        }

        internal void NotifyStandbyStateChanged()
        {
            if (!standby || State != PLAYING || FmodRuntime.Quitting || !UseStandbyCap(Event)) return;
            ReconcileStandby(Event);
        }

        void EnterStandby(double position)
        {
            standby = true;
            skipCooldown = false;
            pendingStart = false;
            everAudible = false;
            inaudibleSinceDsp = -1.0;
            pendingStartPos = position;
            started = true;
            stopping = fading = false;
            stoppingFor = 0f;
            State = PLAYING;
            if (!Event.Playing.Contains(this)) Event.Playing.Add(this);
            FmodRuntime.Untrack(this);
            FmodRuntime.TrackStandbyEvent(Event);
            // Bound standby queue size so a caller that never calls Stop() cannot accumulate handles forever,
            // comparing the incoming standby against existing standbys so a worse incoming candidate is rejected
            // rather than evicting a closer/audible existing standby.
            int standbyCap = Math.Max(Event.Data.maxInstances * 2, 8);
            int standbyCount = 0;
            for (int i = 0; i < Event.Playing.Count; i++)
                if (Event.Playing[i].standby) standbyCount++;
            while (standbyCount > standbyCap)
            {
                FmodInstance victim = FindWorstStandby(Event);
                if (victim == null) break;
                victim.Finish();
                if (victim.released) FmodNative.Recycle(victim);
                standbyCount--;
            }
        }

        static bool PromoteStandby(FmodEvent ev)
        {
            int maxActive = FmodRuntime.EffectiveMaxActiveInstances(ev);
            if (maxActive <= 0 || CountActivePlaying(ev, null) >= maxActive) return false;
            FmodInstance best = PickBestStandby(ev, false);
            if (best == null) return false;
            ActivateStandby(best);
            return true;
        }

        internal static bool ReconcileStandby(FmodEvent ev)
        {
            if (ev == null || !UseStandbyCap(ev)) return false;
            return ReconcileStandby(ev, AudioSettings.dspTime);
        }

        internal static bool ReconcileStandby(FmodEvent ev, double now)
        {
            if (ev == null || !UseStandbyCap(ev)) return false;
            int maxActive = FmodRuntime.EffectiveMaxActiveInstances(ev);
            if (maxActive <= 0) return false;
            int standbyCount = 0;
            int activeCount = 0;
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance inst = ev.Playing[i];
                if (inst.standby)
                {
                    if (inst.State == PLAYING) standbyCount++;
                }
                else if (inst.State == PLAYING)
                {
                    if (!inst.pendingStart || inst.skipCooldown) activeCount++;
                }
                else if (inst.State == STOPPING)
                {
                    if (inst.voices.Count > 0 || inst.LiveChildren() > 0) activeCount++;
                }
            }
            if (standbyCount == 0) return false;

            bool changed = false;
            if (activeCount < maxActive)
            {
                while (CountActivePlaying(ev, null) < maxActive)
                {
                    if (!PromoteStandby(ev)) break;
                    changed = true;
                }
            }
            while (HasEligibleStandby(ev))
            {
                FmodInstance victim = FindInactiveActiveSlot(ev, null, now);
                if (victim == null) break;
                FmodInstance best = PickBestStandby(ev, true);
                if (best == null) break;
                bool wasAudibilitySwap = !victim.WantsPause();
                // Promote `best` BEFORE demoting `victim` so standby queue trimming can never evict `best`.
                ActivateStandby(best);
                victim.DemoteToStandby();
                if (wasAudibilitySwap) ev.LastAudibilitySwapDsp = now;
                changed = true;
            }
            if (!changed) return true;
            for (int i = 0; i < ev.Playing.Count; i++)
                if (ev.Playing[i].standby && ev.Playing[i].State == PLAYING) return true;
            return false;
        }

        internal void StartAt(double dsp, double position)
        {
            everStarted = true;
            FmodEventData data = Event.Data;
            if (data.snapshot >= 0)
            {
                if (ownSnapshot == null)
                {
                    FmodSnapshotData snapshot = FmodRuntime.Data.snapshots[data.snapshot];
                    ownSnapshot = new FmodSnapshotUse { Data = snapshot, Intensity = snapshot.intensity };
                    FmodRuntime.Snapshots.Add(ownSnapshot);
                    FmodRuntime.UpdateBuses();
                }
                State = PLAYING;
                started = true;
                pendingStart = false;
                return;
            }
            if (started) Finish();
            double now = Math.Max(dsp, AudioSettings.dspTime);
            bool standbyCap = UseStandbyCap(Event);
            bool isChild = Parent != null;
            int maxActive = FmodRuntime.EffectiveMaxActiveInstances(Event, isChild);
            bool useAudibleCap = !standbyCap && FmodRuntime.BurstCoalesceEnabled;
            int activeLive = maxActive > 0
                ? (useAudibleCap ? CountAudibleActivePlaying(Event, this, now) : CountActivePlaying(Event, this))
                : 0;
            double cd = FmodRuntime.ComputeEffectiveCooldown(Event, maxActive, activeLive, standbyCap, isChild);
            if (cd > 0.0 && now - Event.LastStart < cd) return;
            if (FmodRuntime.UsesOneshotBurstCoalesce(Event, standbyCap, isChild) &&
                ShouldCoalesceBurstOneshot(Event, this, now, ComputeBurstAudibleGain(true)))
                return;
            Event.LastStart = now;
            if (standbyCap && maxActive > 0)
            {
                if (activeLive >= maxActive && !TryReclaimInactiveActiveSlot(Event, this, now))
                {
                    EnterStandby(position);
                    return;
                }
            }
            else if (maxActive > 0)
            {
                while (Event.Playing.Count >= maxActive)
                {
                    FmodInstance victim = FmodRuntime.BurstCoalesceEnabled
                        ? PickEvictionVictim(Event, this, now)
                        : Event.Playing[0];
                    if (victim == null) break;
                    victim.Stop(true);
                    Event.Playing.Remove(victim);
                }
            }
            FmodRuntime.LoadClips(Event);
            randomDb = -Random01() * data.volumeRandom;
            randomGain = FmodRuntime.Decibels(randomDb);
            randomPitch = RandomCentered(data.pitchRandom);
            started = true;
            pendingStart = false;
            standby = false;
            skipCooldown = false;
            pendingStartPos = 0;
            stopping = fading = false;
            stoppingFor = 0f;
            State = PLAYING;
            if (!Event.Playing.Contains(this)) Event.Playing.Add(this);
            FmodRuntime.Track(this);
            startDsp = now;
            lastEnvDsp = startDsp;
            pausedAtDsp = 0;
            attackElapsed = 0f;
            hasPlayedAnyVoice = false;
            hasRunPlayback = false;
            pausedAsyncVoices.Clear();
            ClearPlacementState();
            hasCallbackPos = true;
            lastCallbackPos = position - 1.0;
            effectivePaused = WantsPause();
            if (effectivePaused) { planPos = position; nextEdgeIndex = -1; }
            else
            {
                hasRunPlayback = true;
                Restart(now, position, true);
            }
        }

        // Computes the effective audible gain of an instance for oneshot burst coalescing.
        // Returns 0 for paused, muted, stopped, standby, or spatially out-of-range instances so an
        // inaudible or paused instance can never suppress an audible incoming sound.
        float ComputeBurstAudibleGain(bool allowPending)
        {
            if (Event == null || Event.Data == null) return 0f;
            if (standby || stopping) return 0f;
            if (!allowPending && (pendingStart || State != PLAYING)) return 0f;
            if (WantsPause()) return 0f;
            float busGain = Event.Bus != null ? Event.Bus.Gain : 1f;
            float g = Event.Gain * Volume * busGain;
            if (float.IsNaN(g) || float.IsInfinity(g) || g <= 0f) return 0f;
            FmodEventData data = Event.Data;
            if (data.is3D)
            {
                float min = MinDistance >= 0 ? MinDistance : data.minDistance;
                float max = MaxDistance >= 0 ? MaxDistance : data.maxDistance;
                float panTmp, distTmp;
                g *= FmodRuntime.Spatialize(min, max, data.rolloff, Position, out panTmp, out distTmp);
                if (float.IsNaN(g) || float.IsInfinity(g) || g <= 0f) return 0f;
            }
            return g;
        }

        bool HasActiveOrUpcomingBurstAudio(double now)
        {
            if (voices.Count > 0 || LiveChildren() > 0) return true;
            if (virtualVoices) return false;
            FmodPlacementData[] placements = Event.Data.placements;
            if (placements == null || placements.Length == 0 || timelineDone) return false;
            double horizonPos = Cursor(now) + FmodRuntime.OneshotBurstWindowFor(Event) * Rate;
            for (int i = 0; i < placements.Length; i++)
            {
                FmodPlacementData p = placements[i];
                if (!p.sheet && !placementState[i].Triggered && p.start >= planPos && p.start <= horizonPos)
                    return true;
            }
            return false;
        }

        static bool ShouldCoalesceBurstOneshot(FmodEvent ev, FmodInstance incoming, double now, float incomingGain)
        {
            if (ev == null) return false;
            double window = FmodRuntime.OneshotBurstWindowFor(ev);
            bool incomingAudible = incomingGain > MinAudibleGain;
            for (int i = 0; i < ev.Playing.Count; i++)
            {
                FmodInstance other = ev.Playing[i];
                if (other == null || other == incoming || other.standby || other.pendingStart ||
                    other.stopping || other.State != PLAYING)
                    continue;
                if (now - other.startDsp >= window)
                    continue;
                if (!other.HasActiveOrUpcomingBurstAudio(now))
                    continue;
                float otherGain = other.ComputeBurstAudibleGain(false);
                if (otherGain <= MinAudibleGain)
                    continue;
                // Never let a quieter/farther active instance suppress a louder/closer incoming one.
                if (!incomingAudible || otherGain >= incomingGain)
                    return true;
            }
            return false;
        }

        bool HasLouderAudiblePendingSibling(float myGain)
        {
            for (int i = 0; i < Event.Playing.Count; i++)
            {
                FmodInstance other = Event.Playing[i];
                if (other == null || other == this || !other.pendingStart || other.skipCooldown) continue;
                float sibGain = other.ComputeBurstAudibleGain(true);
                if (sibGain > MinAudibleGain && sibGain > myGain)
                    return true;
            }
            return false;
        }

        bool BeginDeferredPlayback(double now)
        {
            FmodEventData data = Event.Data;
            bool promoted = skipCooldown;
            skipCooldown = false;
            pendingStart = false;
            double pos = pendingStartPos;
            pendingStartPos = 0;
            bool standbyCap = UseStandbyCap(Event);
            bool isChild = Parent != null;
            int maxActive = FmodRuntime.EffectiveMaxActiveInstances(Event, isChild);
            bool useAudibleCap = !standbyCap && FmodRuntime.BurstCoalesceEnabled;
            int activeLive = maxActive > 0
                ? (useAudibleCap ? CountAudibleActivePlaying(Event, this, now) : CountActivePlaying(Event, this))
                : 0;
            if (!promoted)
            {
                bool burstCoalesce = FmodRuntime.UsesOneshotBurstCoalesce(Event, standbyCap, isChild);
                float myGain = burstCoalesce ? ComputeBurstAudibleGain(true) : 0f;
                if (burstCoalesce && HasLouderAudiblePendingSibling(myGain))
                {
                    if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " cooldown " + data.path);
                    Finish();
                    return false;
                }
                double cd = FmodRuntime.ComputeEffectiveCooldown(Event, maxActive, activeLive, standbyCap, isChild);
                if (cd > 0.0 && now - Event.LastStart < cd)
                {
                    if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " cooldown " + data.path);
                    Finish();
                    return false;
                }
                if (burstCoalesce && ShouldCoalesceBurstOneshot(Event, this, now, myGain))
                {
                    if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " cooldown " + data.path);
                    Finish();
                    return false;
                }
                Event.LastStart = now;
                // Same-tick siblings on a cooldown-gated event, or quieter/duplicate siblings behind an
                // audible burst-coalesced oneshot, are dismissed BEFORE checking maxInstances so they
                // neither allocate wasted voices nor spuriously steal already-playing instances.
                if (data.cooldown > 0f || (burstCoalesce && myGain > MinAudibleGain))
                {
                    for (int i = Event.Playing.Count - 1; i >= 0; i--)
                    {
                        FmodInstance other = Event.Playing[i];
                        if (other == this || !other.pendingStart || other.skipCooldown) continue;
                        if (burstCoalesce && data.cooldown <= 0f)
                        {
                            float sibGain = other.ComputeBurstAudibleGain(true);
                            if (sibGain > myGain) continue;
                        }
                        if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " cooldown " + data.path);
                        other.Finish();
                    }
                }
            }
            if (standbyCap && maxActive > 0)
            {
                if (WantsPause() && HasEligibleStandby(Event))
                {
                    FmodInstance best = PickBestStandby(Event, true);
                    if (best != null) ActivateStandby(best);
                    EnterStandby(pos);
                    return false;
                }
                if (CountActivePlaying(Event, this) >= maxActive && !TryReclaimInactiveActiveSlot(Event, this, now))
                {
                    if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " standby " + data.path);
                    EnterStandby(pos);
                    return false;
                }
            }
            else if (maxActive > 0)
            {
                if (FmodRuntime.BurstCoalesceEnabled)
                {
                    while (Event.Playing.Count > maxActive)
                    {
                        FmodInstance victim = PickEvictionVictim(Event, this, now);
                        if (victim == null) break;
                        if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " steal " + data.path);
                        victim.Stop(true);
                        Event.Playing.Remove(victim);
                    }
                }
                else
                {
                    for (int i = 0; i < Event.Playing.Count && Event.Playing.Count > maxActive; )
                    {
                        FmodInstance oldest = Event.Playing[i];
                        if (oldest == this || oldest.standby) { i++; continue; }
                        if (FmodNative.Tracing) Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " steal " + data.path);
                        oldest.Stop(true);
                        Event.Playing.Remove(oldest);
                    }
                }
            }
            FmodRuntime.LoadClips(Event);
            randomDb = -Random01() * data.volumeRandom;
            randomGain = FmodRuntime.Decibels(randomDb);
            randomPitch = RandomCentered(data.pitchRandom);
            startDsp = now;
            lastEnvDsp = now;
            pausedAtDsp = 0;
            attackElapsed = 0f;
            hasPlayedAnyVoice = false;
            hasRunPlayback = false;
            pausedAsyncVoices.Clear();
            ClearPlacementState();
            hasCallbackPos = true;
            lastCallbackPos = pos - 1.0;
            effectivePaused = WantsPause();
            if (effectivePaused)
            {
                planPos = pos;
                nextEdgeIndex = -1;
                return true;
            }
            hasRunPlayback = true;
            segments = 1;
            segmentDsp[0] = now;
            segmentPos[0] = pos;
            planDsp = now;
            planPos = pos;
            nextEdgeIndex = -1;
            landed = true;
            includeStart = true;
            timelineDone = false;
            for (int i = 0; i < active.Length; i++) active[i] = false;
            return true;
        }

        internal void Seek(int milliseconds)
        {
            MarkDirty();
            double position = Math.Max(0, milliseconds * 48.0);
            if (!started || State == STOPPED || pendingStart || standby)
            {
                pendingStartPos = position;
                return;
            }
            pausedAsyncVoices.Clear();
            ClearPlacementState();
            hasCallbackPos = true;
            lastCallbackPos = position - 1.0;
            if (effectivePaused)
            {
                planPos = position;
                nextEdgeIndex = -1;
                soughtWhilePaused = true;
                return;
            }
            soughtWhilePaused = false;
            StopEverything();
            Restart(AudioSettings.dspTime, position, true);
        }

        void Restart(double now, double position, bool atStart)
        {
            ResetTimeline(now, position, atStart);
            Update(AudioSettings.dspTime, 0f);
        }

        void ResetTimeline(double now, double position, bool atStart)
        {
            ClearStreamOccurrences();
            segments = 1;
            segmentDsp[0] = now;
            segmentPos[0] = position;
            planDsp = now;
            planPos = position;
            nextEdgeIndex = -1;
            landed = true;
            includeStart = atStart;
            timelineDone = false;
            for (int i = 0; i < active.Length; i++)
            {
                active[i] = false;
                if (atStart) spawnAt[i] = double.PositiveInfinity;
                placementState[i].EndDsp = 0;
                placementState[i].Triggered = false;
                placementState[i].MidTailStolen = false;
            }
        }

        internal void SetPaused(bool value)
        {
            if (paused != value)
            {
                paused = value;
                MarkDirty();
                if (!value) NotifyStandbyStateChanged();
            }
        }

        bool WantsPause()
        {
            return paused || (Event.Bus != null && Event.Bus.ChainPaused) || (Parent != null && Parent.effectivePaused);
        }

        internal void Stop(bool immediate)
        {
            MarkDirty();
            if (Event.Data.snapshot >= 0)
            {
                if (ownSnapshot != null) FmodRuntime.Snapshots.Remove(ownSnapshot);
                ownSnapshot = null;
                FmodRuntime.UpdateBuses();
                State = STOPPED;
                started = false;
                if (released) FmodNative.Recycle(this);
                return;
            }
            if (State == STOPPED) return;
            if (standby)
            {
                Finish();
                if (released) FmodNative.Recycle(this);
                return;
            }
            if (pendingStart)
            {
                pendingStart = false;
                pendingStartPos = 0;
                Finish();
                return;
            }
            if (immediate || effectivePaused || (voices.Count == 0 && LiveChildren() == 0 && !Event.HasStoppingTransition))
            {
                Finish();
                return;
            }
            if (State == STOPPING) return;
            State = STOPPING;
            for (int c = 0; c < children.Count; c++)
                if (ChildAlive(c)) children[c].Stop(false);
            if (Event.HasStoppingTransition)
            {
                stopping = true;
                return;
            }
            float release = Mathf.Max(MinRelease, Event.Data.release);
            for (int i = 0; i < active.Length; i++)
                if (active[i]) release = Mathf.Max(release, Instrument(i).release);
            fading = true;
            fadeStart = AudioSettings.dspTime;
            fadeEnd = fadeStart + release;
            RefreshVoicePriorities(fadeStart);
        }

        internal void Release()
        {
            released = true;
            if (State == STOPPED) FmodNative.Recycle(this);
        }

        void Finish()
        {
            bool wasStandby = standby;
            bool wasPending = pendingStart && !skipCooldown;
            FmodEvent ev = Event;
            StopEverything();
            started = false;
            pendingStart = false;
            standby = false;
            skipCooldown = false;
            everAudible = false;
            hasPlayedAnyVoice = false;
            hasRunPlayback = false;
            soughtWhilePaused = false;
            pendingStartPos = 0;
            pausedAtDsp = 0;
            stopping = fading = virtualVoices = needsRevive = false;
            stolenTick = -1;
            stolenFrame = -1;
            stolenDsp = -1.0;
            streamStolenDsp = -1.0;
            inaudibleSinceDsp = -1.0;
            pausedAsyncVoices.Clear();
            ClearPlacementState();
            hasCallbackPos = false;
            lastCallbackPos = -1.0;
            State = STOPPED;
            if (ev != null)
            {
                ev.Playing.Remove(this);
                if (!wasStandby && !wasPending && !FmodRuntime.Quitting && UseStandbyCap(ev))
                    PromoteStandby(ev);
            }
        }

        void StopEverything()
        {
            needsRevive = false;
            for (int i = voices.Count - 1; i >= 0; i--) FmodRuntime.Free(voices[i]);
            voices.Clear();
            for (int c = 0; c < children.Count; c++)
                if (ChildAlive(c)) children[c].Stop(true);
            children.Clear();
            childGenerations.Clear();
            childPlacements.Clear();
            for (int i = 0; i < snapshotUses.Length; i++) RemoveSnapshot(i);
            ReleaseDynamicBuses();
        }

        void RemoveSnapshot(int placement)
        {
            if (snapshotUses[placement] == null) return;
            FmodRuntime.Snapshots.Remove(snapshotUses[placement]);
            FmodRuntime.BusesDirty = true;
            snapshotUses[placement] = null;
            if (activeSnapshotCount > 0) activeSnapshotCount--;
        }

        bool IsShortNonStreamingOneshot(FmodVoice voice)
        {
            return !voice.Stream && !IsMusic && Event.Data.oneshot && Event.Data.length <= 96000;
        }

        internal void Lose(FmodVoice voice)
        {
            double now = AudioSettings.dspTime;
            if (voices.Remove(voice) && State != STOPPED && !virtualVoices &&
                voice.Placement >= 0 && voice.Placement < placementState.Length &&
                voice.Occurrence == placementState[voice.Placement].Epoch &&
                voice.FadeOutEnd <= 0)
            {
                // Suppress mid-tail revival only when a short (<= 2.0s) non-streaming oneshot actually began
                // playback (now >= voice.StartDsp) before being stolen. Placements skipped while silent/fading-in
                // or stolen before voice.StartDsp never played and remain revivable even once cursor >= p.start.
                if (now >= voice.StartDsp && IsShortNonStreamingOneshot(voice))
                {
                    placementState[voice.Placement].MidTailStolen = true;
                    return;
                }
                if (IsRevivable(voice.Placement))
                {
                    needsRevive = true;
                    stolenTick = FmodRuntime.TickSerial;
                    stolenFrame = Time.frameCount;
                    stolenDsp = now;
                    if (voice.Stream && !IsMusic) streamStolenDsp = stolenDsp;
                }
            }
        }

        bool StreamReviveBlocked(double now)
        {
            if (IsMusic || streamStolenDsp < 0.0) return false;
            double cooldown = IsEnvironment ? FmodRuntime.EnvStreamReviveCooldown : FmodRuntime.SfxStreamReviveCooldown;
            return now - streamStolenDsp < cooldown;
        }

        bool IsRevivable(int placement)
        {
            if (placement < 0 || placement >= active.Length) return false;
            if (placementState[placement].MidTailStolen) return false;
            if (placementState[placement].Leaf >= 0 && placementState[placement].LoopEndDsp > 0 &&
                placementState[placement].LoopEndDsp <= AudioSettings.dspTime) return false;
            FmodPlacementData p = Event.Data.placements[placement];
            FmodInstrumentData inst = Instrument(placement);
            if (inst.kind > 1) return false;
            if (!(p.async || p.sheet)) return true;
            return PlacementLoops(placement);
        }

        bool PlacementLoops(int placement)
        {
            return placementState[placement].Leaf >= 0 ? placementState[placement].LoopCount != 0
                                                       : Instrument(placement).loopCount != 0;
        }

        bool IsPlacementLiveForRevive(int placement, double evalNow)
        {
            if (!placementState[placement].Triggered) return false;
            if (active[placement]) return true;
            FmodPlacementData p = Event.Data.placements[placement];
            if (p.async || p.sheet) return false;
            return placementState[placement].EndDsp > evalNow;
        }

        bool HasVoice(int placement)
        {
            int epoch = placementState[placement].Epoch;
            for (int v = 0; v < voices.Count; v++)
                if (voices[v].Placement == placement && voices[v].Occurrence == epoch && voices[v].FadeOutEnd <= 0)
                    return true;
            return false;
        }

        static bool IsFadeInCurve(FmodAutomationData curve)
        {
            return curve.y != null && curve.y.Length >= 2 && curve.y[0] < curve.y[curve.y.Length - 1];
        }

        void VoiceRequestMetrics(
            int placement, double now, double dsp, float db, float attack, double attackStartDsp, double fadeInEnd,
            out float compareVol, out float preHeadroomAudible, out bool fadingOut)
        {
            FmodEventData data = Event.Data;
            int[] automation = data.placements[placement].automation;
            float fadeInAuto = 1f, fadeOutAuto = 1f;
            if (automation.Length > 0)
            {
                double cursor = Cursor(dsp);
                for (int i = 0; i < automation.Length; i++)
                {
                    FmodAutomationData curve = data.automation[automation[i]];
                    if (curve.property == 3) continue;
                    float x = curve.parameter < 0 ? (float)cursor : Parameter(curve.parameter);
                    float y = Evaluate(curve, x);
                    if (curve.property == 0) db += y;
                    else if (curve.property != 1)
                    {
                        float fy = Mathf.Clamp01(y);
                        if (IsFadeInCurve(curve)) fadeInAuto *= fy;
                        else fadeOutAuto *= fy;
                    }
                }
            }
            float linearDb;
            if (db == cachedMetricDb) linearDb = cachedMetricLinearDb;
            else
            {
                linearDb = FmodRuntime.Decibels(db);
                cachedMetricDb = db;
                cachedMetricLinearDb = linearDb;
            }
            bool tapped = TappedBusAudible();
            float effectiveGain = tapped && gain < routedLocalGain ? routedLocalGain : gain;
            compareVol = compareGain * fadeOutAuto * linearDb / FmodRuntime.VoiceHeadroom;
            fadingOut = IsFadingOut;

            // A voice restored exactly at the return starts at zero gain too.
            // Test sustain audibility so it starts on time alongside the outgoing fade.
            if (dsp > now + 1e-6 || (fadeInEnd > now && attackStartDsp >= now - 1e-6 &&
                (lastSegmentIsStreamReturn || HasStreamOccurrences)))
            {
                preHeadroomAudible = compareGain * fadeOutAuto * linearDb;
                return;
            }
            float env = fadeInAuto * fadeOutAuto;
            if (attack > 0f) env *= Mathf.Clamp01((float)(now - attackStartDsp) / attack);
            if (fadeInEnd > 0 && now < fadeInEnd)
                env *= Mathf.Clamp01((float)(1.0 - (fadeInEnd - now) / Math.Max(1e-4, fadeInEnd - attackStartDsp)));
            preHeadroomAudible = effectiveGain * env * linearDb;
        }

        static void RestoreStreamTiming(PlacementState state, ref double dsp, ref double offset)
        {
            if (state.StreamDelay <= 0) return;
            dsp = Math.Max(dsp, state.AttackStartDsp);
            offset = state.TriggerOffset + (dsp - state.AttackStartDsp) * Rate;
        }

        bool CanRevive(double now, int frame)
        {
            int voiceCap = InstanceVoiceCap();
            if (stolenTick > 0)
            {
                if (stolenTick == FmodRuntime.TickSerial) return false;
            }
            else if (stolenTick == 0 && stolenFrame == frame && Math.Abs(now - stolenDsp) < 1e-6)
            {
                return false;
            }
            FmodPlacementData[] placements = Event.Data.placements;
            bool fadingOut = IsFadingOut;
            int tier = FmodRuntime.ComputeStealTier(IsMusic, IsEnvironment, IsPlayerFeedback, fadingOut);
            if (Event.AllPlacementsStream)
            {
                if (StreamReviveBlocked(now)) return false;
                if ((voiceCap == 0 || voices.Count < voiceCap) &&
                    FmodRuntime.IsRevivalBlockedByPool(true, IsEnvironment, tier))
                    return false;
            }
            if (HasStreamOccurrences && !StreamReviveBlocked(now)) return true;
            double evalNow = segments > 0 && segmentDsp[segments - 1] > now ? segmentDsp[segments - 1] : now;
            double cursor = Cursor(evalNow);
            bool anyMissing = false;
            for (int i = 0; i < placements.Length; i++)
            {
                if (!placementState[i].Triggered) continue;
                if (!IsPlacementLiveForRevive(i, evalNow) || !IsRevivable(i) || HasVoice(i)) continue;
                FmodPlacementData p = placements[i];
                bool async = p.async || p.sheet;
                double spawnDsp = evalNow;
                double offset = 0;
                if (!async)
                {
                    offset = cursor - p.start;
                    RestoreStreamTiming(placementState[i], ref spawnDsp, ref offset);
                    if (offset < 0)
                    {
                        spawnDsp = evalNow - offset / Rate;
                        offset = 0;
                    }
                    else if (p.length - offset < MinVoice) continue;
                }
                FmodInstrumentData inst = Instrument(i);
                float db, attack;
                bool stream;
                if (placementState[i].Leaf >= 0)
                {
                    FmodInstrumentData leaf = FmodRuntime.Data.instruments[placementState[i].Leaf];
                    if (leaf.clip < 0) continue;
                    FmodClipData clipData = FmodRuntime.Data.clips[leaf.clip];
                    bool loop = PlacementLoops(i);
                    if (!async && !loop && clipData.samples > 0 && clipData.rate > 0)
                    {
                        double clipOffset = Math.Max(0, offset - placementState[i].OriginOffset);
                        float pitchKey = placementState[i].Pitch + randomPitch + Event.Data.pitch;
                        float ratio = (pitchKey == 0f ? 1f : Mathf.Pow(2f, pitchKey / 12f)) * Pitch;
                        long sample = (long)((clipOffset * ratio + placementState[i].Trim) * clipData.rate / Rate);
                        if (placementState[i].StartOffset > 0f)
                            sample += (long)(clipData.samples * Mathf.Clamp(placementState[i].StartOffset, 0f, 100f) / 100f);
                        if (sample >= clipData.samples - MinVoice * clipData.rate / Rate) continue;
                    }
                    db = placementState[i].Db;
                    attack = placementState[i].Attack;
                    if (clipData.channels == 1) db -= MonoCentreDb;
                    stream = clipData.stream;
                }
                else
                {
                    db = p.volume + FmodRuntime.EstimateInstrumentDb(FmodRuntime.Data, p.instrument, out stream);
                    if (float.IsNegativeInfinity(db)) continue;
                    attack = inst.attack;
                }
                anyMissing = true;
                if (stream && StreamReviveBlocked(now)) continue;
                if (stream && (voiceCap == 0 || voices.Count < voiceCap) &&
                    FmodRuntime.IsRevivalBlockedByPool(true, IsEnvironment, tier))
                    continue;
                float estGain, preAudible;
                bool metricFadingOut;
                VoiceRequestMetrics(i, now, spawnDsp, db, attack, placementState[i].AttackStartDsp, placementState[i].FadeInEnd,
                                    out estGain, out preAudible, out metricFadingOut);
                if (preAudible <= MinAudibleGain) continue;
                int concurrent = voiceCap > 0 ? CountConcurrentActiveVoices(now, spawnDsp) : voices.Count;
                bool releasesStream = !stream;
                if (voiceCap > 0 && concurrent >= voiceCap)
                {
                    FmodVoice replaceLocal;
                    bool replaceFading, blockedByStreamCap;
                    if (!TryPickLocalReplacement(now, spawnDsp, estGain, metricFadingOut, stream, tier, true, out replaceLocal, out replaceFading, out blockedByStreamCap))
                        continue;
                    bool envStream = stream && IsEnvironment;
                    releasesStream = !stream || (envStream ? replaceLocal.EnvStream : replaceLocal.Stream);
                }
                bool firstAudibility = !hasPlayedAnyVoice && concurrent == 0;
                if (!FmodRuntime.ShouldShedByOpenBudget(now, tier, IsPlayerFeedback, true, concurrent, firstAudibility) &&
                    (releasesStream || FmodRuntime.CanAllocate(stream, IsEnvironment, tier, estGain, true, null, now)))
                    return true;
            }
            if (!anyMissing) needsRevive = false;
            return false;
        }

        bool ChildAlive(int c)
        {
            FmodInstance child = children[c];
            return child.Generation == childGenerations[c] && child.State != STOPPED;
        }

        int LiveChildren()
        {
            int live = 0;
            for (int c = 0; c < children.Count; c++)
                if (ChildAlive(c)) live++;
            return live;
        }

        FmodInstrumentData Instrument(int placement) { return FmodRuntime.Data.instruments[Event.Data.placements[placement].instrument]; }

        // ------------------------------------------------------------ frame update

        bool DrainElapsedSegments(double now)
        {
            while (segments > 1 && segmentDsp[1] <= now)
            {
                if (hasCallbackPos)
                {
                    if (HasTimelineCallbacks())
                    {
                        double segEnd = segmentPos[0] + Math.Max(0.0, segmentDsp[1] - segmentDsp[0]) * Rate;
                        if (segEnd > lastCallbackPos)
                        {
                            double prevPos = lastCallbackPos;
                            lastCallbackPos = segEnd;
                            FireTimelineCallbacks(prevPos, segEnd);
                            if (State == STOPPED) return false;
                        }
                    }
                    lastCallbackPos = segmentPos[1];
                }
                for (int i = 1; i < segments; i++)
                {
                    segmentDsp[i - 1] = segmentDsp[i];
                    segmentPos[i - 1] = segmentPos[i];
                }
                segments--;
            }
            return true;
        }

        internal bool Update(double now)
        {
            return Update(now, Time.unscaledDeltaTime, Time.frameCount);
        }

        internal bool Update(double now, float dt)
        {
            return Update(now, dt, Time.frameCount);
        }

        internal bool Update(double now, float dt, int frame)
        {
            float stepDt = (dt > 0f && LastTickFrame != frame) ? dt : 0f;
            dirty = false;
            lastStateRevision = FmodRuntime.StateRevision;
            FmodEventData data = Event.Data;
            if (data.snapshot >= 0) return State != STOPPED;
            if (State == STOPPED) return false;
            if (standby) return false;
            if (FmodRuntime.Quitting) return true;
            if (pendingStart)
            {
                if (!BeginDeferredPlayback(now)) return false;
                if (effectivePaused) return true;
            }
            bool wanted = WantsPause();
            if (wanted == effectivePaused) return effectivePaused || Advance(now, stepDt, frame);
            effectivePaused = wanted;
            if (wanted)
            {
                hasRunPlayback = true;
                pausedAtDsp = now;
                planPos = Cursor(now);
                nextEdgeIndex = -1;
                SavePauseState(now);
                StopEverything();
                if (UseStandbyCap(Event))
                {
                    if (State == PLAYING && HasEligibleStandby(Event))
                    {
                        FmodInstance best = PickBestStandby(Event, true);
                        if (best != null) ActivateStandby(best);
                        DemoteToStandby();
                        return false;
                    }
                    if (State == STOPPING)
                        PromoteStandby(Event);
                }
                return true;
            }

            lastEnvDsp = now;
            if (!hasRunPlayback || soughtWhilePaused)
            {
                bool fresh = !hasRunPlayback;
                hasRunPlayback = true;
                soughtWhilePaused = false;
                if (fresh)
                {
                    startDsp = now;
                    attackElapsed = 0f;
                }
                ResetTimeline(now, planPos, true);
                return Advance(now, stepDt, frame);
            }

            ShiftPausedPlacementTimers(now);
            // Advance once on resume. Restart would run a nested Update that can finish an
            // expired fade, leaving the outer update to schedule voices on a stopped instance.
            ResetTimeline(now, planPos, false);
            resuming = true;
            try { return Advance(now, stepDt, frame); }
            finally
            {
                resuming = false;
                pausedAsyncVoices.Clear();
                if (pausedSelections != null) pausedSelections.Clear();
            }
        }

        static void SaveSelection(ref PlacementState state, FmodVoice voice)
        {
            state.Leaf = voice.LeafInstrument;
            state.LoopCount = voice.LoopCount;
            state.OriginOffset = voice.OriginOffset;
            state.LoopEndDsp = voice.LoopCount > 0 ? voice.EndDsp : 0;
            int clip = FmodRuntime.Data.instruments[voice.LeafInstrument].clip;
            state.Db = voice.Db + (clip >= 0 && FmodRuntime.Data.clips[clip].channels == 1 ? MonoCentreDb : 0f);
            state.Pitch = voice.Pitch;
            state.StartOffset = voice.StartOffset;
            state.Attack = voice.Attack;
            state.Trim = voice.Trim;
        }

        bool KeepStreamDecision(int placement, double now)
        {
            // A delayed stream belongs to the current turn once its trigger has
            // passed, even if only the previous turn's fading voice is audible.
            PlacementState state = placementState[placement];
            if (state.AttackStartDsp - state.StreamDelay <= now + 1e-6)
                return state.StreamDelay > 0 || state.StreamSkipped;
            if (!HasStreamOccurrences) return false;
            // Lookahead already replaced the current turn with a future one.
            for (int j = streamOccurrences.Count - 1; j >= 0; j--)
            {
                StreamOccurrence previous = streamOccurrences[j];
                if (previous.Placement != placement || previous.State.EndDsp <= now ||
                    previous.State.AttackStartDsp - previous.State.StreamDelay > now + 1e-6) continue;
                if (previous.State.StreamDelay <= 0 && !previous.State.StreamSkipped) return false;
                placementState[placement] = previous.State;
                placementState[placement].FadeInEnd = 0;
                return true;
            }
            return false;
        }

        void SavePauseState(double now)
        {
            pausedAsyncVoices.Clear();
            if (pausedSelections != null) pausedSelections.Clear();
            for (int i = 0; i < placementState.Length; i++)
            {
                // StopEverything() discards any outgoing crossfade partner on pause (and stolen crossfade voices
                // also rebuild as a single voice at planPos), so never carry a jump FadeInEnd across pause.
                placementState[i].FadeInEnd = 0;
                // Snapshot the voice that is actually audible at `now` (StartDsp <= now < EndDsp), NOT a future
                // lookahead occurrence (such as an upcoming loop-crossfade incoming voice) that already overwrote
                // placementState[i].
                FmodVoice liveVoice = null;
                for (int v = 0; v < voices.Count; v++)
                {
                    FmodVoice candidate = voices[v];
                    if (candidate.Placement != i || candidate.EndDsp <= now) continue;
                    if (candidate.StartDsp > now)
                    {
                        // Lookahead already consumed the sequence/RNG for these occurrences.
                        if (candidate.Sync && candidate.LeafInstrument >= 0)
                        {
                            var saved = new PausedSelection { Placement = i, Delay = candidate.StartDsp - now };
                            SaveSelection(ref saved.Choice, candidate);
                            if (pausedSelections == null) pausedSelections = new List<PausedSelection>();
                            pausedSelections.Add(saved);
                        }
                        continue;
                    }
                    if (liveVoice == null || (liveVoice.FadeOutEnd > 0 && candidate.FadeOutEnd <= 0))
                        liveVoice = candidate;
                }
                if (placementState[i].StreamSkipped && placementState[i].AttackStartDsp > now)
                {
                    // A skipped future occurrence has no voice to save above.
                    if (pausedSelections == null) pausedSelections = new List<PausedSelection>();
                    pausedSelections.Add(new PausedSelection { Placement = i,
                        Delay = placementState[i].AttackStartDsp - now, Choice = placementState[i] });
                }
                if (KeepStreamDecision(i, now)) continue;
                placementState[i].StreamSkipped = false;
                if (liveVoice != null)
                {
                    placementState[i].AttackStartDsp = liveVoice.AttackStartDsp;
                    if (liveVoice.LeafInstrument >= 0)
                        SaveSelection(ref placementState[i], liveVoice);
                }
                else if (!active[i] && !(placementState[i].EndDsp > now))
                {
                    placementState[i].Leaf = -1;
                    placementState[i].OriginOffset = 0;
                    placementState[i].AttackStartDsp = 0;
                    placementState[i].StreamDelay = 0;
                }
                else if (placementState[i].AttackStartDsp > now)
                {
                    // Placement state belonged to a future lookahead occurrence (e.g., upcoming loop crossfade
                    // while the outgoing voice was stolen): clear its future attack start too.
                    placementState[i].AttackStartDsp = 0;
                    placementState[i].StreamDelay = 0;
                }
            }
            if (fading) return;
            for (int i = 0; i < voices.Count; i++)
            {
                FmodVoice voice = voices[i];
                if (voice.Sync || voice.Source == null || voice.Source.loop || voice.FadeOutEnd > 0) continue;
                if (voice.Placement < 0 || voice.Placement >= Event.Data.placements.Length || voice.LeafInstrument < 0) continue;
                if (now >= voice.EndDsp || (now > voice.StartDsp + 0.1 && !voice.Source.isPlaying)) continue;
                double remainingDelay = voice.StartDsp > now ? voice.StartDsp - now : 0.0;
                double rateScale = voice.Ratio > 0f ? voice.Ratio : 1.0;
                double elapsed = voice.PlayOffset + (remainingDelay > 0.0 ? 0.0 : (now - voice.StartDsp) * Rate * rateScale);
                double attackElapsedSec = voice.Attack > 0f ? Math.Max(0.0, now - voice.AttackStartDsp) : 0.0;
                pausedAsyncVoices.Add(new PausedAsyncVoice
                {
                    Placement = voice.Placement,
                    LeafInstrument = voice.LeafInstrument,
                    Db = voice.Db,
                    Pitch = voice.Pitch,
                    StartOffset = voice.StartOffset,
                    Attack = voice.Attack,
                    Trim = voice.Trim,
                    ElapsedOffset = elapsed,
                    RemainingDelay = remainingDelay,
                    AttackElapsed = attackElapsedSec,
                });
            }
        }

        void ShiftPausedPlacementTimers(double now)
        {
            double pauseDelta = Math.Max(0.0, now - pausedAtDsp);
            for (int i = 0; i < placementState.Length; i++)
            {
                placementState[i].WasActiveBeforePause = active[i];
                if (!active[i])
                    spawnAt[i] = double.PositiveInfinity;
                else if (pauseDelta > 0.0 && !double.IsPositiveInfinity(spawnAt[i]))
                    spawnAt[i] += pauseDelta;
                if (pauseDelta > 0.0 && (placementState[i].Leaf >= 0 || placementState[i].StreamDelay > 0))
                {
                    placementState[i].AttackStartDsp += pauseDelta;
                    if (placementState[i].LoopEndDsp > 0) placementState[i].LoopEndDsp += pauseDelta;
                }
            }
        }

        void RestorePausedAsyncVoices(double now)
        {
            if (virtualVoices || fading || pausedAsyncVoices.Count == 0) return;
            FmodData data = FmodRuntime.Data;
            int voiceCap = InstanceVoiceCap();
            for (int i = 0; i < pausedAsyncVoices.Count; i++)
            {
                if (voiceCap > 0 && voices.Count >= voiceCap) break;
                PausedAsyncVoice saved = pausedAsyncVoices[i];
                if (saved.Placement < 0 || saved.Placement >= Event.Data.placements.Length) continue;
                if (saved.LeafInstrument < 0 || saved.LeafInstrument >= data.instruments.Length) continue;
                FmodPlacementData where = Event.Data.placements[saved.Placement];
                FmodInstrumentData leaf = data.instruments[saved.LeafInstrument];
                if (leaf.clip < 0) continue;
                AudioClip clip = FmodRuntime.Clip(leaf.clip);
                if (clip == null) continue;
                FmodClipData clipData = data.clips[leaf.clip];
                long frames = clipData.samples > 0 ? clipData.samples : clip.samples;
                int freq = clipData.rate > 0 ? clipData.rate : clip.frequency;
                long sample = (long)((saved.ElapsedOffset + saved.Trim) * freq / Rate);
                if (saved.StartOffset > 0f) sample += (long)(frames * Mathf.Clamp(saved.StartOffset, 0f, 100f) / 100f);
                if (sample >= frames - MinVoice * freq / Rate) continue;
                double dsp = now + saved.RemainingDelay;
                bool stream = clipData.stream;
                float requestGain, preAudible;
                bool fadingOut;
                VoiceRequestMetrics(saved.Placement, now, dsp, saved.Db, saved.Attack, dsp - saved.AttackElapsed, 0,
                                    out requestGain, out preAudible, out fadingOut);
                int tier = FmodRuntime.ComputeStealTier(IsMusic, IsEnvironment, IsPlayerFeedback, fadingOut);
                bool shedByBudget;
                FmodVoice voice = FmodRuntime.Allocate(stream, IsEnvironment, tier, requestGain, false, IsPlayerFeedback, voices.Count, !hasPlayedAnyVoice && voices.Count == 0, out shedByBudget, this);
                if (voice == null) continue;
                int createdTrackBus = -1;
                try
                {
                    int targetBus = 0;
                    int tdIdx = -1;
                    if (FmodRuntime.BusDspAvailable)
                    {
                        bool trackCreated = false;
                        int trackBus = where.trackDynamics >= 0 ? EnsureTrackBus(where.trackDynamics, out trackCreated) : 0;
                        if (trackCreated) createdTrackBus = where.trackDynamics;
                        if (trackBus > 0) { targetBus = trackBus; tdIdx = where.trackDynamics; }
                        else if (eventBusId > 0) targetBus = eventBusId;
                        else if (effectiveMixerBusId > 0) targetBus = effectiveMixerBusId;
                    }
                    voice.Owner = this;
                    voice.Placement = saved.Placement;
                    voice.Occurrence = placementState[saved.Placement].Epoch;
                    voice.LeafInstrument = saved.LeafInstrument;
                    voice.LoopCount = 0;
                    voice.OriginOffset = 0;
                    voice.Trim = saved.Trim;
                    voice.StartOffset = saved.StartOffset;
                    voice.TrackDynamics = tdIdx;
                    FmodRuntime.RouteVoice(voice, targetBus, targetBus > 0 ? FmodRuntime.VoiceHeadroom : 1f);
                    FmodRuntime.EqualizeVoice(voice, where.threeBandEq);
                    voice.Stream = stream;
                    voice.Sync = false;
                    voice.Loop = false;
                    voice.NeedPlayingPoll = true;
                    voice.Db = saved.Db;
                    voice.Pitch = saved.Pitch;
                    voice.Attack = saved.Attack;
                    voice.CachedDb = float.NaN;
                    voice.CachedPitchKey = float.NaN;
                    voice.AttackStartDsp = dsp - saved.AttackElapsed;
                    voice.PlayOffset = saved.ElapsedOffset;
                    voice.Ratio = 0f;
                    voice.Volume = -1f;
                    voice.Pan = 2f;
                    voice.StartDsp = dsp;
                    voice.EndDsp = double.MaxValue;
                    voice.FadeOutStart = voice.FadeOutEnd = 0;
                    voice.FadeInEnd = 0;
                    voice.Clip = leaf.clip;
                    AudioSource source = voice.Source;
                    source.clip = clip;
                    source.loop = false;
                    source.timeSamples = (int)sample;
                    Mix(voice, Cursor(dsp), dsp);
                    voice.InitialRatio = voice.Ratio;
                    if (dsp <= now + 0.005) source.Play();
                    else source.PlayScheduled(dsp);
                    voices.Add(voice);
                    hasPlayedAnyVoice = true;
                }
                catch
                {
                    if (createdTrackBus >= 0) RollbackTrackBus(createdTrackBus);
                    FmodRuntime.Free(voice);
                    throw;
                }
            }
        }

        bool HasTimelineCallbacks()
        {
            return Callback != null &&
                   (CallbackMask & (FmodNative.CB_TIMELINE_MARKER | FmodNative.CB_TIMELINE_BEAT)) != 0u;
        }

        void FireTimelineCallbacks(double prevPos, double curPos)
        {
            if (curPos <= prevPos || State == STOPPED) return;
            FmodEventData data = Event != null ? Event.Data : null;
            if (data == null) return;
            if ((CallbackMask & FmodNative.CB_TIMELINE_MARKER) != 0u && data.markers != null && data.markers.Length > 0)
            {
                FireMarkersInRange(data.markers, prevPos, curPos);
                if (State == STOPPED) return;
            }
            if ((CallbackMask & FmodNative.CB_TIMELINE_BEAT) != 0u)
                FireBeatsInRange(data.tempos, prevPos, curPos);
        }

        void FireMarkersInRange(FmodMarkerData[] markers, double prevPos, double curPos)
        {
            // Fire in ascending timeline position order without heap allocation.
            int count = markers.Length;
            double floorPos = prevPos;
            int fired = 0;
            while (fired < count)
            {
                double nextPos = double.MaxValue;
                for (int i = 0; i < count; i++)
                {
                    FmodMarkerData m = markers[i];
                    if (m.region) continue;
                    double mp = m.position;
                    if (mp > floorPos && mp <= curPos && mp < nextPos) nextPos = mp;
                }
                if (nextPos == double.MaxValue) break;
                for (int i = 0; i < count; i++)
                {
                    FmodMarkerData m = markers[i];
                    if (m.region || m.position != nextPos) continue;
                    FmodNative.FireMarkerCallback(this, m.name, m.position / 48);
                    fired++;
                    if (State == STOPPED) return;
                }
                floorPos = nextPos;
            }
        }

        void FireBeatsInRange(FmodTempoData[] tempos, double prevPos, double curPos)
        {
            const int MaxBeatsPerTick = 64;
            int fired = 0;
            int barBase = 0;
            int count = tempos != null ? tempos.Length : 0;

            // Find earliest tempo position; if none at 0, start with FMOD's implicit 120 BPM 4/4 from 0.
            double firstTempoPos = double.MaxValue;
            for (int i = 0; i < count; i++)
                if (tempos[i].position < firstTempoPos) firstTempoPos = tempos[i].position;

            if (firstTempoPos > 0.0)
            {
                if (!FireBeatsInRegion(0.0, firstTempoPos, 120f, 4, 4, prevPos, curPos, ref barBase, ref fired, MaxBeatsPerTick))
                    return;
            }

            if (count == 0) return;
            double cursorPos = -1.0;
            for (int step = 0; step < count; step++)
            {
                int curIdx = -1;
                double curStart = double.MaxValue;
                for (int i = 0; i < count; i++)
                {
                    double tp = tempos[i].position;
                    if (tp > cursorPos && tp < curStart)
                    {
                        curStart = tp;
                        curIdx = i;
                    }
                }
                if (curIdx < 0) break;
                // If multiple tempo markers share the exact same position, use the last one.
                for (int i = curIdx + 1; i < count; i++)
                    if (tempos[i].position == curStart) curIdx = i;

                double nextStart = double.MaxValue;
                for (int i = 0; i < count; i++)
                {
                    double tp = tempos[i].position;
                    if (tp > curStart && tp < nextStart) nextStart = tp;
                }
                FmodTempoData td = tempos[curIdx];
                float bpm = td.bpm > 0f ? td.bpm : 120f;
                int upper = td.upper > 0 ? td.upper : 4;
                int lower = td.lower > 0 ? td.lower : 4;
                if (!FireBeatsInRegion(curStart, nextStart, bpm, upper, lower, prevPos, curPos, ref barBase, ref fired, MaxBeatsPerTick))
                    return;
                cursorPos = curStart;
            }
        }

        bool FireBeatsInRegion(
            double rStart, double rEnd, float bpm, int upper, int lower,
            double prevPos, double curPos, ref int barBase, ref int fired, int maxBeats)
        {
            double beatSamples = (60.0 / Math.Max(1f, bpm)) * (4.0 / Math.Max(1, lower)) * Rate;
            if (beatSamples <= 0.0) return true;
            if (curPos >= rStart && prevPos < rEnd)
            {
                int k;
                if (prevPos < rStart) k = 0;
                else
                {
                    k = (int)Math.Floor((prevPos - rStart) / beatSamples) + 1;
                    while (k > 0 && rStart + (k - 1) * beatSamples > prevPos + 1e-6) k--;
                    while (rStart + k * beatSamples <= prevPos + 1e-6) k++;
                }
                while (true)
                {
                    double beatPos = rStart + k * beatSamples;
                    if (beatPos > curPos + 1e-6 || beatPos >= rEnd - 1e-6) break;
                    int bar = barBase + 1 + (k / upper);
                    int beat = 1 + (k % upper);
                    FmodNative.FireBeatCallback(this, bar, beat, (int)(beatPos / 48.0), bpm, upper, lower);
                    fired++;
                    if (State == STOPPED || fired >= maxBeats) return false;
                    k++;
                }
            }
            if (rEnd < double.MaxValue && rEnd > rStart)
            {
                double barSamples = beatSamples * upper;
                barBase += (int)Math.Ceiling((rEnd - rStart) / barSamples - 1e-6);
            }
            return true;
        }

        bool Advance(double now, float dt, int frame)
        {
            if (dt > 0f) LastTickFrame = frame;
            if (!DrainElapsedSegments(now)) return false;
            float prevGain = gain, prevAudible = audibleGain, prevPan = pan;
            int prevBusId = effectiveMixerBusId;
            ComputeGain(now);
            if (children.Count > 0 && (Math.Abs(gain - prevGain) > 1e-5f ||
                Math.Abs(audibleGain - prevAudible) > 1e-5f || Math.Abs(pan - prevPan) > 1e-5f ||
                effectiveMixerBusId != prevBusId))
                MarkChildrenDirty();
            if (fading && now >= fadeEnd)
            {
                Finish();
                return false;
            }
            if (stopping)
            {
                stoppingFor += dt;
                if (stoppingFor > StoppingLimit)
                {
                    Finish();
                    return false;
                }
            }
            ReapEndedVoices(now);
            if (streamOccurrences != null)
                for (int i = streamOccurrences.Count - 1; i >= 0; i--)
                    if (streamOccurrences[i].State.EndDsp <= now) streamOccurrences.RemoveAt(i);
            bool audible = audibleGain > 0.0005f || TappedBusAudible();
            if (audible)
            {
                everAudible = true;
                inaudibleSinceDsp = -1.0;
            }
            silentFor = audible ? 0f : silentFor + dt;
            // For a 3D source with live voices that only crossed maxDistance (not muted via Volume/Bus),
            // require silentFor > 0.25s before freeing its voices so 1-frame boundary jitter does not thrash streams.
            bool spatialRolloffOnly = Event.Data.is3D && voices.Count > 0 && Volume > 0f &&
                                      (Event.Bus == null || Event.Bus.Gain > 0f);
            bool allowImmediateVirt = audibleGain == 0f && !spatialRolloffOnly;
            if (!audible && !virtualVoices && (allowImmediateVirt || silentFor > 0.25f))
            {
                virtualVoices = true;
                needsRevive = false;
                for (int i = voices.Count - 1; i >= 0; i--) FmodRuntime.Free(voices[i]);
                voices.Clear();
                if (State == PLAYING && UseStandbyCap(Event) && HasEligibleStandby(Event) &&
                    (!everAudible || now - Event.LastAudibilitySwapDsp >= FmodRuntime.StandbyAudibilityHysteresis))
                {
                    FmodInstance best = PickBestStandby(Event, true);
                    if (best != null) ActivateStandby(best);
                    DemoteToStandby();
                    Event.LastAudibilitySwapDsp = now;
                    return false;
                }
            }
            else if (audible && virtualVoices)
            {
                virtualVoices = false;
                if (!fading)
                {
                    needsRevive = true;
                    if (CanRevive(now, frame)) Revive(now);
                }
            }
            else if (audible && !virtualVoices && !fading && needsRevive && CanRevive(now, frame))
            {
                Revive(now);
            }
            if (!fading)
            {
                Plan(now, now + (Event.Streams ? FmodRuntime.StreamLookahead : FmodRuntime.Lookahead));
                if (Event.HasSheets) Sheets(now);
                if (Event.HasScatter) Scatter(now);
                if (resuming && pausedAsyncVoices.Count > 0) RestorePausedAsyncVoices(now);
            }
            if (!DrainElapsedSegments(now)) return false;
            double cursor = Cursor(now);
            if (hasCallbackPos && cursor > lastCallbackPos)
            {
                double prevPos = lastCallbackPos;
                lastCallbackPos = cursor;
                if (HasTimelineCallbacks())
                {
                    FireTimelineCallbacks(prevPos, cursor);
                    if (State == STOPPED) return false;
                }
            }
            if (activeSnapshotCount > 0) UpdateSnapshots(cursor, now);
            for (int i = voices.Count - 1; i >= 0; i--)
            {
                FmodVoice voice = voices[i];
                bool checkPlaying = false;
                if (now > voice.StartDsp + 0.1)
                {
                    if (voice.NeedPlayingPoll)
                    {
                        checkPlaying = true;
                    }
                    else if (now >= voice.NextPlayingCheckDsp)
                    {
                        voice.NextPlayingCheckDsp = now + FmodRuntime.PlayingHealthCheckInterval;
                        checkPlaying = true;
                    }
                }
                if (now >= voice.EndDsp || (checkPlaying && !voice.Source.isPlaying))
                {
                    voices.RemoveAt(i);
                    FmodRuntime.Free(voice);
                    continue;
                }
                double mixDsp = now >= voice.StartDsp ? now : voice.StartDsp;
                double mixCursor = now >= voice.StartDsp ? cursor : Cursor(mixDsp);
                Mix(voice, mixCursor, mixDsp);
            }
            if (timelineDone && cursor >= Event.Data.length && voices.Count == 0 && LiveChildren() == 0 &&
                !(Event.HasSheets && LoopingSheetActive(now)))
            {
                Finish();
                return false;
            }
            return true;
        }

        void ComputeGain(double now)
        {
            FmodEventData data = Event.Data;
            routedBus = Parent != null ? Parent.routedBus : Event.Bus;
            float g = Event.Gain * Volume * randomGain;
            float parentEnvelope = 1f;
            float parentFadeOut = 1f;
            float busGain = 1f;
            float belowBusGain = 1f;
            pan = 0f;
            effectiveMixerBusId = 0;
            float ownEnv = 1f;
            float ownFadeOut = 1f;
            if (now > lastEnvDsp)
            {
                attackElapsed += Mathf.Min((float)(now - lastEnvDsp), 0.05f);
                lastEnvDsp = now;
            }
            if (data.attack > 0f) ownEnv *= Mathf.Clamp01(attackElapsed / data.attack);
            if (fading)
            {
                ownFadeOut = Mathf.Clamp01((float)((fadeEnd - now) / Math.Max(1e-4, fadeEnd - fadeStart)));
                ownEnv *= ownFadeOut;
            }
            if (Parent != null)
            {
                double evalAt = Math.Max(now, startDsp);
                float placeGain = ParentPlacement >= 0 ? Parent.PlacementGain(ParentPlacement, evalAt) : 1f;
                float ownLocal = g * placeGain;
                g = ownLocal * Parent.ChildAudibleGain;
                parentEnvelope = Parent.ChildEnvelopeAt(evalAt);
                parentFadeOut = Parent.ChildFadeOutAt(evalAt);
                pan = Parent.ChildPan;
                effectiveMixerBusId = Parent.ChildBusId;
                busGain = Parent.ChildBusGain;
                float parentRouted = Parent.ChildRoutedGainAt(evalAt);
                routedLocalGainBase = ownLocal * parentRouted;
                localGain = routedLocalGainBase * ownEnv;
                routedLocalGain = localGain;
            }
            else
            {
                if (Event.Bus != null)
                {
                    busGain = Event.Bus.Gain;
                    if (FmodRuntime.BusDspAvailable && Event.Bus.EffectiveMixerBus != null)
                    {
                        effectiveMixerBusId = Event.Bus.EffectiveMixerBus.MixerBusId;
                        belowBusGain = Event.Bus.GainBelowNativeBus;
                    }
                }
                if (data.is3D)
                {
                    float min = MinDistance >= 0 ? MinDistance : data.minDistance;
                    float max = MaxDistance >= 0 ? MaxDistance : data.maxDistance;
                    if (spatialValid && FmodRuntime.ListenerSet &&
                        spatialListenerPos.x == FmodRuntime.ListenerPosition.x &&
                        spatialListenerPos.y == FmodRuntime.ListenerPosition.y &&
                        spatialListenerPos.z == FmodRuntime.ListenerPosition.z &&
                        spatialPos.x == Position.x && spatialPos.y == Position.y && spatialPos.z == Position.z &&
                        spatialMin == min && spatialMax == max)
                    {
                        g *= spatialGain;
                        pan = spatialPan;
                        distance = spatialDist;
                    }
                    else
                    {
                        float sg = FmodRuntime.Spatialize(min, max, data.rolloff, Position, out pan, out distance);
                        g *= sg;
                        if (FmodRuntime.ListenerSet)
                        {
                            spatialValid = true;
                            spatialListenerPos = FmodRuntime.ListenerPosition;
                            spatialPos = Position;
                            spatialMin = min;
                            spatialMax = max;
                            spatialGain = sg;
                            spatialPan = pan;
                            spatialDist = distance;
                        }
                        else
                        {
                            spatialValid = false;
                        }
                    }
                }
                else if (Event.HasDistanceParam) distance = DistanceTo();
                else distance = 0f;
                routedLocalGainBase = g * belowBusGain;
                localGain = g * ownEnv;
                routedLocalGain = routedLocalGainBase * ownEnv;
                g *= busGain;
            }
            effectiveBusGain = busGain;
            effectiveBelowBusGain = belowBusGain;
            if (Event.HasDistanceParam)
            {
                for (int s = 0; s < data.parameters.Length; s++)
                {
                    FmodParameterData p = FmodRuntime.Data.parameters[data.parameters[s]];
                    if (p.distance) parameters[s] = Mathf.Clamp(distance, p.minimum, p.maximum);
                }
            }
            audibleGain = g;
            float baseCompare = g * parentFadeOut * ownFadeOut;
            float tappedCompare = routedLocalGainBase * ownFadeOut;
            compareGain = TappedBusAudible() && tappedCompare > baseCompare ? tappedCompare : baseCompare;
            gain = g * parentEnvelope * ownEnv;
            SyncDynamicBuses();
            SyncVoiceRoutes();
        }

        bool TappedBusAudible()
        {
            if (effectiveMixerBusId <= 0 || routedLocalGainBase <= MinAudibleGain) return false;
            FmodInstance root = this;
            while (root.Parent != null) root = root.Parent;
            FmodBus b = root.Event != null ? root.Event.Bus : null;
            while (b != null)
            {
                if (b.InputTapRefCount > 0 || b.ActiveSidechainTap == 1) return true;
                if (b.OwnGain <= 0f) return false;
                if (b.ActiveSidechainTap == 2) return true;
                if (b.TapRefCount > 0 && (b.Parent == null || b.Parent.GainBelowNativeBus > 0f))
                    return true;
                b = b.Parent;
            }
            return false;
        }

        int VoiceTargetBus(FmodVoice voice)
        {
            if (!FmodRuntime.BusDspAvailable) return 0;
            if (voice.TrackDynamics >= 0 && trackBusIds != null &&
                voice.TrackDynamics < trackBusIds.Length && trackBusIds[voice.TrackDynamics] > 0)
                return trackBusIds[voice.TrackDynamics];
            if (eventBusId > 0) return eventBusId;
            return effectiveMixerBusId > 0 ? effectiveMixerBusId : 0;
        }

        void SyncVoiceRoutes()
        {
            if (!FmodRuntime.BusDspAvailable || voices.Count == 0) return;
            for (int i = 0; i < voices.Count; i++)
            {
                FmodVoice voice = voices[i];
                int targetBus = VoiceTargetBus(voice);
                FmodRuntime.RouteVoice(voice, targetBus, targetBus > 0 ? FmodRuntime.VoiceHeadroom : 1f);
            }
        }

        void SyncDynamicBuses()
        {
            if (!FmodRuntime.BusDspAvailable) return;
            if (Event.HasActiveDynamics || (Event.HasSends && FmodRuntime.EventSends))
            {
                float pre = localGain;
                float post = effectiveMixerBusId > 0
                    ? effectiveBelowBusGain
                    : (FmodRuntime.VoiceHeadroom > 0f ? effectiveBusGain / FmodRuntime.VoiceHeadroom : 0f);
                if (eventBusId <= 0)
                {
                    if (!eventBusTried && voices.Count == 0)
                    {
                        int id = FmodRuntime.AcquireDynamicBus(effectiveMixerBusId, pre, post, Event.Data.dynamics);
                        if (id > 0)
                        {
                            bool sendsOk;
                            try
                            {
                                sendsOk = FmodRuntime.ApplyInstanceSends(id, Event.Data.sends);
                            }
                            catch
                            {
                                try { FmodRuntime.ReleaseDynamicBus(id); } catch { }
                                throw;
                            }
                            if (!sendsOk)
                            {
                                FmodRuntime.ReleaseDynamicBus(id);
                                return;
                            }
                        }
                        eventBusId = id;
                        eventBusTried = true;
                        lastEventBusParent = effectiveMixerBusId;
                        lastEventBusGain = pre;
                        lastEventBusPost = post;
                    }
                }
                else if (effectiveMixerBusId != lastEventBusParent ||
                         Math.Abs(pre - lastEventBusGain) > 1e-4f || Math.Abs(post - lastEventBusPost) > 1e-4f)
                {
                    FmodRuntime.UpdateDynamicBus(eventBusId, effectiveMixerBusId, pre, post);
                    lastEventBusParent = effectiveMixerBusId;
                    lastEventBusGain = pre;
                    lastEventBusPost = post;
                }
            }
            if (trackBusIds != null)
            {
                int tParent = eventBusId > 0 ? eventBusId : effectiveMixerBusId;
                float tPost = eventBusId > 0
                    ? 1f
                    : (effectiveMixerBusId > 0
                        ? routedLocalGain
                        : (FmodRuntime.VoiceHeadroom > 0f ? gain / FmodRuntime.VoiceHeadroom : 0f));
                for (int i = 0; i < trackBusIds.Length; i++)
                {
                    if (trackBusIds[i] <= 0) continue;
                    if (lastTrackBusParent[i] != tParent || Math.Abs(tPost - lastTrackBusPost[i]) > 1e-4f)
                    {
                        FmodRuntime.UpdateDynamicBus(trackBusIds[i], tParent, 1f, tPost);
                        lastTrackBusParent[i] = tParent;
                        lastTrackBusPost[i] = tPost;
                    }
                }
            }
        }

        int EnsureTrackBus(int tdIdx, out bool created)
        {
            created = false;
            if (!FmodRuntime.BusDspAvailable) return 0;
            FmodTrackDynamicsData[] tds = Event.Data.trackDynamics;
            if (tds == null || tdIdx < 0 || tdIdx >= tds.Length) return 0;
            if (!FmodRuntime.HasActiveDynamics(tds[tdIdx].dynamics) &&
                !(FmodRuntime.EventSends && tds[tdIdx].sends != null && tds[tdIdx].sends.Length > 0))
                return 0;
            if (trackBusIds == null || trackBusIds.Length != tds.Length)
            {
                trackBusIds = new int[tds.Length];
                lastTrackBusParent = new int[tds.Length];
                lastTrackBusPost = new float[tds.Length];
                for (int i = 0; i < lastTrackBusPost.Length; i++)
                {
                    lastTrackBusParent[i] = -1;
                    lastTrackBusPost[i] = -1f;
                }
            }
            if (trackBusIds[tdIdx] <= 0)
            {
                int tParent = eventBusId > 0 ? eventBusId : effectiveMixerBusId;
                float tPost = eventBusId > 0
                    ? 1f
                    : (effectiveMixerBusId > 0
                        ? routedLocalGain
                        : (FmodRuntime.VoiceHeadroom > 0f ? gain / FmodRuntime.VoiceHeadroom : 0f));
                int id = FmodRuntime.AcquireDynamicBus(tParent, 1f, tPost, tds[tdIdx].dynamics);
                if (id > 0)
                {
                    bool sendsOk;
                    try
                    {
                        sendsOk = FmodRuntime.ApplyInstanceSends(id, tds[tdIdx].sends);
                    }
                    catch
                    {
                        try { FmodRuntime.ReleaseDynamicBus(id); } catch { }
                        throw;
                    }
                    if (!sendsOk)
                    {
                        FmodRuntime.ReleaseDynamicBus(id);
                        return 0;
                    }
                }
                trackBusIds[tdIdx] = id;
                lastTrackBusParent[tdIdx] = tParent;
                lastTrackBusPost[tdIdx] = tPost;
                created = id > 0;
            }
            return trackBusIds[tdIdx];
        }

        void RollbackTrackBus(int tdIdx)
        {
            if (trackBusIds == null || tdIdx < 0 || tdIdx >= trackBusIds.Length) return;
            int id = trackBusIds[tdIdx];
            trackBusIds[tdIdx] = 0;
            if (lastTrackBusPost != null && tdIdx < lastTrackBusPost.Length) lastTrackBusPost[tdIdx] = -1f;
            if (lastTrackBusParent != null && tdIdx < lastTrackBusParent.Length) lastTrackBusParent[tdIdx] = -1;
            if (id > 0)
            {
                try { FmodRuntime.ReleaseDynamicBus(id); } catch { }
            }
        }

        float DistanceTo()
        {
            if (!FmodRuntime.ListenerSet) return 0f;
            Vector3 offset = Position - FmodRuntime.ListenerPosition;
            offset.z = 0f;
            return offset.magnitude;
        }

        bool LoopingSheetActive(double now)
        {
            FmodPlacementData[] placements = Event.Data.placements;
            for (int i = 0; i < placements.Length; i++)
            {
                if (!placements[i].sheet || !active[i] || !placementState[i].Triggered) continue;
                if (placementState[i].Leaf < 0)
                {
                    if (Instrument(i).loopCount < 0) return true;
                    continue;
                }
                // A finite loop may be virtual until its original deadline, never beyond it.
                if (placementState[i].LoopCount < 0 || placementState[i].LoopEndDsp > now) return true;
            }
            return false;
        }

        internal float PlacementGain(int placement, double now)
        {
            FmodEventData data = Event.Data;
            if (placement < 0 || placement >= data.placements.Length) return 1f;
            FmodPlacementData where = data.placements[placement];
            float db = where.volume;
            float fade = 1f;
            int[] automation = where.automation;
            double cursor = Cursor(now);
            for (int i = 0; i < automation.Length; i++)
            {
                FmodAutomationData curve = data.automation[automation[i]];
                if (curve.property == 3) continue;
                float x = curve.parameter < 0 ? (float)cursor : Parameter(curve.parameter);
                float y = Evaluate(curve, x);
                if (curve.property == 0) db += y;
                else if (curve.property != 1) fade *= Mathf.Clamp01(y);
            }
            return fade * FmodRuntime.Decibels(db);
        }

        internal void ApplyVoicePriority(FmodVoice voice, bool voiceFadingOut)
        {
            int tier = FmodRuntime.ComputeStealTier(IsMusic, IsEnvironment, IsPlayerFeedback, voiceFadingOut);
            voice.StealTier = tier;
            int sourcePriority = FmodRuntime.ComputeSourcePriority(tier);
            if (voice.SourcePriority != sourcePriority)
            {
                voice.SourcePriority = sourcePriority;
                if (!object.ReferenceEquals(voice.Source, null)) voice.Source.priority = sourcePriority;
            }
        }

        void RefreshVoicePriorities(double now)
        {
            for (int i = 0; i < voices.Count; i++)
            {
                FmodVoice voice = voices[i];
                bool voiceFadingOut = IsFadingOut || (voice.FadeOutEnd > 0 && now >= voice.FadeOutStart);
                ApplyVoicePriority(voice, voiceFadingOut);
            }
            for (int c = 0; c < children.Count; c++)
                if (ChildAlive(c)) children[c].RefreshVoicePriorities(now);
        }

        float FilterCutoff(FmodFilterData filter, double cursor)
        {
            if (filter == null) return 0f;
            int index = filter.automation;
            if (index < 0 || index >= Event.Data.automation.Length) return filter.cutoff;
            FmodAutomationData curve = Event.Data.automation[index];
            if (curve.x.Length == 0 || curve.y.Length != curve.x.Length) return filter.cutoff;
            return Evaluate(curve, curve.parameter < 0 ? (float)cursor : Parameter(curve.parameter));
        }

        void Mix(FmodVoice voice, double cursor, double now)
        {
            FmodEventData data = Event.Data;
            FmodPlacementData placement = data.placements[voice.Placement];
            FmodFilters filters = routedBus != null ? routedBus.Filters : new FmodFilters();
            if (data.lowPass != null) filters.IncludeLow(FilterCutoff(data.lowPass, cursor), data.lowPass.resonance);
            if (data.highPass != null) filters.IncludeHigh(FilterCutoff(data.highPass, cursor), data.highPass.resonance);
            if (filters.LowHz > 0f || filters.HighHz > 0f || voice.LowHz > 0f || voice.HighHz > 0f)
                FmodRuntime.FilterVoice(voice, filters.LowHz, filters.LowHz > 0f ? filters.LowQ : 1f,
                    filters.HighHz, filters.HighHz > 0f ? filters.HighQ : 1f);
            float db = voice.Db, semitones = voice.Pitch, fadeInAuto = 1f, fadeOutAuto = 1f;
            int[] automation = placement.automation;
            for (int i = 0; i < automation.Length; i++)
            {
                FmodAutomationData curve = data.automation[automation[i]];
                if (curve.property == 3) continue;
                float x = curve.parameter < 0 ? (float)cursor : Parameter(curve.parameter);
                float y = Evaluate(curve, x);
                if (curve.property == 0) db += y;
                else if (curve.property == 1) semitones += y;
                else
                {
                    float fy = Mathf.Clamp01(y);
                    if (IsFadeInCurve(curve)) fadeInAuto *= fy;
                    else fadeOutAuto *= fy;
                }
            }
            float fadeOut = 1f;
            if (voice.FadeOutEnd > 0 && now > voice.FadeOutStart)
                fadeOut = Mathf.Clamp01((float)((voice.FadeOutEnd - now) / Math.Max(1e-4, voice.FadeOutEnd - voice.FadeOutStart)));
            float envFade = fadeOutAuto * fadeOut;
            float fade = envFade * fadeInAuto;
            if (voice.Attack > 0f) fade *= Mathf.Clamp01((float)(now - voice.AttackStartDsp) / voice.Attack);
            if (voice.FadeInEnd > 0 && now < voice.FadeInEnd)
                fade *= Mathf.Clamp01((float)(1.0 - (voice.FadeInEnd - now) / Math.Max(1e-4, voice.FadeInEnd - voice.AttackStartDsp)));
            float baseGain;
            if (voice.BusId <= 0) baseGain = gain;
            else if ((voice.TrackDynamics >= 0 && trackBusIds != null && voice.TrackDynamics < trackBusIds.Length
                      && voice.BusId == trackBusIds[voice.TrackDynamics])
                     || (eventBusId > 0 && voice.BusId == eventBusId))
                baseGain = 1f;
            else baseGain = routedLocalGain;
            float linearDb;
            if (db == voice.CachedDb) linearDb = voice.CachedLinearDb;
            else
            {
                linearDb = FmodRuntime.Decibels(db);
                voice.CachedDb = db;
                voice.CachedLinearDb = linearDb;
            }
            float headroom = FmodRuntime.VoiceHeadroom;
            float scaledLinear = headroom == 1f ? linearDb : linearDb / headroom;
            float volume = Mathf.Min(1f, baseGain * fade * scaledLinear);
            voice.AudibleVolume = Mathf.Min(1f, gain * fade * scaledLinear);
            voice.CompareVolume = compareGain * envFade * scaledLinear;
            bool voiceFadingOut = IsFadingOut || (voice.FadeOutEnd > 0 && (now >= voice.FadeOutStart || AudioSettings.dspTime >= voice.FadeOutStart));
            ApplyVoicePriority(voice, voiceFadingOut);
            float volEps = headroom == 1f ? 0.002f : 0.002f / headroom;
            if (Math.Abs(volume - voice.Volume) > volEps) voice.Source.volume = voice.Volume = volume;
            if (Math.Abs(pan - voice.Pan) > 0.01f) voice.Source.panStereo = voice.Pan = pan;
            float pitchKey = semitones + randomPitch + data.pitch;
            float pitchFactor;
            if (pitchKey == voice.CachedPitchKey) pitchFactor = voice.CachedPitchFactor;
            else
            {
                pitchFactor = pitchKey == 0f ? 1f : Mathf.Pow(2f, pitchKey / 12f);
                voice.CachedPitchKey = pitchKey;
                voice.CachedPitchFactor = pitchFactor;
            }
            float ratio = pitchFactor * Pitch;
            if (Math.Abs(ratio - voice.Ratio) > 0.001f)
            {
                voice.Source.pitch = voice.Ratio = ratio;
                if (!voice.Loop && voice.InitialRatio > 0f && ratio > voice.InitialRatio + 0.001f)
                    voice.NeedPlayingPoll = true;
            }
        }

        internal static float Evaluate(FmodAutomationData curve, float x)
        {
            return Evaluate(curve.x, curve.y, curve.step, x);
        }

        static float Evaluate(float[] xs, float[] ys, bool[] step, float x)
        {
            int len = xs.Length;
            if (len == 0) return 0f;
            if (x <= xs[0]) return ys[0];
            int last = len - 1;
            if (x > xs[last]) return ys[last];
            if (len == 2 && (step == null || step.Length == 0))
                return ys[0] + (ys[1] - ys[0]) * (x - xs[0]) / Math.Max(1e-6f, xs[1] - xs[0]);
            for (int i = 1; i < len; i++)
            {
                if (x > xs[i]) continue;
                // A step holds the preceding value only until the next knot.
                if (x == xs[i]) return ys[i];
                if (step != null && i - 1 < step.Length && step[i - 1]) return ys[i - 1];
                return ys[i - 1] + (ys[i] - ys[i - 1]) * (x - xs[i - 1]) / Math.Max(1e-6f, xs[i] - xs[i - 1]);
            }
            return ys[last];
        }

        // ------------------------------------------------------------ timeline

        void Plan(double now, double horizon)
        {
            FmodEventData data = Event.Data;
            for (int guard = 0; guard < 8 && planDsp < horizon && !timelineDone; guard++)
            {
                // While a return is queued, use the same lead on the destination
                // timeline. A stop may take an exit just after the return.
                if (segments > 1 && lastSegmentIsStreamReturn && !stopping)
                {
                    horizon = Math.Min(horizon, now + StreamReturnLead);
                    if (planDsp >= horizon) return;
                }
                double windowEnd = planPos + (horizon - planDsp) * Rate;
                double playedThrough = planPos + (now - planDsp) * Rate;
                double jumpAt = double.MaxValue;
                int jump = -1;
                for (int t = 0; t < data.transitions.Length; t++)
                {
                    FmodTransitionData transition = data.transitions[t];
                    if (transition.start == transition.end)
                    {
                        double at = transition.start;
                        bool crossed = includeStart ? at >= planPos : at > planPos;
                        if (!crossed || at > windowEnd || at >= jumpAt) continue;
                        // A stop-only point may win over a later unconditional return
                        // at the same tick if Stop(false) arrives inside lookahead.
                        if (PendingReleaseDecision(transition, at, playedThrough) ||
                            (TransitionConditionsHold(transition) && TransitionChanceHolds(transition)))
                        {
                            jumpAt = at;
                            jump = t;
                        }
                        continue;
                    }
                    if (!TransitionConditionsHold(transition)) continue;
                    if (transition.quantization == 0)
                    {
                        double at = Math.Max(planPos, transition.start);
                        if (at >= transition.end || at > windowEnd || at >= jumpAt) continue;
                        if (PendingReleaseDecision(transition, at, playedThrough) || TransitionChanceHolds(transition))
                        {
                            jumpAt = at;
                            jump = t;
                        }
                        continue;
                    }
                    bool atInclusive = transition.start > planPos || includeStart;
                    double qPos = Math.Max(planPos, transition.start);
                    double qAt = Quantize(qPos, transition, atInclusive);
                    while (qAt < transition.end && qAt <= windowEnd && qAt < jumpAt)
                    {
                        if (PendingReleaseDecision(transition, qAt, playedThrough) || TransitionChanceHolds(transition))
                        {
                            jumpAt = qAt;
                            jump = t;
                            break;
                        }
                        qAt = Quantize(qAt, transition, false);
                    }
                }
                // A release can still change the selected branch inside lookahead.
                // Plan through the preceding tick, preserving active voices, and
                // re-evaluate the boundary before scheduling either branch.
                if (jump >= 0 && PendingReleaseDecision(data.transitions[jump], jumpAt, playedThrough))
                {
                    windowEnd = Math.Ceiling(jumpAt) - 1;
                    if (windowEnd <= planPos) return;
                    horizon = planDsp + (windowEnd - planPos) / Rate;
                    jump = -1;
                }
                double until = jump >= 0 ? jumpAt : windowEnd;
                jumpTo = jump >= 0 ? data.transitions[jump].destination : -1;
                if (landed)
                {
                    if (Event.HasTimelinePlacements) Placements(planPos, until);
                    nextEdgeIndex = -1;
                }
                else if (Event.HasTimelinePlacements)
                {
                    double[] edges = Event.TimelineEdges;
                    if (edges == null)
                    {
                        Placements(planPos, until);
                    }
                    else
                    {
                        if (nextEdgeIndex < 0) nextEdgeIndex = FindFirstEdgeAfter(edges, planPos);
                        if (nextEdgeIndex < edges.Length && edges[nextEdgeIndex] <= until)
                        {
                            Placements(planPos, until);
                            while (nextEdgeIndex < edges.Length && edges[nextEdgeIndex] <= until) nextEdgeIndex++;
                        }
                    }
                }
                jumpTo = -1;
                includeStart = false;
                landed = false;
                if (jump < 0)
                {
                    planPos = windowEnd;
                    planDsp = horizon;
                    if (planPos > data.length) timelineDone = true;
                    break;
                }
                FmodTransitionData taken = data.transitions[jump];
                double jumpDsp = planDsp + (jumpAt - planPos) / Rate;
                double destination = taken.destination;
                double fadeOut = taken.fadeOut / Rate;
                bool streamReturn = IsStreamReturn(taken);
                if (streamReturn || lastSegmentIsStreamReturn || HasStreamOccurrences)
                    RememberStreamOccurrences(now, jumpDsp, fadeOut);
                lastSegmentIsStreamReturn = streamReturn;
                for (int i = 0; i < data.placements.Length; i++)
                {
                    if (!active[i]) continue;
                    FmodPlacementData p = data.placements[i];
                    bool inside = destination >= p.start && destination < p.start + (double)p.length;
                    if (p.sheet) continue;
                    FmodInstrumentData instrument = Instrument(i);
                    if (instrument.kind == 3)
                    {
                        if (inside)
                        {
                            if (!p.async) SeekChildren(i, jumpDsp, destination - p.start);
                        }
                        else EndPlacement(i, jumpDsp, fadeOut);
                        continue;
                    }
                    if (p.async || instrument.kind >= 2)
                    {
                        if (!inside) EndPlacement(i, jumpDsp, fadeOut);
                        continue;
                    }
                    if (LoopsOver(i, jumpAt, destination)) continue;
                    EndPlacement(i, jumpDsp, fadeOut);
                }
                planPos = destination;
                planDsp = jumpDsp;
                nextEdgeIndex = -1;
                landed = true;
                if (segments == segmentDsp.Length) segments--;
                segmentDsp[segments] = jumpDsp;
                segmentPos[segments] = destination;
                segments++;
                jumpFadeIn = taken.fadeIn;
                if (Event.HasTimelinePlacements) Placements(planPos, planPos);
                jumpFadeIn = 0;
                landed = false;
            }
        }

        static int FindFirstEdgeAfter(double[] edges, double pos)
        {
            int lo = 0, hi = edges.Length;
            while (lo < hi)
            {
                int mid = (lo + hi) >> 1;
                if (edges[mid] <= pos) lo = mid + 1;
                else hi = mid;
            }
            return lo;
        }

        bool TransitionConditionsHold(FmodTransitionData transition)
        {
            if (transition.stopping && stopping == transition.invertStopping) return false;
            return Holds(transition.parameters, transition.minimum, transition.maximum, transition.invert,
                         transition.exclusiveMaximum);
        }

        bool PlacementConditionsHold(FmodPlacementData p)
        {
            if (p.stopping && stopping == p.invertStopping) return false;
            return Holds(p.parameters, p.minimum, p.maximum, p.invert, p.exclusiveMaximum);
        }

        // Studio 2.01.09 committed streamed returns about 450 ms ahead across
        // 5 to 33 ms updates, with and without crossfades.
        const double StreamReturnLead = 0.45;

        bool HasStreamReturn()
        {
            if (!Event.Streams || !Event.HasStoppingTransition) return false;
            foreach (FmodTransitionData transition in Event.Data.transitions)
                if (IsStreamReturn(transition)) return true;
            return false;
        }

        bool IsStreamReturn(FmodTransitionData transition)
        {
            // Short returns can queue several turns at once. Constrained voices
            // may still be in use by the outgoing placement until the edge.
            if (!Event.Streams || !transition.stopping || !transition.invertStopping ||
                transition.start != transition.end ||
                transition.start - (double)transition.destination < FmodRuntime.StreamLookahead * Rate ||
                transition.chance < 100f || (transition.parameters != null && transition.parameters.Length != 0))
                return false;

            // Event.Streams includes unrelated clips and nested alternatives.
            // Only direct, synchronous streams can be rescheduled ahead of time
            // without ending children or removing snapshots before the jump.
            bool outgoing = false, incoming = false;
            foreach (FmodPlacementData placement in Event.Data.placements)
            {
                if (placement.async || placement.sheet || placement.stopping ||
                    (placement.parameters != null && placement.parameters.Length != 0)) return false;
                FmodInstrumentData instrument = FmodRuntime.Data.instruments[placement.instrument];
                if (instrument.kind != 0 || instrument.maxVoices > 0 || instrument.loopCount != 0 ||
                    (instrument.children != null && instrument.children.Length != 0) ||
                    instrument.clip < 0 || instrument.clip >= FmodRuntime.Data.clips.Length ||
                    !FmodRuntime.Data.clips[instrument.clip].stream) return false;
                double end = placement.start + (double)placement.length;
                outgoing |= placement.start < transition.start && transition.start <= end;
                incoming |= placement.start <= transition.destination && transition.destination < end;
            }
            return outgoing && incoming;
        }

        bool PendingReleaseDecision(FmodTransitionData transition, double at, double playedThrough)
        {
            if (!transition.stopping || stopping || transition.chance <= 0f) return false;
            if (IsStreamReturn(transition)) playedThrough += StreamReturnLead * Rate;
            return at > playedThrough + 1e-6;
        }

        static bool TransitionChanceHolds(FmodTransitionData transition)
        {
            return transition.chance >= 100f || FmodRuntime.Rng.NextDouble() * 100.0 < transition.chance;
        }

        bool LoopsOver(int placement, double at, double destination)
        {
            FmodPlacementData where = Event.Data.placements[placement];
            FmodInstrumentData instrument = Instrument(placement);
            if (instrument.loopCount == 0 || instrument.clip < 0 || instrument.pitchRandom > 0f) return false;
            if (destination < where.start || destination >= where.start + (double)where.length) return false;
            FmodClipData clip = FmodRuntime.Data.clips[instrument.clip];
            double turn = clip.samples * Rate / clip.rate / Math.Pow(2.0, (randomPitch + instrument.pitch + Event.Data.pitch) / 12.0);
            return Math.Abs(at - destination - turn) < 64;
        }

        double Quantize(double position, FmodTransitionData transition, bool inclusive)
        {
            if (transition.quantization == 0) return position;
            // FMOD Studio timelines have an implicit default tempo of 120 BPM 4/4 at position 0.
            double tempoPos = -1.0;
            float bpm = 120f;
            int upper = 4;
            int lower = 4;
            double nextTempo = double.MaxValue;
            FmodTempoData[] tempos = Event.Data.tempos;
            for (int i = 0; i < tempos.Length; i++)
            {
                double tp = tempos[i].position;
                if (tp <= position)
                {
                    if (tp >= tempoPos)
                    {
                        tempoPos = tp;
                        bpm = tempos[i].bpm;
                        upper = tempos[i].upper;
                        lower = tempos[i].lower;
                    }
                }
                else if (tp < nextTempo)
                {
                    nextTempo = tp;
                }
            }
            if (tempoPos < 0.0) tempoPos = 0.0;
            // FMOD Studio TRNB quantization units:
            //   1 = measures (bars): count * upper * (4 / lower) quarter notes
            //   2 = eighth-note subdivisions: count * (1/2) quarter note (3 = 1/16, 4 = 1/32, ...)
            double quarter = 60.0 / Math.Max(1f, bpm) * Rate;
            double count = Math.Max(1, transition.quantizationCount);
            double grid;
            if (transition.quantization == 1)
                grid = quarter * (4.0 / Math.Max(1, lower)) * Math.Max(1, upper) * count;
            else
                grid = quarter / (1 << Math.Min(transition.quantization - 1, 8)) * count;
            double n = Math.Ceiling((position - tempoPos) / grid - 1e-9);
            if (n < 0) n = 0;
            double at = tempoPos + n * grid;
            if (!inclusive && at <= position) at = tempoPos + (n + 1) * grid;
            if (nextTempo < at) at = nextTempo;
            return at;
        }

        void Placements(double from, double to)
        {
            FmodPlacementData[] placements = Event.Data.placements;
            int[] order = (InstanceVoiceCap() > 0 || (IsEnvironment && FmodRuntime.MaxEnvStreams > 0))
                ? FmodRuntime.GetPlacementOrder(Event)
                : null;
            for (int idx = 0; idx < placements.Length; idx++)
            {
                int i = order != null ? order[idx] : idx;
                FmodPlacementData placement = placements[i];
                if (placement.sheet) continue;
                double start = placement.start, end = placement.start + (double)placement.length;
                if (landed)
                {
                    if (from >= start && from < end && !active[i])
                    {
                        active[i] = true;
                        placementState[i].Epoch++;
                        placementState[i].EndDsp = 0;
                        placementState[i].Triggered = false;
                        placementState[i].MidTailStolen = false;
                        bool resumingInitial = resuming && segments == 1 && jumpFadeIn == 0;
                        if (!resumingInitial)
                        {
                            placementState[i].Leaf = -1;
                            placementState[i].OriginOffset = 0;
                            placementState[i].FadeInEnd = 0;
                        }
                        Trigger(i, planDsp, from - start);
                    }
                    else if ((from < start || from >= end) && active[i])
                    {
                        active[i] = false;
                        placementState[i].EndDsp = 0;
                    }
                }
                if (start > from && start <= to && !active[i])
                {
                    if (jumpTo >= 0 && start >= to && jumpTo >= start && jumpTo < end) continue;
                    active[i] = true;
                    placementState[i].Epoch++;
                    placementState[i].EndDsp = 0;
                    placementState[i].Triggered = false;
                    placementState[i].MidTailStolen = false;
                    placementState[i].Leaf = -1;
                    placementState[i].OriginOffset = 0;
                    placementState[i].FadeInEnd = 0;
                    Trigger(i, planDsp + (start - from) / Rate, 0);
                }
                if (end > from && end <= to && active[i] && !(jumpTo >= 0 && end >= to && LoopsOver(i, to, jumpTo)))
                {
                    if (jumpTo >= 0 && end >= to && jumpTo >= start && jumpTo < end && (Instrument(i).kind >= 2 || placement.async)) continue;
                    EndPlacement(i, planDsp + (end - from) / Rate, 0);
                }
            }
        }

        void EndPlacement(int placement, double dsp, double fadeOut)
        {
            FmodPlacementData where = Event.Data.placements[placement];
            FmodInstrumentData instrument = Instrument(placement);
            active[placement] = false;
            placementState[placement].EndDsp = !where.async && !where.sheet && instrument.kind <= 1 && fadeOut <= 0 ? dsp : 0;
            switch (instrument.kind)
            {
                case 3:
                    for (int c = 0; c < children.Count; c++)
                        if (childPlacements[c] == placement && ChildAlive(c)) children[c].Stop(false);
                    return;
                case 4:
                    RemoveSnapshot(placement);
                    return;
                case 2:
                    spawnAt[placement] = double.PositiveInfinity;
                    return;
            }
            int epoch = placementState[placement].Epoch;
            for (int v = 0; v < voices.Count; v++)
            {
                FmodVoice voice = voices[v];
                if (voice.Placement != placement || voice.Occurrence != epoch) continue;
                if (where.async || where.sheet)
                {
                    voice.Loop = false;
                    voice.Source.loop = false;
                    voice.NeedPlayingPoll = true;
                    continue;
                }
                if (voice.EndDsp <= dsp) continue;
                if (fadeOut > 0)
                {
                    voice.FadeOutStart = dsp;
                    voice.FadeOutEnd = dsp + fadeOut;
                    voice.EndDsp = dsp + fadeOut;
                    if (AudioSettings.dspTime >= dsp)
                        ApplyVoicePriority(voice, true);
                }
                else voice.EndDsp = dsp;
                voice.Source.SetScheduledEndTime(voice.EndDsp);
            }
        }

        // A return and a subsequent stop exit can replace the same placement
        // twice before either jump is heard. Keep each displaced occurrence's
        // own playback clock until its scheduled end, including any fade tail.
        void RememberStreamOccurrences(double now, double jumpDsp, double fadeOut)
        {
            for (int i = 0; i < placementState.Length; i++)
            {
                PlacementState state = placementState[i];
                if ((!state.Triggered && !state.StreamSkipped) ||
                    (!active[i] && state.EndDsp <= segmentDsp[segments - 1])) continue;
                FmodPlacementData p = Event.Data.placements[i];
                // The region ends on the timeline, but audio advances only after
                // the chosen delay. A jump into the region already has an offset.
                double regionOrigin = planDsp + (p.start - planPos) / Rate;
                double playbackOrigin = regionOrigin;
                if (Instrument(i).delayMax > 0f)
                    playbackOrigin = state.AttackStartDsp - state.TriggerOffset / Rate;
                double end = active[i] ? jumpDsp + (state.StreamSkipped ? 0 : fadeOut) : state.EndDsp;
                state.EndDsp = Math.Min(end, regionOrigin + p.length / Rate);
                for (int v = 0; v < voices.Count; v++)
                {
                    FmodVoice voice = voices[v];
                    if (voice.Placement == i && voice.Occurrence == state.Epoch)
                        state.EndDsp = Math.Min(state.EndDsp, voice.EndDsp);
                }
                if (state.EndDsp <= Math.Max(now, state.AttackStartDsp)) continue;
                if (streamOccurrences == null) streamOccurrences = new List<StreamOccurrence>();
                streamOccurrences.Add(new StreamOccurrence {
                    Placement = i, State = state, OriginDsp = playbackOrigin,
                    FadeOutStart = jumpDsp, FadeOutEnd = state.EndDsp > jumpDsp ? jumpDsp + fadeOut : 0
                });
            }
        }

        void ReviveStreamOccurrence(int index, double now)
        {
            StreamOccurrence saved = streamOccurrences[index];
            if (saved.State.StreamSkipped) return;
            int i = saved.Placement;
            for (int v = 0; v < voices.Count; v++)
                if (voices[v].Placement == i && voices[v].Occurrence == saved.State.Epoch) return;
            double dsp = Math.Max(now, saved.State.AttackStartDsp);
            PlacementState latest = placementState[i];
            placementState[i] = saved.State;
            try
            {
                Spawn(i, dsp, Math.Max(0, (dsp - saved.OriginDsp) * Rate), true, saved.FadeOutStart, saved.FadeOutEnd);
                // A turn first planned while muted makes its clip selection here.
                saved.State = placementState[i];
                streamOccurrences[index] = saved;
            }
            finally { placementState[i] = latest; }
        }

        void Revive(double now)
        {
            needsRevive = false;
            if (HasStreamOccurrences && !StreamReviveBlocked(now))
                for (int i = 0; i < streamOccurrences.Count; i++) ReviveStreamOccurrence(i, now);
            double evalNow = segments > 0 && segmentDsp[segments - 1] > now ? segmentDsp[segments - 1] : now;
            double cursor = Cursor(evalNow);
            FmodPlacementData[] placements = Event.Data.placements;
            int voiceCap = InstanceVoiceCap();
            for (int i = 0; i < placements.Length; i++) reviveTried[i] = false;
            while (true)
            {
                int best = -1;
                int bestTier = int.MaxValue;
                float bestGain = -1f;
                double bestDsp = evalNow;
                double bestOffset = 0;
                for (int i = 0; i < placements.Length; i++)
                {
                    if (reviveTried[i] || !IsPlacementLiveForRevive(i, evalNow) || !IsRevivable(i) || HasVoice(i)) continue;
                    FmodPlacementData p = placements[i];
                    bool async = p.async || p.sheet;
                    double spawnDsp = evalNow;
                    double offset = 0;
                    if (!async)
                    {
                        offset = cursor - p.start;
                        RestoreStreamTiming(placementState[i], ref spawnDsp, ref offset);
                        if (offset < 0)
                        {
                            spawnDsp = evalNow - offset / Rate;
                            offset = 0;
                        }
                        else if (p.length - offset < MinVoice)
                        {
                            reviveTried[i] = true;
                            continue;
                        }
                    }
                    FmodInstrumentData inst = Instrument(i);
                    float db, attack;
                    bool stream;
                    if (placementState[i].Leaf >= 0)
                    {
                        FmodInstrumentData leaf = FmodRuntime.Data.instruments[placementState[i].Leaf];
                        if (leaf.clip < 0)
                        {
                            reviveTried[i] = true;
                            continue;
                        }
                        FmodClipData clipData = FmodRuntime.Data.clips[leaf.clip];
                        db = placementState[i].Db;
                        attack = placementState[i].Attack;
                        if (clipData.channels == 1) db -= MonoCentreDb;
                        stream = clipData.stream;
                    }
                    else
                    {
                        db = p.volume + FmodRuntime.EstimateInstrumentDb(FmodRuntime.Data, p.instrument, out stream);
                        if (float.IsNegativeInfinity(db))
                        {
                            reviveTried[i] = true;
                            continue;
                        }
                        attack = inst.attack;
                    }
                    if (stream && StreamReviveBlocked(now))
                    {
                        reviveTried[i] = true;
                        needsRevive = true;
                        continue;
                    }
                    float estGain, preAudible;
                    bool fadingOut;
                    VoiceRequestMetrics(i, now, spawnDsp, db, attack, placementState[i].AttackStartDsp, placementState[i].FadeInEnd,
                                        out estGain, out preAudible, out fadingOut);
                    if (preAudible <= MinAudibleGain)
                    {
                        reviveTried[i] = true;
                        needsRevive = true;
                        continue;
                    }
                    int tier = FmodRuntime.ComputeStealTier(IsMusic, IsEnvironment, IsPlayerFeedback, fadingOut);
                    if (voiceCap > 0 && CountConcurrentActiveVoices(now, spawnDsp) >= voiceCap)
                    {
                        FmodVoice replaceLocal;
                        bool replaceFading, blockedByStreamCap;
                        if (!TryPickLocalReplacement(now, spawnDsp, estGain, fadingOut, stream, tier, true, out replaceLocal, out replaceFading, out blockedByStreamCap))
                        {
                            if (blockedByStreamCap) needsRevive = true;
                            reviveTried[i] = true;
                            continue;
                        }
                    }
                    if (best < 0 || tier < bestTier || (tier == bestTier && estGain > bestGain))
                    {
                        best = i;
                        bestTier = tier;
                        bestGain = estGain;
                        bestDsp = spawnDsp;
                        bestOffset = async ? 0 : offset;
                    }
                }
                if (best < 0) break;
                reviveTried[best] = true;
                Spawn(best, bestDsp, bestOffset, true);
            }
        }

        void Sheets(double now)
        {
            FmodPlacementData[] placements = Event.Data.placements;
            // End deactivated sheet placements BEFORE triggering newly active ones so leaving tails are
            // already marked inactive (!active[i]) when InstanceVoiceCap() evaluates entering placements.
            for (int i = 0; i < placements.Length; i++)
            {
                FmodPlacementData p = placements[i];
                if (!p.sheet || !active[i]) continue;
                if (!PlacementConditionsHold(p))
                    EndPlacement(i, now, 0);
            }
            int[] order = (InstanceVoiceCap() > 0 || (IsEnvironment && FmodRuntime.MaxEnvStreams > 0))
                ? FmodRuntime.GetPlacementOrder(Event)
                : null;
            for (int idx = 0; idx < placements.Length; idx++)
            {
                int i = order != null ? order[idx] : idx;
                FmodPlacementData p = placements[i];
                if (!p.sheet || active[i]) continue;
                if (!PlacementConditionsHold(p)) continue;
                active[i] = true;
                placementState[i].Epoch++;
                placementState[i].EndDsp = 0;
                placementState[i].Triggered = false;
                placementState[i].MidTailStolen = false;
                if (!resuming)
                {
                    placementState[i].Leaf = -1;
                    placementState[i].OriginOffset = 0;
                    placementState[i].FadeInEnd = 0;
                }
                bool loops = PlacementLoops(i);
                bool isScatter = Instrument(i).kind == 2;
                bool shouldTrigger = isScatter
                    ? (!resuming || !placementState[i].WasActiveBeforePause)
                    : !(resuming && !loops);
                if (shouldTrigger) Trigger(i, now, 0);
            }
        }

        void Scatter(double now)
        {
            FmodPlacementData[] placements = Event.Data.placements;
            for (int i = 0; i < placements.Length; i++)
            {
                if (!active[i]) continue;
                FmodInstrumentData instrument = Instrument(i);
                if (instrument.kind != 2) continue;
                FmodPlacementData p = placements[i];
                if (!PlacementConditionsHold(p)) continue;
                if (now < spawnAt[i]) continue;
                if (!p.sheet && !placementState[i].Triggered)
                {
                    Trigger(i, Math.Max(now, spawnAt[i]), 0);
                    if (!placementState[i].Triggered || now < spawnAt[i]) continue;
                }
                if (instrument.children.Length > 0) Spawn(i, Math.Max(now, spawnAt[i]), 0);
                spawnAt[i] = Math.Max(now, spawnAt[i]) + NextInterval(instrument);
            }
        }

        static double NextInterval(FmodInstrumentData instrument)
        {
            double rate = Math.Max(1f, instrument.spawnRate) / 100.0;
            double interval = instrument.intervalMin + FmodRuntime.Rng.NextDouble() * Math.Max(0f, instrument.intervalMax - instrument.intervalMin);
            return Math.Max(0.01, interval / rate);
        }

        void UpdateSnapshots(double cursor, double now)
        {
            for (int i = 0; i < snapshotUses.Length; i++)
            {
                FmodSnapshotUse use = snapshotUses[i];
                if (use == null) continue;
                FmodPlacementData placement = Event.Data.placements[i];
                float intensity = Instrument(i).intensity / 100f;
                for (int a = 0; a < placement.automation.Length; a++)
                {
                    FmodAutomationData curve = Event.Data.automation[placement.automation[a]];
                    if (curve.property != 3) continue;
                    intensity *= Mathf.Clamp01(Evaluate(curve, curve.parameter < 0 ? (float)cursor : Parameter(curve.parameter)));
                }
                if (fading) intensity *= Mathf.Clamp01((float)((fadeEnd - now) / Math.Max(1e-4, fadeEnd - fadeStart)));
                if (use.Intensity == intensity) continue;
                use.Intensity = intensity;
                FmodRuntime.BusesDirty = true;  // the lean mixer updates the buses only when something changed
            }
        }

        void Trigger(int placement, double dsp, double offset)
        {
            FmodPlacementData where = Event.Data.placements[placement];
            FmodInstrumentData instrument = Instrument(placement);
            bool resumeCurrent = resuming && landed && segments == 1 && jumpFadeIn == 0;
            if (resumeCurrent && placementState[placement].StreamSkipped) return;
            bool resumeKeep = resumeCurrent && (placementState[placement].Leaf >= 0 || placementState[placement].StreamDelay > 0);
            // Start each new occurrence cleanly, including paths that return
            // before a selection or delay is made.
            if (!resumeKeep)
            {
                placementState[placement].StreamDelay = 0;
                placementState[placement].StreamSkipped = false;
            }
            double triggerDsp = dsp;
            if (instrument.kind == 2) spawnAt[placement] = double.PositiveInfinity;
            if (!where.sheet && !PlacementConditionsHold(where))
            {
                if (instrument.kind == 2) spawnAt[placement] = dsp;
                return;
            }
            bool restored = false;
            if (resuming && !resumeKeep && pausedSelections != null)
            {
                for (int i = 0; i < pausedSelections.Count; i++)
                {
                    PausedSelection saved = pausedSelections[i];
                    if (saved.Placement != placement) continue;
                    double scheduled = AudioSettings.dspTime + saved.Delay;
                    if (scheduled < dsp - 1 / Rate || scheduled > dsp + instrument.delayMax + 1 / Rate) continue;
                    saved.Choice.Epoch = placementState[placement].Epoch;
                    saved.Choice.LoopEndDsp = 0;
                    placementState[placement] = saved.Choice;
                    pausedSelections.RemoveAt(i);
                    if (saved.Choice.StreamSkipped)
                    {
                        placementState[placement].AttackStartDsp = dsp;
                        return;
                    }
                    dsp = scheduled;
                    restored = true;
                    break;
                }
            }
            if (!resumeKeep && !restored && instrument.probability < 100f && FmodRuntime.Rng.NextDouble() * 100.0 >= instrument.probability)
            {
                if (HasStreamReturn())
                {
                    placementState[placement].StreamSkipped = true;
                    placementState[placement].AttackStartDsp = dsp;
                }
                return;
            }
            if (!resumeKeep && !restored && instrument.delayMax > 0f) dsp += instrument.delayMin + FmodRuntime.Rng.NextDouble() * (instrument.delayMax - instrument.delayMin);
            switch (instrument.kind)
            {
                case 2:
                    placementState[placement].Triggered = true;
                    spawnAt[placement] = dsp;
                    return;
                case 3:
                    StartChild(placement, instrument, dsp, where.async || where.sheet ? 0 : offset);
                    return;
                case 4:
                    if (snapshotUses[placement] == null && instrument.snapshot >= 0)
                    {
                        snapshotUses[placement] = new FmodSnapshotUse { Data = FmodRuntime.Data.snapshots[instrument.snapshot], Intensity = instrument.intensity / 100f };
                        activeSnapshotCount++;
                        FmodRuntime.Snapshots.Add(snapshotUses[placement]);
                        FmodRuntime.BusesDirty = true;
                    }
                    return;
                case 5:
                    return;
            }
            placementState[placement].Triggered = true;
            if (!resumeKeep)
            {
                placementState[placement].AttackStartDsp = dsp;
                placementState[placement].TriggerOffset = offset;
                placementState[placement].FadeInEnd = jumpFadeIn > 0 ? dsp + jumpFadeIn / Rate : 0;
                if (instrument.delayMax > 0f && HasStreamReturn())
                    placementState[placement].StreamDelay = dsp - triggerDsp;
            }
            else RestoreStreamTiming(placementState[placement], ref dsp, ref offset);
            bool loops = PlacementLoops(placement);
            if (resuming && (where.async || where.sheet) && !loops) return;
            Spawn(placement, dsp, where.async || where.sheet ? 0 : offset);
        }

        void StartChild(int placement, FmodInstrumentData instrument, double dsp, double offset)
        {
            if (instrument.@event < 0) return;
            FmodInstance child = FmodNative.CreateChild(FmodRuntime.Events[instrument.@event], this);
            if (child == null) return;
            for (int s = 0; s < child.Event.Data.parameters.Length; s++)
            {
                int mine = SlotOf(child.Event.Data.parameters[s]);
                if (mine >= 0) child.SetParameter(s, Parameter(mine));
            }
            child.ParentPlacement = placement;
            child.Volume = FmodRuntime.Decibels(instrument.volume);
            children.Add(child);
            childGenerations.Add(child.Generation);
            childPlacements.Add(placement);
            child.StartAt(dsp, offset > MinVoice ? offset : 0);
        }

        void SeekChildren(int placement, double dsp, double position)
        {
            for (int c = 0; c < children.Count; c++)
                if (childPlacements[c] == placement && ChildAlive(c)) children[c].JumpAt(dsp, position);
        }

        internal void JumpAt(double dsp, double position)
        {
            if (State == STOPPED || effectivePaused) return;
            if (streamOccurrences != null)
            {
                for (int i = streamOccurrences.Count - 1; i >= 0; i--)
                {
                    StreamOccurrence saved = streamOccurrences[i];
                    if (saved.State.AttackStartDsp >= dsp) streamOccurrences.RemoveAt(i);
                    else if (saved.State.EndDsp > dsp)
                    {
                        saved.State.EndDsp = dsp;
                        streamOccurrences[i] = saved;
                    }
                }
            }
            for (int i = voices.Count - 1; i >= 0; i--)
            {
                FmodVoice voice = voices[i];
                if (voice.StartDsp >= dsp - 0.001)
                {
                    voices.RemoveAt(i);
                    FmodRuntime.Free(voice);
                }
                else if (voice.Sync && voice.EndDsp > dsp)
                {
                    voice.EndDsp = dsp;
                    voice.Source.SetScheduledEndTime(dsp);
                }
            }
            for (int i = 0; i < active.Length; i++)
                if (active[i] && Instrument(i).kind <= 1 && !Event.Data.placements[i].async && !Event.Data.placements[i].sheet)
                {
                    active[i] = false;
                    placementState[i].EndDsp = 0;
                    placementState[i].Triggered = false;
                    placementState[i].MidTailStolen = false;
                    placementState[i].Leaf = -1;
                    placementState[i].OriginOffset = 0;
                    placementState[i].FadeInEnd = 0;
                }
            while (segments > 1 && segmentDsp[segments - 1] >= dsp) segments--;
            if (segments == segmentDsp.Length) segments--;
            segmentDsp[segments] = dsp;
            segmentPos[segments] = position;
            lastSegmentIsStreamReturn = false;
            segments++;
            planDsp = dsp;
            planPos = position;
            nextEdgeIndex = -1;
            landed = true;
            includeStart = true;
            timelineDone = false;
            if (Event.HasTimelinePlacements) Placements(planPos, planPos);
            landed = false;
        }

        void Spawn(int placement, double dsp, double offset)
        {
            Spawn(placement, dsp, offset, false);
        }

        void Spawn(int placement, double dsp, double offset, bool reviving, double returnEdgeDsp = 0, double fadeOutEnd = 0)
        {
            if (virtualVoices) return;
            FmodData data = FmodRuntime.Data;
            FmodPlacementData where = Event.Data.placements[placement];
            FmodInstrumentData instrument = data.instruments[where.instrument], leaf = instrument;
            bool sync = !where.async && !where.sheet && instrument.kind <= 1;
            if (instrument.maxVoices > 0)
            {
                int count = 0;
                for (int v = 0; v < voices.Count; v++) if (voices[v].Placement == placement) count++;
                if (count >= instrument.maxVoices) return;
            }
            double clipOffset = offset;
            int leafIdx = where.instrument;
            float db, semitones, startOffset, attack;
            int trim, loopCount;
            bool cacheChoice = instrument.kind <= 1;
            if (cacheChoice && placementState[placement].Leaf >= 0)
            {
                PlacementState saved = placementState[placement];
                leafIdx = saved.Leaf;
                leaf = data.instruments[leafIdx];
                db = saved.Db;
                semitones = saved.Pitch;
                startOffset = saved.StartOffset;
                attack = saved.Attack;
                trim = saved.Trim;
                loopCount = saved.LoopCount;
                if (sync) clipOffset = Math.Max(0, offset - saved.OriginOffset);
            }
            else
            {
                db = where.volume + instrument.volume - Random01() * instrument.volumeRandom;
                semitones = instrument.pitch + RandomCentered(instrument.pitchRandom);
                startOffset = instrument.startOffset + Random01() * instrument.startOffsetRandom;
                attack = instrument.attack;
                trim = instrument.trim;
                loopCount = instrument.loopCount;
                // Each multi owns its own weights and shuffle/sequence state. Resolve one
                // path per occurrence. An authored empty branch is silence, never a reroll.
                int depth = 0;
                while (leaf.children != null && leaf.children.Length > 0)
                {
                    if (++depth > FmodRuntime.MaxSelectorDepth) return;
                    leafIdx = FmodRuntime.Pick(leaf);
                    if (leafIdx < 0 || leafIdx >= data.instruments.Length) return;
                    leaf = data.instruments[leafIdx];
                    if (leaf == null) return;
                    db += leaf.volume - Random01() * leaf.volumeRandom;
                    semitones += leaf.pitch + RandomCentered(leaf.pitchRandom);
                    startOffset += leaf.startOffset;
                    if (leaf.startOffsetRandom > 0f) startOffset += Random01() * leaf.startOffsetRandom;
                    attack = Mathf.Max(attack, leaf.attack);
                    trim = leaf.trim;
                    if (leaf.loopCount != 0) loopCount = leaf.loopCount;
                }
                if (leaf.clip >= data.clips.Length) return;
                if (depth > 0 && !reviving) clipOffset = 0;
                if (cacheChoice)
                {
                    placementState[placement].Leaf = leafIdx;
                    placementState[placement].Db = db;
                    placementState[placement].Pitch = semitones;
                    placementState[placement].StartOffset = startOffset;
                    placementState[placement].Attack = attack;
                    placementState[placement].Trim = trim;
                    placementState[placement].LoopCount = loopCount;
                    placementState[placement].LoopEndDsp = 0;
                    placementState[placement].OriginOffset = depth > 0 && sync && !reviving ? offset : 0;
                }
            }
            if (leaf.clip < 0 || leaf.clip >= data.clips.Length) return;
            AudioClip clip = FmodRuntime.Clip(leaf.clip);
            if (clip == null) return;
            FmodClipData clipData = data.clips[leaf.clip];
            // FMOD pans a mono sound into stereo at constant power: at the centre each side gets 0.707 (-3 dB). The
            // mixer (as Unity does) plays a centred mono source at full level on both sides.
            if (clipData.channels == 1) db -= MonoCentreDb;
            float spawnPitchKey = semitones + randomPitch + Event.Data.pitch;
            float ratio = (spawnPitchKey == 0f ? 1f : Mathf.Pow(2f, spawnPitchKey / 12f)) * Pitch;
            long frames = clipData.samples > 0 ? clipData.samples : clip.samples;
            int freq = clipData.rate > 0 ? clipData.rate : clip.frequency;
            double now = AudioSettings.dspTime;
            // A deferred branch can be resolved after its timeline edge. Play() starts
            // now, so advance the new synchronous voice through the elapsed interval.
            // Revive already supplies the cursor offset. Future PlayScheduled calls
            // have their own DSP deadline and the mixer handles late decoder opens.
            double late = sync && !reviving && dsp < now ? now - dsp : 0;
            if (late > 0)
            {
                offset += late * Rate;
                // Match Mix at the intended onset before deciding that a clip has elapsed.
                float key = semitones;
                for (int i = 0; i < where.automation.Length; i++)
                {
                    FmodAutomationData curve = Event.Data.automation[where.automation[i]];
                    if (curve.property == 1)
                        key += Evaluate(curve, curve.parameter < 0 ? (float)Cursor(dsp) : Parameter(curve.parameter));
                }
                key += randomPitch + Event.Data.pitch;
                ratio = (key == 0f ? 1f : Mathf.Pow(2f, key / 12f)) * Pitch;
            }
            double initial = (clipOffset * ratio + trim) * freq / Rate;
            if (startOffset > 0f) initial += (long)(frames * Mathf.Clamp(startOffset, 0f, 100f) / 100f);
            long sample = (long)(initial + (late > 0 ? late * freq * ratio + 1e-6 : 0));
            bool loop = loopCount != 0;
            // A committed stream may still be carrying the other side of a
            // crossfade. Keep its exact end even inside the usual tail cutoff.
            bool trimTail = reviving && returnEdgeDsp <= 0;
            if (frames <= 0 || freq <= 0 || sample < 0) return;
            if (sync && (offset >= where.length || (trimTail && where.length - offset < MinVoice))) return;
            long remainingLoops = loopCount;
            if (loop)
            {
                if (loopCount > 0 && late > 0)
                {
                    remainingLoops -= sample / frames - (long)initial / frames;
                    if (remainingLoops < 0) return;
                }
                sample %= frames;
            }
            else if (sample >= frames || (trimTail && sample >= frames - MinVoice * freq / Rate)) return;
            bool stream = clipData.stream;
            if (cacheChoice && placementState[placement].LoopEndDsp > 0 &&
                placementState[placement].LoopEndDsp <= Math.Max(now, dsp)) return;
            double attackStartDsp = instrument.kind <= 1 ? placementState[placement].AttackStartDsp : dsp;
            double fadeInEnd = instrument.kind <= 1 ? placementState[placement].FadeInEnd : 0;
            if (audibleGain <= MinAudibleGain && !IsMusic && !TappedBusAudible())
            {
                // Never allocate or steal a voice/stream for a silent non-Music instance (e.g. a timeline
                // transition firing during the 0.25s 3D spatial hysteresis grace period); mark needsRevive
                // so if the instance returns to audible range it revives cleanly without stealing ambience.
                if (IsRevivable(placement)) needsRevive = true;
                return;
            }
            float requestGain, preAudible;
            bool fadingOut;
            VoiceRequestMetrics(placement, now, dsp, db, attack, attackStartDsp, fadeInEnd,
                                out requestGain, out preAudible, out fadingOut);
            if (reviving && preAudible <= MinAudibleGain)
            {
                if (IsRevivable(placement)) needsRevive = true;
                return;
            }
            int tier = FmodRuntime.ComputeStealTier(IsMusic, IsEnvironment, IsPlayerFeedback, fadingOut);
            bool shedByBudget;
            int voiceCap = InstanceVoiceCap();
            int concurrent = voiceCap > 0 ? CountConcurrentActiveVoices(now, dsp) : voices.Count;
            bool firstAudibility = !hasPlayedAnyVoice && concurrent == 0;
            if (voiceCap > 0 && concurrent >= voiceCap)
            {
                FmodVoice replaceLocal;
                bool replaceFading, blockedByStreamCap;
                if (!TryPickLocalReplacement(now, dsp, requestGain, fadingOut, stream, tier, reviving, out replaceLocal, out replaceFading, out blockedByStreamCap))
                {
                    if (blockedByStreamCap && IsRevivable(placement)) needsRevive = true;
                    return;
                }
                if (FmodRuntime.ShouldShedByOpenBudget(now, tier, IsPlayerFeedback, reviving, concurrent, firstAudibility))
                {
                    if (IsRevivable(placement)) needsRevive = true;
                    return;
                }
                bool envStream = stream && IsEnvironment;
                bool releasesStream = !stream || (envStream ? replaceLocal.EnvStream : replaceLocal.Stream);
                if (!releasesStream && !FmodRuntime.CanAllocate(stream, IsEnvironment, tier, requestGain, reviving, this, now))
                {
                    if (IsRevivable(placement)) needsRevive = true;
                    return;
                }
                voices.Remove(replaceLocal);
                FmodRuntime.Free(replaceLocal);
                concurrent--;
            }
            FmodVoice voice = FmodRuntime.Allocate(stream, IsEnvironment, tier, requestGain, reviving, IsPlayerFeedback, concurrent, firstAudibility, out shedByBudget, this);
            if (voice == null)
            {
                if (IsRevivable(placement)) needsRevive = true;
                return;
            }
            int createdTrackBus = -1;
            try
            {
                int targetBus = 0;
                int tdIdx = -1;
                if (FmodRuntime.BusDspAvailable)
                {
                    bool trackCreated = false;
                    int trackBus = where.trackDynamics >= 0 ? EnsureTrackBus(where.trackDynamics, out trackCreated) : 0;
                    if (trackCreated) createdTrackBus = where.trackDynamics;
                    if (trackBus > 0) { targetBus = trackBus; tdIdx = where.trackDynamics; }
                    else if (eventBusId > 0) targetBus = eventBusId;
                    else if (effectiveMixerBusId > 0) targetBus = effectiveMixerBusId;
                }
                if (reviving && FmodNative.Tracing)
                    Debug.Log((string.IsNullOrEmpty(FmodConfig.LogTag) ? "RADICAL_FMOD" : FmodConfig.LogTag) + "_EV f=" + Time.frameCount + " voice revived " + Event.Data.path + " pl=" + placement + " sample=" + sample);
                voice.Owner = this;
                voice.Placement = placement;
                voice.Occurrence = placementState[placement].Epoch;
                voice.LeafInstrument = leafIdx;
                voice.LoopCount = loopCount;
                voice.OriginOffset = sync ? placementState[placement].OriginOffset : 0;
                voice.Trim = trim;
                voice.StartOffset = startOffset;
                voice.TrackDynamics = tdIdx;
                FmodRuntime.RouteVoice(voice, targetBus, targetBus > 0 ? FmodRuntime.VoiceHeadroom : 1f);
                FmodRuntime.EqualizeVoice(voice, where.threeBandEq);
                voice.Stream = stream;
                voice.Sync = sync;
                voice.Loop = loop;
                voice.InitialRatio = ratio;
                voice.NeedPlayingPoll = !loop && (!sync || frames <= 0 || freq <= 0 || ratio <= 0f);
                voice.NextPlayingCheckDsp = Math.Max(now, dsp) + FmodRuntime.PlayingHealthCheckInterval;
                voice.Db = db;
                voice.Pitch = semitones;
                voice.Attack = attack;
                voice.CachedDb = float.NaN;
                voice.CachedPitchKey = float.NaN;
                voice.AttackStartDsp = attackStartDsp;
                voice.PlayOffset = 0;
                voice.Ratio = 0f;
                voice.Volume = -1f;
                voice.Pan = 2f;
                voice.StartDsp = dsp;
                voice.EndDsp = double.MaxValue;
                voice.FadeOutStart = fadeOutEnd > 0 ? returnEdgeDsp : 0;
                voice.FadeOutEnd = fadeOutEnd;
                voice.FadeInEnd = fadeInEnd;
                voice.Clip = leaf.clip;
                AudioSource source = voice.Source;
                source.clip = clip;
                source.loop = loop;
                source.timeSamples = (int)sample;
                Mix(voice, Cursor(dsp), dsp);
                // Mix applies placement pitch automation before the source starts.
                ratio = voice.Ratio;
                bool shortVoice = sync && (where.length - offset <= MinVoice ||
                    (!loop && frames - sample <= MinVoice * freq / Rate));
                if (dsp <= now || (!shortVoice && placementState[placement].StreamDelay <= 0 && dsp <= now + 0.005)) source.Play();
                else source.PlayScheduled(dsp);
                if (sync)
                {
                    double regionLeft = (where.length - offset) / Rate;
                    voice.EndDsp = Math.Max(now, dsp) + regionLeft;
                    if (placementState[placement].EndDsp > 0)
                        voice.EndDsp = Math.Min(voice.EndDsp, placementState[placement].EndDsp);
                    if (!loop && ratio > 0f)
                        voice.EndDsp = Math.Min(voice.EndDsp, Math.Max(now, dsp) + (frames - sample) / (double)freq / ratio + (shortVoice ? 0 : 0.05));
                }
                if (loopCount > 0 && ratio > 0f)
                {
                    double turns = (frames * (double)remainingLoops + (frames - sample)) / (double)freq / ratio;
                    double deadline = Math.Max(now, dsp) + turns;
                    if (cacheChoice)
                    {
                        if (placementState[placement].LoopEndDsp > 0)
                            deadline = Math.Min(deadline, placementState[placement].LoopEndDsp);
                        placementState[placement].LoopEndDsp = deadline;
                    }
                    voice.EndDsp = Math.Min(voice.EndDsp, deadline);
                }
                if (voice.EndDsp < double.MaxValue && (sync || loopCount > 0)) source.SetScheduledEndTime(voice.EndDsp);
                voices.Add(voice);
                hasPlayedAnyVoice = true;
            }
            catch
            {
                if (createdTrackBus >= 0) RollbackTrackBus(createdTrackBus);
                FmodRuntime.Free(voice);
                throw;
            }
        }

        static float Random01() { return (float)FmodRuntime.Rng.NextDouble(); }

        static float RandomCentered(float range)
        {
            return range > 0f ? (float)((FmodRuntime.Rng.NextDouble() - 0.5) * range) : 0f;
        }
    }
}
