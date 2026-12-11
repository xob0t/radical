// The visibility probe's coroutine watcher (VisibilityProbe.cs): OnBecameVisible and OnBecameInvisible returning
// IEnumerator, which Unity runs as coroutines. Each logs its first step and the step after one yield.
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class VisibilityCoroutineWatcher : MonoBehaviour
    {
        IEnumerator OnBecameVisible() { return Run("OnBecameVisible"); }
        IEnumerator OnBecameInvisible() { return Run("OnBecameInvisible"); }

        IEnumerator Run(string message)
        {
            Log(message, 0);
            yield return null;
            Log(message, 1);
        }

        void Log(string message, int step)
        {
            Renderer r = GetComponent<Renderer>();
            Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " " + message +
                      " step=" + step + " isVisible=" + (r != null ? Conf.B(r.isVisible) : "-"));
        }
    }
}
