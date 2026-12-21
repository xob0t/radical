using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("gpu-projection")]
    public class GpuProjectionProbe : Probe
    {
        protected override void Step()
        {
            if (Frame != 0) return;
            var cam = new GameObject("GpuProjCam").AddComponent<Camera>();
            cam.enabled = false;
            Conf.Line("hdrDefault=" + Conf.B(cam.allowHDR));
            cam.allowHDR = false;
            Conf.Line("hdrFalse=" + Conf.B(cam.allowHDR));
            cam.allowHDR = true;
            Conf.Line("hdrTrue=" + Conf.B(cam.allowHDR));

            var persp = new Matrix4x4();
            persp.m00 = 1.25f;
            persp.m11 = 1.5f;
            persp.m22 = -1.25f;
            persp.m23 = -0.5f;
            persp.m32 = -1.0f;

            Matrix4x4 ortho = Matrix4x4.Ortho(-2f, 2f, -1f, 1f, 0.25f, 4.25f);

            LogMatrix("perspScreen", GL.GetGPUProjectionMatrix(persp, false));
            LogMatrix("perspTex", GL.GetGPUProjectionMatrix(persp, true));
            LogMatrix("orthoScreen", GL.GetGPUProjectionMatrix(ortho, false));
            LogMatrix("orthoTex", GL.GetGPUProjectionMatrix(ortho, true));
            Finish();
        }

        static void LogMatrix(string name, Matrix4x4 m)
        {
            Conf.Begin(name);
            for (int i = 0; i < 16; i++) Conf.Add("m" + i, Conf.F(m[i]));
            Conf.End();
        }
    }
}
