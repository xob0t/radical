// Timeline: PlayableDirectors and their AnimationTracks (radical#432: a director holds its start time on the frame it
// is played). Logged after the directors' update each frame: each director's time and state and the animated position.
// The timelines are made by the editor build (Editor/ConformanceBuild.cs), each one AnimationTrack with one clip that
// moves Body.x 0 -> 2 over 1 s:
//   manual  playOnAwake off, wrap Hold; Play() from this probe's Update on frame 5, Stop() and Play() on frame 70
//   auto    playOnAwake on, wrap None: plays from the first frame and stops at its end (the stopped event is logged)
//   chained playOnAwake off, wrap None: Play() from auto's stopped event
// Cases (Conf.Case): "manual" logs the manual director; "chain" logs auto and chained and the stopped events.
using UnityEngine;
using UnityEngine.Playables;

namespace RadicalConformance
{
    public class TimelineProbe : Probe
    {
        public PlayableDirector manual, auto, chained;
        public Transform manualBody, autoBody, chainedBody;

        public override int Frames { get { return 120; } }

        void Awake()
        {
            auto.stopped += OnAutoStopped;
            chained.stopped += d => Event("stopped", "chained");
        }

        void OnAutoStopped(PlayableDirector d)
        {
            Event("stopped", "auto");
            chained.Play();
        }

        void Event(string what, string who)
        {
            if (Conf.Case == "manual") return;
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
            else
            {
                Add("auto", auto, autoBody);
                Add("chained", chained, chainedBody);
            }
            Conf.End();
        }
    }
}
