using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("animator-rect-transform")]
    public class AnimatorRectTransformProbe : Probe
    {
        public Animator actor;
        public RectTransform rtLocalXYOnly;
        public RectTransform rtLocalXYZ;
        public RectTransform rtBothApAndLp;
        public RectTransform rtTransformLocalPos;
        public RectTransform rtTransformAndAp;
        public RectTransform rtApOnly;

        public override int Frames { get { return 1; } }

        static void LogRt(string label, RectTransform rt)
        {
            Vector3 lp = rt.localPosition;
            Vector2 ap = rt.anchoredPosition;
            Conf.Begin(label);
            Conf.Add("lpx", Conf.F(lp.x));
            Conf.Add("lpy", Conf.F(lp.y));
            Conf.Add("lpz", Conf.F(lp.z));
            Conf.Add("apx", Conf.F(ap.x));
            Conf.Add("apy", Conf.F(ap.y));
            Conf.End();
        }

        void LogAll(string prefix)
        {
            LogRt(prefix + ".lpXY", rtLocalXYOnly);
            LogRt(prefix + ".lpXYZ", rtLocalXYZ);
            LogRt(prefix + ".both", rtBothApAndLp);
            LogRt(prefix + ".trLp", rtTransformLocalPos);
            LogRt(prefix + ".trAndAp", rtTransformAndAp);
            LogRt(prefix + ".apOnly", rtApOnly);
        }

        protected override void Step()
        {
            LogAll("start");
            actor.Play("Anim", 0, 0f);
            actor.Update(0f);
            LogAll("t0");
            actor.Update(0.5f);
            LogAll("t05");
            actor.Update(0.5f);
            LogAll("t1");
            Finish();
        }
    }
}
