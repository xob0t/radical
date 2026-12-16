using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("texture-half")]
    public class TextureHalfProbe : Probe
    {
        static void Pixel(string label, Color c)
        {
            Conf.Line(label + " " + Conf.F(c.r) + " " + Conf.F(c.g) + " " + Conf.F(c.b) + " " + Conf.F(c.a));
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            const float uv = 1f / 1024f;
            var tex = new Texture2D(3, 2, TextureFormat.RGBAHalf, false);
            tex.SetPixels(new[] {
                new Color(uv, 3 * uv, -0.125f, 1.25f),
                new Color(0.1f, 0.2f, 0.3f, 0.4f),
                new Color(-2, 2, 1f / 3f, 0),
                new Color(0.5f, 0.75f, 1 - uv, -uv),
                new Color(1, 0, 0, 1),
                new Color(2 * uv, 7 * uv, 4.5f, 0.625f)
            });
            tex.Apply(false, false);
            Pixel("first", tex.GetPixel(0, 0));
            Pixel("rounded", tex.GetPixel(1, 0));

            // Replace the middle column across both rows, leaving four neighbors intact.
            tex.SetPixels(1, 0, 1, 2, new[] {
                new Color(-uv, 5 * uv, 1.5f, 0.1f),
                new Color(0.333f, -0.2f, 0.7f, 2.5f)
            });
            tex.Apply(false, false);
            Pixel("updated", tex.GetPixel(1, 1));
            Color[] pixels = tex.GetPixels();
            for (int i = 0; i < pixels.Length; ++i) Pixel("pixel " + i, pixels[i]);
            Destroy(tex);
            Finish();
        }
    }
}
