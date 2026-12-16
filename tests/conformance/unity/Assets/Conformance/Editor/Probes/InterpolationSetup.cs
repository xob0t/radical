using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class InterpolationSetup
    {
        [ProbeSetup]
        static void Setup(InterpolationProbe probe)
        {
            var falling = Child(probe.transform, "Falling").AddComponent<Rigidbody>();
            falling.interpolation = RigidbodyInterpolation.Interpolate;
            var moving = Child(probe.transform, "Moving").AddComponent<Rigidbody>();
            moving.isKinematic = true;
            moving.interpolation = RigidbodyInterpolation.Interpolate;
        }
    }
}
