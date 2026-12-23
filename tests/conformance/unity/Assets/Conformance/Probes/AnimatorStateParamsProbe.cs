// Animator state parameter lookups (speedParameter, timeParameter, cycleOffsetParameter) when the referenced
// parameter is a valid Float vs missing (deleted from the controller's parameter table).
// The controller (Editor/Probes/AnimatorStateParamsSetup.cs) plays a looping 1 s linear clip (Body.x: 0 -> 1)
// across states covering valid and deleted state parameters, logging Body.x, normalizedTime, speedMultiplier
// and length after the Animator's update.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-state-params")]
    public class AnimatorStateParamsProbe : Probe
    {
        public Animator actor;
        public Transform body;

        static readonly string[] States =
        {
            "SpeedValid",
            "SpeedMissing",
            "TimeMissing",
            "CycleValid",
            "CycleMissing",
        };

        const int StepsPerState = 4;

        public override int Frames { get { return States.Length * StepsPerState + 4; } }

        protected override void Step()
        {
            int idx = Frame / StepsPerState;
            int sub = Frame % StepsPerState;
            if (idx < States.Length)
            {
                if (sub == 0) actor.Play(States[idx], 0, 0f);
            }
            else
            {
                Finish();
            }
        }

        static string StateName(AnimatorStateInfo s)
        {
            foreach (string n in States)
                if (s.IsName(n)) return n;
            return "?";
        }

        void LateUpdate()
        {
            int idx = Frame / StepsPerState;
            if (idx >= States.Length) return;
            AnimatorStateInfo s = actor.GetCurrentAnimatorStateInfo(0);
            Conf.Begin("frame");
            Conf.Add("i", Frame);
            Conf.Add("state", StateName(s));
            Conf.Add("x", Conf.F(body.localPosition.x));
            Conf.Add("norm", Conf.F(s.normalizedTime));
            Conf.Add("mult", Conf.F(s.speedMultiplier));
            Conf.Add("len", Conf.F(s.length));
            Conf.End();
        }
    }
}
