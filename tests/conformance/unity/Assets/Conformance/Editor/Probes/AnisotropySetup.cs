using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AnisotropySetup
    {
        [ProbeSetup]
        static void Setup(AnisotropyProbe probe)
        {
            var source = new Texture2D(256, 256, TextureFormat.RGBA32, true, true);
            source.filterMode = FilterMode.Trilinear;
            for (int mip = 0; mip < source.mipmapCount; mip++)
            {
                int side = 256 >> mip;
                var pixels = new Color32[side * side];
                for (int i = 0; i < pixels.Length; i++) pixels[i] = new Color32((byte)(30 * mip), 0, 0, 255);
                source.SetPixels32(pixels, mip);
            }
            source.Apply(false, false);
            Save(source, "Anisotropy.asset");
            probe.source = source;
            probe.material = new Material(Shader.Find("Hidden/Conformance/Anisotropy"));
            Save(probe.material, "Anisotropy.mat");
        }
    }
}
