// The visibility probe's mutator (VisibilityProbe.cs, case "mutate"): on its first OnBecameVisible it tints its own
// sprite red and disables the renderer of "B", which entered the view in the same cull.
using UnityEngine;

namespace RadicalConformance
{
    public class VisibilityMutator : MonoBehaviour
    {
        bool m_done;

        void OnBecameVisible()
        {
            Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " OnBecameVisible");
            if (m_done) return;
            m_done = true;
            GetComponent<SpriteRenderer>().color = Color.red;
            GameObject b = GameObject.Find("B");
            if (b != null) b.GetComponent<SpriteRenderer>().enabled = false;
            Conf.Line("M f=" + VisibilityProbe.At + " " + name + " tinted itself and disabled B");
        }

        void OnBecameInvisible()
        {
            Conf.Line("M f=" + VisibilityProbe.At + " " + VisibilityProbe.Phase + " " + name + " OnBecameInvisible");
        }
    }
}
