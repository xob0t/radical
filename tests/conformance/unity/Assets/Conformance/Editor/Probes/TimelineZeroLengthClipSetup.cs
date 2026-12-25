// Setup for TimelineZeroLengthClipProbe.
using UnityEditor;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineZeroLengthClipSetup
    {
        static AnimationClip MakeZeroClip(string name, float x, float y, bool propActive, bool loopTime)
        {
            var clip = new AnimationClip { name = name, frameRate = 60f };
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.x", new AnimationCurve(new Keyframe(0f, x)));
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.y", new AnimationCurve(new Keyframe(0f, y)));
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.z", new AnimationCurve(new Keyframe(0f, 0f)));
            clip.SetCurve("Prop", typeof(GameObject), "m_IsActive",
                new AnimationCurve(new Keyframe(0f, propActive ? 1f : 0f)));
            Save(clip, name + ".anim");
            if (loopTime)
            {
                var settings = AnimationUtility.GetAnimationClipSettings(clip);
                settings.loopTime = true;
                AnimationUtility.SetAnimationClipSettings(clip, settings);
                EditorUtility.SetDirty(clip);
            }
            return clip;
        }

        static AnimationClip MakeMoveClip(string name, float length, float x0, float x1, float y, bool propActive)
        {
            var clip = new AnimationClip { name = name, frameRate = 60f };
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0f, x0, length, x1));
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.y", new AnimationCurve(new Keyframe(0f, y)));
            clip.SetCurve("Body", typeof(Transform), "m_LocalPosition.z", new AnimationCurve(new Keyframe(0f, 0f)));
            clip.SetCurve("Prop", typeof(GameObject), "m_IsActive",
                new AnimationCurve(new Keyframe(0f, propActive ? 1f : 0f)));
            Save(clip, name + ".anim");
            return clip;
        }

        static void SetInfiniteClip(AnimationTrack track, AnimationClip clip)
        {
            var so = new SerializedObject(track);
            so.FindProperty("m_InfiniteClip").objectReferenceValue = clip;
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

        static PlayableDirector MakeDirector(GameObject go, TimelineAsset t, DirectorWrapMode wrap)
        {
            var d = go.AddComponent<PlayableDirector>();
            d.playableAsset = t;
            d.playOnAwake = true;
            d.extrapolationMode = wrap;
            d.timeUpdateMode = DirectorUpdateMode.GameTime;
            return d;
        }

        static Animator MakeActorWithProp(Transform parent, out Transform body, out GameObject prop)
        {
            Animator a = Actor(parent, "Actor", null, out body);
            body.localPosition = new Vector3(-1f, -2f, 0f);
            prop = Child(a.transform, "Prop");
            prop.SetActive(false);
            return a;
        }

        [ProbeSetup]
        static void Setup(TimelineZeroLengthClipProbe p)
        {
            // 1. sequence: 0.4s clip followed immediately by 0-length non-empty clip [0.4, 0.9) with LoopMode.On.
            p.seqRoot = Child(p.transform, "Sequence");
            p.seqRoot.SetActive(false);
            Animator seqActor = MakeActorWithProp(p.seqRoot.transform, out p.seqBody, out p.seqProp);
            AnimationClip showClip = MakeMoveClip("ZeroSeqShow", 0.4f, 0f, 2f, 1f, true);
            AnimationClip idleClip = MakeZeroClip("ZeroSeqIdle", 5f, 3f, true, true);
            p.seqZeroClip = idleClip;

            var tSeq = ScriptableObject.CreateInstance<TimelineAsset>();
            tSeq.name = "ZeroLenSequence";
            tSeq.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tSeq, "ZeroLenSequence.playable");
            AnimationTrack trSeq = tSeq.CreateTrack<AnimationTrack>(null, "Anim");
            TimelineClip cShow = trSeq.CreateClip(showClip);
            cShow.start = 0.0;
            cShow.duration = 0.4;
            TimelineClip cIdle = trSeq.CreateClip(idleClip);
            cIdle.start = 0.4;
            cIdle.duration = 0.5;
            ((AnimationPlayableAsset)cIdle.asset).loop = AnimationPlayableAsset.LoopMode.On;
            EditorUtility.SetDirty(tSeq);
            p.seqDirector = MakeDirector(p.seqRoot, tSeq, DirectorWrapMode.None);
            p.seqDirector.SetGenericBinding(trSeq, seqActor);

            // 2. infinite: 0-length non-empty m_InfiniteClip paired with a 0.5s ActivationTrack(LeaveAsIs).
            p.infRoot = Child(p.transform, "Infinite");
            p.infRoot.SetActive(false);
            p.infTarget = Child(p.infRoot.transform, "Target");
            p.infTarget.SetActive(false);
            Animator infActor = MakeActorWithProp(p.infRoot.transform, out p.infBody, out p.infProp);
            AnimationClip infClip = MakeZeroClip("ZeroInfClip", 7f, 4f, true, false);
            p.infZeroClip = infClip;

            var tInf = ScriptableObject.CreateInstance<TimelineAsset>();
            tInf.name = "ZeroLenInfinite";
            tInf.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tInf, "ZeroLenInfinite.playable");
            AnimationTrack trInfAnim = tInf.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(trInfAnim, infClip);
            ActivationTrack trInfAct = AddActTrack(tInf, "Act", 0.0, 0.5);
            EditorUtility.SetDirty(tInf);
            p.infDirector = MakeDirector(p.infRoot, tInf, DirectorWrapMode.None);
            p.infDirector.SetGenericBinding(trInfAnim, infActor);
            p.infDirector.SetGenericBinding(trInfAct, p.infTarget);

            // 3. infinite-sole: 0-length non-empty m_InfiniteClip as the sole track of a BasedOnClips Hold timeline.
            p.soleRoot = Child(p.transform, "InfiniteSole");
            p.soleRoot.SetActive(false);
            Animator soleActor = MakeActorWithProp(p.soleRoot.transform, out p.soleBody, out p.soleProp);
            AnimationClip soleClip = MakeZeroClip("ZeroInfSoleClip", 6f, 2f, true, false);
            p.soleZeroClip = soleClip;

            var tSole = ScriptableObject.CreateInstance<TimelineAsset>();
            tSole.name = "ZeroLenInfiniteSole";
            tSole.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tSole, "ZeroLenInfiniteSole.playable");
            AnimationTrack trSoleAnim = tSole.CreateTrack<AnimationTrack>(null, "Anim");
            SetInfiniteClip(trSoleAnim, soleClip);
            EditorUtility.SetDirty(tSole);
            p.soleDirector = MakeDirector(p.soleRoot, tSole, DirectorWrapMode.Hold);
            p.soleDirector.SetGenericBinding(trSoleAnim, soleActor);

            // 4. extrapolation: 0-length clip [0.2, 0.5) with Hold pre-extrapolation, Loop post-extrapolation,
            //    LoopMode.On, timeScale = 2, clipIn = 0.25, paired with a 0.8s ActivationTrack(LeaveAsIs).
            p.extrapRoot = Child(p.transform, "Extrapolation");
            p.extrapRoot.SetActive(false);
            p.extrapTarget = Child(p.extrapRoot.transform, "Target");
            p.extrapTarget.SetActive(false);
            Animator extrapActor = MakeActorWithProp(p.extrapRoot.transform, out p.extrapBody, out p.extrapProp);
            AnimationClip extrapClip = MakeZeroClip("ZeroExtrapClip", 8f, -3f, true, true);
            p.extrapZeroClip = extrapClip;

            var tExtrap = ScriptableObject.CreateInstance<TimelineAsset>();
            tExtrap.name = "ZeroLenExtrap";
            tExtrap.durationMode = TimelineAsset.DurationMode.BasedOnClips;
            Save(tExtrap, "ZeroLenExtrap.playable");
            AnimationTrack trExtrapAnim = tExtrap.CreateTrack<AnimationTrack>(null, "Anim");
            TimelineClip cExtrap = trExtrapAnim.CreateClip(extrapClip);
            cExtrap.start = 0.2;
            cExtrap.duration = 0.3;
            cExtrap.clipIn = 0.25;
            cExtrap.timeScale = 2.0;
            var extrapFlags = System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic;
            typeof(TimelineClip).GetField("m_PreExtrapolationMode", extrapFlags)
                .SetValue(cExtrap, TimelineClip.ClipExtrapolation.Hold);
            typeof(TimelineClip).GetField("m_PostExtrapolationMode", extrapFlags)
                .SetValue(cExtrap, TimelineClip.ClipExtrapolation.Loop);
            ((AnimationPlayableAsset)cExtrap.asset).loop = AnimationPlayableAsset.LoopMode.On;
            ActivationTrack trExtrapAct = AddActTrack(tExtrap, "Act", 0.0, 0.8);
            EditorUtility.SetDirty(tExtrap);
            p.extrapDirector = MakeDirector(p.extrapRoot, tExtrap, DirectorWrapMode.None);
            p.extrapDirector.SetGenericBinding(trExtrapAnim, extrapActor);
            p.extrapDirector.SetGenericBinding(trExtrapAct, p.extrapTarget);
        }
    }
}
