// Renderer visibility: Renderer.isVisible and the OnBecameVisible / OnBecameInvisible / OnWillRenderObject messages,
// with sprites made in code and cameras of the probe's own (the scene's camera is turned off). Needs a player that
// renders (probes.json "graphics"): with -nographics no camera renders and nothing is ever visible.
//
// Every line carries the probe's frame (Frame, 0 at its first Update) and the phase it was written in: A (Awake),
// S (Start), F (FixedUpdate), U (Update), L (LateUpdate), R:<camera> (Camera.onPreCull), P:<camera> (Camera.onPostRender),
// E (WaitForEndOfFrame). "U"/"L" lines list each object's isVisible; "M" lines are the messages (VisibilityWatcher).
//
// Cases (Conf.Case):
//   default    one camera. In view and out of view from the start; one moved out (Update) and back; one moved out
//              in LateUpdate; a renderer disabled and enabled, one starting disabled; a GameObject deactivated and
//              activated; one made during Update
//   destroy    a visible renderer's GameObject destroyed, and a visible renderer destroyed on its own
//   cameras    two cameras with different culling masks and places: a camera disabled and enabled, a culling mask
//              cleared and restored, a camera that renders into a RenderTexture, an object only a masked-out camera
//              would see
//   coroutine  OnBecameVisible / OnBecameInvisible returning IEnumerator (VisibilityCoroutineWatcher)
//   willrender OnWillRenderObject with two cameras that both see the object (VisibilityRenderWatcher)
using System.Collections;
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-900)]
    public class VisibilityProbe : Probe
    {
        public static VisibilityProbe Instance;
        public static string Phase = "A";
        public static int At { get { return Instance != null ? Instance.Frame : -1; } }

        readonly List<SpriteRenderer> m_objects = new List<SpriteRenderer>();
        readonly Dictionary<string, SpriteRenderer> m_byName = new Dictionary<string, SpriteRenderer>();
        Sprite m_sprite;
        Camera m_c1, m_c2, m_c3;

        public override int Frames { get { return 14; } }

        void Awake()
        {
            Instance = this;
            Phase = "A";
            foreach (Camera c in Camera.allCameras) c.enabled = false;  // the scene's camera
            Camera.onPreCull += OnAnyPreCull;
            Camera.onPostRender += OnAnyPostRender;

            var tex = new Texture2D(4, 4);
            m_sprite = Sprite.Create(tex, new Rect(0f, 0f, 4f, 4f), new Vector2(0.5f, 0.5f), 4f);

            switch (Conf.Case)
            {
                case "cameras":
                    m_c1 = MakeCamera("C1", 0f, 1 << 0, 0f);
                    m_c2 = MakeCamera("C2", 50f, 1 << 8, 1f);
                    m_c3 = MakeCamera("C3", 100f, 1 << 0, -1f);
                    m_c3.targetTexture = new RenderTexture(64, 64, 0);
                    Make("A", 0f, 0, typeof(VisibilityWatcher));
                    Make("B", 50f, 8, typeof(VisibilityWatcher));
                    Make("X", 50f, 0, typeof(VisibilityWatcher));    // where C2 looks, on a layer C2 doesn't render
                    Make("T", 100f, 0, typeof(VisibilityWatcher));   // seen only by C3 (a RenderTexture)
                    break;
                case "destroy":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    Make("In", 0f, 0, typeof(VisibilityWatcher));
                    Make("Doomed", 0f, 0, typeof(VisibilityWatcher));
                    Make("DoomedRenderer", 0f, 0, typeof(VisibilityWatcher));
                    break;
                case "coroutine":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    Make("In", 0f, 0, typeof(VisibilityCoroutineWatcher));
                    Make("Mover", 0f, 0, typeof(VisibilityCoroutineWatcher));
                    break;
                case "willrender":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    m_c2 = MakeCamera("C2", 0f, ~0, 1f);
                    Make("In", 0f, 0, typeof(VisibilityRenderWatcher));
                    Make("Out", 100f, 0, typeof(VisibilityRenderWatcher));
                    Make("Off", 0f, 0, typeof(VisibilityRenderWatcher)).enabled = false;
                    break;
                default:
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    Make("In", 0f, 0, typeof(VisibilityWatcher));
                    Make("Out", 100f, 0, typeof(VisibilityWatcher));
                    Make("Mover", 0f, 0, typeof(VisibilityWatcher));
                    Make("LateMover", 0f, 0, typeof(VisibilityWatcher));
                    Make("Off", 0f, 0, typeof(VisibilityWatcher));
                    Make("Hidden", 0f, 0, typeof(VisibilityWatcher)).enabled = false;
                    Make("Inactive", 0f, 0, typeof(VisibilityWatcher));
                    break;
            }
            LogAll("A");
            StartCoroutine(EndOfFrame());
        }

        void OnDestroy()
        {
            Camera.onPreCull -= OnAnyPreCull;
            Camera.onPostRender -= OnAnyPostRender;
        }

        Camera MakeCamera(string name, float x, int mask, float depth)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = new Vector3(x, 0f, -10f);
            Camera c = go.AddComponent<Camera>();
            c.orthographic = true;
            c.orthographicSize = 5f;
            c.clearFlags = CameraClearFlags.SolidColor;
            c.cullingMask = mask;
            c.depth = depth;
            return c;
        }

        SpriteRenderer Make(string name, float x, int layer, System.Type watcher)
        {
            var go = new GameObject(name);
            go.layer = layer;
            go.transform.SetParent(transform, false);
            go.transform.position = new Vector3(x, 0f, 0f);
            SpriteRenderer r = go.AddComponent<SpriteRenderer>();
            r.sprite = m_sprite;
            if (watcher != null) go.AddComponent(watcher);
            m_objects.Add(r);
            m_byName[name] = r;
            return r;
        }

        void FixedUpdate() { Phase = "F"; }

        void Start()
        {
            Phase = "S";
            LogAll("S");
        }

        static string CamName(Camera c) { return c != null ? c.name : "-"; }
        static void OnAnyPreCull(Camera c) { Phase = "R:" + CamName(c); }
        static void OnAnyPostRender(Camera c) { Phase = "P:" + CamName(c); }

        IEnumerator EndOfFrame()
        {
            var wait = new WaitForEndOfFrame();
            while (true)
            {
                yield return wait;
                Phase = "E";
            }
        }

        void LogAll(string tag)
        {
            Conf.Begin(tag);
            Conf.Add("f", Frame);
            foreach (SpriteRenderer r in m_objects)
                Conf.Add(r != null ? r.name : "gone", r != null ? Conf.B(r.isVisible) : "-");
            Conf.End();
        }

        void Move(string name, float x) { m_byName[name].transform.position = new Vector3(x, 0f, 0f); }

        protected override void Step()
        {
            Phase = "U";
            if (Conf.Case == "default")
            {
                if (Frame == 0) Make("Made", 0f, 0, typeof(VisibilityWatcher));
                if (Frame == 3)
                {
                    Move("Mover", 100f);
                    m_byName["Off"].enabled = false;
                    m_byName["Hidden"].enabled = true;
                    m_byName["Inactive"].gameObject.SetActive(false);
                }
                if (Frame == 6)
                {
                    Move("Mover", 0f);
                    m_byName["Off"].enabled = true;
                    m_byName["Inactive"].gameObject.SetActive(true);
                }
            }
            else if (Conf.Case == "destroy")
            {
                if (Frame == 3)
                {
                    Destroy(m_byName["Doomed"].gameObject);
                    m_objects.Remove(m_byName["Doomed"]);
                }
                if (Frame == 5)
                {
                    Destroy(m_byName["DoomedRenderer"]);  // the renderer only
                    m_objects.Remove(m_byName["DoomedRenderer"]);
                }
            }
            else if (Conf.Case == "cameras")
            {
                if (Frame == 3) m_c2.enabled = false;
                if (Frame == 5) m_c2.enabled = true;
                if (Frame == 7) m_c1.cullingMask = 0;
                if (Frame == 9) m_c1.cullingMask = 1 << 0;
            }
            else if (Conf.Case == "coroutine")
            {
                if (Frame == 3) Move("Mover", 100f);
                if (Frame == 6) Move("Mover", 0f);
            }
            LogAll("U");
            if (Frame >= Frames) Finish();
        }

        void LateUpdate()
        {
            Phase = "L";
            if (Conf.Case == "default")
            {
                if (Frame == 4) Move("LateMover", 100f);
                if (Frame == 7) Move("LateMover", 0f);
            }
            LogAll("L");
        }
    }
}
