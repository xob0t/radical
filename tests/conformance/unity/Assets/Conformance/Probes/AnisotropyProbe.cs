using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("anisotropy")]
    public class AnisotropyProbe : Probe
    {
        public Texture2D source;
        public Material material;
        RenderTexture target;
        Texture2D read;

        int Red(AnisotropicFiltering mode, int level)
        {
            QualitySettings.anisotropicFiltering = mode;
            source.anisoLevel = level;
            Graphics.Blit(source, target, material);
            RenderTexture.active = target;
            read.ReadPixels(new Rect(8, 8, 1, 1), 0, 0, false);
            RenderTexture.active = null;
            return read.GetPixels32()[0].r;
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            target = new RenderTexture(16, 16, 0, RenderTextureFormat.ARGB32);
            target.Create();
            read = new Texture2D(1, 1, TextureFormat.RGBA32, false);
            const AnisotropicFiltering normal = AnisotropicFiltering.Enable;
            const AnisotropicFiltering forced = AnisotropicFiltering.ForceEnable;
            int plain = Red(normal, 1);
            int high = Red(normal, 16);
            int minimum = Red(normal, 9);
            Conf.Begin("filtered");
            Conf.Add("finer", Conf.B(minimum < plain));
            Conf.Add("disabled", Conf.B(Red(AnisotropicFiltering.Disable, 16) == plain));
            Conf.Add("forced", Conf.B(Red(forced, 1) == minimum));
            Conf.Add("level", source.anisoLevel);
            Conf.Add("higher", Conf.B(Red(forced, 16) == high));
            Conf.Add("zero", Conf.B(Red(forced, 0) == plain));
            source.filterMode = FilterMode.Point;
            Conf.Add("point", Conf.B(Red(forced, 16) == Red(normal, 0)));
            Conf.End();
            Finish();
        }
    }
}
