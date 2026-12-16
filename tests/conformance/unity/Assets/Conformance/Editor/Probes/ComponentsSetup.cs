// The components probe (ComponentsProbe.cs): source filters with independent settings and enabled states.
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
            var source = filters.AddComponent<AudioSource>();
            source.playOnAwake = false;
            source.bypassEffects = true;
            filters.AddComponent<AudioLowPassFilter>().cutoffFrequency = 5500;
            var high = filters.AddComponent<AudioHighPassFilter>();
            high.cutoffFrequency = 456;
            high.enabled = false;
            var distortion = filters.AddComponent<AudioDistortionFilter>();
            distortion.distortionLevel = .375f;
            distortion.enabled = false;
            filters.AddComponent<AudioEchoFilter>().enabled = false;
            probe.target = filters;
        }
    }
}
