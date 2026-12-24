using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("camera-defaults")]
    public class CameraDefaultsProbe : Probe
    {
        protected override void Step()
        {
            if (Frame != 0) return;
            var go = new GameObject("DefaultCam");
            var cam = go.AddComponent<Camera>();
            cam.enabled = false;

            Conf.Begin("defaults");
            Conf.Add("ortho", Conf.B(cam.orthographic));
            Conf.Add("fov", Conf.F(cam.fieldOfView));
            Conf.Add("orthoSize", Conf.F(cam.orthographicSize));
            Conf.Add("near", Conf.F(cam.nearClipPlane));
            Conf.Add("far", Conf.F(cam.farClipPlane));
            Conf.Add("depth", Conf.F(cam.depth));
            Conf.Add("clearFlags", (int)cam.clearFlags);
            Conf.Add("cullingMask", cam.cullingMask);
            Conf.Add("allowHDR", Conf.B(cam.allowHDR));
            Conf.Add("renderingPath", (int)cam.renderingPath);
            Conf.Add("physical", Conf.B(cam.usePhysicalProperties));
            Conf.Add("dtm", (int)cam.depthTextureMode);
            Conf.Add("targetNull", Conf.B(cam.targetTexture == null));
            Conf.End();

            Color bg = cam.backgroundColor;
            Conf.Begin("bg");
            Conf.Add("rgb", Conf.V(new Vector3(bg.r, bg.g, bg.b)));
            Conf.Add("a", Conf.F(bg.a));
            Conf.End();

            Rect r = cam.rect;
            Conf.Begin("rect");
            Conf.Add("xy", Conf.V(new Vector2(r.x, r.y)));
            Conf.Add("wh", Conf.V(new Vector2(r.width, r.height)));
            Conf.End();

            Conf.Line("lensShift=" + Conf.V(cam.lensShift));

            // Verify default projection is perspective (foreshortens with depth) without setting cam.orthographic.
            cam.targetTexture = new RenderTexture(400, 200, 0);
            Vector3 pNear = cam.WorldToScreenPoint(new Vector3(1f, 1f, 2f));
            Vector3 pFar = cam.WorldToScreenPoint(new Vector3(1f, 1f, 4f));
            Conf.Line("pNear=" + Mathf.RoundToInt(pNear.x) + "," + Mathf.RoundToInt(pNear.y) + " z=" + Conf.F(pNear.z));
            Conf.Line("pFar=" + Mathf.RoundToInt(pFar.x) + "," + Mathf.RoundToInt(pFar.y) + " z=" + Conf.F(pFar.z));
            Finish();
        }
    }
}
