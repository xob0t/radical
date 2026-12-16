using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("camera-depth-stack")]
    public class CameraDepthStackProbe : Probe
    {
        public Camera first, last;
        Camera middle;
        RenderTexture target;
        Texture2D read;

        public override int Frames { get { return 3; } }

        protected override void Step()
        {
            if (Frame == 0)
            {
                middle = GetComponent<Camera>();
                target = new RenderTexture(16, 16, 24, RenderTextureFormat.ARGB32);
                target.Create();
                read = new Texture2D(16, 16, TextureFormat.RGBA32, false);
                first.targetTexture = middle.targetTexture = last.targetTexture = target;
                return;
            }
            Conf.Line("last " + Pair(target));
            if (Frame == 1) middle.clearFlags = CameraClearFlags.Depth;
            else Finish();
        }

        void OnRenderImage(RenderTexture source, RenderTexture destination)
        {
            if (!Conf.Done)
                Conf.Line("effect " + Pair(source) + " sourceTarget=" + Conf.B(source == target) +
                          " destTarget=" + Conf.B(destination == target));
            Graphics.Blit(source, destination);
        }

        string Pair(RenderTexture rt)
        {
            var saved = RenderTexture.active;
            RenderTexture.active = rt;
            read.ReadPixels(new Rect(0, 0, 16, 16), 0, 0, false);
            RenderTexture.active = saved;
            var pixels = read.GetPixels32();
            return Rgb(pixels[8 * 16 + 4]) + " " + Rgb(pixels[8 * 16 + 12]);
        }

        static string Rgb(Color32 c)
        {
            return c.r.ToString("X2") + c.g.ToString("X2") + c.b.ToString("X2");
        }
    }
}
