// RectTransform.sendChildDimensionsChange and OnChildRectTransformDimensionsChange, the message Unity sends a
// RectTransform's behaviours when the size of one of its direct children changes. uGUI's LayoutGroup sets the flag in
// OnEnable and lays its children out again on the message, so a child whose size a script sets moves its siblings.
// One action a frame on a small hierarchy under an overlay canvas; every behaviour (ChildDimsReceiver) logs both
// messages with the frame and whether they came inside the action or later in the frame.
// Cases (Conf.Case): default (active GameObjects, enabled receivers); inactive (a disabled receiver on the parent, a
// child on an inactive GameObject, a receiver disabled for one action).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("childdims")]
    public class ChildDimsProbe : Probe
    {
        public static bool Logging;
        public static int At = -1;
        public static string Phase = "-";

        public override int Frames { get { return 20; } }

        RectTransform _p, _c1, _g, _c2, _c3, _q, _q1, _s;
        ChildDimsReceiver _pa;

        static RectTransform Rect(Transform parent, string name, Vector2 anchorMin, Vector2 anchorMax, Vector2 size)
        {
            var go = new GameObject(name, typeof(RectTransform));
            var rt = (RectTransform)go.transform;
            rt.SetParent(parent, false);
            rt.anchorMin = anchorMin;
            rt.anchorMax = anchorMax;
            rt.pivot = new Vector2(0.5f, 0.5f);
            rt.anchoredPosition = Vector2.zero;
            rt.sizeDelta = size;
            return rt;
        }

        static ChildDimsReceiver Receiver(RectTransform rt, string label)
        {
            var r = rt.gameObject.AddComponent<ChildDimsReceiver>();
            r.label = label;
            return r;
        }

        static string Size(RectTransform rt) { return rt.name + "=" + Conf.V(rt.rect.size); }

        void Do(string what, System.Action action)
        {
            Conf.Line("F" + Frame + " " + what);
            Phase = "in";
            action();
            Phase = "after";
        }

        protected override void Step()
        {
            At = Frame;
            Phase = "update";
            if (Conf.Case == "inactive") StepInactive();
            else StepDefault();
        }

        void Build(bool inactiveParts)
        {
            Vector2 mid = new Vector2(0.5f, 0.5f);
            var root = new GameObject("ChildDimsCanvas", typeof(RectTransform));
            root.transform.SetParent(transform, false);
            root.AddComponent<Canvas>().renderMode = RenderMode.ScreenSpaceOverlay;
            _p = Rect(root.transform, "P", mid, mid, new Vector2(200f, 100f));
            _pa = Receiver(_p, "P.a");
            Receiver(_p, "P.b");
            if (inactiveParts) Receiver(_p, "P.off").enabled = false;
            _c1 = Rect(_p, "C1", mid, mid, new Vector2(50f, 50f));
            Receiver(_c1, "C1");
            _g = Rect(_c1, "G", mid, mid, new Vector2(10f, 10f));
            Receiver(_g, "G");
            _c2 = Rect(_p, "C2", Vector2.zero, Vector2.one, Vector2.zero);
            Receiver(_c2, "C2");
            if (inactiveParts)
            {
                _c3 = Rect(_p, "C3", mid, mid, new Vector2(20f, 20f));
                Receiver(_c3, "C3");
                _c3.gameObject.SetActive(false);
            }
            _q = Rect(root.transform, "Q", mid, mid, new Vector2(100f, 100f));
            Receiver(_q, "Q");
            _q1 = Rect(_q, "Q1", mid, mid, new Vector2(10f, 10f));
            Receiver(_q1, "Q1");
            _s = Rect(_q, "S", Vector2.zero, Vector2.one, Vector2.zero);
            Receiver(_s, "S");
            Conf.Begin("flag");
            Conf.Add("P", Conf.B(_p.sendChildDimensionsChange));
            _p.sendChildDimensionsChange = true;
            Conf.Add("Pset", Conf.B(_p.sendChildDimensionsChange));
            Conf.Add("Q", Conf.B(_q.sendChildDimensionsChange));
            Conf.End();
        }

        void StepDefault()
        {
            switch (Frame)
            {
                case 0:
                    Build(false);
                    return;
                case 1:
                    Logging = true;
                    Do("child sizeDelta", () => _c1.sizeDelta = new Vector2(60f, 50f));
                    break;
                case 2:
                    Do("child sizeDelta unchanged", () => _c1.sizeDelta = new Vector2(60f, 50f));
                    break;
                case 3:
                    Do("child anchoredPosition", () => _c1.anchoredPosition = new Vector2(5f, 5f));
                    break;
                case 4:
                    Do("child localScale", () => _c1.localScale = new Vector3(2f, 2f, 1f));
                    break;
                case 5:
                    Do("child anchorMax", () => _c1.anchorMax = new Vector2(0.75f, 0.5f));
                    break;
                case 6:
                    Do("grandchild sizeDelta", () => _g.sizeDelta = new Vector2(20f, 10f));
                    break;
                case 7:
                    Do("parent sizeDelta", () => _p.sizeDelta = new Vector2(300f, 100f));
                    break;
                case 8:
                    Do("child sizeDelta, parent without the flag", () => _q1.sizeDelta = new Vector2(20f, 10f));
                    break;
                case 9:
                    Do("flag cleared, child sizeDelta", () =>
                    {
                        _p.sendChildDimensionsChange = false;
                        _c1.sizeDelta = new Vector2(70f, 50f);
                        Conf.Line("flag P=" + Conf.B(_p.sendChildDimensionsChange));
                        _p.sendChildDimensionsChange = true;
                    });
                    break;
                case 10:
                    Do("stretched child moved in", () => _s.SetParent(_p, false));
                    break;
                case 11:
                    Conf.Line("sizes " + Size(_p) + " " + Size(_c1) + " " + Size(_c2) + " " + Size(_s));
                    Logging = false;
                    Finish();
                    break;
            }
        }

        void StepInactive()
        {
            switch (Frame)
            {
                case 0:
                    Build(true);
                    return;
                case 1:
                    Logging = true;
                    Do("child sizeDelta", () => _c1.sizeDelta = new Vector2(60f, 50f));
                    break;
                case 2:
                    Do("inactive child sizeDelta", () => _c3.sizeDelta = new Vector2(30f, 20f));
                    break;
                case 3:
                    Do("one receiver disabled, child sizeDelta", () =>
                    {
                        _pa.enabled = false;
                        _c1.sizeDelta = new Vector2(80f, 50f);
                        _pa.enabled = true;
                    });
                    break;
                case 4:
                    Logging = false;
                    Finish();
                    break;
            }
        }
    }
}
