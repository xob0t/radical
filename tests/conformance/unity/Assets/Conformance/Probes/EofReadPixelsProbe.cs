// WaitForEndOfFrame ordering relative to rendering, presentation, and Destroy.
//
// Cases (Conf.Case):
//   default  Camera clears the screen to red (frame 0) and green (frame 1). WaitForEndOfFrame runs after
//            Camera.onPostRender and before the back buffer is presented, so ReadPixels from screen sees red on
//            frame 0, Graphics.Blit(..., null) draws blue and ReadPixels sees blue, yielding another
//            WaitForEndOfFrame waits until frame 1 (after frame 1's Update and onPostRender), where ReadPixels
//            sees green and a manual Camera.Render() to screen clears to cyan which ReadPixels sees.
//   destroy  Destroy(target) and StartCoroutine(nested WaitForEndOfFrame) called from inside WaitForEndOfFrame:
//            logs when OnDisable, OnDestroy, target == null, and the nested WaitForEndOfFrame run.
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("eof-readpixels")]
    public class EofReadPixelsProbe : Probe
    {
        Camera m_camera;
        Camera m_manualCam;
        Texture2D m_blueTex;
        GameObject m_target;
        bool m_gone;
        int m_step;
        int m_stepFrame = -2;

        public override int Frames { get { return 4; } }

        void Awake()
        {
            if (Conf.Case != "destroy")
            {
                foreach (Camera c in Camera.allCameras) c.enabled = false;
                Camera.onPostRender += OnCamPostRender;
            }
        }

        void OnDestroy()
        {
            Camera.onPostRender -= OnCamPostRender;
        }

        void OnCamPostRender(Camera cam)
        {
            if (!Conf.Done && cam == m_camera) Conf.Line("postrender " + Frame);
        }

        void Start()
        {
            if (Conf.Case == "destroy")
            {
                StartCoroutine(RunDestroy());
                m_target = new GameObject("Target");
                m_target.transform.SetParent(transform, false);
                m_target.AddComponent<EofReadPixelsLog>();
            }
        }

        protected override void Step()
        {
            if (Conf.Case == "destroy")
            {
                Mark("update " + Frame);
                if (Frame == 2) Finish();
                return;
            }
            if (Frame == 0)
            {
                m_camera = MakeCamera("MainEofCamera", Color.red, true);
                m_manualCam = MakeCamera("ManualEofCamera", Color.cyan, false);
                m_blueTex = new Texture2D(2, 2, TextureFormat.RGBA32, false);
                m_blueTex.SetPixels32(new[] {
                    new Color32(0, 0, 255, 255), new Color32(0, 0, 255, 255),
                    new Color32(0, 0, 255, 255), new Color32(0, 0, 255, 255),
                });
                m_blueTex.Apply();
                StartCoroutine(RunReadPixels());
            }
            else if (Frame == 1)
            {
                Conf.Line("update 1");
                m_camera.backgroundColor = Color.green;
            }
        }

        void FixedUpdate()
        {
            if (Conf.Case != "destroy") return;
            if (m_stepFrame != Frame) { m_stepFrame = Frame; m_step = 0; }
            else m_step++;
            Mark("fixed " + (Frame + 1) + "." + m_step);
        }

        void LateUpdate()
        {
            if (Conf.Case != "destroy") return;
            Mark("late " + Frame);
        }

        void Mark(string what)
        {
            if (Frame > 2 || Conf.Done) return;
            Conf.Line(what);
            if (m_target != null) return;
            if (!m_gone)
            {
                m_gone = true;
                Conf.Line("gone");
            }
        }

        Camera MakeCamera(string name, Color bg, bool enabled)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            var cam = go.AddComponent<Camera>();
            cam.orthographic = true;
            cam.clearFlags = CameraClearFlags.SolidColor;
            cam.backgroundColor = bg;
            cam.allowHDR = false;
            cam.allowMSAA = false;
            cam.enabled = enabled;
            return cam;
        }

        IEnumerator RunReadPixels()
        {
            yield return new WaitForEndOfFrame();
            Conf.Begin("eof0");
            Conf.Add("frame", Frame);
            Conf.Add("active_null", Conf.B(RenderTexture.active == null));
            Conf.Add("screen", ReadCenterHex());
            Graphics.Blit(m_blueTex, (RenderTexture)null);
            Conf.Add("after_blit", ReadCenterHex());
            Conf.End();

            yield return new WaitForEndOfFrame();
            Conf.Begin("eof1");
            Conf.Add("frame", Frame);
            Conf.Add("screen", ReadCenterHex());
            m_manualCam.Render();
            Conf.Add("after_cam", ReadCenterHex());
            Conf.End();
            Finish();
        }

        IEnumerator RunDestroy()
        {
            yield return new WaitForEndOfFrame();
            Conf.Line("eof 0 begin");
            StartCoroutine(NestedEof());
            var log = m_target.GetComponent<EofReadPixelsLog>();
            Destroy(m_target);
            Conf.Begin("after destroy");
            Conf.Add("null", Conf.B(m_target == null));
            Conf.Add("activeSelf", Conf.B(m_target.activeSelf));
            Conf.Add("enabled", Conf.B(log.enabled));
            Conf.End();
            Conf.Line("eof 0 end");
        }

        IEnumerator NestedEof()
        {
            yield return new WaitForEndOfFrame();
            Mark("nested eof " + Frame);
        }

        static string ReadCenterHex()
        {
            int w = Screen.width, h = Screen.height;
            var read = new Texture2D(1, 1, TextureFormat.RGBA32, false);
            read.ReadPixels(new Rect(w / 2, h / 2, 1, 1), 0, 0, false);
            Color32 c = read.GetPixels32()[0];
            DestroyImmediate(read);
            return c.r.ToString("X2") + c.g.ToString("X2") + c.b.ToString("X2");
        }
    }
}
