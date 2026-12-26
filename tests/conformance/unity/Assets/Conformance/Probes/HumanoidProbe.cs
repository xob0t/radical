using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("humanoid")]
    public class HumanoidProbe : Probe
    {
        public Animator actor;
        public HumanoidIK ik;
        public override int Frames { get { return 4; } }
        protected override void Step()
        {
            Conf.Line("human=" + Conf.B(actor.isHuman));
            for (int i = 0; i < 6; ++i)
            {
                actor.Play(i < 3 ? "Muscles" : "Baked", 0, (i % 3) * .5f);
                actor.Update(0);
                for (int j = 0; j < 55; ++j)
                {
                    var t = actor.GetBoneTransform((HumanBodyBones)j);
                    Conf.Begin("joint");
                    Conf.Add("sample", i);
                    Conf.Add("bone", j);
                    if (t != null)
                    {
                        Conf.Add("local", Conf.V(t.localPosition));
                        Conf.Add("rotation", Conf.Q(t.localRotation));
                        Conf.Add("world", Conf.V(t.position));
                        Conf.Add("orientation", Conf.Q(t.rotation));
                    }
                    Conf.End();
                }
            }
            ik.record = true;
            actor.Update(0);
            ik.record = false;
            Finish();
        }
    }
}
