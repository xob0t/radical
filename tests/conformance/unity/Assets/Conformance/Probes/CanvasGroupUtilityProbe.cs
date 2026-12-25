// Thorough Canvas, CanvasGroup, and RectTransformUtility conformance probe (resolution-independent):
// - default case: Canvas defaults, scaleFactor clamping/inheritance, sortingOrder int16 wrapping & inheritance,
//   overrideSorting on root vs nested (reparenting + inactive nested activation), isRootCanvas/rootCanvas across 3
//   levels and disabled/inactive roots/mids, nested getter inheritance vs setter forwarding, targetDisplay with
//   camera.targetDisplay = 1, root canvas scaleFactor resize OnRectTransformDimensionsChange subtree delivery,
//   pixelRect & renderingDisplaySize across Overlay, ScreenSpaceCamera (perspective + ortho + sub-viewport + null
//   camera -> assigned camera), and WorldSpace (including nested under WorldSpace), additionalShaderChannels,
//   normalizedSortingGridSize, renderOrder; CanvasGroup defaults, alpha clamping, interactable/blocksRaycasts/
//   ignoreParentGroups, IsRaycastLocationValid, CanvasRenderer.GetInheritedAlpha across nested enabled/disabled/
//   ignoreParentGroups hierarchies, and OnCanvasGroupChanged dispatch (including disabled child);
//   RectTransformUtility across Overlay (sf=1, sf=2), ScreenSpaceCamera (persp + ortho), and WorldSpace canvases,
//   plus FlipLayoutOnAxis and FlipLayoutAxes.
// - inactive-group-msg case (xfail): OnCanvasGroupChanged delivered to inactive child GameObjects (player.cpp).
// - camera-rt-rect case (xfail): Camera.rect respected when Camera.targetTexture is set (renderer.cpp).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("canvas-group-utility")]
    public class CanvasGroupUtilityProbe : Probe
    {
        public static bool LoggingGroups;
        public static bool LoggingDims;
        public override int Frames { get { return 6; } }

        Camera _perspCam, _orthoCam, _subScreenCam, _subRtCam;
        RenderTexture _rtPersp, _rtOrtho, _rtSub;
        Canvas _ov1, _ov2, _camPersp, _camOrtho, _camSubScreen, _camSubRt, _camNull, _world, _worldNested;
        Canvas _nestRoot, _nestMid, _nestLeaf, _nestOvSort;
        Canvas _ordA, _ordB, _ordC;
        Canvas _dimsCanvas;
        RectTransform _ov1Child, _ov2Child, _ov1ZNeg, _ov1ZPos, _ov1RotZ, _ov1RotY45, _ov1NegScale, _ov1ZeroX, _ov1ZeroZ, _ov1NegSize;
        RectTransform _camPerspChild, _camPerspBackface, _camOrthoChild, _worldChild, _worldBehind;

        static string R(Rect r)
        {
            return Conf.F(r.x) + "," + Conf.F(r.y) + "," + Conf.F(r.width) + "," + Conf.F(r.height);
        }

        static RectTransform MakeRt(Transform parent, string name, Vector2 ap, Vector2 sd)
        {
            var go = new GameObject(name, typeof(RectTransform));
            var rt = (RectTransform)go.transform;
            rt.SetParent(parent, false);
            rt.anchorMin = rt.anchorMax = new Vector2(0.5f, 0.5f);
            rt.pivot = new Vector2(0.5f, 0.5f);
            rt.anchoredPosition = ap;
            rt.sizeDelta = sd;
            return rt;
        }

        Canvas MakeCanvas(string name, Transform parent, RenderMode? mode)
        {
            var go = new GameObject(name, typeof(RectTransform));
            go.transform.SetParent(parent, false);
            var c = go.AddComponent<Canvas>();
            if (mode.HasValue) c.renderMode = mode.Value;
            return c;
        }

        Camera MakeCamera(string name, bool ortho, Vector3 pos, Rect viewport, bool withRt, out RenderTexture rt)
        {
            rt = withRt ? new RenderTexture(320, 180, 0) : null;
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = pos;
            go.transform.rotation = Quaternion.identity;
            var cam = go.AddComponent<Camera>();
            if (withRt) cam.targetTexture = rt;
            cam.orthographic = ortho;
            if (ortho) cam.orthographicSize = 5f;
            else cam.fieldOfView = 60f;
            cam.nearClipPlane = 0.3f;
            cam.farClipPlane = 1000f;
            cam.rect = viewport;
            return cam;
        }

        void ReleaseRenderTextures()
        {
            if (_perspCam != null) _perspCam.targetTexture = null;
            if (_orthoCam != null) _orthoCam.targetTexture = null;
            if (_subRtCam != null) _subRtCam.targetTexture = null;
            if (_rtPersp != null) { _rtPersp.Release(); Destroy(_rtPersp); _rtPersp = null; }
            if (_rtOrtho != null) { _rtOrtho.Release(); Destroy(_rtOrtho); _rtOrtho = null; }
            if (_rtSub != null) { _rtSub.Release(); Destroy(_rtSub); _rtSub = null; }
        }

        void OnDestroy()
        {
            ReleaseRenderTextures();
        }

        static void LogCanvasProps(string tag, Canvas c, bool logExactRects)
        {
            float sw = Screen.width;
            float sh = Screen.height;
            Conf.Begin(tag);
            Conf.Add("isRoot", Conf.B(c.isRootCanvas));
            Conf.Add("rootName", c.rootCanvas != null ? c.rootCanvas.name : "null");
            Conf.Add("mode", (int)c.renderMode);
            Conf.Add("cam", c.worldCamera != null ? c.worldCamera.name : "null");
            Conf.Add("sf", Conf.F(c.scaleFactor));
            Conf.Add("rppu", Conf.F(c.referencePixelsPerUnit));
            Conf.Add("pp", Conf.B(c.pixelPerfect));
            Conf.Add("opp", Conf.B(c.overridePixelPerfect));
            Conf.Add("os", Conf.B(c.overrideSorting));
            Conf.Add("so", c.sortingOrder);
            Conf.Add("slid", c.sortingLayerID);
            Conf.Add("sln", c.sortingLayerName);
            Conf.Add("cslv", c.cachedSortingLayerValue);
            Conf.Add("td", c.targetDisplay);
            Conf.Add("pd", Conf.F(c.planeDistance));
            Conf.Add("asc", (int)c.additionalShaderChannels);
            Conf.Add("nsgs", Conf.F(c.normalizedSortingGridSize));
            Conf.Add("vcg", Conf.B(c.vertexColorAlwaysGammaSpace));
            if (logExactRects)
            {
                Conf.Add("pr", R(c.pixelRect));
                Conf.Add("rds", Conf.V(c.renderingDisplaySize));
            }
            else
            {
                Conf.Add("prScreen", Conf.B(c.pixelRect == new Rect(0f, 0f, sw, sh)));
                Conf.Add("rdsScreen", Conf.B(c.renderingDisplaySize == new Vector2(sw, sh)));
                if (c.renderMode == RenderMode.WorldSpace)
                    Conf.Add("rds", Conf.V(c.renderingDisplaySize));
            }
            Conf.End();
        }

        static void LogRtu(string tag, RectTransform rt, Vector2 sp, Camera cam, Vector4 pad, Vector3 worldOffset)
        {
            bool hit = RectTransformUtility.RectangleContainsScreenPoint(rt, sp, cam);
            bool hitPad = RectTransformUtility.RectangleContainsScreenPoint(rt, sp, cam, pad);
            Vector2 localPt;
            bool okLocal = RectTransformUtility.ScreenPointToLocalPointInRectangle(rt, sp, cam, out localPt);
            Vector3 worldPt;
            bool okWorld = RectTransformUtility.ScreenPointToWorldPointInRectangle(rt, sp, cam, out worldPt);
            Conf.Begin(tag);
            Conf.Add("hit", Conf.B(hit));
            Conf.Add("hitPad", Conf.B(hitPad));
            Conf.Add("okL", Conf.B(okLocal));
            if (okLocal) Conf.Add("lp", Conf.V(localPt));
            Conf.Add("okW", Conf.B(okWorld));
            if (okWorld) Conf.Add("wp", Conf.V(worldPt - worldOffset));
            Conf.End();
        }

        protected override void Step()
        {
            if (Conf.Case == "inactive-group-msg")
            {
                StepInactiveGroupMsg();
                return;
            }
            if (Conf.Case == "camera-rt-rect")
            {
                StepCameraRtRect();
                return;
            }
            if (Frame == 0)
            {
                SetupFrame0();
                return;
            }
            if (Frame == 1)
            {
                RunFrame1();
                ReleaseRenderTextures();
                Finish();
            }
        }

        void StepInactiveGroupMsg()
        {
            if (Frame == 0) return;
            if (Frame == 1)
            {
                var pGo = new GameObject("GapCG", typeof(RectTransform));
                pGo.transform.SetParent(transform, false);
                var cgP = pGo.AddComponent<CanvasGroup>();
                var wP = pGo.AddComponent<CanvasGroupWatcher>();
                wP.label = "P";
                var iGo = new GameObject("GapInactive", typeof(RectTransform));
                iGo.transform.SetParent(pGo.transform, false);
                var wI = iGo.AddComponent<CanvasGroupWatcher>();
                wI.label = "I";
                iGo.SetActive(false);

                LoggingGroups = true;
                Conf.Line("gap_alpha");
                cgP.alpha = 0.5f;
                Conf.Line("gap_disable");
                cgP.enabled = false;
                LoggingGroups = false;
                Finish();
            }
        }

        void StepCameraRtRect()
        {
            if (Frame == 0)
            {
                _subRtCam = MakeCamera("SubRtCam", false, new Vector3(0f, 0f, -10f), new Rect(0.1f, 0.2f, 0.5f, 0.6f), true, out _rtSub);
                _camSubRt = MakeCanvas("CamSubRt", transform, RenderMode.ScreenSpaceCamera);
                _camSubRt.worldCamera = _subRtCam;
                _camSubRt.planeDistance = 10f;
                return;
            }
            if (Frame == 1)
            {
                Conf.Begin("sub_rt_cam");
                Conf.Add("pr", R(_camSubRt.pixelRect));
                Conf.Add("rds", Conf.V(_camSubRt.renderingDisplaySize));
                Conf.End();
                ReleaseRenderTextures();
                Finish();
            }
        }

        void SetupFrame0()
        {
            // 1. Fresh Canvas defaults before any edits.
            var freshGo = new GameObject("FreshCanvas", typeof(RectTransform));
            freshGo.transform.SetParent(transform, false);
            var fresh = freshGo.AddComponent<Canvas>();
            LogCanvasProps("canvas_default", fresh, false);

            // overrideSorting lifecycle on root vs nested across reparenting.
            fresh.overrideSorting = true;
            bool rootOs = fresh.overrideSorting;
            var hostC = MakeCanvas("HostC", transform, RenderMode.ScreenSpaceOverlay);
            freshGo.transform.SetParent(hostC.transform, false);
            bool afterNestOs = fresh.overrideSorting;
            fresh.overrideSorting = true;
            bool nestedOs = fresh.overrideSorting;
            freshGo.transform.SetParent(transform, false);
            bool afterUnnestOs = fresh.overrideSorting;
            Conf.Begin("os_lifecycle");
            Conf.Add("root", Conf.B(rootOs));
            Conf.Add("afterNest", Conf.B(afterNestOs));
            Conf.Add("nested", Conf.B(nestedOs));
            Conf.Add("afterUnnest", Conf.B(afterUnnestOs));
            Conf.End();
            Destroy(hostC.gameObject);

            // sortingOrder int16 range.
            fresh.sortingOrder = 32767;
            int soMax = fresh.sortingOrder;
            fresh.sortingOrder = 40000;
            int soOver = fresh.sortingOrder;
            fresh.sortingOrder = -40000;
            int soUnder = fresh.sortingOrder;
            fresh.sortingOrder = -5;
            int soNeg = fresh.sortingOrder;
            Conf.Begin("so_range");
            Conf.Add("max", soMax);
            Conf.Add("over", soOver);
            Conf.Add("under", soUnder);
            Conf.Add("neg", soNeg);
            Conf.End();

            // scaleFactor range.
            fresh.scaleFactor = 2.5f;
            float sf25 = fresh.scaleFactor;
            fresh.scaleFactor = 0f;
            float sf0 = fresh.scaleFactor;
            fresh.scaleFactor = -1f;
            float sfNeg = fresh.scaleFactor;
            fresh.scaleFactor = 1f;
            Conf.Begin("sf_range");
            Conf.Add("sf25", Conf.F(sf25));
            Conf.Add("sf0", Conf.F(sf0));
            Conf.Add("sfNeg", Conf.F(sfNeg));
            Conf.End();

            // additionalShaderChannels & normalizedSortingGridSize clamping.
            fresh.additionalShaderChannels = AdditionalCanvasShaderChannels.TexCoord1 | AdditionalCanvasShaderChannels.Normal | AdditionalCanvasShaderChannels.Tangent;
            fresh.normalizedSortingGridSize = 0.01f;
            float g001 = fresh.normalizedSortingGridSize;
            fresh.normalizedSortingGridSize = 0.25f;
            float g25 = fresh.normalizedSortingGridSize;
            fresh.normalizedSortingGridSize = 0f;
            float g0 = fresh.normalizedSortingGridSize;
            fresh.normalizedSortingGridSize = -1f;
            float gNeg = fresh.normalizedSortingGridSize;
            fresh.normalizedSortingGridSize = 2f;
            float g2 = fresh.normalizedSortingGridSize;
            Conf.Begin("canvas_misc_set");
            Conf.Add("asc", (int)fresh.additionalShaderChannels);
            Conf.Add("g001", Conf.F(g001));
            Conf.Add("g25", Conf.F(g25));
            Conf.Add("g0", Conf.F(g0));
            Conf.Add("gNeg", Conf.F(gNeg));
            Conf.Add("g2", Conf.F(g2));
            Conf.End();
            Destroy(freshGo);

            // 2. Cameras (320x180 RenderTextures for exact resolution-independent tests + screen sub-viewport camera).
            _perspCam = MakeCamera("PerspCam", false, new Vector3(0f, 0f, -10f), new Rect(0f, 0f, 1f, 1f), true, out _rtPersp);
            _orthoCam = MakeCamera("OrthoCam", true, new Vector3(0f, 0f, -10f), new Rect(0f, 0f, 1f, 1f), true, out _rtOrtho);
            RenderTexture unused;
            _subScreenCam = MakeCamera("SubScreenCam", false, new Vector3(0f, 0f, -10f), new Rect(0.25f, 0.25f, 0.5f, 0.5f), false, out unused);

            // 3. Canvases for mode / pixelRect / RectTransformUtility testing.
            _ov1 = MakeCanvas("Ov1", transform, RenderMode.ScreenSpaceOverlay);
            _ov1.scaleFactor = 1f;
            _ov1.sortingOrder = 0;

            _ov2 = MakeCanvas("Ov2", transform, RenderMode.ScreenSpaceOverlay);
            _ov2.scaleFactor = 2f;
            _ov2.sortingOrder = 5;

            _camPersp = MakeCanvas("CamPersp", transform, RenderMode.ScreenSpaceCamera);
            _camPersp.worldCamera = _perspCam;
            _camPersp.planeDistance = 11f;
            _camPersp.scaleFactor = 1f;
            _camPersp.sortingOrder = 1;

            _camOrtho = MakeCanvas("CamOrtho", transform, RenderMode.ScreenSpaceCamera);
            _camOrtho.worldCamera = _orthoCam;
            _camOrtho.planeDistance = 11f;
            _camOrtho.scaleFactor = 2f;
            _camOrtho.sortingOrder = 2;

            _camSubScreen = MakeCanvas("CamSubScreen", transform, RenderMode.ScreenSpaceCamera);
            _camSubScreen.worldCamera = _subScreenCam;
            _camSubScreen.planeDistance = 10f;
            _camSubScreen.scaleFactor = 1f;

            _camNull = MakeCanvas("CamNull", transform, RenderMode.ScreenSpaceCamera);
            _camNull.worldCamera = null;
            _camNull.scaleFactor = 1f;

            _world = MakeCanvas("WorldCanvas", transform, RenderMode.WorldSpace);
            _world.worldCamera = _perspCam;
            var worldRt = (RectTransform)_world.transform;
            worldRt.sizeDelta = new Vector2(200f, 100f);
            worldRt.position = new Vector3(0f, 0f, 1f);
            worldRt.rotation = new Quaternion(0f, 0.25881904f, 0f, 0.9659258f);
            worldRt.localScale = new Vector3(0.02f, 0.02f, 0.02f);

            _worldNested = MakeCanvas("WorldNested", _world.transform, null);
            ((RectTransform)_worldNested.transform).sizeDelta = new Vector2(80f, 40f);

            // 4. Nested Canvas hierarchy (3 levels + overrideSorting).
            _nestRoot = MakeCanvas("NestRoot", transform, RenderMode.ScreenSpaceCamera);
            _nestRoot.worldCamera = _perspCam;
            _nestRoot.scaleFactor = 2f;
            _nestRoot.referencePixelsPerUnit = 50f;
            _nestRoot.pixelPerfect = true;
            _nestRoot.sortingOrder = 10;
            _nestRoot.planeDistance = 25f;
            _nestRoot.targetDisplay = 1;
            _nestRoot.vertexColorAlwaysGammaSpace = true;
            _nestRoot.additionalShaderChannels = AdditionalCanvasShaderChannels.TexCoord1;

            _nestMid = MakeCanvas("NestMid", _nestRoot.transform, null);
            _nestMid.sortingOrder = 20;
            _nestMid.pixelPerfect = false;

            _nestLeaf = MakeCanvas("NestLeaf", _nestMid.transform, null);
            _nestLeaf.sortingOrder = 30;

            _nestOvSort = MakeCanvas("NestOvSort", _nestRoot.transform, null);
            _nestOvSort.overrideSorting = true;
            _nestOvSort.sortingOrder = 40;
            _nestOvSort.overridePixelPerfect = true;
            _nestOvSort.pixelPerfect = false;

            // 5. Canvases specifically to verify renderOrder ordering.
            _ordA = MakeCanvas("OrdA", transform, RenderMode.ScreenSpaceOverlay);
            _ordA.sortingOrder = 20;
            _ordB = MakeCanvas("OrdB", transform, RenderMode.ScreenSpaceOverlay);
            _ordB.sortingOrder = -10;
            _ordC = MakeCanvas("OrdC", transform, RenderMode.ScreenSpaceOverlay);
            _ordC.sortingOrder = 10;

            // 6. Canvas for root-canvas scaleFactor resize -> OnRectTransformDimensionsChange subtree check.
            _dimsCanvas = MakeCanvas("DimsCanvas", transform, RenderMode.ScreenSpaceOverlay);
            _dimsCanvas.scaleFactor = 1f;
            _dimsCanvas.gameObject.AddComponent<CanvasDimsWatcher>().label = "Root";

            var dEn = MakeRt(_dimsCanvas.transform, "DimsEn", Vector2.zero, Vector2.zero);
            dEn.anchorMin = Vector2.zero; dEn.anchorMax = Vector2.one;
            dEn.gameObject.AddComponent<CanvasDimsWatcher>().label = "En";

            var dDis = MakeRt(_dimsCanvas.transform, "DimsDis", Vector2.zero, Vector2.zero);
            dDis.anchorMin = Vector2.zero; dDis.anchorMax = Vector2.one;
            var wDis = dDis.gameObject.AddComponent<CanvasDimsWatcher>();
            wDis.label = "Dis";
            wDis.enabled = false;

            var dInact = MakeRt(_dimsCanvas.transform, "DimsInact", Vector2.zero, Vector2.zero);
            dInact.anchorMin = Vector2.zero; dInact.anchorMax = Vector2.one;
            dInact.gameObject.AddComponent<CanvasDimsWatcher>().label = "Inact";
            dInact.gameObject.SetActive(false);

            var dFix = MakeRt(_dimsCanvas.transform, "DimsFix", Vector2.zero, new Vector2(40f, 40f));
            dFix.gameObject.AddComponent<CanvasDimsWatcher>().label = "Fix";

            // 7. RectTransforms for RectTransformUtility tests.
            _ov1Child = MakeRt(_ov1.transform, "Ov1Child", new Vector2(10f, -5f), new Vector2(100f, 60f));
            _ov2Child = MakeRt(_ov2.transform, "Ov2Child", new Vector2(10f, -5f), new Vector2(50f, 30f));

            _ov1ZNeg = MakeRt(_ov1.transform, "Ov1ZNeg", Vector2.zero, new Vector2(100f, 60f));
            _ov1ZNeg.localPosition = new Vector3(0f, 0f, -200f);

            _ov1ZPos = MakeRt(_ov1.transform, "Ov1ZPos", Vector2.zero, new Vector2(100f, 60f));
            _ov1ZPos.localPosition = new Vector3(0f, 0f, 200f);

            _ov1RotZ = MakeRt(_ov1.transform, "Ov1RotZ", Vector2.zero, new Vector2(100f, 40f));
            _ov1RotZ.localRotation = new Quaternion(0f, 0f, 0.38268343f, 0.92387953f);

            _ov1RotY45 = MakeRt(_ov1.transform, "Ov1RotY45", Vector2.zero, new Vector2(100f, 40f));
            _ov1RotY45.localRotation = new Quaternion(0f, 0.38268343f, 0f, 0.92387953f);

            _ov1NegScale = MakeRt(_ov1.transform, "Ov1NegScale", Vector2.zero, new Vector2(100f, 60f));
            _ov1NegScale.localScale = new Vector3(-1f, 1f, 1f);

            _ov1ZeroX = MakeRt(_ov1.transform, "Ov1ZeroX", Vector2.zero, new Vector2(100f, 60f));
            _ov1ZeroX.localScale = new Vector3(0f, 1f, 1f);

            _ov1ZeroZ = MakeRt(_ov1.transform, "Ov1ZeroZ", Vector2.zero, new Vector2(100f, 60f));
            _ov1ZeroZ.localScale = new Vector3(1f, 1f, 0f);

            _ov1NegSize = MakeRt(_ov1.transform, "Ov1NegSize", Vector2.zero, new Vector2(-100f, -60f));

            _camPerspChild = MakeRt(_camPersp.transform, "CamPerspChild", new Vector2(20f, -10f), new Vector2(100f, 60f));
            _camPerspBackface = MakeRt(_camPersp.transform, "CamPerspBackface", Vector2.zero, new Vector2(100f, 60f));
            _camPerspBackface.localRotation = new Quaternion(0f, 1f, 0f, 0f);

            _camOrthoChild = MakeRt(_camOrtho.transform, "CamOrthoChild", new Vector2(10f, -5f), new Vector2(50f, 30f));

            _worldChild = MakeRt(_world.transform, "WorldChild", new Vector2(10f, -5f), new Vector2(100f, 60f));
            _worldBehind = MakeRt(_world.transform, "WorldBehind", Vector2.zero, new Vector2(100f, 60f));
            _worldBehind.position = new Vector3(0f, 0f, -20f);
        }

        void RunFrame1()
        {
            float sw = Screen.width;
            float sh = Screen.height;

            // A. Canvas modes, driven rects, pixelRect, renderingDisplaySize.
            LogCanvasProps("c_ov1", _ov1, false);
            LogCanvasProps("c_ov2", _ov2, false);
            LogCanvasProps("c_camPersp", _camPersp, true);
            LogCanvasProps("c_camOrtho", _camOrtho, true);
            LogCanvasProps("c_camNull", _camNull, false);
            LogCanvasProps("c_world", _world, false);
            LogCanvasProps("c_worldNested", _worldNested, false);

            // Screen-backed sub-viewport camera (normalized against Screen.width/height).
            Rect subPr = _camSubScreen.pixelRect;
            Vector2 subRds = _camSubScreen.renderingDisplaySize;
            Conf.Begin("c_camSubScreen");
            Conf.Add("prMatch", Conf.B(Mathf.Abs(subPr.x - sw * 0.25f) <= 1f && Mathf.Abs(subPr.y - sh * 0.25f) <= 1f &&
                                       Mathf.Abs(subPr.width - sw * 0.5f) <= 1f && Mathf.Abs(subPr.height - sh * 0.5f) <= 1f));
            Conf.Add("rdsMatch", Conf.B(Mathf.Abs(subRds.x - subPr.width) <= 1f && Mathf.Abs(subRds.y - subPr.height) <= 1f));
            Conf.End();

            // Reassigning worldCamera onto ScreenSpaceCamera-with-null-cam restores mode=1.
            int modeBeforeCam = (int)_camNull.renderMode;
            _camNull.worldCamera = _perspCam;
            int modeAfterCam = (int)_camNull.renderMode;
            _camNull.worldCamera = null;
            int modeAfterClear = (int)_camNull.renderMode;
            Conf.Begin("camnull_toggle");
            Conf.Add("before", modeBeforeCam);
            Conf.Add("after", modeAfterCam);
            Conf.Add("clear", modeAfterClear);
            Conf.End();

            // Overlay driven RectTransform checks (normalized against Screen.width/height).
            foreach (var c in new[] { _ov1, _ov2, _camNull })
            {
                var rt = (RectTransform)c.transform;
                float sf = c.scaleFactor;
                Conf.Begin("crt_ov_" + c.name);
                Conf.Add("rectMatch", Conf.B(rt.rect == new Rect(-sw / (2f * sf), -sh / (2f * sf), sw / sf, sh / sf)));
                Conf.Add("posMatch", Conf.B(rt.position == new Vector3(sw * 0.5f, sh * 0.5f, 0f)));
                Conf.Add("scale", Conf.V(rt.localScale));
                Conf.End();
            }

            // Camera-backed & WorldSpace driven RectTransform checks (exact 320x180 RenderTexture).
            foreach (var c in new[] { _camPersp, _camOrtho, _world })
            {
                var rt = (RectTransform)c.transform;
                Conf.Begin("crt_" + c.name);
                Conf.Add("rect", R(rt.rect));
                Conf.Add("pos", Conf.V(rt.position));
                Conf.Add("scale", Conf.V(rt.localScale));
                Conf.End();
            }

            // B. Nested canvas inheritance & setter forwarding.
            LogCanvasProps("c_nestRoot", _nestRoot, true);
            LogCanvasProps("c_nestMid", _nestMid, true);
            LogCanvasProps("c_nestLeaf", _nestLeaf, true);
            LogCanvasProps("c_nestOvSort", _nestOvSort, true);

            // Check which setters on a nested canvas forward to rootCanvas!
            var fRoot = MakeCanvas("FwdRoot", transform, RenderMode.ScreenSpaceCamera);
            fRoot.worldCamera = _perspCam;
            fRoot.scaleFactor = 1f;
            fRoot.referencePixelsPerUnit = 100f;
            fRoot.planeDistance = 10f;
            fRoot.targetDisplay = 0;
            fRoot.sortingOrder = 5;
            var fChild = MakeCanvas("FwdChild", fRoot.transform, null);
            fChild.scaleFactor = 3f;
            fChild.referencePixelsPerUnit = 75f;
            fChild.planeDistance = 42f;
            fChild.targetDisplay = 2;
            fChild.worldCamera = _orthoCam;
            fChild.renderMode = RenderMode.ScreenSpaceOverlay;
            Conf.Begin("nest_setter_fwd");
            Conf.Add("r_mode", (int)fRoot.renderMode);
            Conf.Add("r_cam", fRoot.worldCamera != null ? fRoot.worldCamera.name : "null");
            Conf.Add("r_sf", Conf.F(fRoot.scaleFactor));
            Conf.Add("r_rppu", Conf.F(fRoot.referencePixelsPerUnit));
            Conf.Add("r_pd", Conf.F(fRoot.planeDistance));
            Conf.Add("r_td", fRoot.targetDisplay);
            Conf.Add("c_mode", (int)fChild.renderMode);
            Conf.Add("c_sf", Conf.F(fChild.scaleFactor));
            Conf.Add("c_rppu", Conf.F(fChild.referencePixelsPerUnit));
            Conf.Add("c_pd", Conf.F(fChild.planeDistance));
            Conf.Add("c_td", fChild.targetDisplay);
            Conf.End();
            Destroy(fRoot.gameObject);

            // Disabled & inactive ancestor / nested Canvas behavior for isRootCanvas / rootCanvas / overrideSorting.
            _nestRoot.enabled = false;
            Conf.Begin("nest_root_disabled");
            Conf.Add("mid_isRoot", Conf.B(_nestMid.isRootCanvas));
            Conf.Add("mid_root", _nestMid.rootCanvas.name);
            Conf.Add("leaf_isRoot", Conf.B(_nestLeaf.isRootCanvas));
            Conf.Add("leaf_root", _nestLeaf.rootCanvas.name);
            Conf.End();
            _nestRoot.enabled = true;

            _nestMid.enabled = false;
            Conf.Begin("nest_mid_disabled");
            Conf.Add("mid_isRoot", Conf.B(_nestMid.isRootCanvas));
            Conf.Add("mid_root", _nestMid.rootCanvas.name);
            Conf.Add("leaf_isRoot", Conf.B(_nestLeaf.isRootCanvas));
            Conf.Add("leaf_root", _nestLeaf.rootCanvas.name);
            Conf.End();
            _nestMid.enabled = true;

            _nestRoot.gameObject.SetActive(false);
            Conf.Begin("nest_root_inactive");
            Conf.Add("mid_isRoot", Conf.B(_nestMid.isRootCanvas));
            Conf.Add("mid_root", _nestMid.rootCanvas.name);
            Conf.Add("leaf_isRoot", Conf.B(_nestLeaf.isRootCanvas));
            Conf.Add("leaf_root", _nestLeaf.rootCanvas.name);
            Conf.End();
            _nestRoot.gameObject.SetActive(true);

            _nestMid.gameObject.SetActive(false);
            Conf.Begin("nest_mid_inactive");
            Conf.Add("mid_isRoot", Conf.B(_nestMid.isRootCanvas));
            Conf.Add("mid_root", _nestMid.rootCanvas.name);
            Conf.Add("leaf_isRoot", Conf.B(_nestLeaf.isRootCanvas));
            Conf.Add("leaf_root", _nestLeaf.rootCanvas.name);
            Conf.End();
            _nestMid.gameObject.SetActive(true);

            // overrideSorting + sortingOrder set on an inactive nested canvas, then activated.
            var inactNest = MakeCanvas("InactNest", _nestRoot.transform, null);
            inactNest.gameObject.SetActive(false);
            inactNest.overrideSorting = true;
            inactNest.sortingOrder = 7;
            Conf.Begin("inact_nest_os_before");
            Conf.Add("isRoot", Conf.B(inactNest.isRootCanvas));
            Conf.Add("os", Conf.B(inactNest.overrideSorting));
            Conf.Add("so", inactNest.sortingOrder);
            Conf.End();
            inactNest.gameObject.SetActive(true);
            Conf.Begin("inact_nest_os_after");
            Conf.Add("isRoot", Conf.B(inactNest.isRootCanvas));
            Conf.Add("os", Conf.B(inactNest.overrideSorting));
            Conf.Add("so", inactNest.sortingOrder);
            Conf.End();
            Destroy(inactNest.gameObject);

            // targetDisplay with camera.targetDisplay = 1 vs Overlay targetDisplay = 2.
            var tdCamGo = new GameObject("TdCam");
            tdCamGo.transform.SetParent(transform, false);
            var tdCam = tdCamGo.AddComponent<Camera>();
            tdCam.targetDisplay = 1;
            var tdCamCanvas = MakeCanvas("TdCamCanvas", transform, RenderMode.ScreenSpaceCamera);
            tdCamCanvas.worldCamera = tdCam;
            tdCamCanvas.targetDisplay = 2;
            var tdCamChild = MakeCanvas("TdCamChild", tdCamCanvas.transform, null);
            var tdOvCanvas = MakeCanvas("TdOvCanvas", transform, RenderMode.ScreenSpaceOverlay);
            tdOvCanvas.targetDisplay = 2;
            var tdOvChild = MakeCanvas("TdOvChild", tdOvCanvas.transform, null);
            Conf.Begin("target_display_modes");
            Conf.Add("camC_td", tdCamCanvas.targetDisplay);
            Conf.Add("camCh_td", tdCamChild.targetDisplay);
            Conf.Add("ovC_td", tdOvCanvas.targetDisplay);
            Conf.Add("ovCh_td", tdOvChild.targetDisplay);
            Conf.End();
            Destroy(tdCamCanvas.gameObject);
            Destroy(tdOvCanvas.gameObject);
            Destroy(tdCamGo);

            // Root canvas scaleFactor resize -> OnRectTransformDimensionsChange subtree delivery.
            LoggingDims = true;
            Conf.Line("dims_resize_begin");
            _dimsCanvas.scaleFactor = 2f;
            Conf.Line("dims_resize_end");
            LoggingDims = false;

            // C. Canvas.renderOrder checks.
            Conf.Begin("render_order_rel");
            Conf.Add("b_lt_c", Conf.B(_ordB.renderOrder < _ordC.renderOrder));
            Conf.Add("c_lt_a", Conf.B(_ordC.renderOrder < _ordA.renderOrder));
            Conf.Add("ov1_lt_ov2", Conf.B(_ov1.renderOrder < _ov2.renderOrder));
            Conf.End();

            // D. CanvasGroup tests.
            TestCanvasGroups();

            // E. RectTransformUtility tests.
            TestRectTransformUtility(new Vector2(sw * 0.5f, sh * 0.5f));

            // F. FlipLayoutOnAxis & FlipLayoutAxes.
            TestFlipLayout();
        }

        void TestCanvasGroups()
        {
            var pGo = new GameObject("CG_Parent", typeof(RectTransform));
            pGo.transform.SetParent(_ov1.transform, false);
            var cgP = pGo.AddComponent<CanvasGroup>();
            var crP = pGo.AddComponent<CanvasRenderer>();
            var wP = pGo.AddComponent<CanvasGroupWatcher>();
            wP.label = "P";

            Conf.Begin("cg_default");
            Conf.Add("a", Conf.F(cgP.alpha));
            Conf.Add("int", Conf.B(cgP.interactable));
            Conf.Add("blk", Conf.B(cgP.blocksRaycasts));
            Conf.Add("ign", Conf.B(cgP.ignoreParentGroups));
            Conf.Add("en", Conf.B(cgP.enabled));
            Conf.Add("ray", Conf.B(cgP.IsRaycastLocationValid(Vector2.zero, null)));
            Conf.End();

            cgP.alpha = -0.5f;
            float aNeg = cgP.alpha;
            cgP.alpha = 1.5f;
            float aOver = cgP.alpha;
            cgP.alpha = 0.5f;
            float aHalf = cgP.alpha;
            Conf.Begin("cg_clamp");
            Conf.Add("neg", Conf.F(aNeg));
            Conf.Add("over", Conf.F(aOver));
            Conf.Add("half", Conf.F(aHalf));
            Conf.End();

            var cGo = new GameObject("CG_Child", typeof(RectTransform));
            cGo.transform.SetParent(pGo.transform, false);
            var cgC = cGo.AddComponent<CanvasGroup>();
            var crC = cGo.AddComponent<CanvasRenderer>();
            var wC = cGo.AddComponent<CanvasGroupWatcher>();
            wC.label = "C";

            var gGo = new GameObject("CG_Grand", typeof(RectTransform));
            gGo.transform.SetParent(cGo.transform, false);
            var crG = gGo.AddComponent<CanvasRenderer>();
            var wG = gGo.AddComponent<CanvasGroupWatcher>();
            wG.label = "G";

            var dGo = new GameObject("CG_DisWatch", typeof(RectTransform));
            dGo.transform.SetParent(pGo.transform, false);
            var wD = dGo.AddComponent<CanvasGroupWatcher>();
            wD.label = "D";
            wD.enabled = false;

            cgP.alpha = 0.5f;
            cgC.alpha = 0.4f;
            Conf.Begin("cg_inh_basic");
            Conf.Add("p", Conf.F(crP.GetInheritedAlpha()));
            Conf.Add("c", Conf.F(crC.GetInheritedAlpha()));
            Conf.Add("g", Conf.F(crG.GetInheritedAlpha()));
            Conf.End();

            cgC.ignoreParentGroups = true;
            Conf.Begin("cg_inh_ignore");
            Conf.Add("p", Conf.F(crP.GetInheritedAlpha()));
            Conf.Add("c", Conf.F(crC.GetInheritedAlpha()));
            Conf.Add("g", Conf.F(crG.GetInheritedAlpha()));
            Conf.End();

            cgC.enabled = false;
            Conf.Begin("cg_inh_c_disabled");
            Conf.Add("p", Conf.F(crP.GetInheritedAlpha()));
            Conf.Add("c", Conf.F(crC.GetInheritedAlpha()));
            Conf.Add("g", Conf.F(crG.GetInheritedAlpha()));
            Conf.Add("ray_c_dis", Conf.B(cgC.IsRaycastLocationValid(Vector2.zero, null)));
            Conf.End();

            cgC.enabled = true;
            cgC.blocksRaycasts = false;
            Conf.Begin("cg_ray_off");
            Conf.Add("ray", Conf.B(cgC.IsRaycastLocationValid(Vector2.zero, null)));
            Conf.End();
            cgC.blocksRaycasts = true;
            cgC.ignoreParentGroups = false;

            // OnCanvasGroupChanged notifications (active + disabled children).
            LoggingGroups = true;
            Conf.Line("cg_step alpha_same");
            cgP.alpha = 0.5f;
            Conf.Line("cg_step alpha_change");
            cgP.alpha = 0.75f;
            Conf.Line("cg_step alpha_overshoot1");
            cgP.alpha = 1.5f;
            Conf.Line("cg_step alpha_overshoot2");
            cgP.alpha = 1.5f;
            Conf.Line("cg_step interactable");
            cgP.interactable = false;
            Conf.Line("cg_step blocks");
            cgP.blocksRaycasts = false;
            Conf.Line("cg_step ignore");
            cgP.ignoreParentGroups = true;
            Conf.Line("cg_step disable");
            cgP.enabled = false;
            Conf.Line("cg_step while_disabled");
            cgP.alpha = 0.25f;
            Conf.Line("cg_step enable");
            cgP.enabled = true;
            LoggingGroups = false;
        }

        void TestRectTransformUtility(Vector2 ctr)
        {
            var pad = new Vector4(10f, 5f, 15f, 10f);
            var ctr3 = new Vector3(ctr.x, ctr.y, 0f);

            // Overlay sf=1 (center = ctr; _ov1Child at +10,-5 size 100x60 -> x:[-40,+60], y:[-35,+25] from ctr).
            LogRtu("ov1_in", _ov1Child, ctr + new Vector2(10f, -5f), null, pad, ctr3);
            LogRtu("ov1_pad_cut", _ov1Child, ctr + new Vector2(-35f, -5f), null, pad, ctr3);
            LogRtu("ov1_out", _ov1Child, ctr + new Vector2(-110f, -40f), null, pad, ctr3);
            LogRtu("ov1_edge_min", _ov1Child, ctr + new Vector2(-40f, -35f), null, Vector4.zero, ctr3);
            LogRtu("ov1_edge_max", _ov1Child, ctr + new Vector2(60f, 25f), null, Vector4.zero, ctr3);
            LogRtu("ov1_zneg", _ov1ZNeg, ctr, null, Vector4.zero, ctr3);
            LogRtu("ov1_zpos", _ov1ZPos, ctr, null, Vector4.zero, ctr3);
            LogRtu("ov1_rotz_in", _ov1RotZ, ctr + new Vector2(25f, 15f), null, Vector4.zero, ctr3);
            LogRtu("ov1_rotz_out", _ov1RotZ, ctr + new Vector2(40f, 0f), null, Vector4.zero, ctr3);
            LogRtu("ov1_roty45_in", _ov1RotY45, ctr + new Vector2(20f, 10f), null, Vector4.zero, ctr3);
            LogRtu("ov1_roty45_out", _ov1RotY45, ctr + new Vector2(45f, 10f), null, Vector4.zero, ctr3);
            LogRtu("ov1_negscale", _ov1NegScale, ctr + new Vector2(15f, 5f), null, pad, ctr3);
            LogRtu("ov1_zerox", _ov1ZeroX, ctr, null, Vector4.zero, ctr3);
            LogRtu("ov1_zeroz", _ov1ZeroZ, ctr, null, Vector4.zero, ctr3);
            LogRtu("ov1_negsize", _ov1NegSize, ctr, null, Vector4.zero, ctr3);

            // Overlay sf=2 (_ov2Child at +10,-5 size 50x30 -> screen x:[-30,+70], y:[-40,+20] from ctr).
            LogRtu("ov2_in", _ov2Child, ctr + new Vector2(20f, -10f), null, pad, ctr3);
            LogRtu("ov2_pad_cut", _ov2Child, ctr + new Vector2(-20f, -10f), null, pad, ctr3);
            LogRtu("ov2_out", _ov2Child, ctr + new Vector2(-40f, -10f), null, pad, ctr3);

            // ScreenSpaceCamera Perspective (320x180 RT, planeDistance=11 -> z=1; sample off-center so all coords non-zero).
            LogRtu("persp_in", _camPerspChild, new Vector2(190f, 70f), _perspCam, pad, Vector3.zero);
            LogRtu("persp_pad_cut", _camPerspChild, new Vector2(135f, 70f), _perspCam, pad, Vector3.zero);
            LogRtu("persp_out", _camPerspChild, new Vector2(20f, 20f), _perspCam, pad, Vector3.zero);
            LogRtu("persp_backface", _camPerspBackface, new Vector2(170f, 80f), _perspCam, Vector4.zero, Vector3.zero);

            // ScreenSpaceCamera Ortho (320x180 RT, sf=2, planeDistance=11 -> z=1).
            LogRtu("ortho_in", _camOrthoChild, new Vector2(190f, 70f), _orthoCam, pad, Vector3.zero);
            LogRtu("ortho_out", _camOrthoChild, new Vector2(20f, 20f), _orthoCam, pad, Vector3.zero);

            // WorldSpace (320x180 RT on _perspCam, rotated 30 deg Y at z=1).
            Vector2 wCenterSp = RectTransformUtility.WorldToScreenPoint(_perspCam, _worldChild.position);
            LogRtu("world_in", _worldChild, wCenterSp + new Vector2(5f, -3f), _perspCam, pad, Vector3.zero);
            LogRtu("world_out", _worldChild, new Vector2(80f, 40f), _perspCam, pad, Vector3.zero);
            LogRtu("world_behind", _worldBehind, new Vector2(160f, 90f), _perspCam, Vector4.zero, Vector3.zero);

            // WorldToScreenPoint.
            Conf.Begin("w2sp");
            Conf.Add("ov1", Conf.V(RectTransformUtility.WorldToScreenPoint(null, _ov1Child.position) - ctr));
            Conf.Add("persp", Conf.V(RectTransformUtility.WorldToScreenPoint(_perspCam, _camPerspChild.position)));
            Conf.Add("ortho", Conf.V(RectTransformUtility.WorldToScreenPoint(_orthoCam, _camOrthoChild.position)));
            Conf.Add("world", Conf.V(wCenterSp));
            Conf.End();
        }

        void TestFlipLayout()
        {
            foreach (bool keep in new[] { false, true })
            {
                foreach (bool rec in new[] { false, true })
                {
                    var p = MakeRt(_ov1.transform, "FlipP", Vector2.zero, new Vector2(200f, 100f));
                    p.anchorMin = new Vector2(0.1f, 0.2f);
                    p.anchorMax = new Vector2(0.4f, 0.7f);
                    p.pivot = new Vector2(0.25f, 0.8f);
                    p.anchoredPosition = new Vector2(15f, -10f);

                    var ch = MakeRt(p, "FlipC", Vector2.zero, new Vector2(40f, 20f));
                    ch.anchorMin = new Vector2(0.2f, 0.1f);
                    ch.anchorMax = new Vector2(0.5f, 0.6f);
                    ch.pivot = new Vector2(0.3f, 0.7f);
                    ch.anchoredPosition = new Vector2(8f, -6f);

                    RectTransformUtility.FlipLayoutOnAxis(p, 0, keep, rec);
                    string k = (keep ? "k1" : "k0") + "_" + (rec ? "r1" : "r0");
                    LogFlip("flip0_" + k + "_p", p);
                    LogFlip("flip0_" + k + "_c", ch);

                    RectTransformUtility.FlipLayoutAxes(p, keep, rec);
                    LogFlip("flipBoth_" + k + "_p", p);
                    LogFlip("flipBoth_" + k + "_c", ch);
                }
            }
        }

        static void LogFlip(string tag, RectTransform rt)
        {
            Conf.Begin(tag);
            Conf.Add("amin", Conf.V(rt.anchorMin));
            Conf.Add("amax", Conf.V(rt.anchorMax));
            Conf.Add("piv", Conf.V(rt.pivot));
            Conf.Add("ap", Conf.V(rt.anchoredPosition));
            Conf.Add("sd", Conf.V(rt.sizeDelta));
            Conf.End();
        }
    }
}
