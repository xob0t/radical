using UnityEngine;
using UnityEngine.LowLevel;
using UnityEngine.Playables;
using UnityEngine.PlayerLoop;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-activation")]
    public class TimelineActivationProbe : Probe
    {
        public GameObject actThenAnimRoot;
        public PlayableDirector actThenAnimDirector;
        public GameObject actThenAnimParent, actThenAnimEyeOn, actThenAnimEyeOff;

        public GameObject animThenActRoot;
        public PlayableDirector animThenActDirector;
        public GameObject animThenActParent, animThenActEyeOn, animThenActEyeOff;

        public GameObject actAtZeroRoot;
        public PlayableDirector actAtZeroDirector;
        public GameObject actAtZeroParent, actAtZeroEyeOn, actAtZeroEyeOff;

        public GameObject reverseRoot;
        public PlayableDirector reverseDirector;
        public GameObject reverseParent, reverseEyeOff;

        public GameObject inactiveNoActRoot;
        public PlayableDirector inactiveNoActDirector;
        public GameObject inactiveNoActParent, inactiveNoActEyeOn;

        public GameObject manualEvalRoot;
        public PlayableDirector manualEvalDirector;
        public GameObject manualEvalParent, manualEvalEyeOn;

        public GameObject pulseRoot;
        public PlayableDirector pulseDirector;
        public GameObject pulseCandleGap, pulseCandlePulse;
        public GameObject ctrlCandleGap, ctrlCandlePulse;

        public GameObject subCtrlRoot;
        public PlayableDirector subCtrlDirector;
        public GameObject subCtrlParent, subCtrlChild, subCtrlEmitter, subCtrlEarlyEmitter;

        public GameObject actOnlyCtrlRoot;
        public PlayableDirector actOnlyCtrlDirector;
        public GameObject actOnlyCtrlParent, actOnlyCtrlEmitter;

        public int CurrentFrame { get { return Frame; } }
        public override int Frames { get { return 50; } }

        void Awake()
        {
            if (Conf.Case == "act-then-anim") actThenAnimRoot.SetActive(true);
            else if (Conf.Case == "anim-then-act") animThenActRoot.SetActive(true);
            else if (Conf.Case == "act-at-zero") actAtZeroRoot.SetActive(true);
            else if (Conf.Case == "reverse-deactivate") reverseRoot.SetActive(true);
            else if (Conf.Case == "inactive-no-act") inactiveNoActRoot.SetActive(true);
            else if (Conf.Case == "manual-eval") manualEvalRoot.SetActive(true);
            else if (Conf.Case == "pulse-20fps" || Conf.Case == "pulse-50fps") pulseRoot.SetActive(true);
            else if (Conf.Case == "sub-ctrl")
            {
                subCtrlRoot.SetActive(true);
                InsertAfterDirectorUpdate();
            }
            else if (Conf.Case == "act-only-ctrl") actOnlyCtrlRoot.SetActive(true);
        }

        void InsertAfterDirectorUpdate()
        {
            PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
            for (int i = 0; i < root.subSystemList.Length; i++)
            {
                if (root.subSystemList[i].type != typeof(UnityEngine.PlayerLoop.Update)) continue;
                var subs = new System.Collections.Generic.List<PlayerLoopSystem>(root.subSystemList[i].subSystemList);
                for (int j = 0; j < subs.Count; j++)
                {
                    if (subs[j].type == typeof(UnityEngine.PlayerLoop.Update.DirectorUpdate))
                    {
                        subs.Insert(j + 1, new PlayerLoopSystem
                        {
                            type = typeof(TimelineActivationProbe),
                            updateDelegate = AfterDirectorUpdate,
                        });
                        break;
                    }
                }
                root.subSystemList[i].subSystemList = subs.ToArray();
                break;
            }
            PlayerLoop.SetPlayerLoop(root);
        }

        void AfterDirectorUpdate()
        {
            if (Frame == 11 || Frame == 26)
            {
                Conf.Begin("after_dir");
                Conf.Add("f", Frame);
                Conf.Add("p", Conf.B(subCtrlParent.activeSelf));
                Conf.Add("ch", Conf.B(subCtrlChild.activeSelf));
                Conf.Add("em", Conf.B(subCtrlEmitter.activeSelf));
                Conf.Add("emE", Conf.B(subCtrlEarlyEmitter.activeSelf));
                Conf.End();
            }
        }

        protected override void Step()
        {
            if (Conf.Case == "inactive-no-act" && Frame == 15)
            {
                Conf.Begin("script");
                Conf.Add("f", Frame);
                Conf.Add("eyeOnSelfBefore", Conf.B(inactiveNoActEyeOn.activeSelf));
                Conf.Add("eyeOnXBefore", Conf.F(inactiveNoActEyeOn.transform.localPosition.x));
                Conf.End();
                inactiveNoActParent.SetActive(true);
            }
            if (Conf.Case == "manual-eval")
            {
                if (Frame == 2)
                {
                    manualEvalDirector.time = 0.25;
                    manualEvalDirector.Evaluate();
                }
                else if (Frame == 4)
                {
                    manualEvalDirector.time = 0.55;
                    manualEvalDirector.Evaluate();
                }
                else if (Frame == 6)
                {
                    Finish();
                }
                return;
            }
            if (Conf.Case == "pulse-20fps" && Frame == 15) { Finish(); return; }
            if (Conf.Case == "pulse-50fps" && Frame == 30) { Finish(); return; }
            if (Frame == 44) Finish();
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            if (Conf.Case == "act-then-anim")
            {
                Conf.Add("t", Conf.D(actThenAnimDirector.time));
                Conf.Add("p", Conf.B(actThenAnimParent.activeSelf));
                Conf.Add("on", Conf.B(actThenAnimEyeOn.activeSelf));
                Conf.Add("off", Conf.B(actThenAnimEyeOff.activeSelf));
            }
            else if (Conf.Case == "anim-then-act")
            {
                Conf.Add("t", Conf.D(animThenActDirector.time));
                Conf.Add("p", Conf.B(animThenActParent.activeSelf));
                Conf.Add("on", Conf.B(animThenActEyeOn.activeSelf));
                Conf.Add("off", Conf.B(animThenActEyeOff.activeSelf));
            }
            else if (Conf.Case == "act-at-zero")
            {
                Conf.Add("t", Conf.D(actAtZeroDirector.time));
                Conf.Add("p", Conf.B(actAtZeroParent.activeSelf));
                Conf.Add("on", Conf.B(actAtZeroEyeOn.activeSelf));
                Conf.Add("off", Conf.B(actAtZeroEyeOff.activeSelf));
            }
            else if (Conf.Case == "reverse-deactivate")
            {
                Conf.Add("t", Conf.D(reverseDirector.time));
                Conf.Add("p", Conf.B(reverseParent.activeSelf));
                Conf.Add("off", Conf.B(reverseEyeOff.activeSelf));
            }
            else if (Conf.Case == "inactive-no-act")
            {
                Conf.Add("t", Conf.D(inactiveNoActDirector.time));
                Conf.Add("p", Conf.B(inactiveNoActParent.activeSelf));
                Conf.Add("on", Conf.B(inactiveNoActEyeOn.activeSelf));
                Conf.Add("x", Conf.F(inactiveNoActEyeOn.transform.localPosition.x));
            }
            else if (Conf.Case == "manual-eval")
            {
                Conf.Add("t", Conf.D(manualEvalDirector.time));
                Conf.Add("p", Conf.B(manualEvalParent.activeSelf));
                Conf.Add("on", Conf.B(manualEvalEyeOn.activeSelf));
            }
            else if (Conf.Case == "pulse-20fps" || Conf.Case == "pulse-50fps")
            {
                Conf.Add("t", Conf.D(pulseDirector.time));
                Conf.Add("gap", Conf.B(pulseCandleGap.activeSelf));
                Conf.Add("pulse", Conf.B(pulseCandlePulse.activeSelf));
                Conf.Add("cGap", Conf.B(ctrlCandleGap.activeSelf));
                Conf.Add("cPulse", Conf.B(ctrlCandlePulse.activeSelf));
            }
            else if (Conf.Case == "sub-ctrl")
            {
                Conf.Add("t", Conf.D(subCtrlDirector.time));
                Conf.Add("p", Conf.B(subCtrlParent.activeSelf));
                Conf.Add("ch", Conf.B(subCtrlChild.activeSelf));
                Conf.Add("em", Conf.B(subCtrlEmitter.activeSelf));
                Conf.Add("emE", Conf.B(subCtrlEarlyEmitter.activeSelf));
            }
            else if (Conf.Case == "act-only-ctrl")
            {
                Conf.Add("t", Conf.D(actOnlyCtrlDirector.time));
                Conf.Add("p", Conf.B(actOnlyCtrlParent.activeSelf));
                Conf.Add("em", Conf.B(actOnlyCtrlEmitter.activeSelf));
            }
            Conf.End();
        }
    }
}
