// Renderer visibility: Renderer.isVisible and the OnBecameVisible / OnBecameInvisible / OnWillRenderObject messages,
// with sprites made in code and cameras of the probe's own (the scene's camera is turned off). Needs a player that
// renders (a case file's "graphics"): with -nographics no camera renders and nothing is ever visible.
//
// Every line carries the probe's frame (Frame, 0 at its first Update) and the phase it was written in: A (Awake),
// S (Start), F (FixedUpdate), U (Update), L (LateUpdate), R:<camera> (Camera.onPreCull), Q:<camera>
// (Camera.onPreRender), P:<camera> (Camera.onPostRender), E (WaitForEndOfFrame). "U"/"L" lines list each object's isVisible; "M" lines are the messages (VisibilityWatcher).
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
//   willrender-mutate    material tint before drawing, disabled scripts, masking, self-disable and destruction
//   mutate     two renderers moved into view together at frame 2: the first's OnBecameVisible tints itself red and
//              disables the second (VisibilityMutator); the camera renders into a RenderTexture whose centre pixel,
//              read after the render from frame 3, shows the tint drawn. The phase of the messages (R:, before any
//              Q:) is what places them before OnPreRender and the draw
//   render     a disabled camera rendered by hand (Camera.Render) from Update every frame into a RenderTexture: the
//              only camera that sees "Manual". Logged without the phase (VisibilityQuietWatcher): Radical's
//              Camera.Render doesn't fire Camera.onPreCull (bindings/camera.cpp)
//   reader     isVisible read with no OnBecameVisible / OnBecameInvisible anywhere (in view, out of view, moved out and
//              back, disabled and enabled)
//   reenable   two cameras see "X"; in the first camera's onPostRender (frame 3) X is disabled and enabled again
//   animation  an Animator whose clip turns the SpriteRenderer's m_Enabled off from 0.1 s to 0.2 s (a scene object:
//              ConformanceBuild makes it, inactive, under the probe's root), held at speed 0 and played at 0.15 s
//              (frame 3) and 0.35 s (frame 6), so the clock's start doesn't matter
using System.Collections;
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-900)]
    [ConformanceProbe("visibility")]
    public class VisibilityProbe : Probe
    {
        public static VisibilityProbe Instance;
        public static string Phase = "A";
        public static int At { get { return Instance != null ? Instance.Frame : -1; } }

        readonly List<SpriteRenderer> m_objects = new List<SpriteRenderer>();
        readonly Dictionary<string, SpriteRenderer> m_byName = new Dictionary<string, SpriteRenderer>();
        Sprite m_sprite;
        Camera m_c1, m_c2, m_c3;
        Texture2D m_readback;

        public override int Frames { get { return 14; } }

        void Awake()
        {
            Instance = this;
            Phase = "A";
            foreach (Camera c in Camera.allCameras) c.enabled = false;  // the scene's camera
            Camera.onPreCull += OnAnyPreCull;
            Camera.onPreRender += OnAnyPreRender;
            Camera.onPostRender += OnAnyPostRender;

            var tex = new Texture2D(4, 4);
            var white = new Color[16];
            for (int i = 0; i < white.Length; i++) white[i] = Color.white;
            tex.SetPixels(white);
            tex.Apply();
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
                case "willrender-mutate":
                    m_c1 = MakeCamera("C1", 0f, 1, 0f);
                    m_c1.targetTexture = new RenderTexture(32, 32, 24);
                    m_c1.backgroundColor = Color.black;
                    m_readback = new Texture2D(1, 1, TextureFormat.RGBA32, false);
                    Make("Tint", 0f, 0, typeof(VisibilityRenderWatcher)).transform.localScale = new Vector3(4f, 4f, 1f);
                    Make("Masked", 0f, 8, typeof(VisibilityRenderWatcher));
                    break;
                case "mutate":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    m_c1.targetTexture = new RenderTexture(32, 32, 24);
                    m_c1.backgroundColor = Color.black;
                    m_readback = new Texture2D(1, 1, TextureFormat.RGBA32, false);
                    Make("A", 100f, 0, typeof(VisibilityMutator)).transform.localScale = new Vector3(4f, 4f, 1f);
                    Make("B", 100f, 3f, 0, typeof(VisibilityWatcher));
                    break;
                case "render":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    m_c2 = MakeCamera("C2", 200f, ~0, 1f);
                    m_c2.targetTexture = new RenderTexture(32, 32, 24);
                    m_c2.enabled = false;
                    Make("In", 0f, 0, typeof(VisibilityQuietWatcher));
                    Make("Manual", 200f, 0, typeof(VisibilityQuietWatcher));
                    break;
                case "reader":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    Make("In", 0f, 0, null);
                    Make("Out", 100f, 0, null);
                    Make("Mover", 0f, 0, null);
                    break;
                case "reenable":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                    m_c2 = MakeCamera("C2", 0f, ~0, 1f);
                    Make("X", 0f, 0, typeof(VisibilityWatcher));
                    break;
                case "animation":
                    m_c1 = MakeCamera("C1", 0f, ~0, 0f);
                {
                    // Serialized with its Animator (ConformanceBuild): turned on here.
                    Transform anim = transform.Find("Anim");
                    var r = anim.GetComponent<SpriteRenderer>();
                    r.sprite = m_sprite;
                    anim.position = Vector3.zero;
                    m_objects.Add(r);
                    m_byName["Anim"] = r;
                    anim.gameObject.SetActive(true);
                    anim.GetComponent<Animator>().speed = 0f;  // driven by Play at set frames, not by the clock
                }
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
            Camera.onPreRender -= OnAnyPreRender;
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

        SpriteRenderer Make(string name, float x, int layer, System.Type watcher) { return Make(name, x, 0f, layer, watcher); }

        SpriteRenderer Make(string name, float x, float y, int layer, System.Type watcher)
        {
            var go = new GameObject(name);
            go.layer = layer;
            go.transform.SetParent(transform, false);
            go.transform.position = new Vector3(x, y, 0f);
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
        static void OnAnyPreRender(Camera c) { Phase = "Q:" + CamName(c); }

        static void OnAnyPostRender(Camera c)
        {
            Phase = "P:" + CamName(c);
            if (Instance != null) Instance.PostRender(c);
        }

        void PostRender(Camera c)
        {
            // From frame 3: Unity's readback in onPostRender shows the target as before the frame's draw on the frame a
            // renderer enters (black at frame 2), so the tint is checked from the next frame on.
            if ((Conf.Case == "mutate" || Conf.Case == "willrender-mutate") && c == m_c1 && Frame >= 3 && Frame <= 4)
            {
                RenderTexture saved = RenderTexture.active;
                RenderTexture.active = c.targetTexture;
                m_readback.ReadPixels(new Rect(16f, 16f, 1f, 1f), 0, 0);
                m_readback.Apply();
                RenderTexture.active = saved;
                Color32 p = m_readback.GetPixel(0, 0);
                string what = p.r > 200 && p.g < 60 && p.b < 60 ? "red" : p.r > 200 && p.g > 200 && p.b > 200 ? "white"
                    : p.r < 30 && p.g < 30 && p.b < 30 ? "black" : "other";
                Conf.Line("PIX f=" + Frame + " " + what);
            }
            if (Conf.Case == "reenable" && c == m_c1 && Frame == 3)
            {
                Conf.Line("X off and on in " + Phase);
                m_byName["X"].enabled = false;
                m_byName["X"].enabled = true;
            }
        }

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
            else if (Conf.Case == "willrender-mutate")
            {
                if (Frame == 1 || Frame == 3)
                    m_byName["Tint"].GetComponent<VisibilityRenderWatcher>().enabled = Frame == 3;
                if (Frame == 7) m_byName["Tint"].enabled = true;
            }
            else if (Conf.Case == "mutate")
            {
                if (Frame == 2)
                {
                    m_byName["A"].transform.position = new Vector3(0f, 0f, 0f);
                    m_byName["B"].transform.position = new Vector3(0f, 3f, 0f);
                }
            }
            else if (Conf.Case == "animation")
            {
                // Blink is 0.5 s: m_Enabled off from 0.1 s to 0.2 s.
                if (Frame == 3) m_byName["Anim"].GetComponent<Animator>().Play("Blink", 0, 0.3f);
                if (Frame == 6) m_byName["Anim"].GetComponent<Animator>().Play("Blink", 0, 0.7f);
            }
            else if (Conf.Case == "render")
            {
                m_c2.Render();
                Conf.Line("rendered C2 f=" + Frame);
            }
            else if (Conf.Case == "reader")
            {
                if (Frame == 3) Move("Mover", 100f);
                if (Frame == 6) Move("Mover", 0f);
                if (Frame == 8) m_byName["In"].enabled = false;
                if (Frame == 9) m_byName["In"].enabled = true;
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
