using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineActivationSetup
    {
        static GameObject LoggedChild(Transform parent, string name, bool active, TimelineActivationProbe owner, string label)
        {
            GameObject go = Child(parent, name);
            var log = go.AddComponent<TimelineActivationLog>();
            log.owner = owner;
            log.label = label;
            go.SetActive(active);
            return go;
        }

        static AnimationCurve StepCurve(params Keyframe[] keys)
        {
            return Constant(new AnimationCurve(keys));
        }

        static Animator PlainAnimator(GameObject go)
        {
            Animator a = go.AddComponent<Animator>();
            a.cullingMode = AnimatorCullingMode.AlwaysAnimate;
            a.updateMode = AnimatorUpdateMode.Normal;
            a.applyRootMotion = false;
            return a;
        }

        static void BuildActivationOrderCase(
            TimelineActivationProbe p, string rootName, string assetName, bool animFirst,
            double actStart, double actDuration, bool manualMode,
            out GameObject root, out PlayableDirector dir, out GameObject parent,
            out GameObject eyeOn, out GameObject eyeOff)
        {
            root = Child(p.transform, rootName);
            root.SetActive(false);

            parent = Child(root.transform, "Parent");
            Animator anim = PlainAnimator(parent);
            eyeOn = LoggedChild(parent.transform, "EyeOn", true, p, "EyeOn");
            eyeOff = LoggedChild(parent.transform, "EyeOff", false, p, "EyeOff");
            parent.SetActive(false);

            var t = ScriptableObject.CreateInstance<TimelineAsset>();
            t.name = assetName;
            Save(t, assetName + ".playable");

            ActivationTrack actTrack = null;
            AnimationTrack animTrack = null;

            if (!animFirst)
            {
                actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac = actTrack.CreateDefaultClip();
                ac.start = actStart;
                ac.duration = actDuration;
            }

            animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
            animTrack.CreateInfiniteClip("Recorded");
            animTrack.infiniteClip.SetCurve("EyeOn", typeof(GameObject), "m_IsActive",
                StepCurve(new Keyframe(0f, 0f), new Keyframe(0.50f, 1f), new Keyframe(0.75f, 1f)));
            animTrack.infiniteClip.SetCurve("EyeOff", typeof(GameObject), "m_IsActive",
                StepCurve(new Keyframe(0f, 1f), new Keyframe(0.50f, 0f), new Keyframe(0.75f, 0f)));

            if (animFirst)
            {
                actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac = actTrack.CreateDefaultClip();
                ac.start = actStart;
                ac.duration = actDuration;
            }

            EditorUtility.SetDirty(t);

            dir = root.AddComponent<PlayableDirector>();
            dir.playableAsset = t;
            dir.playOnAwake = !manualMode;
            dir.extrapolationMode = DirectorWrapMode.Hold;
            dir.timeUpdateMode = manualMode ? DirectorUpdateMode.Manual : DirectorUpdateMode.GameTime;
            dir.SetGenericBinding(actTrack, parent);
            dir.SetGenericBinding(animTrack, anim);
        }

        [ProbeSetup]
        static void Setup(TimelineActivationProbe p)
        {
            BuildActivationOrderCase(p, "ActThenAnim", "TActThenAnim", false, 0.20, 0.55, false,
                out p.actThenAnimRoot, out p.actThenAnimDirector, out p.actThenAnimParent,
                out p.actThenAnimEyeOn, out p.actThenAnimEyeOff);

            BuildActivationOrderCase(p, "AnimThenAct", "TAnimThenAct", true, 0.20, 0.55, false,
                out p.animThenActRoot, out p.animThenActDirector, out p.animThenActParent,
                out p.animThenActEyeOn, out p.animThenActEyeOff);

            BuildActivationOrderCase(p, "ActAtZero", "TActAtZero", false, 0.00, 0.75, false,
                out p.actAtZeroRoot, out p.actAtZeroDirector, out p.actAtZeroParent,
                out p.actAtZeroEyeOn, out p.actAtZeroEyeOff);

            // Reverse case: parent starts active, ActivationTrack turns it OFF at 0.20,
            // while AnimationTrack turns EyeOff ON at 0.20.
            {
                p.reverseRoot = Child(p.transform, "Reverse");
                p.reverseRoot.SetActive(false);
                p.reverseParent = Child(p.reverseRoot.transform, "Parent");
                Animator anim = PlainAnimator(p.reverseParent);
                p.reverseEyeOff = LoggedChild(p.reverseParent.transform, "EyeOff", false, p, "EyeOff");

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TReverse";
                Save(t, "TReverse.playable");
                ActivationTrack actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac = actTrack.CreateDefaultClip();
                ac.start = 0.0;
                ac.duration = 0.20;
                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                animTrack.infiniteClip.SetCurve("EyeOff", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 0f), new Keyframe(0.20f, 1f), new Keyframe(0.75f, 1f)));
                EditorUtility.SetDirty(t);

                p.reverseDirector = p.reverseRoot.AddComponent<PlayableDirector>();
                p.reverseDirector.playableAsset = t;
                p.reverseDirector.playOnAwake = true;
                p.reverseDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.reverseDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.reverseDirector.SetGenericBinding(actTrack, p.reverseParent);
                p.reverseDirector.SetGenericBinding(animTrack, anim);
            }

            // Inactive parent with no ActivationTrack: does AnimationTrack mutate children while parent is inactive?
            {
                p.inactiveNoActRoot = Child(p.transform, "InactiveNoAct");
                p.inactiveNoActRoot.SetActive(false);
                p.inactiveNoActParent = Child(p.inactiveNoActRoot.transform, "Parent");
                Animator anim = PlainAnimator(p.inactiveNoActParent);
                p.inactiveNoActEyeOn = LoggedChild(p.inactiveNoActParent.transform, "EyeOn", true, p, "EyeOn");
                p.inactiveNoActParent.SetActive(false);

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TInactiveNoAct";
                Save(t, "TInactiveNoAct.playable");
                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                animTrack.infiniteClip.SetCurve("EyeOn", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 0f), new Keyframe(0.50f, 1f), new Keyframe(0.75f, 1f)));
                animTrack.infiniteClip.SetCurve("EyeOn", typeof(Transform), "m_LocalPosition.x",
                    AnimationCurve.Constant(0f, 0.75f, 5f));
                EditorUtility.SetDirty(t);

                p.inactiveNoActDirector = p.inactiveNoActRoot.AddComponent<PlayableDirector>();
                p.inactiveNoActDirector.playableAsset = t;
                p.inactiveNoActDirector.playOnAwake = true;
                p.inactiveNoActDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.inactiveNoActDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.inactiveNoActDirector.SetGenericBinding(animTrack, anim);
            }

            // Manual Evaluate()
            {
                GameObject unusedOff;
                BuildActivationOrderCase(p, "ManualEval", "TManualEval", false, 0.20, 0.55, true,
                    out p.manualEvalRoot, out p.manualEvalDirector, out p.manualEvalParent,
                    out p.manualEvalEyeOn, out unusedOff);
            }

            // Pulse / OFF-gap step-over check (Timeline AnimationTrack + AnimatorController side-by-side)
            {
                p.pulseRoot = Child(p.transform, "Pulse");
                p.pulseRoot.SetActive(false);

                var pulseClip = new AnimationClip { name = "PulseClip" };
                pulseClip.SetCurve("CandleGap", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 1f), new Keyframe(0.21f, 0f), new Keyframe(0.24f, 1f), new Keyframe(0.60f, 1f)));
                pulseClip.SetCurve("CandlePulse", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 0f), new Keyframe(0.21f, 1f), new Keyframe(0.24f, 0f), new Keyframe(0.60f, 0f)));
                Save(pulseClip, "PulseClip.anim");

                GameObject tlParent = Child(p.pulseRoot.transform, "TlParent");
                Animator tlAnim = PlainAnimator(tlParent);
                p.pulseCandleGap = LoggedChild(tlParent.transform, "CandleGap", false, p, "TlGap");
                p.pulseCandlePulse = LoggedChild(tlParent.transform, "CandlePulse", false, p, "TlPulse");

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TPulse";
                Save(t, "TPulse.playable");
                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                TimelineClip c = animTrack.CreateClip(pulseClip);
                c.start = 0;
                c.duration = 0.60;
                EditorUtility.SetDirty(t);

                p.pulseDirector = p.pulseRoot.AddComponent<PlayableDirector>();
                p.pulseDirector.playableAsset = t;
                p.pulseDirector.playOnAwake = true;
                p.pulseDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.pulseDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.pulseDirector.SetGenericBinding(animTrack, tlAnim);

                AnimatorController ctrl = NewController("PulseCtrl.controller");
                ctrl.layers[0].stateMachine.defaultState = ctrl.layers[0].stateMachine.AddState("Play");
                ctrl.layers[0].stateMachine.defaultState.motion = pulseClip;

                GameObject ctrlParent = Child(p.pulseRoot.transform, "CtrlParent");
                Animator ctrlAnim = PlainAnimator(ctrlParent);
                ctrlAnim.runtimeAnimatorController = ctrl;
                p.ctrlCandleGap = LoggedChild(ctrlParent.transform, "CandleGap", false, p, "CtrlGap");
                p.ctrlCandlePulse = LoggedChild(ctrlParent.transform, "CandlePulse", false, p, "CtrlPulse");
            }

            // Sub-controller inside a Timeline-activated + AnimationTrack-hidden child (exact MirrorRoom pattern!)
            {
                p.subCtrlRoot = Child(p.transform, "SubCtrl");
                p.subCtrlRoot.SetActive(false);

                var emitterOnClip = new AnimationClip { name = "EmitterOn" };
                emitterOnClip.SetCurve("Emitter", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 1f), new Keyframe(1f, 1f)));
                Save(emitterOnClip, "EmitterOn.anim");

                AnimatorController subCtrlAsset = NewController("SubEmitterCtrl.controller");
                subCtrlAsset.layers[0].stateMachine.defaultState = subCtrlAsset.layers[0].stateMachine.AddState("Play");
                subCtrlAsset.layers[0].stateMachine.defaultState.motion = emitterOnClip;

                // Create one sub-controller BEFORE Parent so its creation order is earlier than Parent's Animator
                GameObject earlySub = Child(p.subCtrlRoot.transform, "SubEarly");
                Animator earlyAnim = PlainAnimator(earlySub);
                earlyAnim.runtimeAnimatorController = subCtrlAsset;
                p.subCtrlEarlyEmitter = LoggedChild(earlySub.transform, "Emitter", false, p, "EarlyEmitter");

                p.subCtrlParent = Child(p.subCtrlRoot.transform, "Parent");
                Animator parentAnim = PlainAnimator(p.subCtrlParent);
                p.subCtrlChild = LoggedChild(p.subCtrlParent.transform, "Child", true, p, "Child");

                earlySub.transform.SetParent(p.subCtrlChild.transform, false);

                GameObject lateSub = Child(p.subCtrlChild.transform, "SubLate");
                Animator lateAnim = PlainAnimator(lateSub);
                lateAnim.runtimeAnimatorController = subCtrlAsset;
                p.subCtrlEmitter = LoggedChild(lateSub.transform, "Emitter", false, p, "LateEmitter");

                p.subCtrlParent.SetActive(false);

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TSubCtrl";
                Save(t, "TSubCtrl.playable");
                ActivationTrack actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac = actTrack.CreateDefaultClip();
                ac.start = 0.20;
                ac.duration = 0.55;
                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                animTrack.infiniteClip.SetCurve("Child", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 0f), new Keyframe(0.50f, 1f), new Keyframe(0.75f, 1f)));
                EditorUtility.SetDirty(t);

                p.subCtrlDirector = p.subCtrlRoot.AddComponent<PlayableDirector>();
                p.subCtrlDirector.playableAsset = t;
                p.subCtrlDirector.playOnAwake = true;
                p.subCtrlDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.subCtrlDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.subCtrlDirector.SetGenericBinding(actTrack, p.subCtrlParent);
                p.subCtrlDirector.SetGenericBinding(animTrack, parentAnim);

                // Case act-only-ctrl: ActivationTrack activates Parent at 0.20, NO AnimationTrack.
                // SubCtrl's AnimatorController fires Emitter on frame 11.
                p.actOnlyCtrlRoot = Child(p.transform, "ActOnlyCtrl");
                p.actOnlyCtrlRoot.SetActive(false);
                p.actOnlyCtrlParent = Child(p.actOnlyCtrlRoot.transform, "Parent");
                GameObject sub2 = Child(p.actOnlyCtrlParent.transform, "Sub");
                Animator a2 = PlainAnimator(sub2);
                a2.runtimeAnimatorController = subCtrlAsset;
                p.actOnlyCtrlEmitter = LoggedChild(sub2.transform, "Emitter", false, p, "ActOnlyEmitter");
                p.actOnlyCtrlParent.SetActive(false);

                var t2 = ScriptableObject.CreateInstance<TimelineAsset>();
                t2.name = "TActOnlyCtrl";
                Save(t2, "TActOnlyCtrl.playable");
                ActivationTrack act2 = t2.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac2 = act2.CreateDefaultClip();
                ac2.start = 0.20;
                ac2.duration = 0.55;
                EditorUtility.SetDirty(t2);
                p.actOnlyCtrlDirector = p.actOnlyCtrlRoot.AddComponent<PlayableDirector>();
                p.actOnlyCtrlDirector.playableAsset = t2;
                p.actOnlyCtrlDirector.playOnAwake = true;
                p.actOnlyCtrlDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.actOnlyCtrlDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.actOnlyCtrlDirector.SetGenericBinding(act2, p.actOnlyCtrlParent);
            }
        }
    }
}
