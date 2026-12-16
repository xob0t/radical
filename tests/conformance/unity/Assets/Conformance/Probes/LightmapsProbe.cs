using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("lightmaps")]
    public class LightmapsProbe : Probe
    {
        static string ST(Vector4 v)
        {
            return Conf.F(v.x) + "," + Conf.F(v.y) + "," + Conf.F(v.z) + "," + Conf.F(v.w);
        }

        static void Describe(string label, Renderer r)
        {
            Conf.Line(label + " baked=" + r.lightmapIndex + " " + ST(r.lightmapScaleOffset) +
                      " realtime=" + r.realtimeLightmapIndex + " " + ST(r.realtimeLightmapScaleOffset));
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            var r = new GameObject("Surface").AddComponent<MeshRenderer>();
            Describe("default", r);
            var color = new Texture2D(2, 2);
            var dir = new Texture2D(2, 2);
            var mask = new Texture2D(2, 2);
            var data = new LightmapData { lightmapColor = color, lightmapDir = dir, shadowMask = mask };
            LightmapSettings.lightmapsMode = LightmapsMode.CombinedDirectional;
            LightmapSettings.lightmaps = new[] { new LightmapData(), data };
            data.lightmapDir = null;
            LightmapData[] maps = LightmapSettings.lightmaps;
            Conf.Line("maps=" + maps.Length + " mode=" + (int)LightmapSettings.lightmapsMode +
                      " empty=" + Conf.B(maps[0].lightmapColor == null) +
                      " color=" + Conf.B(maps[1].lightmapColor == color) +
                      " dir=" + Conf.B(maps[1].lightmapDir == dir) +
                      " mask=" + Conf.B(maps[1].shadowMask == mask));
            maps[1].lightmapColor = null;
            Conf.Line("copy=" + Conf.B(LightmapSettings.lightmaps[1].lightmapColor == color));
            r.lightmapIndex = 1;
            r.realtimeLightmapIndex = 3;
            r.lightmapScaleOffset = new Vector4(0.25f, 0.5f, 0.125f, -0.5f);
            r.realtimeLightmapScaleOffset = new Vector4(0.75f, 1, 0, 0.5f);
            Describe("set", r);
            r.lightmapIndex = 65534;
            r.realtimeLightmapIndex = -1;
            Describe("reserved", r);
            LightmapSettings.lightmaps = new LightmapData[0];
            Conf.Line("clear=" + LightmapSettings.lightmaps.Length);
            Finish();
        }
    }
}
