// The blitmultitap probe (BlitMultiTapProbe.cs): its material, of BlitMultiTapProbe.shader, saved as an asset so the
// player builds the shader.
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class BlitMultiTapSetup
    {
        [ProbeSetup]
        static void Setup(BlitMultiTapProbe probe)
        {
            Shader shader = Shader.Find("Hidden/Conformance/BlitMultiTap");
            if (shader == null) throw new System.Exception("Hidden/Conformance/BlitMultiTap not imported");
            var mat = new Material(shader) { name = "BlitMultiTap" };
            Save(mat, "BlitMultiTap.mat");
            probe.material = mat;
        }
    }
}
