// Timeline: PlayableDirectors and their AnimationTracks (radical#432: a director holds its start time on the frame it
// is played). Logged after the directors' update each frame: each director's time and state and the animated position.
// The timelines are made by the editor build (Editor/ConformanceBuild.cs), each one AnimationTrack with one clip that
// moves Body.x 0 -> 2 over 1 s:
//   manual  playOnAwake off, wrap Hold; Play() from this probe's Update on frame 5, Stop() and Play() on frame 70
//   auto    playOnAwake on, wrap None: plays from the first frame and stops at its end (the stopped event is logged)
//   chained playOnAwake off, wrap None: Play() from auto's stopped event
//   odd, oddChained  as auto and chained, with a 59/60 s clip: the timeline's end isn't on the 0.02 s frame grid
//   act, actChained  as odd and oddChained, act's timeline with an ActivationTrack too (its child Shown, 0 - 0.5 s)
// Cases (Conf.Case): "manual" logs the manual director; "chain" logs auto and chained and their stopped events;
// "chain-odd" logs odd and oddChained, "chain-activation" act and actChained, and their stopped events.
using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    [ConformanceProbe("timeline")]
    public class TimelineProbe : Probe
    {
        public PlayableDirector manual, auto, chained, odd, oddChained, act, actChained;
        public Transform manualBody, autoBody, chainedBody, oddBody, oddChainedBody, actBody, actChainedBody;

        public override int Frames { get { return 120; } }

        void Awake()
        {
            auto.stopped += OnAutoStopped;
            chained.stopped += d => Event("stopped", "chained");
            odd.stopped += d => { Event("stopped", "odd"); oddChained.Play(); };
            oddChained.stopped += d => Event("stopped", "oddChained");
            act.stopped += d => { Event("stopped", "act"); actChained.Play(); };
            actChained.stopped += d => Event("stopped", "actChained");
        }

        void OnAutoStopped(PlayableDirector d)
        {
            Event("stopped", "auto");
            chained.Play();
        }

        void Event(string what, string who)
        {
            // Each case logs its own directors' events.
            string mine = who.StartsWith("odd") ? "chain-odd" : who.StartsWith("act") ? "chain-activation" : "chain";
            if (Conf.Case != mine) return;
            Conf.Begin("event");
            Conf.Add("frame", Frame);
            Conf.Add("what", what);
            Conf.Add("director", who);
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 5) manual.Play();
            if (Frame == 70) { manual.Stop(); manual.Play(); }
            if (Frame == 119) Finish();
        }

        static void Add(string name, PlayableDirector d, Transform body)
        {
            Conf.Add(name, Conf.D(d.time));
            Conf.Add(name + "State", d.state == PlayState.Playing ? "play" : "pause");
            Conf.Add(name + "X", Conf.F(body.localPosition.x));
        }

        void LateUpdate()
        {
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            if (Conf.Case == "manual")
            {
                Add("manual", manual, manualBody);
            }
            else if (Conf.Case == "chain-activation")
            {
                Add("act", act, actBody);
                Add("actChained", actChained, actChainedBody);
            }
            else if (Conf.Case == "chain-odd")
            {
                Add("odd", odd, oddBody);
                Add("oddChained", oddChained, oddChainedBody);
            }
            else
            {
                Add("auto", auto, autoBody);
                Add("chained", chained, chainedBody);
            }
            Conf.End();
        }
    }
}
