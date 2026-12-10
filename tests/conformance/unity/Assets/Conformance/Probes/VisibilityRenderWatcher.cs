// The visibility probe's OnWillRenderObject watcher (VisibilityProbe.cs): logs each call with the camera rendering
// (Camera.current), plus OnBecameVisible and OnBecameInvisible.
using UnityEngine;

namespace RadicalConformance
{
    public class VisibilityRenderWatcher : MonoBehaviour
    {
        void OnWillRenderObject()
        {
            Renderer r = GetComponent<Renderer>();
            Conf.Line("W f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " camera=" +
                      (Camera.current != null ? Camera.current.name : "-") + " isVisible=" + Conf.B(r.isVisible));
        }

        void OnBecameVisible() { Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " OnBecameVisible"); }
        void OnBecameInvisible() { Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " OnBecameInvisible"); }
    }
}
