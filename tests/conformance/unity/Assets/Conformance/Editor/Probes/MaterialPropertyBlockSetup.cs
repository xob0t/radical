using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class MaterialPropertyBlockSetup
    {
        [ProbeSetup]
        static void Setup(MaterialPropertyBlockProbe probe)
        {
            var matA = new Material(Shader.Find("Hidden/Conformance/MaterialProps"));
            Save(matA, "MaterialPropsA.mat");
            var matB = new Material(Shader.Find("Hidden/Conformance/MaterialPropsAlt"));
            Save(matB, "MaterialPropsB.mat");
            probe.shaderA = matA.shader;
            probe.shaderB = matB.shader;
        }
    }
}
