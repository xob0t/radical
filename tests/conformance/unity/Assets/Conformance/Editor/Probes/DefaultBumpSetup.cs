using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class DefaultBumpSetup
    {
        [ProbeSetup]
        static void Setup(DefaultBumpProbe probe)
        {
            var material = new Material(Shader.Find("Hidden/Conformance/DefaultBump"));
            Save(material, "DefaultBump.mat");
            probe.material = material;
        }
    }
}
