using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-loop-pose")]
    public class AnimatorLoopPoseProbe : Probe
    {
        public Animator actor;
        public Transform body, euler;
        public SpriteRenderer sprite;

        public override int Frames { get { return 4; } }

        protected override void Step()
        {
            for (int i = 0; i < 4; ++i)
            {
                for (int j = 1; j <= 4; ++j)
                {
                    actor.Play("Pose" + i, 0, j * .25f);
                    actor.Update(0f);
                    Quaternion q = body.localRotation;
                    Conf.Begin("pose");
                    Conf.Add("flags", i);
                    Conf.Add("quarter", j);
                    Conf.Add("root", Conf.F(actor.transform.localPosition.x));
                    Conf.Add("x", Conf.F(body.localPosition.x));
                    Conf.Add("scale", Conf.F(body.localScale.x));
                    Conf.Add("alpha", Conf.F(sprite.color.a));
                    Conf.Add("qx", Conf.F(q.x));
                    Conf.Add("qy", Conf.F(q.y));
                    Conf.Add("qz", Conf.F(q.z));
                    Conf.Add("qw", Conf.F(q.w));
                    Conf.Add("eulerY", Conf.F(euler.localRotation.y));
                    Conf.End();
                }
            }
            Finish();
        }
    }
}
