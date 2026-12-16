using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("prepass")]
    public class PrepassProbe : Probe
    {
        RenderTexture target;
        public override int Frames { get { return 2; } }

        protected override void Step()
        {
            if (Frame == 0)
            {
                target = new RenderTexture(64, 64, 24, RenderTextureFormat.ARGB32);
                target.Create();
                var camera = GetComponent<Camera>();
                Conf.Line("path " + (int)camera.renderingPath);
                var mesh = GetComponentInChildren<MeshRenderer>();
                mesh.shadowCastingMode = UnityEngine.Rendering.ShadowCastingMode.ShadowsOnly;
                mesh.receiveShadows = false;
                if (mesh.shadowCastingMode != UnityEngine.Rendering.ShadowCastingMode.ShadowsOnly || mesh.receiveShadows)
                    Conf.Line("shadow flags did not round-trip");
                mesh.shadowCastingMode = UnityEngine.Rendering.ShadowCastingMode.On;
                mesh.receiveShadows = true;
                if (mesh.shadowCastingMode != UnityEngine.Rendering.ShadowCastingMode.On || !mesh.receiveShadows)
                    Conf.Line("shadow flags did not reset");
                camera.targetTexture = target;
                return;
            }
            var read = new Texture2D(64, 64, TextureFormat.RGBA32, false);
            RenderTexture.active = target;
            read.ReadPixels(new Rect(0, 0, 64, 64), 0, 0, false);
            RenderTexture.active = null;
            Color32 pixel = read.GetPixels32()[32 * 64 + 32];
            Conf.Line("centre " + pixel.r + " " + pixel.g + " " + pixel.b);
            Finish();
        }
    }
}
