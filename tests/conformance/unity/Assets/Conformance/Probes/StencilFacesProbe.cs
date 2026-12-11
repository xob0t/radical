// Two-sided stencil and culling: which faces a Stencil block's CompFront/PassFront and CompBack/PassBack reach, and
// which ones Cull Back and Cull Front remove, when a camera renders into a RenderTexture (drawn upside down on D3D,
// which turns the winding on the target) and to the screen.
//
// A camera of the probe's own (the scene's camera is turned off), orthographic, aspect 1, sees four quads, one per
// quadrant of its view: the left ones clockwise on the screen (front faces), the right ones counter-clockwise (back
// faces). Drawn in this order (render queues 2000 to 2004), all with Cull Off unless named:
//   - the top quads write stencil and no colour: front faces Replace 7, back faces IncrSat (the clear's 0 to 1);
//   - a full-view red quad where the stencil is 7, a green one where it is 1;
//   - the bottom quads in blue with Cull Back, then in yellow with Cull Front.
// So Unity's semantics give red, green, blue, yellow (top-left, top-right, bottom-left, bottom-right). Each quadrant's
// centre is logged as RRGGBB.
//
// Cases (Conf.Case):
//   texture  the camera renders into a 64x64 RenderTexture with a depth-stencil buffer, read on frame 1
//   screen   the camera renders to the screen, read in WaitForEndOfFrame on frame 0
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("stencilfaces")]
    public class StencilFacesProbe : Probe
    {
        public Material write, red, green, blue, yellow;  // StencilFacesSetup

        Camera m_camera;
        RenderTexture m_rt;

        public override int Frames { get { return 2; } }

        void Awake()
        {
            foreach (Camera c in Camera.allCameras) c.enabled = false;  // the scene's camera
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                if (write == null || red == null || green == null || blue == null || yellow == null)
                {
                    Conf.Line("ERROR no materials");
                    Finish();
                    return;
                }
                write.renderQueue = 2000;
                red.renderQueue = 2001;
                green.renderQueue = 2002;
                blue.renderQueue = 2003;
                yellow.renderQueue = 2004;

                var go = new GameObject("StencilFacesCamera");
                go.transform.position = Vector3.zero;
                m_camera = go.AddComponent<Camera>();
                m_camera.orthographic = true;
                m_camera.orthographicSize = 1f;
                m_camera.nearClipPlane = 0.1f;
                m_camera.farClipPlane = 10f;
                m_camera.clearFlags = CameraClearFlags.SolidColor;
                m_camera.backgroundColor = Color.black;
                m_camera.allowHDR = false;
                m_camera.allowMSAA = false;
                m_rt = new RenderTexture(64, 64, 24, RenderTextureFormat.ARGB32);
                m_rt.filterMode = FilterMode.Point;
                m_rt.Create();
                if (Conf.Case == "screen") StartCoroutine(ReadScreen());
                else m_camera.targetTexture = m_rt;
                m_camera.aspect = 1f;

                Quad("TopLeft", 0f, 0.5f, true, write);
                Quad("TopRight", 0.5f, 0.5f, false, write);
                Quad("Red", -0.5f, -0.5f, true, red, 2f);
                Quad("Green", -0.5f, -0.5f, true, green, 2f);
                Quad("BottomLeftBlue", 0f, 0f, true, blue);
                Quad("BottomRightBlue", 0.5f, 0f, false, blue);
                Quad("BottomLeftYellow", 0f, 0f, true, yellow);
                Quad("BottomRightYellow", 0.5f, 0f, false, yellow);
            }
            else if (Frame == 1 && Conf.Case != "screen")
            {
                var read = new Texture2D(64, 64, TextureFormat.RGBA32, false);
                RenderTexture.active = m_rt;
                read.ReadPixels(new Rect(0, 0, 64, 64), 0, 0, false);
                RenderTexture.active = null;
                Log("texture", read, 64, 64);
                Finish();
            }
        }

        // The screen as the camera left it this frame.
        IEnumerator ReadScreen()
        {
            yield return new WaitForEndOfFrame();
            int w = Screen.width, h = Screen.height;
            var read = new Texture2D(w, h, TextureFormat.RGBA32, false);
            read.ReadPixels(new Rect(0, 0, w, h), 0, 0, false);
            Log("screen", read, w, h);
            Finish();
        }

        // A quad over the camera's view from viewport (u, v), `size` wide and high, clockwise on the screen or not.
        void Quad(string name, float u, float v, bool clockwise, Material mat, float size = 0.5f)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            var corners = new Vector3[4];
            // Top-left, top-right, bottom-right, bottom-left on the screen (viewport y up), 5 units in front.
            Vector2[] at = { new Vector2(u, v + size), new Vector2(u + size, v + size), new Vector2(u + size, v),
                             new Vector2(u, v) };
            for (int i = 0; i < 4; i++)
                corners[i] = new Vector3((at[i].x - 0.5f) * 2f, (at[i].y - 0.5f) * 2f, 5f);
            var mesh = new Mesh { name = name };
            mesh.vertices = corners;
            mesh.triangles = clockwise ? new[] { 0, 1, 2, 0, 2, 3 } : new[] { 0, 2, 1, 0, 3, 2 };
            mesh.RecalculateBounds();
            go.AddComponent<MeshFilter>().sharedMesh = mesh;
            go.AddComponent<MeshRenderer>().sharedMaterial = mat;
        }

        static void Log(string target, Texture2D read, int w, int h)
        {
            Color32[] px = read.GetPixels32();  // rows bottom first
            Conf.Begin(target);
            Conf.Add("tl", Hex(px[(h * 3 / 4) * w + w / 4]));
            Conf.Add("tr", Hex(px[(h * 3 / 4) * w + w * 3 / 4]));
            Conf.Add("bl", Hex(px[(h / 4) * w + w / 4]));
            Conf.Add("br", Hex(px[(h / 4) * w + w * 3 / 4]));
            Conf.End();
        }

        static string Hex(Color32 c) { return c.r.ToString("X2") + c.g.ToString("X2") + c.b.ToString("X2"); }
    }
}
