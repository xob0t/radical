using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Timeline;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class TimelineTransformPrecedenceSetup
    {
        static Animator PlainAnimator(GameObject go, bool rootMotion = false)
        {
            Animator a = go.AddComponent<Animator>();
            a.cullingMode = AnimatorCullingMode.AlwaysAnimate;
            a.updateMode = AnimatorUpdateMode.Normal;
            a.applyRootMotion = rootMotion;
            return a;
        }

        static AnimationCurve StepCurve(params Keyframe[] keys)
        {
            return Constant(new AnimationCurve(keys));
        }

        [ProbeSetup]
        static void Setup(TimelineTransformPrecedenceProbe p)
        {
            // ---- Case 1: timeline-wd-root ----
            // Initially inactive Parent activated by ActivationTrack at t=0, while AnimationTrack moves
            // ChildEarly (created before Parent) and ChildLate (created after Parent) from -4.87 to -1.67.
            // Both children have scene rest localPosition.x = -2.18 and a WriteDefaultValues=true controller
            // whose default state animates <root> localScale.x = 2 while an unplayed state binds <root> localPosition.x.
            AnimatorController wdChildCtrl;
            {
                p.wdRoot = Child(p.transform, "WdRoot");
                p.wdRoot.SetActive(false);

                var idleScaleClip = new AnimationClip { name = "TxWdIdleScale" };
                idleScaleClip.SetCurve("", typeof(Transform), "m_LocalScale.x", AnimationCurve.Constant(0f, 1f, 2f));
                idleScaleClip.SetCurve("", typeof(Transform), "m_LocalScale.y", AnimationCurve.Constant(0f, 1f, 1f));
                idleScaleClip.SetCurve("", typeof(Transform), "m_LocalScale.z", AnimationCurve.Constant(0f, 1f, 1f));
                Save(idleScaleClip, "TxWdIdleScale.anim");

                var unplayedPosClip = new AnimationClip { name = "TxWdUnplayedPos" };
                unplayedPosClip.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 99f));
                unplayedPosClip.SetCurve("", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                unplayedPosClip.SetCurve("", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                Save(unplayedPosClip, "TxWdUnplayedPos.anim");

                wdChildCtrl = NewController("TxWdChildCtrl.controller");
                AnimatorState idle = wdChildCtrl.layers[0].stateMachine.AddState("Idle");
                idle.writeDefaultValues = true;
                idle.motion = idleScaleClip;
                wdChildCtrl.layers[0].stateMachine.defaultState = idle;
                AnimatorState other = wdChildCtrl.layers[0].stateMachine.AddState("Other");
                other.writeDefaultValues = true;
                other.motion = unplayedPosClip;

                // ChildEarly created BEFORE Parent so its Animator has earlier creation order than Parent.
                GameObject childEarly = Child(p.wdRoot.transform, "ChildEarly");
                childEarly.transform.localPosition = new Vector3(-2.18f, 0.73f, 0f);
                Animator earlyAnim = PlainAnimator(childEarly);
                earlyAnim.runtimeAnimatorController = wdChildCtrl;

                GameObject parent = Child(p.wdRoot.transform, "Parent");
                Animator parentAnim = PlainAnimator(parent);

                childEarly.transform.SetParent(parent.transform, false);

                GameObject childLate = Child(parent.transform, "ChildLate");
                childLate.transform.localPosition = new Vector3(-2.18f, 0.73f, 0f);
                Animator lateAnim = PlainAnimator(childLate);
                lateAnim.runtimeAnimatorController = wdChildCtrl;

                parent.SetActive(false);

                p.wdChildEarly = childEarly.transform;
                p.wdChildLate = childLate.transform;

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TTxWdRoot";
                Save(t, "TTxWdRoot.playable");
                ActivationTrack actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac = actTrack.CreateDefaultClip();
                ac.start = 0.0;
                ac.duration = 1.0;

                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                foreach (string childName in new[] { "ChildEarly", "ChildLate" })
                {
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "m_LocalPosition.x",
                        StepCurve(new Keyframe(0f, -4.87f), new Keyframe(0.16f, -1.67f), new Keyframe(1f, -1.67f)));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "m_LocalPosition.y",
                        AnimationCurve.Constant(0f, 1f, 0.52f));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "m_LocalPosition.z",
                        AnimationCurve.Constant(0f, 1f, 0f));
                }
                EditorUtility.SetDirty(t);

                p.wdDirector = p.wdRoot.AddComponent<PlayableDirector>();
                p.wdDirector.playableAsset = t;
                p.wdDirector.playOnAwake = true;
                p.wdDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.wdDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.wdDirector.SetGenericBinding(actTrack, parent);
                p.wdDirector.SetGenericBinding(animTrack, parentAnim);
            }

            // ---- Case 2: timeline-active-root ----
            // Parent Timeline drives Child Position + Rotation, while Child Controller actively drives <root>
            // Position + Rotation + non-conflicting Scale, plus an applyRootMotion=true child with moving <root> Position.
            {
                p.activeRoot = Child(p.transform, "ActiveRoot");
                p.activeRoot.SetActive(false);

                var childActiveClip = new AnimationClip { name = "TxActiveChild" };
                childActiveClip.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 7f));
                childActiveClip.SetCurve("", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                childActiveClip.SetCurve("", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                childActiveClip.SetCurve("", typeof(Transform), "localEulerAnglesRaw.x", AnimationCurve.Constant(0f, 1f, 0f));
                childActiveClip.SetCurve("", typeof(Transform), "localEulerAnglesRaw.y", AnimationCurve.Constant(0f, 1f, 0f));
                childActiveClip.SetCurve("", typeof(Transform), "localEulerAnglesRaw.z", AnimationCurve.Constant(0f, 1f, 120f));
                childActiveClip.SetCurve("", typeof(Transform), "m_LocalScale.x", AnimationCurve.Constant(0f, 1f, 3f));
                childActiveClip.SetCurve("", typeof(Transform), "m_LocalScale.y", AnimationCurve.Constant(0f, 1f, 1f));
                childActiveClip.SetCurve("", typeof(Transform), "m_LocalScale.z", AnimationCurve.Constant(0f, 1f, 1f));
                Save(childActiveClip, "TxActiveChild.anim");

                AnimatorController childCtrl = NewController("TxActiveChildCtrl.controller");
                AnimatorState st = childCtrl.layers[0].stateMachine.AddState("Run");
                st.writeDefaultValues = true;
                st.motion = childActiveClip;
                childCtrl.layers[0].stateMachine.defaultState = st;

                var rmClip = new AnimationClip { name = "TxRootMotionChild" };
                rmClip.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Linear(0f, 0f, 1f, 10f));
                rmClip.SetCurve("", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                rmClip.SetCurve("", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                Save(rmClip, "TxRootMotionChild.anim");

                AnimatorController rmCtrl = NewController("TxRootMotionChildCtrl.controller");
                AnimatorState rmSt = rmCtrl.layers[0].stateMachine.AddState("Walk");
                rmSt.writeDefaultValues = true;
                rmSt.motion = rmClip;
                rmCtrl.layers[0].stateMachine.defaultState = rmSt;

                GameObject childEarly = Child(p.activeRoot.transform, "ChildEarly");
                Animator earlyAnim = PlainAnimator(childEarly);
                earlyAnim.runtimeAnimatorController = childCtrl;

                GameObject parent = Child(p.activeRoot.transform, "Parent");
                Animator parentAnim = PlainAnimator(parent);

                childEarly.transform.SetParent(parent.transform, false);

                GameObject childLate = Child(parent.transform, "ChildLate");
                Animator lateAnim = PlainAnimator(childLate);
                lateAnim.runtimeAnimatorController = childCtrl;

                GameObject childRm = Child(parent.transform, "ChildRM");
                Animator rmAnim = PlainAnimator(childRm, true);
                rmAnim.runtimeAnimatorController = rmCtrl;

                p.activeChildEarly = childEarly.transform;
                p.activeChildLate = childLate.transform;
                p.activeChildRootMotion = childRm.transform;

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TTxActiveRoot";
                Save(t, "TTxActiveRoot.playable");
                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                foreach (string childName in new[] { "ChildEarly", "ChildLate" })
                {
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "m_LocalPosition.x",
                        StepCurve(new Keyframe(0f, -4.87f), new Keyframe(0.10f, -1.67f), new Keyframe(1f, -1.67f)));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "m_LocalPosition.y",
                        AnimationCurve.Constant(0f, 1f, 0f));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "m_LocalPosition.z",
                        AnimationCurve.Constant(0f, 1f, 0f));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "localEulerAnglesRaw.x",
                        AnimationCurve.Constant(0f, 1f, 0f));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "localEulerAnglesRaw.y",
                        AnimationCurve.Constant(0f, 1f, 0f));
                    animTrack.infiniteClip.SetCurve(childName, typeof(Transform), "localEulerAnglesRaw.z",
                        AnimationCurve.Constant(0f, 1f, 45f));
                }
                animTrack.infiniteClip.SetCurve("ChildRM", typeof(Transform), "m_LocalPosition.x",
                    AnimationCurve.Constant(0f, 1f, -3.5f));
                animTrack.infiniteClip.SetCurve("ChildRM", typeof(Transform), "m_LocalPosition.y",
                    AnimationCurve.Constant(0f, 1f, 0f));
                animTrack.infiniteClip.SetCurve("ChildRM", typeof(Transform), "m_LocalPosition.z",
                    AnimationCurve.Constant(0f, 1f, 0f));
                EditorUtility.SetDirty(t);

                p.activeDirector = p.activeRoot.AddComponent<PlayableDirector>();
                p.activeDirector.playableAsset = t;
                p.activeDirector.playOnAwake = true;
                p.activeDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.activeDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.activeDirector.SetGenericBinding(animTrack, parentAnim);
            }

            // ---- Case 3: timeline-sub-default-capture ----
            // Inactive Parent enabled by ActivationTrack at t=0; AnimationTrack writes ChildWd/Sub and ChildAct/Sub
            // to -4.87 at t=0. ChildWd has WriteDefaultValues=true (rest pose -2.18, unplayed clip binds Sub);
            // ChildAct actively drives Sub to 7.0. Both verify pre-Timeline default capture AND that Child Controller
            // beats Parent Timeline on non-root Child/Sub.
            {
                p.subRoot = Child(p.transform, "SubRoot");
                p.subRoot.SetActive(false);

                var emptyClip = new AnimationClip { name = "TxSubEmpty" };
                Save(emptyClip, "TxSubEmpty.anim");

                var unplayedSubClip = new AnimationClip { name = "TxSubUnplayed" };
                unplayedSubClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 99f));
                unplayedSubClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                unplayedSubClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                Save(unplayedSubClip, "TxSubUnplayed.anim");

                AnimatorController wdSubCtrl = NewController("TxSubWdCtrl.controller");
                AnimatorState wdIdle = wdSubCtrl.layers[0].stateMachine.AddState("Idle");
                wdIdle.writeDefaultValues = true;
                wdIdle.motion = emptyClip;
                wdSubCtrl.layers[0].stateMachine.defaultState = wdIdle;
                AnimatorState wdOther = wdSubCtrl.layers[0].stateMachine.AddState("Other");
                wdOther.writeDefaultValues = true;
                wdOther.motion = unplayedSubClip;

                var activeSubClip = new AnimationClip { name = "TxSubActive" };
                activeSubClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 7f));
                activeSubClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                activeSubClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                Save(activeSubClip, "TxSubActive.anim");

                AnimatorController actSubCtrl = NewController("TxSubActCtrl.controller");
                AnimatorState actSt = actSubCtrl.layers[0].stateMachine.AddState("Run");
                actSt.writeDefaultValues = true;
                actSt.motion = activeSubClip;
                actSubCtrl.layers[0].stateMachine.defaultState = actSt;

                GameObject parent = Child(p.subRoot.transform, "Parent");
                Animator parentAnim = PlainAnimator(parent);

                GameObject childWd = Child(parent.transform, "ChildWd");
                Animator childWdAnim = PlainAnimator(childWd);
                childWdAnim.runtimeAnimatorController = wdSubCtrl;
                GameObject subWd = Child(childWd.transform, "Sub");
                subWd.transform.localPosition = new Vector3(-2.18f, 0f, 0f);

                GameObject childAct = Child(parent.transform, "ChildAct");
                Animator childActAnim = PlainAnimator(childAct);
                childActAnim.runtimeAnimatorController = actSubCtrl;
                GameObject subAct = Child(childAct.transform, "Sub");
                subAct.transform.localPosition = new Vector3(-2.18f, 0f, 0f);

                parent.SetActive(false);

                p.subWdTarget = subWd.transform;
                p.subActiveTarget = subAct.transform;

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TTxSubDefault";
                Save(t, "TTxSubDefault.playable");
                ActivationTrack actTrack = t.CreateTrack<ActivationTrack>(null, "Act");
                TimelineClip ac = actTrack.CreateDefaultClip();
                ac.start = 0.0;
                ac.duration = 1.0;

                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                foreach (string subPath in new[] { "ChildWd/Sub", "ChildAct/Sub" })
                {
                    animTrack.infiniteClip.SetCurve(subPath, typeof(Transform), "m_LocalPosition.x",
                        AnimationCurve.Constant(0f, 1f, -4.87f));
                    animTrack.infiniteClip.SetCurve(subPath, typeof(Transform), "m_LocalPosition.y",
                        AnimationCurve.Constant(0f, 1f, 0f));
                    animTrack.infiniteClip.SetCurve(subPath, typeof(Transform), "m_LocalPosition.z",
                        AnimationCurve.Constant(0f, 1f, 0f));
                }
                EditorUtility.SetDirty(t);

                p.subDirector = p.subRoot.AddComponent<PlayableDirector>();
                p.subDirector.playableAsset = t;
                p.subDirector.playOnAwake = true;
                p.subDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.subDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.subDirector.SetGenericBinding(actTrack, parent);
                p.subDirector.SetGenericBinding(animTrack, parentAnim);
            }

            // ---- Case 4: ctrl-vs-ctrl (controllers created at runtime in Awake for exact creation order) ----
            {
                var parentClip = new AnimationClip { name = "TxCtrlParent" };
                parentClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 55f));
                parentClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                parentClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                parentClip.SetCurve("Child/Sub", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 55f));
                parentClip.SetCurve("Child/Sub", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                parentClip.SetCurve("Child/Sub", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                parentClip.SetCurve("Child", typeof(TimelineTransformPrecedenceValue), "val", AnimationCurve.Constant(0f, 1f, 55f));
                Save(parentClip, "TxCtrlParent.anim");

                AnimatorController parentCtrl = NewController("TxCtrlParent.controller");
                AnimatorState pSt = parentCtrl.layers[0].stateMachine.AddState("Run");
                pSt.writeDefaultValues = true;
                pSt.motion = parentClip;
                parentCtrl.layers[0].stateMachine.defaultState = pSt;

                var childClip = new AnimationClip { name = "TxCtrlChild" };
                childClip.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 70f));
                childClip.SetCurve("", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                childClip.SetCurve("", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                childClip.SetCurve("", typeof(Transform), "m_LocalScale.x", AnimationCurve.Constant(0f, 1f, 2.5f));
                childClip.SetCurve("", typeof(Transform), "m_LocalScale.y", AnimationCurve.Constant(0f, 1f, 1f));
                childClip.SetCurve("", typeof(Transform), "m_LocalScale.z", AnimationCurve.Constant(0f, 1f, 1f));
                childClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 70f));
                childClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                childClip.SetCurve("Sub", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                childClip.SetCurve("", typeof(TimelineTransformPrecedenceValue), "val", AnimationCurve.Constant(0f, 1f, 70f));
                Save(childClip, "TxCtrlChild.anim");

                AnimatorController childCtrl = NewController("TxCtrlChild.controller");
                AnimatorState cSt = childCtrl.layers[0].stateMachine.AddState("Run");
                cSt.writeDefaultValues = true;
                cSt.motion = childClip;
                childCtrl.layers[0].stateMachine.defaultState = cSt;

                p.ctrlParentAsset = parentCtrl;
                p.ctrlChildAsset = childCtrl;
            }

            // ---- Case 5: ctrl-wd-default-capture (controller-only WD default capture, both creation orders) ----
            {
                var wdParentClip = new AnimationClip { name = "TxCtrlWdParent" };
                wdParentClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 55f));
                wdParentClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                wdParentClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                Save(wdParentClip, "TxCtrlWdParent.anim");

                AnimatorController wdParentCtrl = NewController("TxCtrlWdParent.controller");
                AnimatorState ps = wdParentCtrl.layers[0].stateMachine.AddState("Run");
                ps.writeDefaultValues = true;
                ps.motion = wdParentClip;
                wdParentCtrl.layers[0].stateMachine.defaultState = ps;

                p.wdParentCtrlAsset = wdParentCtrl;
                p.wdChildCtrlAsset = wdChildCtrl;
            }

            // ---- Case 6: disable-while-claimed ----
            // Previously running Child Animator (writeDefaultValuesOnDisable=true, keepAnimatorStateOnDisable=false,
            // rest localPosition.x=-2.18, active curve=7.0) disabled on the same frame an ancestor Timeline or
            // ancestor Controller writes Child.localPosition.x=-1.67 / 55.0.
            {
                p.disableRoot = Child(p.transform, "DisableRoot");
                p.disableRoot.SetActive(false);

                var childPos7 = new AnimationClip { name = "TxDisChild7" };
                childPos7.SetCurve("", typeof(Transform), "m_LocalPosition.x", AnimationCurve.Constant(0f, 1f, 7f));
                childPos7.SetCurve("", typeof(Transform), "m_LocalPosition.y", AnimationCurve.Constant(0f, 1f, 0f));
                childPos7.SetCurve("", typeof(Transform), "m_LocalPosition.z", AnimationCurve.Constant(0f, 1f, 0f));
                Save(childPos7, "TxDisChild7.anim");

                AnimatorController disChildCtrl = NewController("TxDisChildCtrl.controller");
                AnimatorState ds = disChildCtrl.layers[0].stateMachine.AddState("Run");
                ds.writeDefaultValues = true;
                ds.motion = childPos7;
                disChildCtrl.layers[0].stateMachine.defaultState = ds;

                // 6a: Timeline starts at frame 4, sets ChildAct pos=-1.67 & m_IsActive=0.
                GameObject tlParent = Child(p.disableRoot.transform, "TlParent");
                Animator tlParentAnim = PlainAnimator(tlParent);

                GameObject tlChild = Child(tlParent.transform, "ChildAct");
                tlChild.transform.localPosition = new Vector3(-2.18f, 0f, 0f);
                Animator tlChildAnim = PlainAnimator(tlChild);
                tlChildAnim.runtimeAnimatorController = disChildCtrl;
                tlChildAnim.writeDefaultValuesOnDisable = true;
                tlChildAnim.keepAnimatorStateOnDisable = false;

                p.disableTlChild = tlChild.transform;

                var t = ScriptableObject.CreateInstance<TimelineAsset>();
                t.name = "TTxDisableClaimed";
                Save(t, "TTxDisableClaimed.playable");
                AnimationTrack animTrack = t.CreateTrack<AnimationTrack>(null, "Anim");
                animTrack.CreateInfiniteClip("Recorded");
                animTrack.infiniteClip.SetCurve("ChildAct", typeof(Transform), "m_LocalPosition.x",
                    AnimationCurve.Constant(0f, 1f, -1.67f));
                animTrack.infiniteClip.SetCurve("ChildAct", typeof(Transform), "m_LocalPosition.y",
                    AnimationCurve.Constant(0f, 1f, 0f));
                animTrack.infiniteClip.SetCurve("ChildAct", typeof(Transform), "m_LocalPosition.z",
                    AnimationCurve.Constant(0f, 1f, 0f));
                animTrack.infiniteClip.SetCurve("ChildAct", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 0f), new Keyframe(1f, 0f)));
                EditorUtility.SetDirty(t);

                p.disableTlDirector = tlParent.AddComponent<PlayableDirector>();
                p.disableTlDirector.playableAsset = t;
                p.disableTlDirector.playOnAwake = false;
                p.disableTlDirector.extrapolationMode = DirectorWrapMode.Hold;
                p.disableTlDirector.timeUpdateMode = DirectorUpdateMode.GameTime;
                p.disableTlDirector.SetGenericBinding(animTrack, tlParentAnim);

                // 6c: Parent AnimatorController holds Child active until t=0.08 (frame 4), then sets pos=55 & m_IsActive=0.
                var ctrlDisClip = new AnimationClip { name = "TxDisCtrlParent" };
                ctrlDisClip.SetCurve("Child", typeof(GameObject), "m_IsActive",
                    StepCurve(new Keyframe(0f, 1f), new Keyframe(0.08f, 0f), new Keyframe(1f, 0f)));
                ctrlDisClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.x",
                    StepCurve(new Keyframe(0f, 33f), new Keyframe(0.08f, 55f), new Keyframe(1f, 55f)));
                ctrlDisClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.y",
                    AnimationCurve.Constant(0f, 1f, 0f));
                ctrlDisClip.SetCurve("Child", typeof(Transform), "m_LocalPosition.z",
                    AnimationCurve.Constant(0f, 1f, 0f));
                Save(ctrlDisClip, "TxDisCtrlParent.anim");

                AnimatorController ctrlDisCtrl = NewController("TxDisCtrlParent.controller");
                AnimatorState cds = ctrlDisCtrl.layers[0].stateMachine.AddState("Run");
                cds.writeDefaultValues = true;
                cds.motion = ctrlDisClip;
                ctrlDisCtrl.layers[0].stateMachine.defaultState = cds;

                GameObject ctrlParent = Child(p.disableRoot.transform, "CtrlParent");
                Animator ctrlParentAnim = PlainAnimator(ctrlParent);
                ctrlParentAnim.runtimeAnimatorController = ctrlDisCtrl;
                GameObject ctrlChild = Child(ctrlParent.transform, "Child");
                ctrlChild.transform.localPosition = new Vector3(-2.18f, 0f, 0f);
                Animator ctrlChildAnim = PlainAnimator(ctrlChild);
                ctrlChildAnim.runtimeAnimatorController = disChildCtrl;
                ctrlChildAnim.writeDefaultValuesOnDisable = true;
                ctrlChildAnim.keepAnimatorStateOnDisable = false;
                p.disableCtrlChild = ctrlChild.transform;
            }
        }
    }
}
