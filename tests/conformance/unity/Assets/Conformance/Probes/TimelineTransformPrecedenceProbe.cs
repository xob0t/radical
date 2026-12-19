using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-transform-precedence")]
    public class TimelineTransformPrecedenceProbe : Probe
    {
        // Case 1: timeline-wd-root
        public GameObject wdRoot;
        public PlayableDirector wdDirector;
        public Transform wdChildEarly, wdChildLate;

        // Case 2: timeline-active-root
        public GameObject activeRoot;
        public PlayableDirector activeDirector;
        public Transform activeChildEarly, activeChildLate, activeChildRootMotion;

        // Case 3: timeline-sub-default-capture
        public GameObject subRoot;
        public PlayableDirector subDirector;
        public Transform subWdTarget, subActiveTarget;

        // Case 4: ctrl-vs-ctrl (runtime-created so Parent-first vs Child-first creation order is exact)
        public RuntimeAnimatorController ctrlParentAsset;
        public RuntimeAnimatorController ctrlChildAsset;
        Animator ctrlParentEarlyAnim, ctrlParentLateAnim;
        Transform ctrlChildEarly, ctrlSubEarly;
        Transform ctrlChildLate, ctrlSubLate;
        TimelineTransformPrecedenceValue ctrlValEarly, ctrlValLate;

        // Case 5: ctrl-wd-default-capture (controller-only WD default capture in both creation orders, Normal + Fixed)
        public RuntimeAnimatorController wdChildCtrlAsset;
        public RuntimeAnimatorController wdParentCtrlAsset;
        Animator wdCtrlParentEarly, wdCtrlParentLate;
        Animator wdCtrlParentFixedEarly, wdCtrlParentFixedLate;
        Transform wdCtrlChildEarly, wdCtrlChildLate;
        Transform wdCtrlChildFixedEarly, wdCtrlChildFixedLate;

        // Case 6: disable-while-claimed (writeDefaultValuesOnDisable=true when Timeline/Controller disables Child)
        public GameObject disableRoot;
        public PlayableDirector disableTlDirector;
        public Transform disableTlChild, disableCtrlChild;

        public override int Frames { get { return 40; } }

        static Animator AddPlainAnimator(GameObject go, RuntimeAnimatorController ctrl, AnimatorUpdateMode mode)
        {
            Animator a = go.AddComponent<Animator>();
            a.cullingMode = AnimatorCullingMode.AlwaysAnimate;
            a.updateMode = mode;
            a.applyRootMotion = false;
            a.runtimeAnimatorController = ctrl;
            return a;
        }

        void BuildRuntimeCtrlVsCtrl()
        {
            // Pair A: hierarchy built first, then Parent Animator added BEFORE Child Animator
            // (Parent.creation < Child.creation -> generic val = 70, Transforms = 55)
            GameObject parentA = new GameObject("ParentEarly");
            parentA.transform.SetParent(transform, false);
            GameObject childA = new GameObject("Child");
            childA.transform.SetParent(parentA.transform, false);
            ctrlValEarly = childA.AddComponent<TimelineTransformPrecedenceValue>();
            GameObject subA = new GameObject("Sub");
            subA.transform.SetParent(childA.transform, false);
            ctrlParentEarlyAnim = AddPlainAnimator(parentA, ctrlParentAsset, AnimatorUpdateMode.Normal);
            AddPlainAnimator(childA, ctrlChildAsset, AnimatorUpdateMode.Normal);
            ctrlChildEarly = childA.transform;
            ctrlSubEarly = subA.transform;

            // Pair B: hierarchy built first, then Child Animator added BEFORE Parent Animator
            // (Child.creation < Parent.creation -> generic val = 55, Transforms = 55)
            GameObject parentB = new GameObject("ParentLate");
            parentB.transform.SetParent(transform, false);
            GameObject childB = new GameObject("Child");
            childB.transform.SetParent(parentB.transform, false);
            ctrlValLate = childB.AddComponent<TimelineTransformPrecedenceValue>();
            GameObject subB = new GameObject("Sub");
            subB.transform.SetParent(childB.transform, false);
            AddPlainAnimator(childB, ctrlChildAsset, AnimatorUpdateMode.Normal);
            ctrlParentLateAnim = AddPlainAnimator(parentB, ctrlParentAsset, AnimatorUpdateMode.Normal);
            ctrlChildLate = childB.transform;
            ctrlSubLate = subB.transform;
        }

        void BuildRuntimeCtrlWdPair(string prefix, AnimatorUpdateMode mode,
            out Animator pEarly, out Transform cEarly, out Animator pLate, out Transform cLate)
        {
            // Parent Animator added BEFORE Child Animator
            GameObject pa = new GameObject(prefix + "ParentEarly");
            pa.transform.SetParent(transform, false);
            GameObject ca = new GameObject("Child");
            ca.transform.SetParent(pa.transform, false);
            ca.transform.localPosition = new Vector3(-2.18f, 0.73f, 0f);
            pEarly = AddPlainAnimator(pa, wdParentCtrlAsset, mode);
            AddPlainAnimator(ca, wdChildCtrlAsset, mode);
            cEarly = ca.transform;

            // Child Animator added BEFORE Parent Animator
            GameObject pb = new GameObject(prefix + "ParentLate");
            pb.transform.SetParent(transform, false);
            GameObject cb = new GameObject("Child");
            cb.transform.SetParent(pb.transform, false);
            cb.transform.localPosition = new Vector3(-2.18f, 0.73f, 0f);
            AddPlainAnimator(cb, wdChildCtrlAsset, mode);
            pLate = AddPlainAnimator(pb, wdParentCtrlAsset, mode);
            cLate = cb.transform;
        }

        void Awake()
        {
            if (Conf.Case == "timeline-wd-root") wdRoot.SetActive(true);
            else if (Conf.Case == "timeline-active-root") activeRoot.SetActive(true);
            else if (Conf.Case == "timeline-sub-default-capture") subRoot.SetActive(true);
            else if (Conf.Case == "ctrl-vs-ctrl") BuildRuntimeCtrlVsCtrl();
            else if (Conf.Case == "ctrl-wd-default-capture")
            {
                BuildRuntimeCtrlWdPair("Norm", AnimatorUpdateMode.Normal,
                    out wdCtrlParentEarly, out wdCtrlChildEarly, out wdCtrlParentLate, out wdCtrlChildLate);
                BuildRuntimeCtrlWdPair("Fixed", AnimatorUpdateMode.Fixed,
                    out wdCtrlParentFixedEarly, out wdCtrlChildFixedEarly, out wdCtrlParentFixedLate, out wdCtrlChildFixedLate);
            }
            else if (Conf.Case == "disable-while-claimed") disableRoot.SetActive(true);
        }

        protected override void Step()
        {
            if (Conf.Case == "timeline-wd-root")
            {
                if (Frame == 18) wdDirector.Stop();
                if (Frame == 24) Finish();
            }
            else if (Conf.Case == "timeline-active-root")
            {
                if (Frame == 12) activeDirector.Stop();
                if (Frame == 18) Finish();
            }
            else if (Conf.Case == "timeline-sub-default-capture")
            {
                if (Frame == 14) Finish();
            }
            else if (Conf.Case == "ctrl-vs-ctrl")
            {
                if (Frame == 8)
                {
                    ctrlParentEarlyAnim.enabled = false;
                    ctrlParentLateAnim.enabled = false;
                }
                if (Frame == 14) Finish();
            }
            else if (Conf.Case == "ctrl-wd-default-capture")
            {
                if (Frame == 6)
                {
                    wdCtrlParentEarly.enabled = false;
                    wdCtrlParentLate.enabled = false;
                    wdCtrlParentFixedEarly.enabled = false;
                    wdCtrlParentFixedLate.enabled = false;
                }
                if (Frame == 12) Finish();
            }
            else if (Conf.Case == "disable-while-claimed")
            {
                if (Frame == 4) disableTlDirector.Play();
                if (Frame == 12) Finish();
            }
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            if (Conf.Case == "timeline-wd-root")
            {
                Conf.Add("ex", Conf.F(wdChildEarly.localPosition.x));
                Conf.Add("esx", Conf.F(wdChildEarly.localScale.x));
                Conf.Add("lx", Conf.F(wdChildLate.localPosition.x));
                Conf.Add("lsx", Conf.F(wdChildLate.localScale.x));
            }
            else if (Conf.Case == "timeline-active-root")
            {
                Conf.Add("ex", Conf.F(activeChildEarly.localPosition.x));
                Conf.Add("erz", Conf.F(activeChildEarly.localRotation.z));
                Conf.Add("erw", Conf.F(activeChildEarly.localRotation.w));
                Conf.Add("esx", Conf.F(activeChildEarly.localScale.x));
                Conf.Add("lx", Conf.F(activeChildLate.localPosition.x));
                Conf.Add("lrz", Conf.F(activeChildLate.localRotation.z));
                Conf.Add("lrw", Conf.F(activeChildLate.localRotation.w));
                Conf.Add("lsx", Conf.F(activeChildLate.localScale.x));
                Conf.Add("rmx", Conf.F(activeChildRootMotion.localPosition.x));
            }
            else if (Conf.Case == "timeline-sub-default-capture")
            {
                Conf.Add("wdx", Conf.F(subWdTarget.localPosition.x));
                Conf.Add("actx", Conf.F(subActiveTarget.localPosition.x));
            }
            else if (Conf.Case == "ctrl-vs-ctrl")
            {
                Conf.Add("ecx", Conf.F(ctrlChildEarly.localPosition.x));
                Conf.Add("ecsx", Conf.F(ctrlChildEarly.localScale.x));
                Conf.Add("esubx", Conf.F(ctrlSubEarly.localPosition.x));
                Conf.Add("eval", Conf.F(ctrlValEarly.val));
                Conf.Add("lcx", Conf.F(ctrlChildLate.localPosition.x));
                Conf.Add("lcsx", Conf.F(ctrlChildLate.localScale.x));
                Conf.Add("lsubx", Conf.F(ctrlSubLate.localPosition.x));
                Conf.Add("lval", Conf.F(ctrlValLate.val));
            }
            else if (Conf.Case == "ctrl-wd-default-capture")
            {
                Conf.Add("nex", Conf.F(wdCtrlChildEarly.localPosition.x));
                Conf.Add("nesx", Conf.F(wdCtrlChildEarly.localScale.x));
                Conf.Add("nlx", Conf.F(wdCtrlChildLate.localPosition.x));
                Conf.Add("nlsx", Conf.F(wdCtrlChildLate.localScale.x));
                Conf.Add("fex", Conf.F(wdCtrlChildFixedEarly.localPosition.x));
                Conf.Add("fesx", Conf.F(wdCtrlChildFixedEarly.localScale.x));
                Conf.Add("flx", Conf.F(wdCtrlChildFixedLate.localPosition.x));
                Conf.Add("flsx", Conf.F(wdCtrlChildFixedLate.localScale.x));
            }
            else if (Conf.Case == "disable-while-claimed")
            {
                Conf.Add("tlAct", Conf.B(disableTlChild.gameObject.activeSelf));
                Conf.Add("tlx", Conf.F(disableTlChild.localPosition.x));
                Conf.Add("ctrlAct", Conf.B(disableCtrlChild.gameObject.activeSelf));
                Conf.Add("ctrlx", Conf.F(disableCtrlChild.localPosition.x));
            }
            Conf.End();
        }
    }
}
