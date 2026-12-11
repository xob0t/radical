// The anim-event-coroutine probe's receiver (AnimEventCoroutineProbe.cs), on the Animator's GameObject.
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class AnimEventCoroutineTarget : MonoBehaviour
    {
        static void Log(string what, int step, int value)
        {
            Conf.Begin(what);
            Conf.Add("step", step);
            Conf.Add("value", value);
            Conf.End();
        }

        IEnumerator Beat(int id)
        {
            int at = AnimEventCoroutineProbe.Frame_;
            Log("beat", 0, id);
            yield return null;
            Log("beat", 1, AnimEventCoroutineProbe.Frame_ - at);
        }

        IEnumerator Named()
        {
            int at = AnimEventCoroutineProbe.Frame_;
            Log("named", 0, at);
            yield return null;
            Log("named", 1, AnimEventCoroutineProbe.Frame_ - at);
        }
    }
}
