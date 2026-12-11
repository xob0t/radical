// Graphics.BlitMultiTap: a full-screen quad into dest whose vertices carry one texture coordinate per offset. The
// source is 24x12 texels, each its own id (red = x * 10, green = y * 20), point sampled and repeating; dest is 8x4, so a
// dest pixel's centre is a source texel's centre plus half a texel and the offsets (quarters of a texel off the
// integers) never land on a texel edge. For each TEXCOORD the material (BlitMultiTapProbe.shader) draws the texel it
// points at, so the output shows each coordinate's base, its offset's units (source texels, dest pixels or UV),
// its direction, and the dest's orientation; alpha its z and w; blue whether the material's second pass was drawn too.
// Also logged: the material's _MainTex, RenderTexture.active after the call, and _BlurOffsets.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("blitmultitap")]
    public class BlitMultiTapProbe : Probe
    {
        public Material material;  // BlitMultiTapSetup

        Texture2D m_src;
        RenderTexture m_dst;
        Texture2D m_read;

        protected override void Step()
        {
            if (Frame != 0) return;
            if (material == null)
            {
                Conf.Line("ERROR no material");
                Finish();
                return;
            }
            m_src = new Texture2D(24, 12, TextureFormat.RGBA32, false);
            m_src.filterMode = FilterMode.Point;
            m_src.wrapMode = TextureWrapMode.Repeat;
            var px = new Color32[24 * 12];
            for (int y = 0; y < 12; y++)
                for (int x = 0; x < 24; x++)
                    px[y * 24 + x] = new Color32((byte)(x * 10), (byte)(y * 20), 0, 255);
            m_src.SetPixels32(px);
            m_src.Apply();
            m_dst = new RenderTexture(8, 4, 0, RenderTextureFormat.ARGB32);
            m_dst.filterMode = FilterMode.Point;
            m_dst.Create();
            m_read = new Texture2D(8, 4, TextureFormat.RGBA32, false);

            Run("four", new Vector2(1.25f, -2.25f), new Vector2(-3.25f, 0.25f), new Vector2(0.25f, 3.25f),
                new Vector2(-1.25f, -1.25f));
            Run("two", new Vector2(2.25f, 1.25f), new Vector2(-2.25f, -1.25f));
            Run("one", new Vector2(-0.25f, 1.25f));
            Run("six", new Vector2(1.25f, 0.25f), new Vector2(2.25f, 0.25f), new Vector2(3.25f, 0.25f),
                new Vector2(0.25f, 1.25f), new Vector2(0.25f, 2.25f), new Vector2(0.25f, 3.25f));
            Finish();
        }

        // One blit per TEXCOORD the material reads (0 to 7).
        void Run(string name, params Vector2[] offsets)
        {
            for (int tap = 0; tap < 8; tap++)
            {
                RenderTexture.active = m_dst;
                GL.Clear(false, true, new Color(1f, 0f, 1f, 0f));
                RenderTexture.active = null;
                material.SetFloat("_Tap", tap);
                Graphics.BlitMultiTap(m_src, m_dst, material, offsets);
                Conf.Begin(name);
                Conf.Add("tap", tap);
                Conf.Add("active", Conf.B(RenderTexture.active == m_dst));
                Conf.Add("main", Conf.B(material.GetTexture("_MainTex") == m_src));
                Vector4 bo = material.GetVector("_BlurOffsets");
                Conf.Add("blur", Conf.F(bo.x) + "," + Conf.F(bo.y) + "," + Conf.F(bo.z) + "," + Conf.F(bo.w));
                Conf.End();
                RenderTexture.active = m_dst;
                m_read.ReadPixels(new Rect(0, 0, 8, 4), 0, 0, false);
                RenderTexture.active = null;
                Color32[] got = m_read.GetPixels32();
                // Rows bottom first; a pixel as its bytes, RRGGBBAA.
                for (int y = 0; y < 4; y++)
                {
                    var sb = new System.Text.StringBuilder();
                    sb.Append(name).Append(" tap=").Append(tap).Append(" row=").Append(y);
                    for (int x = 0; x < 8; x++)
                    {
                        Color32 c = got[y * 8 + x];
                        sb.Append(' ').Append(c.r.ToString("X2")).Append(c.g.ToString("X2"))
                          .Append(c.b.ToString("X2")).Append(c.a.ToString("X2"));
                    }
                    Conf.Line(sb.ToString());
                }
            }
        }
    }
}
