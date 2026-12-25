// Helper MonoBehaviour for CanvasGroupUtilityProbe: records OnRectTransformDimensionsChange notifications.
using UnityEngine;

namespace RadicalConformance
{
    public class CanvasDimsWatcher : MonoBehaviour
    {
        public string label;

        void OnRectTransformDimensionsChange()
        {
            if (CanvasGroupUtilityProbe.LoggingDims)
                Conf.Line("dims_msg " + label);
        }
    }
}
