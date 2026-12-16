using UnityEngine;

namespace RadicalConformance
{
    static class ParticleReplaySetup
    {
        [ProbeSetup]
        public static void Setup(ParticleReplayProbe probe)
        {
            var go = new GameObject("Emitter");
            go.transform.SetParent(probe.transform);
            probe.source = go.AddComponent<ParticleSystem>();
            var main = probe.source.main;
            main.playOnAwake = false;
            main.cullingMode = ParticleSystemCullingMode.AlwaysSimulate;
            var emission = probe.source.emission;
            emission.rateOverTime = 10f;
            probe.source.randomSeed = 12345;
        }
    }
}
