// Pixel-perfect screen-space canvases: RectTransformUtility.PixelAdjustRect (what uGUI's Graphic draws on a
// pixel-perfect canvas: Graphic.GetPixelAdjustedRect), PixelAdjustPoint, which nested canvases are pixel-perfect
// (Canvas.pixelPerfect inherited from the root unless overridePixelPerfect), degenerate/rotated/scaled/negative
// edge cases ("edge"), and Unity's native CanvasRenderer transform-change OnRectTransformDimensionsChange delivery
// on pixel-perfect screen-space canvases ("move").
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("pixeladjust")]
    public class PixelAdjustProbe : Probe
    {
        public static bool Logging;
        public static int At = -1;

        public override int Frames { get { return 20; } }

        // Default case fields.
        Canvas _root, _nestedInherit, _nestedOverride;
        RectTransform[] _elements;

        // Move case fields.
        Canvas _ppCanvas, _nonPpCanvas, _nestedOffCanvas, _nestedOnCanvas, _worldCanvas;
        RectTransform _light, _glow, _glowChild, _parentNoCr, _childNoCr;
        RectTransform _disabledRecvRt, _inactiveGoRt, _initInactiveRt, _initInactiveSameFrameRt;
        RectTransform _nonPpRt, _nestedOffRt, _nestedOnRt, _worldRt;

        static RectTransform Element(Transform parent, string name, Vector2 pos, Vector2 size, float scale)
        {
            return Element3(parent, name, pos, size, new Vector3(scale, scale, 1f), 0f);
        }

        static RectTransform Element3(Transform parent, string name, Vector2 pos, Vector2 size, Vector3 scale, float rotZ)
        {
            var go = new GameObject(name, typeof(RectTransform));
            var rt = (RectTransform)go.transform;
            rt.SetParent(parent, false);
            rt.anchorMin = rt.anchorMax = new Vector2(0.5f, 0.5f);
            rt.pivot = new Vector2(0.5f, 0.5f);
            rt.anchoredPosition = pos;
            rt.sizeDelta = size;
            rt.localScale = scale;
            if (rotZ != 0f) rt.localRotation = Quaternion.Euler(0f, 0f, rotZ);
            return rt;
        }

        static string R(Rect r)
        {
            return Conf.F(r.x) + "," + Conf.F(r.y) + "," + Conf.F(r.width) + "," + Conf.F(r.height);
        }

        static void LogElem(string label, RectTransform rt, Canvas c, Vector2 pt)
        {
            Rect adj = RectTransformUtility.PixelAdjustRect(rt, c);
            Vector2 p = RectTransformUtility.PixelAdjustPoint(pt, rt, c);
            Conf.Line(label + " adj=" + R(adj) + " pt=" + Conf.F(p.x) + "," + Conf.F(p.y));
        }

        protected override void Step()
        {
            At = Frame;
            if (Conf.Case == "edge") StepEdge();
            else if (Conf.Case == "move") StepMove();
            else StepDefault();
        }

        void StepDefault()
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

        // Edge cases: zero scale (all axes & single axis, self & ancestor), tiny scale, negative scale, rotated self
        // and ancestor, non-unit scaleFactor (0.5 and 1.5), pixelPerfect=false, nested overridePixelPerfect,
        // WorldSpace, null canvas, zero/negative/sub-pixel sizes.
        Canvas _edge05, _edge10, _edge15, _edgeOff, _edgeNestedOff, _edgeNestedOn, _edgeWorld;
        RectTransform _edgeNestedOffRt, _edgeNestedOnRt;

        void StepEdge()
        {
            if (Frame == 0)
            {
                _edge05 = MakeCanvas("Edge05", RenderMode.ScreenSpaceOverlay, 0.5f, true);
                _edge10 = MakeCanvas("Edge10", RenderMode.ScreenSpaceOverlay, 1.0f, true);
                _edge15 = MakeCanvas("Edge15", RenderMode.ScreenSpaceOverlay, 1.5f, true);
                _edgeOff = MakeCanvas("EdgeOff", RenderMode.ScreenSpaceOverlay, 1f, false);
                _edgeWorld = MakeCanvas("EdgeWorld", RenderMode.WorldSpace, 1f, true);

                var nOff = Element(_edge05.transform, "NestedOff", Vector2.zero, new Vector2(100f, 100f), 1f);
                _edgeNestedOff = nOff.gameObject.AddComponent<Canvas>();
                _edgeNestedOff.overridePixelPerfect = true;
                _edgeNestedOff.pixelPerfect = false;
                _edgeNestedOffRt = Element(nOff, "UnderNestedOff", new Vector2(3.25f, 5.25f), new Vector2(50f, 50f), 1f);

                var nOn = Element(_edgeOff.transform, "NestedOn", Vector2.zero, new Vector2(100f, 100f), 1f);
                _edgeNestedOn = nOn.gameObject.AddComponent<Canvas>();
                _edgeNestedOn.overridePixelPerfect = true;
                _edgeNestedOn.pixelPerfect = true;
                _edgeNestedOnRt = Element(nOn, "UnderNestedOn", new Vector2(3.25f, 5.25f), new Vector2(50f, 50f), 1f);
                return;
            }
            if (Frame != 1) return;

            Vector2 pos = new Vector2(3.25f, 5.25f);
            Vector2 sz = new Vector2(100f, 80f);
            Vector2 pt = new Vector2(12.25f, -45.75f);

            foreach (Canvas c in new[] { _edge05, _edge15 })
            {
                string tag = c.name + " ";
                Transform p = c.transform;
                // Zero scales (self)
                LogElem(tag + "s000", Element3(p, "s000", pos, sz, Vector3.zero, 0f), c, pt);
                LogElem(tag + "s011", Element3(p, "s011", pos, sz, new Vector3(0f, 1f, 1f), 0f), c, pt);
                LogElem(tag + "s101", Element3(p, "s101", pos, sz, new Vector3(1f, 0f, 1f), 0f), c, pt);
                LogElem(tag + "s110", Element3(p, "s110", pos, sz, new Vector3(1f, 1f, 0f), 0f), c, pt);
                // Zero scales (ancestor)
                var a000 = Element3(p, "a000", new Vector2(1.25f, 2.25f), new Vector2(10f, 10f), Vector3.zero, 0f);
                LogElem(tag + "anc000", Element3(a000, "c", pos, sz, Vector3.one, 0f), c, pt);
                var a011 = Element3(p, "a011", new Vector2(1.25f, 2.25f), new Vector2(10f, 10f), new Vector3(0f, 1f, 1f), 0f);
                LogElem(tag + "anc011", Element3(a011, "c", pos, sz, Vector3.one, 0f), c, pt);
                var a101 = Element3(p, "a101", new Vector2(1.25f, 2.25f), new Vector2(10f, 10f), new Vector3(1f, 0f, 1f), 0f);
                LogElem(tag + "anc101", Element3(a101, "c", pos, sz, Vector3.one, 0f), c, pt);
                var a110 = Element3(p, "a110", new Vector2(1.25f, 2.25f), new Vector2(10f, 10f), new Vector3(1f, 1f, 0f), 0f);
                LogElem(tag + "anc110", Element3(a110, "c", pos, sz, Vector3.one, 0f), c, pt);
                // Rotated zero-scale self and Z-zero ancestor (where Unity's matrix det is exact zero)
                LogElem(tag + "rot30s011", Element3(p, "rot30s011", pos, sz, new Vector3(0f, 1f, 1f), 30f), c, pt);
                var aR30z = Element3(p, "aR30z", new Vector2(1.25f, 2.25f), new Vector2(10f, 10f), new Vector3(1f, 1f, 0f), 30f);
                LogElem(tag + "ancRot30s110", Element3(aR30z, "c", pos, sz, Vector3.one, 30f), c, pt);
                // Negative scales
                LogElem(tag + "snegx", Element3(p, "snegx", pos, sz, new Vector3(-1f, 1f, 1f), 0f), c, pt);
                LogElem(tag + "snegxy", Element3(p, "snegxy", pos, sz, new Vector3(-1f, -1f, 1f), 0f), c, pt);
                // Rotated self (including non-0.5 pivot) and rotated ancestor
                LogElem(tag + "rot45", Element3(p, "rot45", pos, sz, Vector3.one, 45f), c, pt);
                var rotPiv = Element3(p, "rot45piv", pos, sz, Vector3.one, 45f);
                rotPiv.pivot = new Vector2(0.25f, 0.75f);
                LogElem(tag + "rot45piv", rotPiv, c, pt);
                LogElem(tag + "rot90", Element3(p, "rot90", pos, sz, Vector3.one, 90f), c, pt);
                var arot45 = Element3(p, "arot45", new Vector2(1.25f, 2.25f), new Vector2(10f, 10f), Vector3.one, 45f);
                LogElem(tag + "ancRot45", Element3(arot45, "c", pos, sz, Vector3.one, 0f), c, pt);
                // Negative rect size
                LogElem(tag + "szNeg", Element3(p, "szNeg", pos, new Vector2(-10f, -10f), Vector3.one, 0f), c, pt);
            }

            // Tiny scales, zero size, and sub-pixel collapse (positive, negative, mirrored, rotated 90/45/85) on
            // binary-exact scale factors (0.5 and 1.0), plus sub-pixel collapse width/height on 1.5.
            foreach (Canvas c in new[] { _edge05, _edge10 })
            {
                string tag = c.name + " ";
                Transform p = c.transform;
                LogElem(tag + "s001", Element3(p, "s001", pos, sz, new Vector3(0.01f, 0.01f, 1f), 0f), c, pt);
                LogElem(tag + "s1e6", Element3(p, "s1e6", pos, sz, new Vector3(1e-6f, 1e-6f, 1f), 0f), c, pt);
                LogElem(tag + "sz0", Element3(p, "sz0", pos, Vector2.zero, Vector3.one, 0f), c, pt);
                LogElem(tag + "szSub", Element3(p, "szSub", pos, new Vector2(0.1f, 0.1f), Vector3.one, 0f), c, pt);
                LogElem(tag + "szNegSub", Element3(p, "szNegSub", pos, new Vector2(-0.1f, -0.1f), Vector3.one, 0f), c, pt);
                LogElem(tag + "mirXSub", Element3(p, "mirXSub", pos, new Vector2(0.1f, 0.1f), new Vector3(-1f, 1f, 1f), 0f), c, pt);
                LogElem(tag + "rot90Sub", Element3(p, "rot90Sub", pos, new Vector2(0.1f, 0.1f), Vector3.one, 90f), c, pt);
                LogElem(tag + "rot90SubW", Element3(p, "rot90SubW", pos, new Vector2(0.1f, 100f), Vector3.one, 90f), c, pt);
                LogElem(tag + "rot45Sub", Element3(p, "rot45Sub", new Vector2(3.25f, 5.125f), new Vector2(0.1f, 0.1f), Vector3.one, 45f), c, pt);
                LogElem(tag + "rot85SubX", Element3(p, "rot85SubX", pos, new Vector2(2f, 100f), Vector3.one, 85f), c, pt);
            }
            {
                Rect rSub15 = RectTransformUtility.PixelAdjustRect(
                    Element3(_edge15.transform, "szSub15", pos, new Vector2(0.1f, 0.1f), Vector3.one, 0f), _edge15);
                Conf.Line("Edge15 szSub size=" + Conf.F(rSub15.width) + "," + Conf.F(rSub15.height));
            }

            // pixelPerfect=false, nested overridePixelPerfect, WorldSpace, null canvas
            LogElem("ppOff", Element3(_edgeOff.transform, "off", pos, sz, Vector3.one, 0f), _edgeOff, pt);
            LogElem("nestedOff", _edgeNestedOffRt, _edgeNestedOff, pt);
            LogElem("nestedOffViaRoot", _edgeNestedOffRt, _edge05, pt);
            LogElem("nestedOn", _edgeNestedOnRt, _edgeNestedOn, pt);
            LogElem("nestedOnViaRoot", _edgeNestedOnRt, _edgeOff, pt);
            LogElem("world", Element3(_edgeWorld.transform, "w", pos, sz, Vector3.one, 0f), _edgeWorld, pt);
            LogElem("nullCanvas", Element3(_edge05.transform, "nc", pos, sz, Vector3.one, 0f), null, pt);
            Finish();
        }

        Canvas MakeCanvas(string name, RenderMode mode, float sf, bool pp)
        {
            var go = new GameObject(name, typeof(RectTransform));
            go.transform.SetParent(transform, false);
            var c = go.AddComponent<Canvas>();
            c.renderMode = mode;
            c.scaleFactor = sf;
            c.pixelPerfect = pp;
            return c;
        }

        static PixelAdjustDimsReceiver AddRecv(RectTransform rt, string label, bool withCr)
        {
            if (withCr) rt.gameObject.AddComponent<CanvasRenderer>();
            var r = rt.gameObject.AddComponent<PixelAdjustDimsReceiver>();
            r.label = label;
            return r;
        }

        // Transform-change -> OnRectTransformDimensionsChange on pixelPerfect screen-space canvases.
        void StepMove()
        {
            switch (Frame)
            {
                case 0:
                    _ppCanvas = MakeCanvas("PPCanvas", RenderMode.ScreenSpaceOverlay, 1f, true);
                    _parentNoCr = Element(_ppCanvas.transform, "ParentNoCR", Vector2.zero, new Vector2(100f, 100f), 1f);
                    _parentNoCr.sendChildDimensionsChange = true;
                    AddRecv(_parentNoCr, "ParentNoCR", false);
                    _childNoCr = Element(_parentNoCr, "ChildNoCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_childNoCr, "ChildNoCR", false);

                    // MomLight-like hierarchy: Light starts at scale (0,0,0), child Glow has CanvasRenderer.
                    _light = Element3(_parentNoCr, "Light", Vector2.zero, new Vector2(100f, 100f), Vector3.zero, 0f);
                    _glow = Element(_light, "Glow", Vector2.zero, new Vector2(100f, 100f), 1f);
                    AddRecv(_glow, "Glow", true);
                    _glowChild = Element(_glow, "GlowChild", Vector2.zero, new Vector2(40f, 40f), 1f);
                    AddRecv(_glowChild, "GlowChild", true);

                    // Disabled MonoBehaviour on active GO (must STILL receive OnRectTransformDimensionsChange),
                    // inactive GO (must NOT receive even when moved), and initially inactive GOs activated later.
                    _disabledRecvRt = Element(_ppCanvas.transform, "DisabledRecvCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_disabledRecvRt, "DisabledRecvCR", true).enabled = false;

                    _inactiveGoRt = Element(_ppCanvas.transform, "InactiveGoCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_inactiveGoRt, "InactiveGoEn", true);
                    AddRecv(_inactiveGoRt, "InactiveGoDis", false).enabled = false;
                    _inactiveGoRt.gameObject.SetActive(false);

                    _initInactiveRt = Element(_ppCanvas.transform, "InitInactiveCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_initInactiveRt, "InitInactiveCR", true);
                    _initInactiveRt.gameObject.SetActive(false);

                    _initInactiveSameFrameRt = Element(_ppCanvas.transform, "InitInactiveSameCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_initInactiveSameFrameRt, "InitInactiveSameCR", true);
                    _initInactiveSameFrameRt.gameObject.SetActive(false);

                    // Nested overridePixelPerfect=true, pixelPerfect=false under pp=true root.
                    var nOff = Element(_ppCanvas.transform, "NestedOff", Vector2.zero, new Vector2(100f, 100f), 1f);
                    _nestedOffCanvas = nOff.gameObject.AddComponent<Canvas>();
                    _nestedOffCanvas.overridePixelPerfect = true;
                    _nestedOffCanvas.pixelPerfect = false;
                    _nestedOffRt = Element(nOff, "NestedOffCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_nestedOffRt, "NestedOffCR", true);

                    // Non-pixel-perfect root + nested overridePixelPerfect=true, pixelPerfect=true.
                    _nonPpCanvas = MakeCanvas("NonPPCanvas", RenderMode.ScreenSpaceOverlay, 1f, false);
                    _nonPpRt = Element(_nonPpCanvas.transform, "NonPPCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_nonPpRt, "NonPPCR", true);

                    var nOn = Element(_nonPpCanvas.transform, "NestedOn", Vector2.zero, new Vector2(100f, 100f), 1f);
                    _nestedOnCanvas = nOn.gameObject.AddComponent<Canvas>();
                    _nestedOnCanvas.overridePixelPerfect = true;
                    _nestedOnCanvas.pixelPerfect = true;
                    _nestedOnRt = Element(nOn, "NestedOnCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_nestedOnRt, "NestedOnCR", true);

                    // WorldSpace with pixelPerfect=true (must NOT fire on transform changes).
                    _worldCanvas = MakeCanvas("WorldPP", RenderMode.WorldSpace, 1f, true);
                    _worldRt = Element(_worldCanvas.transform, "WorldCR", Vector2.zero, new Vector2(50f, 50f), 1f);
                    AddRecv(_worldRt, "WorldCR", true);
                    return;

                case 1:
                    Logging = true;
                    Conf.Line("F1 glow_adj_at_0=" + R(RectTransformUtility.PixelAdjustRect(_glow, _ppCanvas)));
                    _light.localScale = Vector3.one;
                    break;

                case 2:
                    Conf.Line("F2 glow_adj_at_1=" + R(RectTransformUtility.PixelAdjustRect(_glow, _ppCanvas)));
                    break;

                case 3:
                    Conf.Line("F3 no_move");
                    break;

                case 4:
                    Conf.Line("F4 move_nonpp_nested_world");
                    _nonPpRt.localScale = new Vector3(2f, 2f, 1f);
                    _nestedOffRt.localScale = new Vector3(2f, 2f, 1f);
                    _nestedOnRt.localScale = new Vector3(2f, 2f, 1f);
                    _worldRt.localScale = new Vector3(2f, 2f, 1f);
                    break;

                case 5:
                    Conf.Line("F5 parent_pos_and_rot");
                    _parentNoCr.anchoredPosition = new Vector2(10f, 0f);
                    break;

                case 6:
                    Conf.Line("F6 roundtrip_1_0_1");
                    _glowChild.localScale = Vector3.zero;
                    _glowChild.localScale = Vector3.one;
                    break;

                case 7:
                    Conf.Line("F7 disabled_and_inactive");
                    _disabledRecvRt.localScale = new Vector3(2f, 2f, 1f);
                    _inactiveGoRt.localScale = new Vector3(2f, 2f, 1f);
                    _initInactiveRt.gameObject.SetActive(true);
                    _initInactiveSameFrameRt.gameObject.SetActive(true);
                    _initInactiveSameFrameRt.localScale = new Vector3(2f, 2f, 1f);
                    break;

                case 8:
                    Conf.Line("F8 move_activated");
                    _initInactiveRt.localScale = new Vector3(2f, 2f, 1f);
                    break;

                case 9:
                    Conf.Line("F9 done");
                    Logging = false;
                    Finish();
                    break;
            }
        }
    }
}
