// Pixel-perfect screen-space canvases: RectTransformUtility.PixelAdjustRect (what uGUI's Graphic draws on a
// pixel-perfect canvas: Graphic.GetPixelAdjustedRect), PixelAdjustPoint, and which nested canvases are pixel-perfect
// (Canvas.pixelPerfect inherited from the root unless overridePixelPerfect). The root is an overlay canvas at scale 0.5
// (a 1920x1080 layout drawn at half size, as on a 960x544 screen); its elements are anchored on its centre, so where
// they fall on the pixel grid doesn't depend on the screen's size as long as both sides are even. Each element has
// edges half way across a pixel (odd and even halves, both sides of the centre, which tells how halves round), a quarter
// across, or on one, with odd sizes and a scaled child (the saving icon's 30x35 at 3x). Each line: the element, its rect
// and the adjusted rect (x, y, width, height).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("pixeladjust")]
    public class PixelAdjustProbe : Probe
    {
        Canvas _root, _nestedInherit, _nestedOverride;
        RectTransform[] _elements;

        static RectTransform Element(Transform parent, string name, Vector2 pos, Vector2 size, float scale)
        {
            var go = new GameObject(name, typeof(RectTransform));
            var rt = (RectTransform)go.transform;
            rt.SetParent(parent, false);
            rt.anchorMin = rt.anchorMax = new Vector2(0.5f, 0.5f);
            rt.pivot = new Vector2(0.5f, 0.5f);
            rt.anchoredPosition = pos;
            rt.sizeDelta = size;
            rt.localScale = new Vector3(scale, scale, 1f);
            return rt;
        }

        static string R(Rect r)
        {
            return Conf.F(r.x) + "," + Conf.F(r.y) + "," + Conf.F(r.width) + "," + Conf.F(r.height);
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                var root = new GameObject("PixelAdjustRoot", typeof(RectTransform));
                root.transform.SetParent(transform, false);
                _root = root.AddComponent<Canvas>();
                _root.renderMode = RenderMode.ScreenSpaceOverlay;
                _root.scaleFactor = 0.5f;
                _root.pixelPerfect = true;
                _elements = new[]
                {
                    Element(root.transform, "icon", new Vector2(832f, 416f), new Vector2(30f, 35f), 3f),
                    Element(root.transform, "odd", new Vector2(1f, -3f), new Vector2(45f, 21f), 1f),
                    Element(root.transform, "quarter", new Vector2(0.5f, 0.5f), new Vector2(100.5f, 33f), 1f),
                    Element(root.transform, "whole", new Vector2(10f, 20f), new Vector2(40f, 60f), 1f),
                    Element(root.transform, "neg", new Vector2(-301f, -177f), new Vector2(7f, 9f), 2f),
                    // Corners on halves, odd and even ones from the canvas centre, both sides of it.
                    Element(root.transform, "half+", new Vector2(2f, 2f), new Vector2(2f, 2f), 1f),
                    Element(root.transform, "half++", new Vector2(4f, 4f), new Vector2(2f, 2f), 1f),
                    Element(root.transform, "half-", new Vector2(-2f, -2f), new Vector2(2f, 2f), 1f),
                    Element(root.transform, "half--", new Vector2(-4f, -4f), new Vector2(2f, 2f), 1f),
                };
                var a = Element(root.transform, "nestedInherit", Vector2.zero, new Vector2(10f, 10f), 1f);
                _nestedInherit = a.gameObject.AddComponent<Canvas>();
                _nestedInherit.pixelPerfect = false;
                var b = Element(root.transform, "nestedOverride", Vector2.zero, new Vector2(10f, 10f), 1f);
                _nestedOverride = b.gameObject.AddComponent<Canvas>();
                _nestedOverride.overridePixelPerfect = true;
                _nestedOverride.pixelPerfect = false;
                return;
            }
            if (Frame != 1) return;
            Conf.Begin("canvas");
            Conf.Add("root", _root.pixelPerfect ? 1 : 0);
            Conf.Add("nestedInherit", _nestedInherit.pixelPerfect ? 1 : 0);
            Conf.Add("nestedOverride", _nestedOverride.pixelPerfect ? 1 : 0);
            Conf.End();
            foreach (RectTransform rt in _elements)
            {
                Conf.Line(rt.name + " rect " + R(rt.rect) + " adjusted " + R(RectTransformUtility.PixelAdjustRect(rt, _root)));
                Vector2 p = RectTransformUtility.PixelAdjustPoint(rt.rect.min, rt, _root);
                Conf.Line(rt.name + " min point " + Conf.F(p.x) + "," + Conf.F(p.y));
            }
            Finish();
        }
    }
}
