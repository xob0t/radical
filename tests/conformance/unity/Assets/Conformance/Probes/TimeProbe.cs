// Time: deltaTime, time, fixedTime, fixedDeltaTime and the FixedUpdate count per frame (Unity's tick clock), run at
// several capture frame rates (tests/conformance/cases), through timeScale 0 and 0.5 and a fixedDeltaTime change.
// Cases (Conf.Case):
//   paused    pause in Awake, then resume at a fraction of the fixed step
//   default   every value as it is, from the first frame, plus Time.frameCount, Time.inFixedTimeStep and a
//             maximumDeltaTime set below the frame's delta
//   relative  counted from the first frame whose Time.time is past 0 (Unity's first frame already is, Radical's
//             second), so where the clock started doesn't matter: the FixedUpdates per frame, deltaTime,
//             fixedDeltaTime, timeScale and how far fixedTime lags time (radical#430). Its settings change by that
//             count too.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("time")]
    public class TimeProbe : Probe
    {
        int m_fixed;  // FixedUpdates since the last Update
        int m_fixedTotal;
        float m_start;
        bool Absolute { get { return Conf.Case != "relative"; } }
        int m_count = -1;  // relative: frames since the first one with Time.time > 0

        public override int Frames { get { return 102; } }

        void Awake()
        {
            if (Conf.Case == "paused" || Conf.Case == "threshold") Time.timeScale = 0f;
        }

        void FixedUpdate()
        {
            m_fixed++;
            m_fixedTotal++;
            if (!Absolute || Conf.Case == "threshold") return;
            Conf.Begin("fixed");
            Conf.Add("n", m_fixedTotal);
            Conf.Add("time", Conf.F(Time.time));
            Conf.Add("fixedTime", Conf.F(Time.fixedTime));
            Conf.Add("dt", Conf.F(Time.deltaTime));
            Conf.Add("fdt", Conf.F(Time.fixedDeltaTime));
            Conf.Add("inFixed", Conf.B(Time.inFixedTimeStep));
            Conf.End();
        }

        protected override void Step()
        {
            if (Conf.Case == "threshold")
            {
                if (Frame == 0)
                {
                    Time.fixedDeltaTime = 1f / 60f;
                    Time.timeScale = 0.0055f;
                }
                if (Frame == 40)
                {
                    m_start = Time.time;
                    Time.timeScale = 1f;
                }
                if (Frame >= 99)
                    Conf.Line(Frame + " elapsed>0.5 " + Conf.B(Time.time - m_start > 0.5f) +
                              " fixed " + m_fixedTotal);
                if (Frame == 101) Finish();
                return;
            }
            if (Absolute)
            {
                Conf.Begin("frame");
                Conf.Add("i", Frame);
                Conf.Add("frameCount", Time.frameCount);
                Conf.Add("fixedSteps", m_fixed);
                Conf.Add("time", Conf.F(Time.time));
                Conf.Add("dt", Conf.F(Time.deltaTime));
                Conf.Add("fixedTime", Conf.F(Time.fixedTime));
                Conf.Add("fdt", Conf.F(Time.fixedDeltaTime));
                Conf.Add("maxDt", Conf.F(Time.maximumDeltaTime));
                Conf.Add("scale", Conf.F(Time.timeScale));
                Conf.Add("sinceLoad", Conf.F(Time.timeSinceLevelLoad));
                Conf.End();
            }
            else
            {
                if (m_count < 0 && Time.time > 0f) m_count = 0;
                else if (m_count >= 0) m_count++;
            }
            if (!Absolute && m_count > 0)
            {
                Conf.Begin("frame");
                Conf.Add("n", m_count);
                Conf.Add("fixedSteps", m_fixed);
                Conf.Add("dt", Conf.F(Time.deltaTime));
                Conf.Add("fdt", Conf.F(Time.fixedDeltaTime));
                Conf.Add("scale", Conf.F(Time.timeScale));
                // In 10 us units: time and fixedTime are floats of a growing clock.
                Conf.Add("lag", Mathf.RoundToInt((Time.time - Time.fixedTime) * 100000f));
                Conf.End();
            }
            m_fixed = 0;

            if (Conf.Case == "paused")
            {
                if (Frame == 2) Time.timeScale = 0.5f;
                if (Frame == 8) Finish();
                return;
            }

            // Settings for the frames after this one.
            if (!Absolute && m_count < 0) return;
            switch (Absolute ? Frame : m_count)
            {
                case 29: Time.timeScale = 0f; break;
                case 39: Time.timeScale = 0.5f; break;
                case 49: Time.timeScale = 1f; Time.fixedDeltaTime = 1f / 60f; break;
                case 69: if (Absolute) Time.maximumDeltaTime = 0.01f; break;
                case 89: if (Absolute) Time.maximumDeltaTime = 1f / 3f; Time.fixedDeltaTime = 0.02f; break;
                case 99: Finish(); break;
            }
        }
    }
}
