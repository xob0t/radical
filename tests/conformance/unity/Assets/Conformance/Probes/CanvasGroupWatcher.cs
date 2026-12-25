// Helper MonoBehaviour for CanvasGroupUtilityProbe: records OnCanvasGroupChanged notifications.
using UnityEngine;

namespace RadicalConformance
{
    public class CanvasGroupWatcher : MonoBehaviour
    {
        public string label;

        void OnCanvasGroupChanged()
        {
            if (CanvasGroupUtilityProbe.LoggingGroups)
                Conf.Line("cg_msg " + label);
        }
    }
}
