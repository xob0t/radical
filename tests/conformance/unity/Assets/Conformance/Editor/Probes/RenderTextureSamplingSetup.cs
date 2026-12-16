using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class RenderTextureSamplingSetup
    {
        [ProbeSetup]
        static void Setup(RenderTextureSamplingProbe probe)
        {
            probe.authored = new RenderTexture(16, 16, 0);
            probe.authored.wrapMode = TextureWrapMode.Repeat;
            probe.authored.filterMode = FilterMode.Point;
            probe.authored.anisoLevel = 3;
            Save(probe.authored, "Sampling.renderTexture");
        }
    }
}
