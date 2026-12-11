// The visibility probe's watcher without the phase (VisibilityProbe.cs, case "render"): which frame the messages come
// in and isVisible then, for cameras whose callbacks Radical doesn't fire (Camera.Render).
using UnityEngine;

namespace RadicalConformance
{
    public class VisibilityQuietWatcher : MonoBehaviour
    {
        void OnBecameVisible() { Log("OnBecameVisible"); }
        void OnBecameInvisible() { Log("OnBecameInvisible"); }

        void Log(string message)
        {
            Renderer r = GetComponent<Renderer>();
            Conf.Line("M f=" + VisibilityProbe.At + " " + name + " " + message + " isVisible=" + Conf.B(r.isVisible));
        }
    }
}
