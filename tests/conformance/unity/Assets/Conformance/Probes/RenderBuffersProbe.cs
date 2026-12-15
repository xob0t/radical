using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("render-buffers")]
    public class RenderBuffersProbe : Probe
    {
        static void Clear(RenderTexture target, Color value)
        {
            Conf.Begin("clear");
            Conf.Add("before", Conf.B(target.IsCreated()));
            RenderBuffer color = target.colorBuffer;
            Conf.Add("color", Conf.B(target.IsCreated()));
            RenderBuffer depth = target.depthBuffer;
            Conf.Add("depth", Conf.B(target.IsCreated()));
            Graphics.SetRenderTarget(color, depth);
            Conf.Add("active", Conf.B(RenderTexture.active == target));
            Conf.End();
            GL.Clear(false, true, value);
        }

        static void Read(RenderTexture target, Texture2D pixel)
        {
            RenderTexture.active = target;
            pixel.ReadPixels(new Rect(0, 0, 1, 1), 0, 0, false);
            Color32 c = pixel.GetPixels32()[0];
            Conf.Line("pixel " + c.r + " " + c.g + " " + c.b);
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var a = new RenderTexture(8, 4, 24, RenderTextureFormat.ARGB32);
            var b = new RenderTexture(4, 8, 0, RenderTextureFormat.ARGB32);
            Clear(a, Color.red);
            Clear(b, Color.green);
            Graphics.SetRenderTarget((RenderTexture)null);
            Conf.Line("screen " + Conf.B(RenderTexture.active == null));
            var pixel = new Texture2D(1, 1, TextureFormat.RGBA32, false);
            Read(a, pixel);
            Read(b, pixel);
            RenderTexture.active = null;
            Finish();
        }
    }
}
