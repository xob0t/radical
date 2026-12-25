using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineLifecycleSetup
    {
        static GameObject LoggedTarget(Transform parent, string name, bool active, TimelineLifecycleProbe owner, string label)
        {
            GameObject go = Child(parent, name);
            var log = go.AddComponent<TimelineLifecycleLog>();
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

        static void SetLoop(AnimationClip clip)
        {
            AnimationClipSettings settings = AnimationUtility.GetAnimationClipSettings(clip);
            settings.loopTime = true;
            AnimationUtility.SetAnimationClipSettings(clip, settings);
        }

        static void BuildQuadExternal(TimelineLifecycleProbe p, Transform caseRoot, string prefix, string assetName,
                                      AnimatorController ctrl, AnimationClip tlClip, bool playOnAwake, double initialTime,
                                      out GameObject dirGo, out PlayableDirector dir,
                                      out GameObject leave, out GameObject revert, out GameObject act, out GameObject inact,
                                      out Transform body)
        {
            leave = LoggedTarget(caseRoot, prefix + "Leave", false, p, prefix + ".Leave");
            revert = LoggedTarget(caseRoot, prefix + "Revert", false, p, prefix + ".Revert");
            act = LoggedTarget(caseRoot, prefix + "Active", false, p, prefix + ".Active");
            inact = LoggedTarget(caseRoot, prefix + "Inactive", true, p, prefix + ".Inactive");

            Animator anim = Actor(caseRoot, prefix + "Actor", ctrl, out body);
            body.localPosition = new Vector3(-1f, 0f, 0f);

            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = assetName;
            Save(t, assetName + ".playable");

            ActivationTrack trLeave = AddActTrack(t, "Leave", ActivationTrack.PostPlaybackState.LeaveAsIs, 0.0, 1.0);
            ActivationTrack trRevert = AddActTrack(t, "Revert", ActivationTrack.PostPlaybackState.Revert, 0.0, 1.0);
            ActivationTrack trAct = AddActTrack(t, "Active", ActivationTrack.PostPlaybackState.Active, 0.0, 1.0);
            ActivationTrack trInact = AddActTrack(t, "Inactive", ActivationTrack.PostPlaybackState.Inactive, 0.0, 1.0);
            AnimationTrack trAnim = AddAnimTrack(t, "Anim", tlClip, 0.0, 1.0);
            EditorUtility.SetDirty(t);

            dirGo = Child(caseRoot, prefix + "Director");
            dir = dirGo.AddComponent<PlayableDirector>();
            dir.playableAsset = t;
            dir.playOnAwake = playOnAwake;
            dir.initialTime = initialTime;
            dir.extrapolationMode = DirectorWrapMode.Hold;
            dir.timeUpdateMode = DirectorUpdateMode.GameTime;
            dir.SetGenericBinding(trLeave, leave);
            dir.SetGenericBinding(trRevert, revert);
            dir.SetGenericBinding(trAct, act);
            dir.SetGenericBinding(trInact, inact);
            dir.SetGenericBinding(trAnim, anim);
        }

        static void BuildSingleExternal(TimelineLifecycleProbe p, Transform caseRoot, Transform dirParent, string prefix,
                                        string assetName, AnimatorController ctrl, AnimationClip tlClip,
                                        bool playOnAwake, double initialTime,
                                        out GameObject dirGo, out PlayableDirector dir,
                                        out GameObject revert, out Transform body)
        {
            revert = LoggedTarget(caseRoot, prefix + "Revert", false, p, prefix + ".Revert");
            Animator anim = Actor(caseRoot, prefix + "Actor", ctrl, out body);
            body.localPosition = new Vector3(-1f, 0f, 0f);

            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = assetName;
            Save(t, assetName + ".playable");

            ActivationTrack trRevert = AddActTrack(t, "Revert", ActivationTrack.PostPlaybackState.Revert, 0.0, 1.0);
            AnimationTrack trAnim = AddAnimTrack(t, "Anim", tlClip, 0.0, 1.0);
            EditorUtility.SetDirty(t);

            dirGo = Child(dirParent, prefix + "Director");
            dir = dirGo.AddComponent<PlayableDirector>();
            dir.playableAsset = t;
            dir.playOnAwake = playOnAwake;
            dir.initialTime = initialTime;
            dir.extrapolationMode = DirectorWrapMode.Hold;
            dir.timeUpdateMode = DirectorUpdateMode.GameTime;
            dir.SetGenericBinding(trRevert, revert);
            dir.SetGenericBinding(trAnim, anim);
        }

        [ProbeSetup]
        static void Setup(TimelineLifecycleProbe p)
        {
            AnimationClip ctrlClip = Clip("LifecycleCtrlSlide", 1.0f, 10f, 10f);
            SetLoop(ctrlClip);
            Save(ctrlClip, "LifecycleCtrlSlide.anim");

            AnimationClip tlClip = Clip("LifecycleTlSlide", 1.0f, 0f, 2f);
            Save(tlClip, "LifecycleTlSlide.anim");

            AnimatorController ctrl = NewController("LifecycleCtrl.controller");
            ctrl.layers[0].stateMachine.defaultState = ctrl.layers[0].stateMachine.AddState("Drive");
            ctrl.layers[0].stateMachine.defaultState.motion = ctrlClip;

            // 1. deactivate-playing
            p.deactRoot = Child(p.transform, "DeactivatePlaying");
            p.deactRoot.SetActive(false);
            BuildQuadExternal(p, p.deactRoot.transform, "Deact", "TLifecycleDeact", ctrl, tlClip, true, 0.1,
                out p.deactDirGo, out p.deactDir, out p.deactLeave, out p.deactRevert, out p.deactActive,
                out p.deactInactive, out p.deactBody);

            // 2. disable-playing
            p.disRoot = Child(p.transform, "DisablePlaying");
            p.disRoot.SetActive(false);
            GameObject unusedDirGo;
            BuildQuadExternal(p, p.disRoot.transform, "DisPoa", "TLifecycleDisPoa", ctrl, tlClip, true, 0.1,
                out unusedDirGo, out p.disPoaDir, out p.disLeave, out p.disRevert, out p.disActive,
                out p.disInactive, out p.disPoaBody);
            BuildSingleExternal(p, p.disRoot.transform, p.disRoot.transform, "DisMan", "TLifecycleDisMan", ctrl, tlClip,
                false, 0.0, out unusedDirGo, out p.disManualDir, out p.disManualRevert, out p.disManualBody);

            // 3. reparent-inactive
            p.reparentRoot = Child(p.transform, "ReparentInactive");
            p.reparentRoot.SetActive(false);
            p.reparentActiveParent = Child(p.reparentRoot.transform, "ActiveParent");
            p.reparentInactiveParent = Child(p.reparentRoot.transform, "InactiveParent");
            p.reparentInactiveParent.SetActive(false);
            BuildSingleExternal(p, p.reparentRoot.transform, p.reparentActiveParent.transform, "Rep", "TLifecycleRep",
                ctrl, tlClip, true, 0.1, out p.reparentDirGo, out p.reparentDir, out p.reparentRevert, out p.reparentBody);

            // 4. stopped-evaluate
            p.evalRoot = Child(p.transform, "StoppedEvaluate");
            p.evalRoot.SetActive(false);
            BuildSingleExternal(p, p.evalRoot.transform, p.evalRoot.transform, "EvalStop", "TLifecycleEvalStop",
                ctrl, tlClip, false, 0.0, out unusedDirGo, out p.evalStopDir, out p.evalStopTarget, out p.evalStopBody);
            BuildSingleExternal(p, p.evalRoot.transform, p.evalRoot.transform, "EvalDeact", "TLifecycleEvalDeact",
                ctrl, tlClip, false, 0.0, out unusedDirGo, out p.evalDeactDir, out p.evalDeactTarget, out p.evalDeactBody);
            BuildSingleExternal(p, p.evalRoot.transform, p.evalRoot.transform, "EvalDestroy", "TLifecycleEvalDestroy",
                ctrl, tlClip, false, 0.0, out unusedDirGo, out p.evalDestroyDir, out p.evalDestroyTarget, out p.evalDestroyBody);
            GameObject evalNullGo = Child(p.evalRoot.transform, "EvalNullDirector");
            p.evalNullDir = evalNullGo.AddComponent<PlayableDirector>();
            p.evalNullDir.playOnAwake = false;
            p.evalNullDir.extrapolationMode = DirectorWrapMode.Hold;

            // 5. activation-hitch-20fps
            p.hitchRoot = Child(p.transform, "ActivationHitch");
            p.hitchRoot.SetActive(false);
            p.hitchMultiTarget = LoggedTarget(p.hitchRoot.transform, "MultiTarget", false, p, "Multi");
            p.hitchSoleTarget = LoggedTarget(p.hitchRoot.transform, "SoleTarget", false, p, "Sole");

            var tMulti = ScriptableObject.CreateInstance<TimelineAsset>();
            tMulti.name = "TLifecycleHitchMulti";
            Save(tMulti, "TLifecycleHitchMulti.playable");
            ActivationTrack trMulti = AddActTrack(tMulti, "Act", ActivationTrack.PostPlaybackState.LeaveAsIs, 0.21, 0.03);
            TimelineClip c2 = trMulti.CreateDefaultClip();
            c2.start = 0.45;
            c2.duration = 0.10;
            EditorUtility.SetDirty(tMulti);
            GameObject multiGo = Child(p.hitchRoot.transform, "MultiDirector");
            p.hitchMultiDir = multiGo.AddComponent<PlayableDirector>();
            p.hitchMultiDir.playableAsset = tMulti;
            p.hitchMultiDir.playOnAwake = true;
            p.hitchMultiDir.extrapolationMode = DirectorWrapMode.None;
            p.hitchMultiDir.timeUpdateMode = DirectorUpdateMode.GameTime;
            p.hitchMultiDir.SetGenericBinding(trMulti, p.hitchMultiTarget);

            var tSole = ScriptableObject.CreateInstance<TimelineAsset>();
            tSole.name = "TLifecycleHitchSole";
            tSole.durationMode = TimelineAsset.DurationMode.FixedLength;
            tSole.fixedDuration = 0.50;
            Save(tSole, "TLifecycleHitchSole.playable");
            ActivationTrack trSole = AddActTrack(tSole, "Act", ActivationTrack.PostPlaybackState.LeaveAsIs, 0.21, 0.03);
            EditorUtility.SetDirty(tSole);
            GameObject soleGo = Child(p.hitchRoot.transform, "SoleDirector");
            p.hitchSoleDir = soleGo.AddComponent<PlayableDirector>();
            p.hitchSoleDir.playableAsset = tSole;
            p.hitchSoleDir.playOnAwake = true;
            p.hitchSoleDir.extrapolationMode = DirectorWrapMode.None;
            p.hitchSoleDir.timeUpdateMode = DirectorUpdateMode.GameTime;
            p.hitchSoleDir.SetGenericBinding(trSole, p.hitchSoleTarget);
        }
    }
}
