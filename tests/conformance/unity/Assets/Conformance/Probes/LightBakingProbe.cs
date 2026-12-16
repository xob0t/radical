using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("light-baking")]
    public class LightBakingProbe : Probe
    {
        static void Record(Light light)
        {
            var state = light.bakingOutput;
            Conf.Line("enabled " + light.enabled + " baked " + state.isBaked
                      + " type " + (int)state.lightmapBakeType + " mode " + (int)state.mixedLightingMode
                      + " probe " + state.probeOcclusionLightIndex + " mask " + state.occlusionMaskChannel);
        }

        protected override void Step()
        {
            var light = new GameObject("Light").AddComponent<Light>();
            Record(light);
            var state = light.bakingOutput;
            state.isBaked = true;
            state.lightmapBakeType = LightmapBakeType.Baked;
            light.bakingOutput = state;
            Record(light);
            var copy = Object.Instantiate(light);
            Record(copy);
            state.lightmapBakeType = LightmapBakeType.Mixed;
            state.mixedLightingMode = MixedLightingMode.Shadowmask;
            state.probeOcclusionLightIndex = 3;
            state.occlusionMaskChannel = 2;
            light.bakingOutput = state;
            Record(light);
            Record(copy);
            Finish();
        }
    }
}
