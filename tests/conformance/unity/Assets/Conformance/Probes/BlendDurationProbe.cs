using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("blend-duration")]
    public class BlendDurationProbe : Probe
    {
        public Animator actor;
        public override int Frames { get { return 1; } }

        void Sample(float mix, float rate)
        {
            actor.SetFloat("Mix", mix);
            actor.SetFloat("Rate", rate);
            actor.Play("Move", 0, 0f);
            actor.Update(0f);
            actor.Update(0.125f);
            var state = actor.GetCurrentAnimatorStateInfo(0);
            Conf.Begin("blend");
            Conf.Add("mix", Conf.F(mix));
            Conf.Add("rate", Conf.F(rate));
            Conf.Add("length", Conf.F(state.length));
            Conf.Add("phase", Conf.F(state.normalizedTime));
            Conf.End();
        }

        protected override void Step()
        {
            Sample(0f, 1f);
            Sample(0.5f, 1f);
            Sample(1f, 1f);
            Sample(1f, 0.5f);
            Sample(1f, 0f);
            Sample(1f, -1f);
            Finish();
        }
    }
}
