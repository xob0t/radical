// Animator: states entered by script (Play, Play at a normalized time, re-entering the playing state,
// CrossFadeInFixedTime), logged after the Animator's update each frame: the animated position, an
// activation curve, the state, its normalized time and the AnimationEvents that fired (radical#423: a script-entered state is sampled at its entry time
// on the frame it is entered). The controller and clips are made by the editor build (Editor/ConformanceBuild.cs):
//   Idle  (default) Still: Body.x = 5
//   Move  Pulse, 1 s, not looping: Body.x 0 -> 1 linear; Flag active for t < 0.1; events at t = 0 (1) and 0.5 (2)
//   Other Other, 0.5 s: Body.x 10 -> 20 linear
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator")]
    public class AnimatorProbe : Probe
    {
        public Animator actor;
        public Transform body;
        public GameObject flag;
        public static int Frame_ = -1;

        public override int Frames { get { return 50; } }

        static readonly string[] States = { "Idle", "Move", "Other" };

        // Cases (Conf.Case):
        //   play       Play("Move") on the first frame, Play at a normalized time, the playing state re-entered twice
        //   crossfade  Play("Move"), then CrossFadeInFixedTime("Other", 0.1): the activation curve during the
        //              transition to a state that doesn't animate it
        protected override void Step()
        {
            Frame_ = Frame;
            if (Conf.Case == "crossfade")
            {
                if (Frame == 5) actor.Play("Move");
                if (Frame == 20) actor.CrossFadeInFixedTime("Other", 0.1f);
            }
            else
            {
                switch (Frame)
                {
                    case 0: actor.Play("Move"); break;
                    case 15: actor.Play("Move", 0, 0.25f); break;
                    case 25: actor.Play("Move", 0, 0f); break;
                    case 28: actor.Play("Move", 0, 0f); break;
                }
            }
            if (Frame == 39) Finish();
        }

        static string StateName(AnimatorStateInfo s)
        {
            foreach (string n in States)
                if (s.IsName(n)) return n;
            return "?";
        }

        void LateUpdate()
        {
            if (Conf.Case == "crossfade" && Frame < 5) return;  // Idle's own clock is the time probe's (frame 0)
            AnimatorStateInfo s = actor.GetCurrentAnimatorStateInfo(0);
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            Conf.Add("x", Conf.F(body.localPosition.x));
            Conf.Add("flag", Conf.B(flag.activeSelf));
            Conf.Add("state", StateName(s));
            Conf.Add("norm", Conf.F(s.normalizedTime));
            Conf.Add("trans", Conf.B(actor.IsInTransition(0)));
            if (actor.IsInTransition(0))
            {
                AnimatorStateInfo n = actor.GetNextAnimatorStateInfo(0);
                Conf.Add("next", StateName(n));
                Conf.Add("nextNorm", Conf.F(n.normalizedTime));
            }
            Conf.End();
        }
    }
}
