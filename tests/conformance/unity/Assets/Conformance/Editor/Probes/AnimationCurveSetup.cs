using UnityEngine;

namespace RadicalConformance
{
    static class AnimationCurveSetup
    {
        [ProbeSetup]
        static void Setup(AnimationCurveProbe probe)
        {
            probe.saved = AnimationCurve.Linear(0f, 1f, 1f, 5f);
            probe.saved.postWrapMode = WrapMode.Loop;
        }
    }
}
