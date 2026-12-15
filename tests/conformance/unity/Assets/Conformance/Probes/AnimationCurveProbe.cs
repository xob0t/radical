using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animation-curve")]
    public class AnimationCurveProbe : Probe
    {
        public AnimationCurve saved;

        protected override void Step()
        {
            var keys = new[] { new Keyframe(1f, 6f), new Keyframe(0f, 2f, 0f, 4f) };
            var curve = new AnimationCurve(keys);
            keys[0] = new Keyframe(1f, 100f);
            Conf.Begin("curve");
            Conf.Add("default", Conf.F(new AnimationCurve().Evaluate(0.5f)));
            Conf.Add("empty", Conf.F(new AnimationCurve(new Keyframe[0]).Evaluate(0.5f)));
            Conf.Add("middle", Conf.F(curve.Evaluate(0.5f)));
            Conf.Add("end", Conf.F(curve.Evaluate(1f)));
            Conf.Add("saved", Conf.F(saved.Evaluate(0.5f)));
            Conf.Add("loop", Conf.F(saved.Evaluate(1.5f)));
            Conf.End();
            Finish();
        }
    }
}
