using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("default-bump")]
    public class DefaultBumpProbe : Probe
    {
        public Material material;
        RenderTexture target;
        Texture2D read;

        void Sample(string label)
        {
            Graphics.Blit(Texture2D.whiteTexture, target, material);
            RenderTexture.active = target;
            read.ReadPixels(new Rect(0, 0, 2, 1), 0, 0, false);
            RenderTexture.active = null;
            var pixels = read.GetPixels32();
            Color32 raw = pixels[0], normal = pixels[1];
            Conf.Line(label + " raw " + raw.r + " " + raw.g + " " + raw.b + " " + raw.a
                + " normal " + normal.r + " " + normal.g + " " + normal.b);
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            target = new RenderTexture(2, 1, 0, RenderTextureFormat.ARGB32);
            target.Create();
            read = new Texture2D(2, 1, TextureFormat.RGBA32, false);
            Sample("unset");
            material.SetTexture("_BumpMap", Texture2D.whiteTexture);
            Sample("assigned");
            material.SetTexture("_BumpMap", null);
            Sample("cleared");
            Finish();
        }
    }
}
