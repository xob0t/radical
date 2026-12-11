// The visibility probe's watcher (VisibilityProbe.cs): logs OnBecameVisible and OnBecameInvisible with the probe's
// frame, the phase they came in and the renderer's isVisible at that moment.
using UnityEngine;

namespace RadicalConformance
{
    public class VisibilityWatcher : MonoBehaviour
    {
        void OnBecameVisible() { Log("OnBecameVisible"); }
        void OnBecameInvisible() { Log("OnBecameInvisible"); }

        void Log(string message)
        {
            Renderer r = GetComponent<Renderer>();
            Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " " + message +
                      " isVisible=" + (r != null ? Conf.B(r.isVisible) : "-") + " enabled=" + Conf.B(enabled));
        }
    }
}
