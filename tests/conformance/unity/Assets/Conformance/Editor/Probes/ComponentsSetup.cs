// The components probe (ComponentsProbe.cs): Filters, with an AudioSource, an enabled AudioLowPassFilter and a disabled
// AudioHighPassFilter.
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class ComponentsSetup
    {
        [ProbeSetup]
        static void Setup(ComponentsProbe probe)
        {
            GameObject filters = Child(probe.transform, "Filters");
            filters.AddComponent<AudioSource>().playOnAwake = false;
            filters.AddComponent<AudioLowPassFilter>();
            filters.AddComponent<AudioHighPassFilter>().enabled = false;
            probe.target = filters;
        }
    }
}
