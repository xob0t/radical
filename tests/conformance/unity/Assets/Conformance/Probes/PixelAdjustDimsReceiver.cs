using UnityEngine;

namespace RadicalConformance
{
    public class PixelAdjustDimsReceiver : MonoBehaviour
    {
        public string label;

        void OnRectTransformDimensionsChange()
        {
            if (PixelAdjustProbe.Logging)
                Conf.Line("M f=" + PixelAdjustProbe.At + " " + label + " OnRectTransformDimensionsChange");
        }

        void OnChildRectTransformDimensionsChange()
        {
            if (PixelAdjustProbe.Logging)
                Conf.Line("M f=" + PixelAdjustProbe.At + " " + label + " OnChildRectTransformDimensionsChange");
        }
    }
}
