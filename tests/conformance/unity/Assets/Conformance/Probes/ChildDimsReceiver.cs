// The childdims probe's receiver (ChildDimsProbe.cs): logs OnRectTransformDimensionsChange and
// OnChildRectTransformDimensionsChange with the probe's frame and phase.
using UnityEngine;

namespace RadicalConformance
{
    public class ChildDimsReceiver : MonoBehaviour
    {
        public string label;

        void OnRectTransformDimensionsChange() { Log("OnRectTransformDimensionsChange"); }
        void OnChildRectTransformDimensionsChange() { Log("OnChildRectTransformDimensionsChange"); }

        void Log(string message)
        {
            if (!ChildDimsProbe.Logging) return;
            Conf.Line("M f=" + ChildDimsProbe.At + " " + ChildDimsProbe.Phase + " " + label + " " + message);
        }
    }
}
