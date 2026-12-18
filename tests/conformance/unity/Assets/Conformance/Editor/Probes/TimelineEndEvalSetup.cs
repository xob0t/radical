using UnityEditor;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineEndEvalSetup
    {
        static GameObject LoggedTarget(Transform parent, string name, bool active, TimelineEndEvalProbe owner, string label)
        {
            GameObject go = Child(parent, name);
            var log = go.AddComponent<TimelineEndEvalLog>();
            log.owner = owner;
            log.label = label;
            go.SetActive(active);
            return go;
        }

        static ActivationTrack AddActTrack(TimelineAsset t, string name, ActivationTrack.PostPlaybackState post,
                                           double start, double duration)
        {
            ActivationTrack tr = t.CreateTrack<ActivationTrack>(null, name);
            tr.postPlaybackState = post;
            TimelineClip c = tr.CreateDefaultClip();
            c.start = start;
            c.duration = duration;
            return tr;
        }

        static AnimationTrack AddAnimTrack(TimelineAsset t, string name, AnimationClip clip, double start, double duration)
        {
            AnimationTrack tr = t.CreateTrack<AnimationTrack>(null, name);
            TimelineClip c = tr.CreateClip(clip);
            c.start = start;
            c.duration = duration;
            return tr;
        }

        static void BuildQuad(TimelineEndEvalProbe p, Transform parent, string rootName, string assetName,
                              DirectorWrapMode wrap, AnimationClip slide, double clipStart, double clipDur,
                              out GameObject root, out PlayableDirector dir, out GameObject leave,
                              out GameObject revert, out GameObject act, out GameObject inact, out Transform body)
        {
            root = Child(parent, rootName);

            leave = LoggedTarget(root.transform, "Leave", false, p, rootName + ".Leave");
            revert = LoggedTarget(root.transform, "Revert", false, p, rootName + ".Revert");
            act = LoggedTarget(root.transform, "Active", false, p, rootName + ".Active");
            inact = LoggedTarget(root.transform, "Inactive", false, p, rootName + ".Inactive");

            Animator anim = Actor(root.transform, "Actor", null, out body);
            body.localPosition = new Vector3(-1f, 0f, 0f);

            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = assetName;
            Save(t, assetName + ".playable");

            ActivationTrack trLeave = AddActTrack(t, "Leave", ActivationTrack.PostPlaybackState.LeaveAsIs, clipStart, clipDur);
            ActivationTrack trRevert = AddActTrack(t, "Revert", ActivationTrack.PostPlaybackState.Revert, clipStart, clipDur);
            ActivationTrack trAct = AddActTrack(t, "Active", ActivationTrack.PostPlaybackState.Active, clipStart, clipDur);
            ActivationTrack trInact = AddActTrack(t, "Inactive", ActivationTrack.PostPlaybackState.Inactive, clipStart, clipDur);
            AnimationTrack trAnim = AddAnimTrack(t, "Anim", slide, clipStart, clipDur);
            EditorUtility.SetDirty(t);

            dir = root.AddComponent<PlayableDirector>();
            dir.playableAsset = t;
            dir.playOnAwake = true;
            dir.extrapolationMode = wrap;
            dir.timeUpdateMode = DirectorUpdateMode.GameTime;
            dir.SetGenericBinding(trLeave, leave);
            dir.SetGenericBinding(trRevert, revert);
            dir.SetGenericBinding(trAct, act);
            dir.SetGenericBinding(trInact, inact);
            dir.SetGenericBinding(trAnim, anim);
        }

        static PlayableDirector BuildSingle(TimelineEndEvalProbe p, Transform parent, string name, string assetName,
                                            DirectorWrapMode wrap, bool playOnAwake, AnimationClip halfSlide,
                                            bool withAct, out GameObject target, out Transform body)
        {
            GameObject holder = Child(parent, name);
            target = withAct ? LoggedTarget(holder.transform, "Target", false, p, name + ".Target") : null;
            Animator anim = Actor(holder.transform, "Actor", null, out body);
            body.localPosition = new Vector3(-1f, 0f, 0f);

            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = assetName;
            Save(t, assetName + ".playable");

            ActivationTrack trAct = withAct
                ? AddActTrack(t, "Act", ActivationTrack.PostPlaybackState.LeaveAsIs, 0.5, 0.5)
                : null;
            AnimationTrack trAnim = AddAnimTrack(t, "Anim", halfSlide, 0.5, 0.5);
            EditorUtility.SetDirty(t);

            PlayableDirector dir = holder.AddComponent<PlayableDirector>();
            dir.playableAsset = t;
            dir.playOnAwake = playOnAwake;
            dir.extrapolationMode = wrap;
            dir.timeUpdateMode = DirectorUpdateMode.GameTime;
            if (trAct != null) dir.SetGenericBinding(trAct, target);
            dir.SetGenericBinding(trAnim, anim);
            return dir;
        }

        static PlayableDirector BuildNeg(TimelineEndEvalProbe p, Transform parent, string name, string assetName,
                                         DirectorWrapMode wrap, AnimationClip fullSlide,
                                         out GameObject startTarget, out GameObject endTarget, out Transform body)
        {
            GameObject holder = Child(parent, name);
            startTarget = LoggedTarget(holder.transform, "Start", false, p, name + ".Start");
            endTarget = LoggedTarget(holder.transform, "End", false, p, name + ".End");
            Animator anim = Actor(holder.transform, "Actor", null, out body);
            body.localPosition = new Vector3(-1f, 0f, 0f);

            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = assetName;
            Save(t, assetName + ".playable");

            ActivationTrack trStart = AddActTrack(t, "Start", ActivationTrack.PostPlaybackState.LeaveAsIs, 0.0, 0.5);
            ActivationTrack trEnd = AddActTrack(t, "End", ActivationTrack.PostPlaybackState.LeaveAsIs, 0.5, 0.5);
            AnimationTrack trAnim = AddAnimTrack(t, "Anim", fullSlide, 0.0, 1.0);
            EditorUtility.SetDirty(t);

            PlayableDirector dir = holder.AddComponent<PlayableDirector>();
            dir.playableAsset = t;
            dir.playOnAwake = true;
            dir.extrapolationMode = wrap;
            dir.timeUpdateMode = DirectorUpdateMode.GameTime;
            dir.SetGenericBinding(trStart, startTarget);
            dir.SetGenericBinding(trEnd, endTarget);
            dir.SetGenericBinding(trAnim, anim);
            return dir;
        }

        [ProbeSetup]
        static void Setup(TimelineEndEvalProbe p)
        {
            AnimationClip halfSlide = Clip("EndEvalHalfSlide", 0.5f, 0f, 2f);
            Save(halfSlide, "EndEvalHalfSlide.anim");
            AnimationClip fullSlide = Clip("EndEvalFullSlide", 1.0f, 0f, 2f);
            Save(fullSlide, "EndEvalFullSlide.anim");
            AnimationClip shortSlide = Clip("EndEvalShortSlide", 0.06f, 0f, 2f);
            Save(shortSlide, "EndEvalShortSlide.anim");

            BuildQuad(p, p.transform, "NoneEval", "TNoneEval", DirectorWrapMode.None, halfSlide, 0.5, 0.5,
                out p.noneRoot, out p.noneDirector, out p.noneLeave, out p.noneRevert,
                out p.noneActive, out p.noneInactive, out p.noneBody);
            p.noneRoot.SetActive(false);

            BuildQuad(p, p.transform, "HoldEval", "THoldEval", DirectorWrapMode.Hold, halfSlide, 0.5, 0.5,
                out p.holdRoot, out p.holdDirector, out p.holdLeave, out p.holdRevert,
                out p.holdActive, out p.holdInactive, out p.holdBody);
            p.holdRoot.SetActive(false);

            BuildQuad(p, p.transform, "LoopEval", "TLoopEval", DirectorWrapMode.Loop, halfSlide, 0.5, 0.5,
                out p.loopRoot, out p.loopDirector, out p.loopLeave, out p.loopRevert,
                out p.loopActive, out p.loopInactive, out p.loopBody);
            p.loopRoot.SetActive(false);

            p.stoppedRoot = Child(p.transform, "StoppedEval");
            p.stoppedRoot.SetActive(false);
            p.stoppedNone = BuildSingle(p, p.stoppedRoot.transform, "SNone", "TSNone", DirectorWrapMode.None, false,
                halfSlide, true, out p.stoppedNoneTarget, out p.stoppedNoneBody);
            p.stoppedHold = BuildSingle(p, p.stoppedRoot.transform, "SHold", "TSHold", DirectorWrapMode.Hold, false,
                halfSlide, true, out p.stoppedHoldTarget, out p.stoppedHoldBody);
            p.stoppedLoop = BuildSingle(p, p.stoppedRoot.transform, "SLoop", "TSLoop", DirectorWrapMode.Loop, false,
                halfSlide, true, out p.stoppedLoopTarget, out p.stoppedLoopBody);

            p.farPastRoot = Child(p.transform, "FarPastEval");
            p.farPastRoot.SetActive(false);
            p.farNone = BuildSingle(p, p.farPastRoot.transform, "FNone", "TFNone", DirectorWrapMode.None, true,
                halfSlide, true, out p.farNoneTarget, out p.farNoneBody);
            p.farHold = BuildSingle(p, p.farPastRoot.transform, "FHold", "TFHold", DirectorWrapMode.Hold, true,
                halfSlide, true, out p.farHoldTarget, out p.farHoldBody);
            p.farLoop = BuildSingle(p, p.farPastRoot.transform, "FLoop", "TFLoop", DirectorWrapMode.Loop, true,
                halfSlide, true, out p.farLoopTarget, out p.farLoopBody);

            p.negRoot = Child(p.transform, "NegEval");
            p.negRoot.SetActive(false);
            p.negNone = BuildNeg(p, p.negRoot.transform, "NNone", "TNNone", DirectorWrapMode.None, fullSlide,
                out p.negNoneStart, out p.negNoneEnd, out p.negNoneBody);
            p.negHold = BuildNeg(p, p.negRoot.transform, "NHold", "TNHold", DirectorWrapMode.Hold, fullSlide,
                out p.negHoldStart, out p.negHoldEnd, out p.negHoldBody);
            p.negLoop = BuildNeg(p, p.negRoot.transform, "NLoop", "TNLoop", DirectorWrapMode.Loop, fullSlide,
                out p.negLoopStart, out p.negLoopEnd, out p.negLoopBody);

            p.noEvalRoot = Child(p.transform, "NoEvalNext");
            p.noEvalRoot.SetActive(false);
            p.noEvalNone = BuildSingle(p, p.noEvalRoot.transform, "NENone", "TNENone", DirectorWrapMode.None, true,
                halfSlide, true, out p.noEvalNoneTarget, out p.noEvalNoneBody);
            p.noEvalHold = BuildSingle(p, p.noEvalRoot.transform, "NEHold", "TNEHold", DirectorWrapMode.Hold, true,
                halfSlide, true, out p.noEvalHoldTarget, out p.noEvalHoldBody);
            p.noEvalLoop = BuildSingle(p, p.noEvalRoot.transform, "NELoop", "TNELoop", DirectorWrapMode.Loop, true,
                halfSlide, true, out p.noEvalLoopTarget, out p.noEvalLoopBody);
            GameObject unused;
            p.noEvalNoneNoAct = BuildSingle(p, p.noEvalRoot.transform, "NENoneNoAct", "TNENoneNoAct",
                DirectorWrapMode.None, true, halfSlide, false, out unused, out p.noEvalNoneNoActBody);

            p.noneNoActRoot = Child(p.transform, "NoneNoActEval");
            p.noneNoActRoot.SetActive(false);
            p.noneNoActDirector = BuildSingle(p, p.noneNoActRoot.transform, "NoneNoAct", "TNoneNoAct",
                DirectorWrapMode.None, true, halfSlide, false, out unused, out p.noneNoActBody);

            p.midSeekRoot = Child(p.transform, "MidSeek");
            p.midSeekRoot.SetActive(false);
            p.midEvalDirector = BuildSingle(p, p.midSeekRoot.transform, "MidEval", "TMidEval",
                DirectorWrapMode.Hold, true, halfSlide, true, out p.midEvalTarget, out p.midEvalBody);
            p.midNoEvalDirector = BuildSingle(p, p.midSeekRoot.transform, "MidNoEval", "TMidNoEval",
                DirectorWrapMode.Hold, true, halfSlide, true, out p.midNoEvalTarget, out p.midNoEvalBody);

            p.naturalEndRoot = Child(p.transform, "NaturalEnd");
            p.naturalEndRoot.SetActive(false);
            GameObject natHolder, stopHolder;
            BuildQuad(p, p.naturalEndRoot.transform, "Nat", "TNatEnd", DirectorWrapMode.None, shortSlide, 0.04, 0.06,
                out natHolder, out p.natDirector, out p.natLeave, out p.natRevert,
                out p.natActive, out p.natInactive, out p.natBody);
            BuildQuad(p, p.naturalEndRoot.transform, "ExpStop", "TExpStop", DirectorWrapMode.None, shortSlide, 0.04, 0.06,
                out stopHolder, out p.stopDirector, out p.stopLeave, out p.stopRevert,
                out p.stopActive, out p.stopInactive, out p.stopBody);
        }
    }
}
