// StartCoroutine(string) and StartCoroutine(string, object): Unity finds the named method returning IEnumerator
// (private ones too), runs its first step inside the call and resumes it as a coroutine; StopCoroutine(string)
// stops it. Radical used to start nothing when dn2cpp's IEnumerator class for the method's return type wasn't the
// one it looked up by name (Mother Russia Bleeds' typed captions, StartCoroutine("TypeLetters")).
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("coroutine-name")]
    public class CoroutineNameProbe : Probe
    {
        public override int Frames { get { return 10; } }

        protected override void Step()
        {
            if (Frame == 1)
            {
                Conf.Line("start Count");
                Coroutine c = StartCoroutine("Count");
                Conf.Line("started Count handle=" + Conf.B(c != null));
                Conf.Line("start Repeat 3");
                Coroutine r = StartCoroutine("Repeat", 3);
                Conf.Line("started Repeat handle=" + Conf.B(r != null));
            }
            if (Frame == 4)
            {
                Conf.Line("stop Count");
                StopCoroutine("Count");
            }
            if (Frame == 8) Finish();
        }

        IEnumerator Count()
        {
            for (int i = 0; ; i++)
            {
                Conf.Line("Count f=" + Frame + " i=" + i);
                yield return null;
            }
        }

        IEnumerator Repeat(int n)
        {
            for (int i = 0; i < n; i++)
            {
                Conf.Line("Repeat f=" + Frame + " i=" + i + " of " + n);
                yield return null;
            }
            Conf.Line("Repeat f=" + Frame + " done");
        }
    }
}
