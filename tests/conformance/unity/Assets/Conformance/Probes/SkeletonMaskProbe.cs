using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("skeleton-mask")]
    public class SkeletonMaskProbe : Probe
    {
        public Animator actor;
        public Transform body, tip, other, extra;
        public Animator single;
        public Transform singleBody, singleTip;
        public override int Frames { get { return 1; } }

        void Sample(string name, float replace, float add)
        {
            actor.SetLayerWeight(1, replace);
            actor.SetLayerWeight(2, add);
            actor.Play("Replace", 1, 0.5f);
            actor.Play("Add", 2, 0.5f);
            actor.Update(0f);
            Conf.Begin(name);
            Conf.Add("parent", Conf.F(body.localPosition.x));
            Conf.Add("selected", Conf.F(tip.localPosition.x));
            Conf.Add("excluded", Conf.F(other.localPosition.x));
            Conf.Add("unlisted", Conf.F(extra.localPosition.x));
            Conf.End();
        }

        protected override void Step()
        {
            Sample("base", 0, 0);
            Sample("override", 1, 0);
            Sample("additive", 0, 1);
            Sample("both", 0.5f, 0.5f);
            single.Play("Single", 0, 0.5f);
            single.Update(0f);
            singleBody.localPosition = new Vector3(3, 0, 0);
            single.Update(0f);
            Conf.Begin("single");
            Conf.Add("parent", Conf.F(singleBody.localPosition.x));
            Conf.Add("selected", Conf.F(singleTip.localPosition.x));
            Conf.End();
            Finish();
        }
    }
}
