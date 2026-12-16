using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("camera-enable-order")]
    public class CameraEnableOrderProbe : Probe
    {
        public Camera camA, camB, child0, child1;
        public GameObject group;
        public Transform inactiveHolder;

        RenderTexture target;
        Texture2D read;
        readonly List<string> rendered = new List<string>();
        HashSet<Camera> tracked;

        public override int Frames { get { return 8; } }

        void OnEnable()
        {
            Camera.onPreRender += OnCamPreRender;
        }

        void OnDisable()
        {
            Camera.onPreRender -= OnCamPreRender;
        }

        void OnCamPreRender(Camera c)
        {
            if (tracked != null && tracked.Contains(c))
                rendered.Add(c.gameObject.name);
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                tracked = new HashSet<Camera> { camA, camB, child0, child1 };
                target = new RenderTexture(16, 16, 16, RenderTextureFormat.ARGB32);
                target.Create();
                read = new Texture2D(16, 16, TextureFormat.RGBA32, false);
                camA.targetTexture = camB.targetTexture = child0.targetTexture = child1.targetTexture = target;

                // CamA was created before CamB (inactive); CamB was initially active.
                // Activating CamA now places CamA after CamB.
                camA.gameObject.SetActive(true);
                LogAll("all0");
                rendered.Clear();
                return;
            }
            if (Frame == 1)
            {
                LogRendered("f0");
                // Disabling and re-enabling CamB moves CamB after CamA.
                camB.enabled = false;
                camB.enabled = true;
                LogAll("all1");
                rendered.Clear();
                return;
            }
            if (Frame == 2)
            {
                LogRendered("f1");
                // Deactivating and reactivating CamA's GameObject moves CamA after CamB.
                camA.gameObject.SetActive(false);
                camA.gameObject.SetActive(true);
                LogAll("all2");
                rendered.Clear();
                return;
            }
            if (Frame == 3)
            {
                LogRendered("f2");
                // Reparenting CamB under an inactive holder and back moves CamB after CamA.
                camB.transform.SetParent(inactiveHolder, false);
                camB.transform.SetParent(transform, false);
                LogAll("all3");
                rendered.Clear();
                return;
            }
            if (Frame == 4)
            {
                LogRendered("f3");
                // No-op depth set keeps order; changing depth re-inserts at the end of the new depth bucket.
                camA.depth = 0f;
                LogAll("all4a");
                camA.depth = -1f;
                LogAll("all4b");
                camA.depth = 1f;
                LogAll("all4c");
                camA.depth = 0f;
                LogAll("all4");
                rendered.Clear();
                return;
            }
            if (Frame == 5)
            {
                LogRendered("f4");
                // Activating a parent with two sibling cameras enables them in hierarchy order.
                group.SetActive(true);
                LogAll("all5");
                rendered.Clear();
                return;
            }
            if (Frame == 6)
            {
                LogRendered("f5");
                Finish();
            }
        }

        void LogAll(string tag)
        {
            var cams = Camera.allCameras;
            var names = new List<string>();
            for (int i = 0; i < cams.Length; i++)
                if (tracked.Contains(cams[i])) names.Add(cams[i].gameObject.name);
            Conf.Line(tag + " " + string.Join(",", names));
        }

        void LogRendered(string tag)
        {
            Conf.Line(tag + " render=" + string.Join(",", rendered) + " px=" + CenterPixel(target));
        }

        string CenterPixel(RenderTexture rt)
        {
            var saved = RenderTexture.active;
            RenderTexture.active = rt;
            read.ReadPixels(new Rect(0, 0, 16, 16), 0, 0, false);
            RenderTexture.active = saved;
            var c = read.GetPixels32()[8 * 16 + 8];
            return c.r.ToString("X2") + c.g.ToString("X2") + c.b.ToString("X2");
        }
    }
}
