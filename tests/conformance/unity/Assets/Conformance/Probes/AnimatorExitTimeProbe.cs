// Animator exit-time transitions whose condition turns true only after the exit time has passed. The controller
// (Editor/Probes/AnimatorExitTimeSetup.cs) has seven source states on a 1 s clip, each with one transition to Done: an
// exit time and the condition Go == 1, no blend.
//   Once0, Once05, Once1, Once15   not looping, exit time 0, 0.5, 1 and 1.5
//   Loop05, Loop1, Loop15          looping, exit time 0.5, 1 and 1.5
// The case's state is played on frame 0; Go is set on frame 78 (normalized time 1.56 at 50 fps: past 1.5 and short of
// 2). Logged after the Animator's update, frames 74 to 130: the state, its normalized time, whether it is in transition.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-exit-time")]
    public class AnimatorExitTimeProbe : Probe
    {
        public Animator actor;

        public override int Frames { get { return 140; } }

        static readonly string[] States = { "Idle", "Once0", "Once05", "Once1", "Once15", "Loop05", "Loop1", "Loop15", "Done" };

        // Cases (Conf.Case): exit0, exit05, exit1, exit15, loop05, loop1, loop15 (the source state above).
        string Source()
        {
            switch (Conf.Case)
            {
                case "exit0": return "Once0";
                case "exit05": return "Once05";
                case "exit1": return "Once1";
                case "exit15": return "Once15";
                case "loop05": return "Loop05";
                case "loop1": return "Loop1";
                default: return "Loop15";
            }
        }

        protected override void Step()
        {
            if (Frame == 0) actor.Play(Source());
            if (Frame == 78) actor.SetInteger("Go", 1);
            if (Frame == 130) Finish();
        }

        static string StateName(AnimatorStateInfo s)
        {
            foreach (string n in States)
                if (s.IsName(n)) return n;
            return "?";
        }

        void LateUpdate()
        {
            if (Frame < 74) return;
            AnimatorStateInfo s = actor.GetCurrentAnimatorStateInfo(0);
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            Conf.Add("state", StateName(s));
            Conf.Add("norm", Conf.F(s.normalizedTime));
            Conf.Add("trans", Conf.B(actor.IsInTransition(0)));
            Conf.End();
        }
    }
}
