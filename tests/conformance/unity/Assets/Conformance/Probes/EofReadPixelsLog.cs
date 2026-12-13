// Target logger for the eof-readpixels destroy case (EofReadPixelsProbe.cs).
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class EofReadPixelsLog : MonoBehaviour
    {
        void Log(string what)
        {
            if (!Conf.Done) Conf.Line("target " + what);
        }

        void OnEnable()
        {
            StartCoroutine(EndOfFrame());
        }

        IEnumerator EndOfFrame()
        {
            for (;;)
            {
                yield return new WaitForEndOfFrame();
                Log("eof");
            }
        }

        void FixedUpdate() { Log("fixed"); }
        void Update() { Log("update"); }
        void LateUpdate() { Log("late"); }
        void OnDisable() { Log("disable"); }
        void OnDestroy() { Log("destroy"); }
    }
}
