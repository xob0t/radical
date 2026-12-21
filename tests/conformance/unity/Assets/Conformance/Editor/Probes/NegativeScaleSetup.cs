using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class NegativeScaleSetup
    {
        const float CullFront = 1, CullBack = 2;

        [ProbeSetup]
        static void Setup(NegativeScaleProbe probe)
        {
            Shader shader = Shader.Find("Hidden/Conformance/NegativeScale");
            if (shader == null) throw new System.Exception("Hidden/Conformance/NegativeScale not imported");
            probe.cullBack = Make(shader, "NegativeScaleCullBack", CullBack);
            probe.cullFront = Make(shader, "NegativeScaleCullFront", CullFront);
        }

        static Material Make(Shader shader, string name, float cull)
        {
            var mat = new Material(shader) { name = name };
            mat.SetFloat("_Cull", cull);
            Save(mat, name + ".mat");
            return mat;
        }
    }
}
