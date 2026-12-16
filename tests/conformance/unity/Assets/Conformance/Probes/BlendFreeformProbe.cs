using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("blend-freeform")]
    public class BlendFreeformProbe : Probe
    {
        public Animator actor;
        public override int Frames { get { return 1; } }

        void Sample(string state, float x, float y)
        {
            actor.SetFloat("X", x);
            actor.SetFloat("Y", y);
            actor.Play(state, 0, 0f);
            actor.Update(0f);
            var body = actor.transform.Find("Body");
            Conf.Begin(state);
            Conf.Add("x", Conf.F(x));
            Conf.Add("y", Conf.F(y));
            for (int i = 0; i < body.childCount; i++)
                Conf.Add("w" + i, Conf.F(body.GetChild(i).localPosition.x));
            Conf.End();
        }

        protected override void Step()
        {
            foreach (string state in new [] { "FreeformDirectional2D", "FreeformCartesian2D" })
            {
                Sample(state, 0f, 0f);
                Sample(state, 0.25f, 0f);
                Sample(state, 1f, 0f);
                Sample(state, 1.5f, 0f);
                Sample(state, 2.5f, 0f);
                Sample(state, 0.8f, 0.9f);
                Sample(state, 0.3f, 0.4f);
                Sample(state, 1.2f, 0.6f);
                Sample(state, -0.7f, 0.25f);
                Sample(state, -0.7f, -0.25f);
                Sample(state, 0.5f, -1.5f);
                Sample(state, -2f, 2f);
            }
            Finish();
        }
    }
}
