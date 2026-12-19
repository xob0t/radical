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

        // Case 4: ctrl-vs-ctrl
        public GameObject ctrlRoot;
        public Animator ctrlParentEarlyAnim, ctrlParentLateAnim;
        public Transform ctrlChildEarly, ctrlSubEarly;
        public Transform ctrlChildLate, ctrlSubLate;
        public TimelineTransformPrecedenceValue ctrlValEarly, ctrlValLate;

        public override int Frames { get { return 40; } }

        void Awake()
        {
            if (Conf.Case == "timeline-wd-root") wdRoot.SetActive(true);
            else if (Conf.Case == "timeline-active-root") activeRoot.SetActive(true);
            else if (Conf.Case == "timeline-sub-default-capture") subRoot.SetActive(true);
            else if (Conf.Case == "ctrl-vs-ctrl") ctrlRoot.SetActive(true);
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
            Conf.End();
        }
    }
}
