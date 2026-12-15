using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("camera-projection")]
    public class CameraProjectionProbe : Probe
    {
        protected override void Step()
        {
            if (Frame != 0) return;
            var cam = new GameObject("Projection").AddComponent<Camera>();
            cam.enabled = false;
            cam.orthographic = false;
            cam.targetTexture = new RenderTexture(400, 200, 0);
            Conf.Line("deviceVersion=" + Conf.B(!string.IsNullOrEmpty(SystemInfo.graphicsDeviceVersion)));
            Conf.Line("automatic=" + Conf.F(cam.aspect));

            cam.fieldOfView = 90f;
            cam.aspect = 1f;
            cam.nearClipPlane = 0.5f;
            cam.farClipPlane = 128f;
            cam.backgroundColor = new Color(0.25f, 0.5f, 0.75f, 1f);
            Color bg = cam.backgroundColor;
            Conf.Line("background=" + Conf.V(new Vector3(bg.r, bg.g, bg.b)) + "," + Conf.F(bg.a));
            Conf.Line("aspect=" + Conf.F(cam.aspect) + " near=" + Conf.F(cam.nearClipPlane) +
                      " far=" + Conf.F(cam.farClipPlane));
            Matrix4x4 p = Matrix4x4.Perspective(cam.fieldOfView, cam.aspect, cam.nearClipPlane, cam.farClipPlane);
            bool finite = true;
            for (int i = 0; i < 16; i++) finite &= !float.IsNaN(p[i]) && !float.IsInfinity(p[i]);
            Conf.Line("finite=" + Conf.B(finite));
            Vector3 pixel = cam.WorldToScreenPoint(new Vector3(1f, -1f, 2f));
            Conf.Line("pixel=" + Mathf.RoundToInt(pixel.x) + "," + Mathf.RoundToInt(pixel.y) + " depth=" + Conf.F(pixel.z));
            cam.ResetAspect();
            Conf.Line("reset=" + Conf.F(cam.aspect));
            Finish();
        }
    }
}
