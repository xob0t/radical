// Negative-determinant world transform winding (front_ccw) and unity_WorldTransformParams.w.
//
// Orthographic camera, aspect 1, views four centered unit quads placed in the four quadrants:
//   - TL: CW quad, scale (1,  1, 1), Cull Back  -> front face kept,  w = +1 -> FF0000
//   - TR: CW quad, scale (1, -1, 1), Cull Back  -> front face kept,  w = -1 -> 00FFFF
//   - BL: CW quad, scale (1, -1, 1), Cull Front -> front face culled        -> 000000
//   - BR: CCW quad, scale (1, -1, 1), Cull Front -> back face kept,  w = -1 -> 00FFFF
//
// Cases (Conf.Case):
//   texture  camera renders into a 64x64 RenderTexture, read on frame 1
//   screen   camera renders to the screen, read in WaitForEndOfFrame on frame 0
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("negative-scale")]
    public class NegativeScaleProbe : Probe
    {
        public Material cullBack, cullFront;  // NegativeScaleSetup

        Camera m_camera;
        RenderTexture m_rt;

        public override int Frames { get { return 2; } }

        void Awake()
        {
            foreach (Camera c in Camera.allCameras) c.enabled = false;
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                if (cullBack == null || cullFront == null)
                {
                    Conf.Line("ERROR no materials");
                    Finish();
                    return;
                }
                cullBack.renderQueue = 2000;
                cullFront.renderQueue = 2001;

                var go = new GameObject("NegativeScaleCamera");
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

                Quad("TL", -0.5f, 0.5f, new Vector3(1f, 1f, 1f), true, cullBack);
                Quad("TR", 0.5f, 0.5f, new Vector3(1f, -1f, 1f), true, cullBack);
                Quad("BL", -0.5f, -0.5f, new Vector3(1f, -1f, 1f), true, cullFront);
                Quad("BR", 0.5f, -0.5f, new Vector3(1f, -1f, 1f), false, cullFront);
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

        IEnumerator ReadScreen()
        {
            yield return new WaitForEndOfFrame();
            int w = Screen.width, h = Screen.height;
            var read = new Texture2D(w, h, TextureFormat.RGBA32, false);
            read.ReadPixels(new Rect(0, 0, w, h), 0, 0, false);
            Log("screen", read, w, h);
            Finish();
        }

        void Quad(string name, float cx, float cy, Vector3 scale, bool clockwise, Material mat)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.localPosition = new Vector3(cx, cy, 5f);
            go.transform.localScale = scale;
            var mesh = new Mesh { name = name };
            mesh.vertices = new[]
            {
                new Vector3(-0.5f,  0.5f, 0f),
                new Vector3( 0.5f,  0.5f, 0f),
                new Vector3( 0.5f, -0.5f, 0f),
                new Vector3(-0.5f, -0.5f, 0f),
            };
            mesh.triangles = clockwise ? new[] { 0, 1, 2, 0, 2, 3 } : new[] { 0, 2, 1, 0, 3, 2 };
            mesh.RecalculateBounds();
            go.AddComponent<MeshFilter>().sharedMesh = mesh;
            go.AddComponent<MeshRenderer>().sharedMaterial = mat;
        }

        static void Log(string tag, Texture2D tex, int w, int h)
        {
            string Hex(int x, int y)
            {
                Color32 c = tex.GetPixel(x, y);
                return string.Format("{0:X2}{1:X2}{2:X2}", c.r, c.g, c.b);
            }
            Conf.Begin(tag);
            Conf.Add("tl", Hex(w / 4, h * 3 / 4));
            Conf.Add("tr", Hex(w * 3 / 4, h * 3 / 4));
            Conf.Add("bl", Hex(w / 4, h / 4));
            Conf.Add("br", Hex(w * 3 / 4, h / 4));
            Conf.End();
        }
    }
}
