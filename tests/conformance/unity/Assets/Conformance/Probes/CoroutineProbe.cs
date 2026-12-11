// StartCoroutine's handle: Unity runs a coroutine's first step inside StartCoroutine and returns null
// when the coroutine is already over (it never yielded). Games restart work with `if (c == null) c =
// StartCoroutine(...)`, which only works with that null.
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("coroutine")]
    public class CoroutineProbe : Probe
    {
        Coroutine m_restart;
        int m_runs;
        public override int Frames { get { return 8; } }

        protected override void Step()
        {
            if (Frame == 0)
            {
                Coroutine ended = StartCoroutine(Ends());
                Coroutine yielding = StartCoroutine(YieldsOnce());
                Conf.Begin("start");
                Conf.Add("ended_null", Conf.B(ended == null));
                Conf.Add("yielding_null", Conf.B(yielding == null));
                Conf.End();
            }
            // The restart pattern: a new run only while the handle is null.
            if (m_restart == null)
            {
                m_runs++;
                m_restart = StartCoroutine(Ends());
            }
            Conf.Begin("frame");
            Conf.Add("frame", Frame);
            Conf.Add("runs", m_runs);
            Conf.Add("handle_null", Conf.B(m_restart == null));
            Conf.End();
            if (Frame == 4) Finish();
        }

        IEnumerator Ends()
        {
            yield break;
        }

        IEnumerator YieldsOnce()
        {
            yield return null;
            Conf.Begin("resumed");
            Conf.Add("frame", Frame);
            Conf.End();
        }
    }
}
