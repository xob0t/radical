// PlayableDirector.time bounds and Evaluate() semantics at/past clipEnd and negative times across
// DirectorWrapMode.None, Hold, and Loop (playing and stopped, with and without Evaluate()).
using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-end-eval")]
    public class TimelineEndEvalProbe : Probe
    {
        // Full post-playback suite (LeaveAsIs, Revert, Active, Inactive + AnimationTrack) for single-wrap cases.
        public GameObject noneRoot;
        public PlayableDirector noneDirector;
        public GameObject noneLeave, noneRevert, noneActive, noneInactive;
        public Transform noneBody;

        public GameObject holdRoot;
        public PlayableDirector holdDirector;
        public GameObject holdLeave, holdRevert, holdActive, holdInactive;
        public Transform holdBody;

        public GameObject loopRoot;
        public PlayableDirector loopDirector;
        public GameObject loopLeave, loopRevert, loopActive, loopInactive;
        public Transform loopBody;

        // Stopped directors (playOnAwake = false): None, Hold, Loop.
        public GameObject stoppedRoot;
        public PlayableDirector stoppedNone, stoppedHold, stoppedLoop;
        public GameObject stoppedNoneTarget, stoppedHoldTarget, stoppedLoopTarget;
        public Transform stoppedNoneBody, stoppedHoldBody, stoppedLoopBody;

        // Far past duration (time = duration + 5.0) while playing: None, Hold, Loop.
        public GameObject farPastRoot;
        public PlayableDirector farNone, farHold, farLoop;
        public GameObject farNoneTarget, farHoldTarget, farLoopTarget;
        public Transform farNoneBody, farHoldBody, farLoopBody;

        // Negative time (time = -1.0) while playing: None, Hold, Loop, with [0, 0.5] and [0.5, 1.0] tracks.
        public GameObject negRoot;
        public PlayableDirector negNone, negHold, negLoop;
        public GameObject negNoneStart, negNoneEnd, negHoldStart, negHoldEnd, negLoopStart, negLoopEnd;
        public Transform negNoneBody, negHoldBody, negLoopBody;

        // Set time = clipEnd WITHOUT calling Evaluate(), letting DirectorUpdate run: None, Hold, Loop, NoneNoAct.
        public GameObject noEvalRoot;
        public PlayableDirector noEvalNone, noEvalHold, noEvalLoop, noEvalNoneNoAct;
        public GameObject noEvalNoneTarget, noEvalHoldTarget, noEvalLoopTarget;
        public Transform noEvalNoneBody, noEvalHoldBody, noEvalLoopBody, noEvalNoneNoActBody;

        // None without ActivationTrack: set time = clipEnd + Evaluate().
        public GameObject noneNoActRoot;
        public PlayableDirector noneNoActDirector;
        public Transform noneNoActBody;

        // Mid-clip seek (t = 0.75) with vs without Evaluate(), checking time_dirty / dt=0 hold.
        public GameObject midSeekRoot;
        public PlayableDirector midEvalDirector, midNoEvalDirector;
        public GameObject midEvalTarget, midNoEvalTarget;
        public Transform midEvalBody, midNoEvalBody;

        // Natural play-to-end (None with all 4 post-playback states, short 0.1s timeline) vs explicit Stop().
        public GameObject naturalEndRoot;
        public PlayableDirector natDirector, stopDirector;
        public GameObject natLeave, natRevert, natActive, natInactive;
        public GameObject stopLeave, stopRevert, stopActive, stopInactive;
        public Transform natBody, stopBody;

        public int CurrentFrame { get { return Frame; } }
        public override int Frames { get { return 12; } }

        const double ClipEnd = 1.0;

        void Hook(PlayableDirector d, string name)
        {
            d.played += _ => LogEvent("played", name, d);
            d.paused += _ => LogEvent("paused", name, d);
            d.stopped += _ => LogEvent("stopped", name, d);
        }

        void LogEvent(string what, string who, PlayableDirector d)
        {
            Conf.Begin("event");
            Conf.Add("f", Frame);
            Conf.Add("what", what);
            Conf.Add("who", who);
            Conf.Add("t", Conf.D(d.time));
            Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
            Conf.End();
        }

        void Awake()
        {
            if (Conf.Case == "none-eval")
            {
                Hook(noneDirector, "none");
                noneRoot.SetActive(true);
            }
            else if (Conf.Case == "hold-eval")
            {
                Hook(holdDirector, "hold");
                holdRoot.SetActive(true);
            }
            else if (Conf.Case == "loop-eval")
            {
                Hook(loopDirector, "loop");
                loopRoot.SetActive(true);
            }
            else if (Conf.Case == "stopped-eval")
            {
                Hook(stoppedNone, "sNone");
                Hook(stoppedHold, "sHold");
                Hook(stoppedLoop, "sLoop");
                stoppedRoot.SetActive(true);
            }
            else if (Conf.Case == "far-past-eval")
            {
                Hook(farNone, "fNone");
                Hook(farHold, "fHold");
                Hook(farLoop, "fLoop");
                farPastRoot.SetActive(true);
            }
            else if (Conf.Case == "negative-eval")
            {
                Hook(negNone, "nNone");
                Hook(negHold, "nHold");
                Hook(negLoop, "nLoop");
                negRoot.SetActive(true);
            }
            else if (Conf.Case == "no-eval-next-update")
            {
                Hook(noEvalNone, "neNone");
                Hook(noEvalHold, "neHold");
                Hook(noEvalLoop, "neLoop");
                Hook(noEvalNoneNoAct, "neNoneNoAct");
                noEvalRoot.SetActive(true);
            }
            else if (Conf.Case == "none-no-act-eval")
            {
                Hook(noneNoActDirector, "noneNoAct");
                noneNoActRoot.SetActive(true);
            }
            else if (Conf.Case == "mid-seek")
            {
                Hook(midEvalDirector, "midEval");
                Hook(midNoEvalDirector, "midNoEval");
                midSeekRoot.SetActive(true);
            }
            else if (Conf.Case == "natural-end")
            {
                Hook(natDirector, "nat");
                Hook(stopDirector, "expStop");
                naturalEndRoot.SetActive(true);
            }
        }

        void LogQuad(string tag, PlayableDirector d, GameObject leave, GameObject revert, GameObject act,
                     GameObject inact, Transform body)
        {
            Conf.Begin(tag);
            Conf.Add("f", Frame);
            Conf.Add("t", Conf.D(d.time));
            Conf.Add("dur", Conf.D(d.duration));
            Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
            Conf.Add("leave", Conf.B(leave.activeSelf));
            Conf.Add("rev", Conf.B(revert.activeSelf));
            Conf.Add("act", Conf.B(act.activeSelf));
            Conf.Add("inact", Conf.B(inact.activeSelf));
            Conf.Add("x", Conf.F(body.localPosition.x));
            Conf.End();
        }

        void LogSingle(string tag, string who, PlayableDirector d, GameObject target, Transform body)
        {
            Conf.Begin(tag);
            Conf.Add("f", Frame);
            Conf.Add("who", who);
            Conf.Add("t", Conf.D(d.time));
            Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
            if (target != null) Conf.Add("on", Conf.B(target.activeSelf));
            Conf.Add("x", Conf.F(body.localPosition.x));
            Conf.End();
        }

        void LogNeg(string tag, string who, PlayableDirector d, GameObject s, GameObject e, Transform body)
        {
            Conf.Begin(tag);
            Conf.Add("f", Frame);
            Conf.Add("who", who);
            Conf.Add("t", Conf.D(d.time));
            Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
            Conf.Add("s", Conf.B(s.activeSelf));
            Conf.Add("e", Conf.B(e.activeSelf));
            Conf.Add("x", Conf.F(body.localPosition.x));
            Conf.End();
        }

        void RunQuadStep(PlayableDirector d, GameObject leave, GameObject revert, GameObject act,
                         GameObject inact, Transform body)
        {
            if (Frame == 2)
            {
                LogQuad("before_set", d, leave, revert, act, inact, body);
                d.time = ClipEnd;
                LogQuad("after_set", d, leave, revert, act, inact, body);
                d.Evaluate();
                LogQuad("after_eval", d, leave, revert, act, inact, body);
            }
            if (Frame == 6) Finish();
        }

        protected override void Step()
        {
            if (Conf.Case == "none-eval")
            {
                RunQuadStep(noneDirector, noneLeave, noneRevert, noneActive, noneInactive, noneBody);
            }
            else if (Conf.Case == "hold-eval")
            {
                RunQuadStep(holdDirector, holdLeave, holdRevert, holdActive, holdInactive, holdBody);
            }
            else if (Conf.Case == "loop-eval")
            {
                RunQuadStep(loopDirector, loopLeave, loopRevert, loopActive, loopInactive, loopBody);
            }
            else if (Conf.Case == "stopped-eval")
            {
                if (Frame == 1)
                {
                    DoSeekEval("sNone", stoppedNone, stoppedNoneTarget, stoppedNoneBody, ClipEnd);
                    DoSeekEval("sHold", stoppedHold, stoppedHoldTarget, stoppedHoldBody, ClipEnd);
                    DoSeekEval("sLoop", stoppedLoop, stoppedLoopTarget, stoppedLoopBody, ClipEnd);
                }
                if (Frame == 4) Finish();
            }
            else if (Conf.Case == "far-past-eval")
            {
                if (Frame == 2)
                {
                    DoSeekEval("fNone", farNone, farNoneTarget, farNoneBody, farNone.duration + 5.0);
                    DoSeekEval("fHold", farHold, farHoldTarget, farHoldBody, farHold.duration + 5.0);
                    DoSeekEval("fLoop", farLoop, farLoopTarget, farLoopBody, farLoop.duration + 5.0);
                }
                if (Frame == 6) Finish();
            }
            else if (Conf.Case == "negative-eval")
            {
                if (Frame == 2)
                {
                    DoNegSeekEval("nNone", negNone, negNoneStart, negNoneEnd, negNoneBody, -1.0);
                    DoNegSeekEval("nHold", negHold, negHoldStart, negHoldEnd, negHoldBody, -1.0);
                    DoNegSeekEval("nLoop", negLoop, negLoopStart, negLoopEnd, negLoopBody, -1.0);
                }
                if (Frame == 6) Finish();
            }
            else if (Conf.Case == "no-eval-next-update")
            {
                if (Frame == 2)
                {
                    noEvalNone.time = ClipEnd;
                    LogSingle("after_set", "neNone", noEvalNone, noEvalNoneTarget, noEvalNoneBody);
                    noEvalHold.time = ClipEnd;
                    LogSingle("after_set", "neHold", noEvalHold, noEvalHoldTarget, noEvalHoldBody);
                    noEvalLoop.time = ClipEnd;
                    LogSingle("after_set", "neLoop", noEvalLoop, noEvalLoopTarget, noEvalLoopBody);
                    noEvalNoneNoAct.time = ClipEnd;
                    LogSingle("after_set", "neNoneNoAct", noEvalNoneNoAct, null, noEvalNoneNoActBody);
                }
                if (Frame == 6) Finish();
            }
            else if (Conf.Case == "none-no-act-eval")
            {
                if (Frame == 2)
                {
                    DoSeekEval("noneNoAct", noneNoActDirector, null, noneNoActBody, ClipEnd);
                }
                if (Frame == 6) Finish();
            }
            else if (Conf.Case == "mid-seek")
            {
                if (Frame == 2)
                {
                    DoSeekEval("midEval", midEvalDirector, midEvalTarget, midEvalBody, 0.75);
                    LogSingle("before_set", "midNoEval", midNoEvalDirector, midNoEvalTarget, midNoEvalBody);
                    midNoEvalDirector.time = 0.75;
                    LogSingle("after_set", "midNoEval", midNoEvalDirector, midNoEvalTarget, midNoEvalBody);
                }
                if (Frame == 6) Finish();
            }
            else if (Conf.Case == "natural-end")
            {
                if (Frame == 3)
                {
                    LogQuad("before_stop", stopDirector, stopLeave, stopRevert, stopActive, stopInactive, stopBody);
                    stopDirector.Stop();
                    LogQuad("after_stop", stopDirector, stopLeave, stopRevert, stopActive, stopInactive, stopBody);
                }
                if (Frame == 8) Finish();
            }
        }

        void DoSeekEval(string who, PlayableDirector d, GameObject target, Transform body, double t)
        {
            LogSingle("before_set", who, d, target, body);
            d.time = t;
            LogSingle("after_set", who, d, target, body);
            d.Evaluate();
            LogSingle("after_eval", who, d, target, body);
        }

        void DoNegSeekEval(string who, PlayableDirector d, GameObject s, GameObject e, Transform body, double t)
        {
            LogNeg("before_set", who, d, s, e, body);
            d.time = t;
            LogNeg("after_set", who, d, s, e, body);
            d.Evaluate();
            LogNeg("after_eval", who, d, s, e, body);
        }

        void LateUpdate()
        {
            if (Conf.Case == "none-eval")
            {
                LogQuad("frame", noneDirector, noneLeave, noneRevert, noneActive, noneInactive, noneBody);
            }
            else if (Conf.Case == "hold-eval")
            {
                LogQuad("frame", holdDirector, holdLeave, holdRevert, holdActive, holdInactive, holdBody);
            }
            else if (Conf.Case == "loop-eval")
            {
                LogQuad("frame", loopDirector, loopLeave, loopRevert, loopActive, loopInactive, loopBody);
            }
            else if (Conf.Case == "stopped-eval")
            {
                LogSingle("frame", "sNone", stoppedNone, stoppedNoneTarget, stoppedNoneBody);
                LogSingle("frame", "sHold", stoppedHold, stoppedHoldTarget, stoppedHoldBody);
                LogSingle("frame", "sLoop", stoppedLoop, stoppedLoopTarget, stoppedLoopBody);
            }
            else if (Conf.Case == "far-past-eval")
            {
                LogSingle("frame", "fNone", farNone, farNoneTarget, farNoneBody);
                LogSingle("frame", "fHold", farHold, farHoldTarget, farHoldBody);
                LogSingle("frame", "fLoop", farLoop, farLoopTarget, farLoopBody);
            }
            else if (Conf.Case == "negative-eval")
            {
                LogNeg("frame", "nNone", negNone, negNoneStart, negNoneEnd, negNoneBody);
                LogNeg("frame", "nHold", negHold, negHoldStart, negHoldEnd, negHoldBody);
                LogNeg("frame", "nLoop", negLoop, negLoopStart, negLoopEnd, negLoopBody);
            }
            else if (Conf.Case == "no-eval-next-update")
            {
                LogSingle("frame", "neNone", noEvalNone, noEvalNoneTarget, noEvalNoneBody);
                LogSingle("frame", "neHold", noEvalHold, noEvalHoldTarget, noEvalHoldBody);
                LogSingle("frame", "neLoop", noEvalLoop, noEvalLoopTarget, noEvalLoopBody);
                LogSingle("frame", "neNoneNoAct", noEvalNoneNoAct, null, noEvalNoneNoActBody);
            }
            else if (Conf.Case == "none-no-act-eval")
            {
                LogSingle("frame", "noneNoAct", noneNoActDirector, null, noneNoActBody);
            }
            else if (Conf.Case == "mid-seek")
            {
                LogSingle("frame", "midEval", midEvalDirector, midEvalTarget, midEvalBody);
                LogSingle("frame", "midNoEval", midNoEvalDirector, midNoEvalTarget, midNoEvalBody);
            }
            else if (Conf.Case == "natural-end")
            {
                LogQuad("frame_nat", natDirector, natLeave, natRevert, natActive, natInactive, natBody);
                LogQuad("frame_stop", stopDirector, stopLeave, stopRevert, stopActive, stopInactive, stopBody);
            }
        }
    }
}
