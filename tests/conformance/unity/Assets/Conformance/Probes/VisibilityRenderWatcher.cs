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
            if (Conf.Case != "willrender-mutate" || name != "Tint") return;
            if (VisibilityProbe.At == 0) GetComponent<SpriteRenderer>().color = Color.red;
            if (VisibilityProbe.At == 5) r.enabled = false;
            if (VisibilityProbe.At == 9) Destroy(gameObject);
        }

        void OnBecameVisible() { Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " OnBecameVisible"); }
        void OnBecameInvisible() { Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " OnBecameInvisible"); }
    }
}
