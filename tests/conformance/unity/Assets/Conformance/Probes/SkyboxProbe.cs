using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("skybox")]
    public class SkyboxProbe : Probe
    {
        public override int Frames { get { return 3; } }
        Camera cam;
        Texture2D pixel;

        protected override void Step()
        {
            if (Frame == 0)
            {
                SceneManager.LoadScene("Skybox", LoadSceneMode.Additive);
                return;
            }
            if (Frame == 1)
            {
                SceneManager.SetActiveScene(SceneManager.GetSceneByName("Skybox"));
                Conf.Line("material " + Conf.B(RenderSettings.skybox != null));
                cam = new GameObject("Sky").AddComponent<Camera>();
                cam.targetTexture = new RenderTexture(32, 32, 24, RenderTextureFormat.ARGB32);
                cam.allowHDR = false;
                cam.cullingMask = 0;
                cam.clearFlags = CameraClearFlags.Skybox;
                cam.backgroundColor = Color.blue;
                pixel = new Texture2D(1, 1, TextureFormat.RGBA32, false);
                return;
            }
            if (Frame != 2) return;
            cam.enabled = false;
            Sample("automatic");
            cam.transform.position = new Vector3(300, -250, 600);
            cam.Render();
            Sample("translated");
            cam.transform.rotation = Quaternion.Euler(0, 90, 0);
            cam.Render();
            Sample("turned");
            cam.clearFlags = CameraClearFlags.SolidColor;
            cam.Render();
            Sample("solid");
            cam.clearFlags = CameraClearFlags.Skybox;
            RenderSettings.skybox = null;
            cam.Render();
            Sample("disabled");
            Finish();
        }

        void Sample(string label)
        {
            var saved = RenderTexture.active;
            RenderTexture.active = cam.targetTexture;
            pixel.ReadPixels(new Rect(16, 16, 1, 1), 0, 0, false);
            RenderTexture.active = saved;
            Color32 c = pixel.GetPixels32()[0];
            Conf.Line(label + " " + c.r + " " + c.g + " " + c.b);
        }
    }
}
