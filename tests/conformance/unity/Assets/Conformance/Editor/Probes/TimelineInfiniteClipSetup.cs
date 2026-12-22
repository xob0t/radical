// Setup for TimelineInfiniteClipProbe.
using UnityEditor;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineInfiniteClipSetup
    {
        static AnimationClip MakeClip(string name, float fps, float length, float from, float to)
        {
            var clip = new AnimationClip { name = name, frameRate = fps };
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0f, from, length, to));
            Save(clip, name + ".anim");
            return clip;
        }

        static void SetInfiniteClip(AnimationTrack track, AnimationClip clip, double timeOffset)
        {
            var so = new SerializedObject(track);
            so.FindProperty("m_InfiniteClip").objectReferenceValue = clip;
            so.FindProperty("m_InfiniteClipTimeOffset").doubleValue = timeOffset;
            so.ApplyModifiedPropertiesWithoutUndo();
            EditorUtility.SetDirty(track);
        }

        static ActivationTrack AddActTrack(TimelineAsset t, string name, double start, double duration)
        {
            ActivationTrack tr = t.CreateTrack<ActivationTrack>(null, name);
            tr.postPlaybackState = ActivationTrack.PostPlaybackState.LeaveAsIs;
            TimelineClip c = tr.CreateDefaultClip();
            c.start = start;
            c.duration = duration;
            return tr;
        }

        static PlayableDirector MakeDirector(GameObject go, TimelineAsset t, bool playOnAwake)
        {
            var d = go.AddComponent<PlayableDirector>();
            d.playableAsset = t;
            d.playOnAwake = playOnAwake;
            d.extrapolationMode = DirectorWrapMode.None;
            d.timeUpdateMode = DirectorUpdateMode.GameTime;
            return d;
        }

        [ProbeSetup]
        static void Setup(TimelineInfiniteClipProbe p)
        {
            // 1. float-round-up: 55/60s (float32 rounds up), 2186/60s @ 60fps, and 29/24s @ 24fps.
            p.roundRoot = Child(p.transform, "FloatRoundUp");
            p.roundRoot.SetActive(false);
            p.roundTarget = Child(p.roundRoot.transform, "Target");
            p.roundTarget.SetActive(false);
            Animator roundActor = Actor(p.roundRoot.transform, "Actor", null, out p.roundBody);
            p.roundBody.localPosition = new Vector3(-1f, 0f, 0f);

            AnimationClip clip55 = MakeClip("InfClip55_60", 60f, 55f / 60f, 0f, 2f);
            var tRound = ScriptableObject.CreateInstance<TimelineAsset>();
            tRound.name = "InfRound55";
            tRound.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tRound, "InfRound55.playable");
            AnimationTrack trRoundAnim = tRound.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(trRoundAnim, clip55, 0.0);
            ActivationTrack trRoundAct = AddActTrack(tRound, "Act", 0.0, 55.0 / 60.0);
            EditorUtility.SetDirty(tRound);
            p.roundDirector = MakeDirector(p.roundRoot, tRound, true);
            p.roundDirector.SetGenericBinding(trRoundAnim, roundActor);
            p.roundDirector.SetGenericBinding(trRoundAct, p.roundTarget);

            // Stopped directors for additional frame-count / frame-rate precision checks.
            AnimationClip clip2186 = MakeClip("InfClip2186_60", 60f, 2186f / 60f, 0f, 2f);
            var tLong = ScriptableObject.CreateInstance<TimelineAsset>();
            tLong.name = "InfRound2186";
            tLong.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tLong, "InfRound2186.playable");
            AnimationTrack trLongAnim = tLong.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(trLongAnim, clip2186, 0.0);
            EditorUtility.SetDirty(tLong);
            p.longDirector = MakeDirector(Child(p.roundRoot.transform, "Long"), tLong, false);

            AnimationClip clip29 = MakeClip("InfClip29_24", 24f, 29f / 24f, 0f, 2f);
            var t24 = ScriptableObject.CreateInstance<TimelineAsset>();
            t24.name = "InfRound29_24";
            t24.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(t24, "InfRound29_24.playable");
            AnimationTrack tr24Anim = t24.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(tr24Anim, clip29, 0.0);
            EditorUtility.SetDirty(t24);
            p.fps24Director = MakeDirector(Child(p.roundRoot.transform, "Fps24"), t24, false);

            // 2. empty: empty infinite clip (m_StopTime = 1.0f, no curves or events) + 0.5s ActivationTrack.
            p.emptyRoot = Child(p.transform, "Empty");
            p.emptyRoot.SetActive(false);
            p.emptyTarget = Child(p.emptyRoot.transform, "Target");
            p.emptyTarget.SetActive(false);
            Animator emptyActor = Actor(p.emptyRoot.transform, "Actor", null, out p.emptyBody);
            p.emptyBody.localPosition = new Vector3(-1f, 0f, 0f);

            var emptyClip = new AnimationClip { name = "InfClipEmpty", frameRate = 60f };
            Save(emptyClip, "InfClipEmpty.anim");
            var emptySettings = AnimationUtility.GetAnimationClipSettings(emptyClip);
            emptySettings.startTime = 0f;
            emptySettings.stopTime = 1f;
            AnimationUtility.SetAnimationClipSettings(emptyClip, emptySettings);
            EditorUtility.SetDirty(emptyClip);
            p.emptyClip = emptyClip;

            var tEmpty = ScriptableObject.CreateInstance<TimelineAsset>();
            tEmpty.name = "InfEmpty";
            tEmpty.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tEmpty, "InfEmpty.playable");
            AnimationTrack trEmptyAnim = tEmpty.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(trEmptyAnim, emptyClip, 0.0);
            ActivationTrack trEmptyAct = AddActTrack(tEmpty, "Act", 0.0, 0.5);
            EditorUtility.SetDirty(tEmpty);
            p.emptyDirector = MakeDirector(p.emptyRoot, tEmpty, true);
            p.emptyDirector.SetGenericBinding(trEmptyAnim, emptyActor);
            p.emptyDirector.SetGenericBinding(trEmptyAct, p.emptyTarget);

            // 3. time-offset: 0.5s infinite clip with m_InfiniteClipTimeOffset = 0.3.
            p.offsetRoot = Child(p.transform, "TimeOffset");
            p.offsetRoot.SetActive(false);
            Animator offsetActor = Actor(p.offsetRoot.transform, "Actor", null, out p.offsetBody);
            p.offsetBody.localPosition = new Vector3(-1f, 0f, 0f);

            AnimationClip clipHalf = MakeClip("InfClipHalf", 60f, 0.5f, 0f, 2f);
            var tOffset = ScriptableObject.CreateInstance<TimelineAsset>();
            tOffset.name = "InfTimeOffset";
            tOffset.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tOffset, "InfTimeOffset.playable");
            AnimationTrack trOffsetAnim = tOffset.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(trOffsetAnim, clipHalf, 0.3);
            EditorUtility.SetDirty(tOffset);
            p.offsetDirector = MakeDirector(p.offsetRoot, tOffset, true);
            p.offsetDirector.SetGenericBinding(trOffsetAnim, offsetActor);

            // 4. in-clip-mode: AnimationTrack with 1 clip (null AnimationClip, 0.4s) + non-empty 1.0s m_InfiniteClip.
            p.clipModeRoot = Child(p.transform, "InClipMode");
            p.clipModeRoot.SetActive(false);
            Animator clipModeActor = Actor(p.clipModeRoot.transform, "Actor", null, out p.clipModeBody);
            p.clipModeBody.localPosition = new Vector3(-1f, 0f, 0f);

            AnimationClip clipIgnored = MakeClip("InfClipIgnored", 60f, 1f, 10f, 20f);
            var tClipMode = ScriptableObject.CreateInstance<TimelineAsset>();
            tClipMode.name = "InfInClipMode";
            tClipMode.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tClipMode, "InfInClipMode.playable");
            AnimationTrack trClipModeAnim = tClipMode.CreateTrack<AnimationTrack>(null, "Anim");
            TimelineClip tc = trClipModeAnim.CreateClip<AnimationPlayableAsset>();
            tc.start = 0.0;
            tc.duration = 0.4;
            SetInfiniteClip(trClipModeAnim, clipIgnored, 0.0);
            EditorUtility.SetDirty(tClipMode);
            p.clipModeDirector = MakeDirector(p.clipModeRoot, tClipMode, true);
            p.clipModeDirector.SetGenericBinding(trClipModeAnim, clipModeActor);

            // 5. muted-group: muted GroupTrack containing an unmuted child AnimationTrack (2.0s m_InfiniteClip)
            // and an unmuted child track with 2.5s m_Curves, alongside a 1.0s ActivationTrack(LeaveAsIs).
            p.mutedGroupRoot = Child(p.transform, "MutedGroup");
            p.mutedGroupRoot.SetActive(false);
            p.mutedGroupTarget = Child(p.mutedGroupRoot.transform, "Target");
            p.mutedGroupTarget.SetActive(false);
            Animator mutedGroupActor = Actor(p.mutedGroupRoot.transform, "Actor", null, out p.mutedGroupBody);
            p.mutedGroupBody.localPosition = new Vector3(-1f, 0f, 0f);

            AnimationClip clip2s = MakeClip("InfClipMutedGroup2s", 60f, 2f, 10f, 20f);
            AnimationClip curves25s = MakeClip("InfCurvesMutedGroup25s", 60f, 2.5f, 1f, 2f);
            var tMutedGroup = ScriptableObject.CreateInstance<TimelineAsset>();
            tMutedGroup.name = "InfMutedGroup";
            tMutedGroup.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tMutedGroup, "InfMutedGroup.playable");

            ActivationTrack trKeepAct = AddActTrack(tMutedGroup, "Act", 0.0, 1.0);
            GroupTrack mutedGroup = tMutedGroup.CreateTrack<GroupTrack>(null, "MutedGroup");
            mutedGroup.muted = true;
            AnimationTrack trChildAnim = tMutedGroup.CreateTrack<AnimationTrack>(mutedGroup, "ChildAnim");
            SetInfiniteClip(trChildAnim, clip2s, 0.0);
            ActivationTrack trChildCurves = tMutedGroup.CreateTrack<ActivationTrack>(mutedGroup, "ChildCurves");
            var soCurves = new SerializedObject(trChildCurves);
            soCurves.FindProperty("m_Curves").objectReferenceValue = curves25s;
            soCurves.ApplyModifiedPropertiesWithoutUndo();
            EditorUtility.SetDirty(trChildCurves);
            EditorUtility.SetDirty(mutedGroup);
            EditorUtility.SetDirty(tMutedGroup);

            p.mutedGroupDirector = MakeDirector(p.mutedGroupRoot, tMutedGroup, true);
            p.mutedGroupDirector.SetGenericBinding(trKeepAct, p.mutedGroupTarget);
            p.mutedGroupDirector.SetGenericBinding(trChildAnim, mutedGroupActor);

            // 6. muted-parent-override: muted parent AnimationTrack (2.0s m_InfiniteClip) with an unmuted
            // override child AnimationTrack (1.0s m_InfiniteClip, Body.x 0 -> 2).
            p.mutedParentRoot = Child(p.transform, "MutedParentOverride");
            p.mutedParentRoot.SetActive(false);
            Animator mutedParentActor = Actor(p.mutedParentRoot.transform, "Actor", null, out p.mutedParentBody);
            p.mutedParentBody.localPosition = new Vector3(-1f, 0f, 0f);

            AnimationClip clipParent2s = MakeClip("InfClipMutedParent2s", 60f, 2f, 10f, 20f);
            AnimationClip clipOverride1s = MakeClip("InfClipOverride1s", 60f, 1f, 0f, 2f);
            var tMutedParent = ScriptableObject.CreateInstance<TimelineAsset>();
            tMutedParent.name = "InfMutedParentOverride";
            tMutedParent.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tMutedParent, "InfMutedParentOverride.playable");

            AnimationTrack trMutedParent = tMutedParent.CreateTrack<AnimationTrack>(null, "ParentAnim");
            trMutedParent.muted = true;
            SetInfiniteClip(trMutedParent, clipParent2s, 0.0);
            AnimationTrack trOverride = tMutedParent.CreateTrack<AnimationTrack>(trMutedParent, "OverrideAnim");
            SetInfiniteClip(trOverride, clipOverride1s, 0.0);
            EditorUtility.SetDirty(trOverride);
            EditorUtility.SetDirty(trMutedParent);
            EditorUtility.SetDirty(tMutedParent);

            p.mutedParentDirector = MakeDirector(p.mutedParentRoot, tMutedParent, true);
            p.mutedParentDirector.SetGenericBinding(trMutedParent, mutedParentActor);

            // 7. muted-parent-empty-override: muted parent AnimationTrack with empty unmuted override children
            // on an Animator driven by an AnimatorController, plus a 1.0s ActivationTrack(LeaveAsIs).
            p.emptyOverrideRoot = Child(p.transform, "MutedParentEmptyOverride");
            p.emptyOverrideRoot.SetActive(false);
            p.emptyOverrideTarget = Child(p.emptyOverrideRoot.transform, "Target");
            p.emptyOverrideTarget.SetActive(false);

            var ctrl = NewController("InfEmptyOverride.controller");
            var ctrlClip = new AnimationClip { name = "InfCtrlMove", frameRate = 60f };
            ctrlClip.SetCurve("Body", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 0f, 1f, 4f));
            AssetDatabase.AddObjectToAsset(ctrlClip, ctrl);
            var sm = ctrl.layers[0].stateMachine;
            sm.defaultState = sm.AddState("Move");
            sm.defaultState.motion = ctrlClip;

            Animator emptyOverrideActor = Actor(p.emptyOverrideRoot.transform, "Actor", ctrl, out p.emptyOverrideBody);
            p.emptyOverrideBody.localPosition = new Vector3(-1f, 0f, 0f);

            var emptyOverrideClip = new AnimationClip { name = "InfEmptyOverrideClip", frameRate = 60f };
            Save(emptyOverrideClip, "InfEmptyOverrideClip.anim");
            var emptyOverrideSettings = AnimationUtility.GetAnimationClipSettings(emptyOverrideClip);
            emptyOverrideSettings.startTime = 0f;
            emptyOverrideSettings.stopTime = 1.5f;
            AnimationUtility.SetAnimationClipSettings(emptyOverrideClip, emptyOverrideSettings);
            EditorUtility.SetDirty(emptyOverrideClip);

            var tEmptyOverride = ScriptableObject.CreateInstance<TimelineAsset>();
            tEmptyOverride.name = "InfMutedParentEmptyOverride";
            tEmptyOverride.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tEmptyOverride, "InfMutedParentEmptyOverride.playable");

            ActivationTrack trEmptyOverrideAct = AddActTrack(tEmptyOverride, "Act", 0.0, 1.0);
            AnimationTrack trEmptyOverrideParent = tEmptyOverride.CreateTrack<AnimationTrack>(null, "ParentAnim");
            trEmptyOverrideParent.muted = true;
            SetInfiniteClip(trEmptyOverrideParent, clipParent2s, 0.0);
            AnimationTrack trEmptyOverrideNone = tEmptyOverride.CreateTrack<AnimationTrack>(trEmptyOverrideParent, "EmptyNone");
            AnimationTrack trEmptyOverrideBlank = tEmptyOverride.CreateTrack<AnimationTrack>(trEmptyOverrideParent, "EmptyBlank");
            SetInfiniteClip(trEmptyOverrideBlank, emptyOverrideClip, 0.0);
            EditorUtility.SetDirty(trEmptyOverrideNone);
            EditorUtility.SetDirty(trEmptyOverrideBlank);
            EditorUtility.SetDirty(trEmptyOverrideParent);
            EditorUtility.SetDirty(tEmptyOverride);

            p.emptyOverrideDirector = MakeDirector(p.emptyOverrideRoot, tEmptyOverride, true);
            p.emptyOverrideDirector.SetGenericBinding(trEmptyOverrideAct, p.emptyOverrideTarget);
            p.emptyOverrideDirector.SetGenericBinding(trEmptyOverrideParent, emptyOverrideActor);
        }
    }
}
