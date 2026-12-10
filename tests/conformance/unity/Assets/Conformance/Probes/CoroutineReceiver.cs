// The message-coroutine probe's receiver (MessageCoroutineProbe.cs): an IEnumerator Start and an IEnumerator
// message, each logging its steps with the probe's frame.
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class CoroutineReceiver : MonoBehaviour
    {
        void Log(string what, int step)
        {
            Conf.Begin(what);
            Conf.Add("step", step);
            Conf.Add("frame", MessageCoroutineProbe.Instance.ProbeFrame);
            Conf.End();
        }

        IEnumerator Start()
        {
            if (Conf.Case == "send") yield break;
            Log("start", 0);
            yield return null;
            Log("start", 1);
            yield return null;
            Log("start", 2);
        }

        IEnumerator Launch(int n)
        {
            for (int i = 0; i < n; i++)
            {
                Log("launch", i);
                yield return null;
            }
            Log("launch-end", n);
        }
    }
}
