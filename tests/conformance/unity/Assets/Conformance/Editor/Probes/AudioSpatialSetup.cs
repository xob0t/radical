using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AudioSpatialSetup
    {
        [ProbeSetup]
        static void Setup(AudioSpatialProbe probe)
        {
            var s = Child(probe.transform, "Emitter").AddComponent<AudioSource>();
            s.playOnAwake = false;
            s.rolloffMode = AudioRolloffMode.Linear;
            s.spatialBlend = 0.625f;
            s.spread = 90;
            s.panStereo = -0.25f;
            s.dopplerLevel = 1.5f;
            s.minDistance = 2;
            s.maxDistance = 10;
            probe.source = s;
        }
    }
}
