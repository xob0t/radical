// PlayableDirector lifecycle (SetActive(false)/SetActive(true), enabled=false/true, inactive reparent,
// Evaluate() on a stopped director followed by Stop()/SetActive(false)/Destroy()) and ActivationTrack
// short-clip hitch step-over behavior.
using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("timeline-lifecycle")]
    public class TimelineLifecycleProbe : Probe
    {
        // Case deactivate-playing: SetActive(false) then SetActive(true) on a playing playOnAwake director.
        public GameObject deactRoot;
        public GameObject deactDirGo;
        public PlayableDirector deactDir;
        public GameObject deactLeave, deactRevert, deactActive, deactInactive;
        public Transform deactBody;

        // Case disable-playing: enabled = false then enabled = true on playOnAwake + non-playOnAwake directors.
        public GameObject disRoot;
        public PlayableDirector disPoaDir, disManualDir;
        public GameObject disLeave, disRevert, disActive, disInactive, disManualRevert;
        public Transform disPoaBody, disManualBody;

        // Case reparent-inactive: reparent playing director into an inactive parent, then back to active parent.
        public GameObject reparentRoot;
        public GameObject reparentActiveParent, reparentInactiveParent, reparentDirGo;
        public PlayableDirector reparentDir;
        public GameObject reparentRevert;
        public Transform reparentBody;

        // Case stopped-evaluate: Evaluate() on stopped directors followed by Stop(), SetActive(false), Destroy(),
        // plus Evaluate() with playableAsset == null.
        public GameObject evalRoot;
        public PlayableDirector evalStopDir, evalDeactDir, evalDestroyDir, evalNullDir;
        public GameObject evalStopTarget, evalDeactTarget, evalDestroyTarget;
        public Transform evalStopBody, evalDeactBody, evalDestroyBody;

        // Case activation-hitch-20fps: ActivationTrack short clip [0.21, 0.24) stepped over at 20fps (dt=0.05).
        public GameObject hitchRoot;
        public PlayableDirector hitchMultiDir, hitchSoleDir;
        public GameObject hitchMultiTarget, hitchSoleTarget;

        public int CurrentFrame { get { return Frame; } }
        public override int Frames { get { return 20; } }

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
            Conf.Add("gv", Conf.B(d.playableGraph.IsValid()));
            Conf.End();
        }

        void Awake()
        {
            if (Conf.Case == "deactivate-playing")
            {
                Hook(deactDir, "deact");
                deactRoot.SetActive(true);
            }
            else if (Conf.Case == "disable-playing")
            {
                Hook(disPoaDir, "poa");
                Hook(disManualDir, "man");
                disRoot.SetActive(true);
            }
            else if (Conf.Case == "reparent-inactive")
            {
                Hook(reparentDir, "rep");
                reparentRoot.SetActive(true);
            }
            else if (Conf.Case == "stopped-evaluate")
            {
                Hook(evalStopDir, "stop");
                Hook(evalDeactDir, "deact");
                Hook(evalDestroyDir, "destroy");
                Hook(evalNullDir, "null");
                evalRoot.SetActive(true);
            }
            else if (Conf.Case == "activation-hitch-20fps")
            {
                Hook(hitchMultiDir, "multi");
                Hook(hitchSoleDir, "sole");
                hitchRoot.SetActive(true);
            }
        }

        void LogQuad(string tag, string who, PlayableDirector d, GameObject leave, GameObject revert, GameObject act,
                     GameObject inact, Transform body)
        {
            Conf.Begin(tag);
            Conf.Add("f", Frame);
            Conf.Add("who", who);
            Conf.Add("t", Conf.D(d.time));
            Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
            Conf.Add("gv", Conf.B(d.playableGraph.IsValid()));
            Conf.Add("leave", Conf.B(leave.activeSelf));
            Conf.Add("rev", Conf.B(revert.activeSelf));
            Conf.Add("act", Conf.B(act.activeSelf));
            Conf.Add("inact", Conf.B(inact.activeSelf));
            Conf.Add("x", Conf.P(body.localPosition.x));
            Conf.End();
        }

        void LogSingle(string tag, string who, PlayableDirector d, GameObject target, Transform body)
        {
            Conf.Begin(tag);
            Conf.Add("f", Frame);
            Conf.Add("who", who);
            if (d != null)
            {
                Conf.Add("t", Conf.D(d.time));
                Conf.Add("st", d.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("gv", Conf.B(d.playableGraph.IsValid()));
                Conf.Add("gp", Conf.B(d.playableGraph.IsValid() && d.playableGraph.IsPlaying()));
            }
            else
            {
                Conf.Add("gone", 1);
            }
            if (target != null) Conf.Add("on", Conf.B(target.activeSelf));
            if (body != null) Conf.Add("x", Conf.P(body.localPosition.x));
            Conf.End();
        }

        protected override void Step()
        {
            if (Conf.Case == "deactivate-playing")
            {
                if (Frame == 3)
                {
                    LogQuad("before_deact", "deact", deactDir, deactLeave, deactRevert, deactActive, deactInactive, deactBody);
                    deactDirGo.SetActive(false);
                    LogQuad("after_deact", "deact", deactDir, deactLeave, deactRevert, deactActive, deactInactive, deactBody);
                }
                else if (Frame == 7)
                {
                    LogQuad("before_react", "deact", deactDir, deactLeave, deactRevert, deactActive, deactInactive, deactBody);
                    deactDirGo.SetActive(true);
                    LogQuad("after_react", "deact", deactDir, deactLeave, deactRevert, deactActive, deactInactive, deactBody);
                }
                else if (Frame == 11) Finish();
            }
            else if (Conf.Case == "disable-playing")
            {
                if (Frame == 0)
                {
                    disManualDir.Play();
                }
                else if (Frame == 3)
                {
                    LogQuad("before_dis", "poa", disPoaDir, disLeave, disRevert, disActive, disInactive, disPoaBody);
                    LogSingle("before_dis", "man", disManualDir, disManualRevert, disManualBody);
                    disPoaDir.enabled = false;
                    disManualDir.enabled = false;
                    LogQuad("after_dis", "poa", disPoaDir, disLeave, disRevert, disActive, disInactive, disPoaBody);
                    LogSingle("after_dis", "man", disManualDir, disManualRevert, disManualBody);
                }
                else if (Frame == 7)
                {
                    LogQuad("before_en", "poa", disPoaDir, disLeave, disRevert, disActive, disInactive, disPoaBody);
                    LogSingle("before_en", "man", disManualDir, disManualRevert, disManualBody);
                    disPoaDir.enabled = true;
                    disManualDir.enabled = true;
                    LogQuad("after_en", "poa", disPoaDir, disLeave, disRevert, disActive, disInactive, disPoaBody);
                    LogSingle("after_en", "man", disManualDir, disManualRevert, disManualBody);
                }
                else if (Frame == 11) Finish();
            }
            else if (Conf.Case == "reparent-inactive")
            {
                if (Frame == 3)
                {
                    LogSingle("before_rep", "rep", reparentDir, reparentRevert, reparentBody);
                    reparentDirGo.transform.SetParent(reparentInactiveParent.transform, false);
                    LogSingle("after_rep", "rep", reparentDir, reparentRevert, reparentBody);
                }
                else if (Frame == 7)
                {
                    LogSingle("before_back", "rep", reparentDir, reparentRevert, reparentBody);
                    reparentDirGo.transform.SetParent(reparentActiveParent.transform, false);
                    LogSingle("after_back", "rep", reparentDir, reparentRevert, reparentBody);
                }
                else if (Frame == 11) Finish();
            }
            else if (Conf.Case == "stopped-evaluate")
            {
                if (Frame == 1)
                {
                    evalStopDir.time = 0.5;
                    evalStopDir.Evaluate();
                    LogSingle("after_eval", "stop", evalStopDir, evalStopTarget, evalStopBody);

                    evalDeactDir.time = 0.5;
                    evalDeactDir.Evaluate();
                    LogSingle("after_eval", "deact", evalDeactDir, evalDeactTarget, evalDeactBody);

                    evalDestroyDir.time = 0.5;
                    evalDestroyDir.Evaluate();
                    LogSingle("after_eval", "destroy", evalDestroyDir, evalDestroyTarget, evalDestroyBody);

                    evalNullDir.time = 0.5;
                    evalNullDir.Evaluate();
                    LogSingle("after_eval", "null", evalNullDir, null, null);
                }
                else if (Frame == 4)
                {
                    evalStopDir.Stop();
                    LogSingle("after_act", "stop", evalStopDir, evalStopTarget, evalStopBody);

                    evalDeactDir.gameObject.SetActive(false);
                    LogSingle("after_act", "deact", evalDeactDir, evalDeactTarget, evalDeactBody);

                    Destroy(evalDestroyDir);
                    LogSingle("after_act", "destroy", evalDestroyDir, evalDestroyTarget, evalDestroyBody);
                }
                else if (Frame == 8) Finish();
            }
            else if (Conf.Case == "activation-hitch-20fps")
            {
                if (Frame == 14) Finish();
            }
        }

        void LateUpdate()
        {
            if (Conf.Case == "deactivate-playing")
            {
                LogQuad("frame", "deact", deactDir, deactLeave, deactRevert, deactActive, deactInactive, deactBody);
            }
            else if (Conf.Case == "disable-playing")
            {
                LogQuad("frame", "poa", disPoaDir, disLeave, disRevert, disActive, disInactive, disPoaBody);
                LogSingle("frame", "man", disManualDir, disManualRevert, disManualBody);
            }
            else if (Conf.Case == "reparent-inactive")
            {
                LogSingle("frame", "rep", reparentDir, reparentRevert, reparentBody);
            }
            else if (Conf.Case == "stopped-evaluate")
            {
                LogSingle("frame", "stop", evalStopDir, evalStopTarget, evalStopBody);
                LogSingle("frame", "deact", evalDeactDir, evalDeactTarget, evalDeactBody);
                LogSingle("frame", "destroy", evalDestroyDir, evalDestroyTarget, evalDestroyBody);
                LogSingle("frame", "null", evalNullDir, null, null);
            }
            else if (Conf.Case == "activation-hitch-20fps")
            {
                Conf.Begin("frame");
                Conf.Add("i", Frame);
                Conf.Add("mt", Conf.D(hitchMultiDir.time));
                Conf.Add("mst", hitchMultiDir.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("m", Conf.B(hitchMultiTarget.activeSelf));
                Conf.Add("st", Conf.D(hitchSoleDir.time));
                Conf.Add("sst", hitchSoleDir.state == PlayState.Playing ? "play" : "pause");
                Conf.Add("s", Conf.B(hitchSoleTarget.activeSelf));
                Conf.End();
            }
        }
    }
}
