using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("rt-sampling")]
    public class RenderTextureSamplingProbe : Probe
    {
        public RenderTexture authored;

        static void Sample(string label, Texture t)
        {
            Conf.Line(label + " wrap=" + (int)t.wrapMode + " filter=" + (int)t.filterMode + " aniso=" + t.anisoLevel);
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var texture = new Texture2D(8, 8);
            var target = new RenderTexture(8, 8, 0);
            Sample("texture", texture);
            Sample("target", target);
            Sample("authored", authored);
            var temp = RenderTexture.GetTemporary(73, 39, 0);
            Sample("temporary", temp);
            temp.wrapMode = TextureWrapMode.Mirror;
            temp.filterMode = FilterMode.Point;
            temp.anisoLevel = 4;
            Sample("modified", temp);
            RenderTexture.ReleaseTemporary(temp);
            temp = RenderTexture.GetTemporary(73, 39, 0);
            Sample("next", temp);
            RenderTexture.ReleaseTemporary(temp);
            Destroy(target);
            Destroy(texture);
            Finish();
        }
    }
}
