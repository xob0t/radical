using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-curves")]
    public class AnimatorCurvesProbe : Probe
    {
        public Animator actor;
        public override int Frames { get { return 2; } }

        void Read(string label)
        {
            int id = Animator.StringToHash("Output");
            Conf.Begin(label);
            Conf.Add("value", Conf.F(actor.GetFloat("Output")));
            Conf.Add("id", Conf.F(actor.GetFloat(id)));
            Conf.Add("curve", Conf.B(actor.IsParameterControlledByCurve("Output")));
            Conf.Add("byID", Conf.B(actor.IsParameterControlledByCurve(id)));
            Conf.Add("mix", Conf.B(actor.IsParameterControlledByCurve("Mix")));
            Conf.End();
        }

        void Sample(string state, float time)
        {
            actor.Play(state, 0, time);
            actor.Update(0);
            Read(state);
        }

        protected override void Step()
        {
            Read("start");
            actor.SetFloat("Output", 19);
            Read("writeGap");
            Sample("Gap", 0);
            Sample("Ramp", .25f);
            actor.SetFloat("Output", 20);
            Read("writeRamp");
            actor.Update(.25f);
            Read("advance");
            Sample("Hold", 0);
            Sample("Gap", 0);
            actor.SetFloat("Mix", .25f);
            Sample("Blend", .5f);
            Sample("High", 0);
            actor.CrossFadeInFixedTime("Gap", .5f, 0, 0);
            actor.Update(0);
            actor.Update(.25f);
            Read("fade");
            actor.Update(.25f);
            Read("end");
            Finish();
        }
    }
}
