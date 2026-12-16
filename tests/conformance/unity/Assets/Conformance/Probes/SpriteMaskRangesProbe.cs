// Unlimited SpriteMask custom sorting ranges and opaque depth interaction.
//
// An orthographic camera (aspect 2, orthographicSize 1 -> world x in [-2, 2], y in [-1, 1]) renders into a 128x64
// ARGB32 RenderTexture with a 24-bit depth-stencil buffer, cleared to black. Each stage renders on one frame and is
// read back on the next, sampling strip centres (16 pixels wide -> pixel x = 16*k + 8, y = 32) well away from edges.
//
// Cases (Conf.Case):
//   default       Runs four stages exercising >4 SpriteMask custom ranges (10*k, 10*k + 5] and (k, 100 + k]:
//                 disjoint_in   8 vertical strips (k = 0..7), each with a SpriteMask covering strip k with custom
//                               range (10*k, 10*k + 5], and a full-screen VisibleInsideMask SpriteRenderer at order
//                               10*k + 3 in a unique solid RGB colour.
//                 disjoint_out  Same 8 disjoint masks; k = 0..6 draw VisibleInsideMask at order 10*k + 3 (exercising
//                               stencil slot turnover), then k = 7 draws a full-screen VisibleOutsideMask sprite at
//                               order 73 in green.
//                 overlap_in    6 SpriteMasks covering strips 0..5 with distinct overlapping custom ranges (k, 100 + k]
//                               for k = 0..5, and one full-screen VisibleInsideMask sprite at order 50 in green;
//                               strip 6 has no mask.
//                 overlap_out   Same 6 overlapping masks with one full-screen VisibleOutsideMask sprite at order 50
//                               in blue; strip 6 has no mask.
//   opaque-depth  Full-screen opaque Unlit/Color blue quad at z = 2 (writing depth), a SpriteMask covering the left
//                 half at z = 5 (behind the opaque quad), and a full-screen VisibleInsideMask red sprite at z = 1 (in
//                 front of both). Left and right half centres (x = 32 and x = 96, y = 32) are logged.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("spritemask-ranges")]
    public class SpriteMaskRangesProbe : Probe
    {
        const int Width = 128;
        const int Height = 64;
        const int StripWidthPx = 16;
        const float StripWidthWorld = 0.5f;

        static readonly Color32[] StripColors =
        {
            new Color32(255, 0, 0, 255),
            new Color32(0, 255, 0, 255),
            new Color32(0, 0, 255, 255),
            new Color32(255, 255, 0, 255),
            new Color32(0, 255, 255, 255),
            new Color32(255, 0, 255, 255),
            new Color32(255, 255, 255, 255),
            new Color32(255, 128, 0, 255),
        };

        Camera m_camera;
        RenderTexture m_rt;
        Texture2D m_read;
        Sprite m_sprite;
        GameObject m_stage;

        public override int Frames { get { return 5; } }

        void Awake()
        {
            foreach (Camera c in Camera.allCameras) c.enabled = false;
        }

        protected override void Step()
        {
            if (Conf.Case == "opaque-depth")
            {
                if (Frame == 0)
                {
                    SetupCameraAndSprite();
                    BuildOpaqueDepth();
                }
                else if (Frame == 1)
                {
                    LogHalves("opaque_depth");
                    ClearStage();
                    Finish();
                }
                return;
            }

            if (Frame == 0)
            {
                SetupCameraAndSprite();
                BuildDisjointInside();
            }
            else if (Frame == 1)
            {
                LogStrips("disjoint_in", 8);
                BuildDisjointOutside();
            }
            else if (Frame == 2)
            {
                LogStrips("disjoint_out", 8);
                BuildOverlap(SpriteMaskInteraction.VisibleInsideMask, new Color32(0, 255, 0, 255));
            }
            else if (Frame == 3)
            {
                LogStrips("overlap_in", 7);
                BuildOverlap(SpriteMaskInteraction.VisibleOutsideMask, new Color32(0, 0, 255, 255));
            }
            else if (Frame == 4)
            {
                LogStrips("overlap_out", 7);
                ClearStage();
                Finish();
            }
        }

        void SetupCameraAndSprite()
        {
            var go = new GameObject("SpriteMaskRangesCamera");
            go.transform.SetParent(transform, false);
            go.transform.localPosition = Vector3.zero;
            m_camera = go.AddComponent<Camera>();
            m_camera.orthographic = true;
            m_camera.orthographicSize = 1f;
            m_camera.nearClipPlane = 0.1f;
            m_camera.farClipPlane = 10f;
            m_camera.clearFlags = CameraClearFlags.SolidColor;
            m_camera.backgroundColor = Color.black;
            m_camera.allowHDR = false;
            m_camera.allowMSAA = false;

            m_rt = new RenderTexture(Width, Height, 24, RenderTextureFormat.ARGB32);
            m_rt.filterMode = FilterMode.Point;
            m_rt.Create();
            m_camera.targetTexture = m_rt;
            m_camera.aspect = (float)Width / Height;

            m_read = new Texture2D(Width, Height, TextureFormat.RGBA32, false);

            var tex = new Texture2D(4, 4, TextureFormat.RGBA32, false);
            tex.filterMode = FilterMode.Point;
            var white = new Color32[16];
            for (int i = 0; i < white.Length; i++) white[i] = new Color32(255, 255, 255, 255);
            tex.SetPixels32(white);
            tex.Apply(false, false);
            // 4x4 texture at 4 pixels/unit => 1x1 world unit sprite centred on (0, 0).
            m_sprite = Sprite.Create(tex, new Rect(0, 0, 4, 4), new Vector2(0.5f, 0.5f), 4f);
        }

        void ClearStage()
        {
            if (m_stage != null)
            {
                m_stage.SetActive(false);
                Destroy(m_stage);
                m_stage = null;
            }
        }

        void NewStage(string name)
        {
            ClearStage();
            m_stage = new GameObject(name);
            m_stage.transform.SetParent(transform, false);
        }

        static float StripCenterX(int k)
        {
            return -2f + StripWidthWorld * (k + 0.5f);
        }

        void AddMask(string name, float cx, float width, float z, bool customRange, int backOrder, int frontOrder)
        {
            var go = new GameObject(name);
            go.transform.SetParent(m_stage.transform, false);
            go.transform.localPosition = new Vector3(cx, 0f, z);
            go.transform.localScale = new Vector3(width, 2f, 1f);
            var sm = go.AddComponent<SpriteMask>();
            sm.sprite = m_sprite;
            sm.isCustomRangeActive = customRange;
            if (customRange)
            {
                sm.frontSortingLayerID = 0;
                sm.backSortingLayerID = 0;
                sm.frontSortingOrder = frontOrder;
                sm.backSortingOrder = backOrder;
            }
        }

        void AddFullScreenSprite(string name, float z, int sortingOrder, SpriteMaskInteraction interaction, Color32 color)
        {
            var go = new GameObject(name);
            go.transform.SetParent(m_stage.transform, false);
            go.transform.localPosition = new Vector3(0f, 0f, z);
            go.transform.localScale = new Vector3(4f, 2f, 1f);
            var sr = go.AddComponent<SpriteRenderer>();
            sr.sprite = m_sprite;
            sr.sortingLayerID = 0;
            sr.sortingOrder = sortingOrder;
            sr.maskInteraction = interaction;
            sr.color = color;
        }

        void BuildDisjointInside()
        {
            NewStage("DisjointInside");
            for (int k = 0; k < 8; k++)
            {
                AddMask("Mask" + k, StripCenterX(k), StripWidthWorld, 5f, true, 10 * k, 10 * k + 5);
                AddFullScreenSprite("Sprite" + k, 5f, 10 * k + 3, SpriteMaskInteraction.VisibleInsideMask, StripColors[k]);
            }
        }

        void BuildDisjointOutside()
        {
            NewStage("DisjointOutside");
            for (int k = 0; k < 8; k++)
            {
                AddMask("Mask" + k, StripCenterX(k), StripWidthWorld, 5f, true, 10 * k, 10 * k + 5);
            }
            for (int k = 0; k < 7; k++)
            {
                AddFullScreenSprite("SpriteIn" + k, 5f, 10 * k + 3, SpriteMaskInteraction.VisibleInsideMask, StripColors[k]);
            }
            AddFullScreenSprite("SpriteOut7", 5f, 73, SpriteMaskInteraction.VisibleOutsideMask, new Color32(0, 255, 0, 255));
        }

        void BuildOverlap(SpriteMaskInteraction interaction, Color32 color)
        {
            NewStage(interaction == SpriteMaskInteraction.VisibleInsideMask ? "OverlapInside" : "OverlapOutside");
            for (int k = 0; k < 6; k++)
            {
                AddMask("Mask" + k, StripCenterX(k), StripWidthWorld, 5f, true, k, 100 + k);
            }
            AddFullScreenSprite("Sprite50", 5f, 50, interaction, color);
        }

        void BuildOpaqueDepth()
        {
            NewStage("OpaqueDepth");
            Shader unlit = Shader.Find("Unlit/Color");
            if (unlit == null)
            {
                Conf.Line("ERROR no Unlit/Color");
                return;
            }
            var mat = new Material(unlit) { name = "OpaqueBlue" };
            mat.color = new Color32(0, 0, 255, 255);

            var mesh = new Mesh { name = "OpaqueQuad" };
            mesh.vertices = new[]
            {
                new Vector3(-2f, -1f, 0f),
                new Vector3(-2f,  1f, 0f),
                new Vector3( 2f,  1f, 0f),
                new Vector3( 2f, -1f, 0f),
            };
            mesh.triangles = new[] { 0, 1, 2, 0, 2, 3 };
            mesh.RecalculateBounds();

            var quad = new GameObject("OpaqueQuad");
            quad.transform.SetParent(m_stage.transform, false);
            quad.transform.localPosition = new Vector3(0f, 0f, 2f);
            quad.AddComponent<MeshFilter>().sharedMesh = mesh;
            quad.AddComponent<MeshRenderer>().sharedMaterial = mat;

            // Left half x in [-2, 0] at z = 5 (behind opaque quad at z = 2).
            AddMask("LeftMask", -1f, 2f, 5f, true, 0, 10);
            // Full-screen VisibleInsideMask red sprite at z = 1 (in front of both).
            AddFullScreenSprite("FrontSprite", 1f, 5, SpriteMaskInteraction.VisibleInsideMask, new Color32(255, 0, 0, 255));
        }

        Color32[] ReadFrame()
        {
            RenderTexture prev = RenderTexture.active;
            RenderTexture.active = m_rt;
            m_read.ReadPixels(new Rect(0, 0, Width, Height), 0, 0, false);
            RenderTexture.active = prev;
            return m_read.GetPixels32();
        }

        void LogStrips(string tag, int count)
        {
            Color32[] px = ReadFrame();
            int row = (Height / 2) * Width;
            Conf.Begin(tag);
            for (int k = 0; k < count; k++)
                Conf.Add("s" + k, Hex(px[row + k * StripWidthPx + StripWidthPx / 2]));
            Conf.End();
        }

        void LogHalves(string tag)
        {
            Color32[] px = ReadFrame();
            int row = (Height / 2) * Width;
            Conf.Begin(tag);
            Conf.Add("left", Hex(px[row + Width / 4]));
            Conf.Add("right", Hex(px[row + Width * 3 / 4]));
            Conf.End();
        }

        static string Hex(Color32 c) { return c.r.ToString("X2") + c.g.ToString("X2") + c.b.ToString("X2"); }
    }
}
