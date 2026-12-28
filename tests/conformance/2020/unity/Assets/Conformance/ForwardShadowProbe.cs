using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("forward-shadow")]
    public class ForwardShadowProbe : Probe
    {
        RenderTexture target;
        MeshRenderer receiver;
        Light lamp;
        public override int Frames { get { return 5; } }

        protected override void Step()
        {
            if (Frame == 0)
            {
                target = new RenderTexture(65, 65, 24, RenderTextureFormat.ARGB32);
                target.Create();
                GetComponent<Camera>().targetTexture = target;
                receiver = transform.Find("Receiver").GetComponent<MeshRenderer>();
                lamp = GetComponentInChildren<Light>();
                return;
            }
            var read = new Texture2D(65, 65, TextureFormat.RGBA32, false);
            RenderTexture.active = target;
            read.ReadPixels(new Rect(0, 0, 65, 65), 0, 0, false);
            RenderTexture.active = null;
            var pixels = read.GetPixels32();
            int centre = pixels[32 * 65 + 32].r;
            int side = pixels[32 * 65 + 55].r;
            Conf.Line("sample " + Frame + " lit=" + (side > 16 ? 1 : 0) + " shadow=" + (centre + 16 < side ? 1 : 0));
            if (Frame == 4) { Finish(); return; }
            receiver.receiveShadows = Frame == 2;
            if (Frame == 2) lamp.type = LightType.Point;
        }
    }
}
