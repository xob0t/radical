// The stencilfaces probe (StencilFacesProbe.cs): its materials, of StencilFacesProbe.shader, saved as assets so the
// player builds the shader.
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class StencilFacesSetup
    {
        // UnityEngine.Rendering.CompareFunction, StencilOp and CullMode values.
        const float Equal = 3, Always = 8, Keep = 0, Replace = 2, IncrSat = 3, CullOff = 0, CullFront = 1, CullBack = 2;

        [ProbeSetup]
        static void Setup(StencilFacesProbe probe)
        {
            Shader shader = Shader.Find("Hidden/Conformance/StencilFaces");
            if (shader == null) throw new System.Exception("Hidden/Conformance/StencilFaces not imported");
            // Front faces Replace (7), back faces IncrSat (from the camera's clear, 0, to 1); no colour.
            probe.write = Make(shader, "StencilFacesWrite", Color.white, CullOff, 0, 7, Always, Replace, Always, IncrSat);
            probe.red = Make(shader, "StencilFacesRed", Color.red, CullOff, 15, 7, Equal, Keep, Equal, Keep);
            probe.green = Make(shader, "StencilFacesGreen", Color.green, CullOff, 15, 1, Equal, Keep, Equal, Keep);
            probe.blue = Make(shader, "StencilFacesBlue", Color.blue, CullBack, 15, 0, Always, Keep, Always, Keep);
            probe.yellow = Make(shader, "StencilFacesYellow", Color.yellow, CullFront, 15, 0, Always, Keep, Always, Keep);
        }

        static Material Make(Shader shader, string name, Color color, float cull, float mask, float stencilRef,
                             float compFront, float passFront, float compBack, float passBack)
        {
            var mat = new Material(shader) { name = name };
            mat.SetColor("_Color", color);
            mat.SetFloat("_Cull", cull);
            mat.SetFloat("_ColorMask", mask);
            mat.SetFloat("_Ref", stencilRef);
            mat.SetFloat("_CompFront", compFront);
            mat.SetFloat("_PassFront", passFront);
            mat.SetFloat("_CompBack", compBack);
            mat.SetFloat("_PassBack", passBack);
            Save(mat, name + ".mat");
            return mat;
        }
    }
}
