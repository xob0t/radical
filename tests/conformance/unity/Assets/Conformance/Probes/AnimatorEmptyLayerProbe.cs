using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-empty-layer")]
    public class AnimatorEmptyLayerProbe : Probe
    {
        public Animator over, add;
        public override int Frames { get { return 2; } }

        static void Fade(Animator a, string from, string to)
        {
            a.Play(from, 1, 0);
            a.Update(0);
            a.CrossFadeInFixedTime(to, 1, 1, 0);
            a.Update(0);
            Conf.Begin(a.name + " " + from + " " + to);
            for (int i = 0; i <= 4; ++i)
            {
                if (i != 0) a.Update(.25f);
                Conf.Add("x" + i, Conf.F(a.transform.GetChild(0).localPosition.x));
            }
            Conf.End();
        }

        protected override void Step()
        {
            foreach (var a in new[] { over, add })
            {
                Fade(a, "Empty", "Upper");
                Fade(a, "Upper", "Empty");
                Fade(a, "Hold", "Upper");
                Fade(a, "Other", "Upper");
            }
            Finish();
        }
    }
}
