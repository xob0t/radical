// Thorough RectTransform geometry, setter, hierarchy propagation, and helper conformance probe:
// - defaults, point/H-stretch/V-stretch/full-stretch/partial-stretch/inverted anchors, negative sizeDelta;
// - pivot, anchoredPosition, anchoredPosition3D, offsetMin, offsetMax, localPosition interactions (including
//   non-RectTransform / null parents);
// - 3+ nested levels parent resize propagation;
// - SetInsetAndSizeFromParentEdge (all 4 edges, default & non-default pivot), SetSizeWithCurrentAnchors,
//   GetLocalCorners, GetWorldCorners (rotated, non-uniform scale, negative scale, Z offset, nested parent),
//   ForceUpdateRectTransforms.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("rect-transform-geometry")]
    public class RectTransformGeometryProbe : Probe
    {
        static string R(Rect r)
        {
            return Conf.F(r.x) + "," + Conf.F(r.y) + "," + Conf.F(r.width) + "," + Conf.F(r.height);
        }

        static RectTransform MakeRt(Transform parent, string name)
        {
            var go = new GameObject(name, typeof(RectTransform));
            var rt = (RectTransform)go.transform;
            if (parent != null) rt.SetParent(parent, false);
            return rt;
        }

        static void LogRt(string tag, RectTransform rt)
        {
            Conf.Begin(tag);
            Conf.Add("amin", Conf.V(rt.anchorMin));
            Conf.Add("amax", Conf.V(rt.anchorMax));
            Conf.Add("piv", Conf.V(rt.pivot));
            Conf.Add("sd", Conf.V(rt.sizeDelta));
            Conf.Add("ap", Conf.V(rt.anchoredPosition));
            Conf.Add("ap3", Conf.V(rt.anchoredPosition3D));
            Conf.Add("omin", Conf.V(rt.offsetMin));
            Conf.Add("omax", Conf.V(rt.offsetMax));
            Conf.Add("rect", R(rt.rect));
            Conf.Add("lp", Conf.V(rt.localPosition));
            Conf.End();
        }

        static void LogCorners(string tag, RectTransform rt)
        {
            var local = new Vector3[4];
            var world = new Vector3[4];
            rt.GetLocalCorners(local);
            rt.GetWorldCorners(world);
            Conf.Begin(tag + "_local");
            for (int i = 0; i < 4; i++) Conf.Add("c" + i, Conf.V(local[i]));
            Conf.End();
            Conf.Begin(tag + "_world");
            for (int i = 0; i < 4; i++) Conf.Add("c" + i, Conf.V(world[i]));
            Conf.End();
        }

        protected override void Step()
        {
            // 1. Defaults (unparented and under plain Transform).
            var unparented = MakeRt(null, "Unparented");
            LogRt("default_null", unparented);
            unparented.anchoredPosition3D = new Vector3(12f, -34f, 56f);
            unparented.pivot = new Vector2(0.25f, 0.75f);
            unparented.sizeDelta = new Vector2(80f, 40f);
            LogRt("null_edited", unparented);
            unparented.localPosition = new Vector3(100f, -50f, 25f);
            LogRt("null_lp", unparented);

            var plainParent = new GameObject("PlainParent").transform;
            plainParent.SetParent(transform, false);
            plainParent.localPosition = new Vector3(10f, 20f, 30f);
            var underPlain = MakeRt(plainParent, "UnderPlain");
            underPlain.anchorMin = new Vector2(0f, 0f);
            underPlain.anchorMax = new Vector2(1f, 1f);
            underPlain.sizeDelta = new Vector2(60f, 30f);
            underPlain.anchoredPosition = new Vector2(5f, -7f);
            LogRt("under_plain", underPlain);
            Destroy(unparented.gameObject);

            // 2. Anchor configurations under center-pivot and asymmetric-pivot parents.
            var parentCenter = MakeRt(transform, "ParentCenter");
            parentCenter.sizeDelta = new Vector2(400f, 200f);
            parentCenter.pivot = new Vector2(0.5f, 0.5f);
            parentCenter.anchoredPosition = Vector2.zero;

            var parentAsym = MakeRt(transform, "ParentAsym");
            parentAsym.sizeDelta = new Vector2(400f, 200f);
            parentAsym.pivot = new Vector2(0.25f, 0.75f);
            parentAsym.anchoredPosition = Vector2.zero;

            TestAnchorCase("pt_mid", parentCenter, new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(80f, 40f), new Vector2(10f, -20f));
            TestAnchorCase("pt_bl", parentCenter, new Vector2(0f, 0f), new Vector2(0f, 0f), new Vector2(0f, 0f), new Vector2(80f, 40f), new Vector2(15f, 25f));
            TestAnchorCase("pt_tr", parentCenter, new Vector2(1f, 1f), new Vector2(1f, 1f), new Vector2(1f, 1f), new Vector2(80f, 40f), new Vector2(-15f, -25f));
            TestAnchorCase("pt_asym", parentAsym, new Vector2(0.2f, 0.8f), new Vector2(0.2f, 0.8f), new Vector2(0.25f, 0.75f), new Vector2(60f, 30f), new Vector2(12f, -8f));
            TestAnchorCase("h_stretch", parentCenter, new Vector2(0f, 0.5f), new Vector2(1f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(-40f, 50f), new Vector2(10f, -15f));
            TestAnchorCase("v_stretch", parentCenter, new Vector2(0.5f, 0f), new Vector2(0.5f, 1f), new Vector2(0.25f, 0.75f), new Vector2(70f, -30f), new Vector2(-5f, 8f));
            TestAnchorCase("full_stretch", parentCenter, new Vector2(0f, 0f), new Vector2(1f, 1f), new Vector2(0.5f, 0.5f), new Vector2(-50f, -20f), new Vector2(5f, -4f));
            TestAnchorCase("part_stretch", parentAsym, new Vector2(0.25f, 0.1f), new Vector2(0.75f, 0.9f), new Vector2(0.3f, 0.6f), new Vector2(20f, -10f), new Vector2(-6f, 9f));
            TestAnchorCase("inv_anchors", parentCenter, new Vector2(0.8f, 0.7f), new Vector2(0.2f, 0.3f), new Vector2(0.5f, 0.5f), new Vector2(40f, 20f), new Vector2(3f, -4f));
            TestAnchorCase("neg_size", parentCenter, new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(0.25f, 0.75f), new Vector2(-50f, -30f), new Vector2(0f, 0f));

            // 3. Pivot, localPosition, anchoredPosition3D, offsetMin/offsetMax interactions.
            var pInt = MakeRt(parentCenter, "Interact");
            pInt.anchorMin = new Vector2(0.25f, 0.25f);
            pInt.anchorMax = new Vector2(0.75f, 0.75f);
            pInt.pivot = new Vector2(0.5f, 0.5f);
            pInt.sizeDelta = new Vector2(20f, -10f);
            pInt.anchoredPosition3D = new Vector3(12f, -18f, 33f);
            LogRt("int_init", pInt);

            pInt.pivot = new Vector2(0f, 1f);
            LogRt("int_piv01", pInt);

            pInt.pivot = new Vector2(-0.5f, 1.5f);
            LogRt("int_piv_oob", pInt);

            pInt.localPosition = new Vector3(45f, -35f, -12f);
            LogRt("int_lp", pInt);

            pInt.anchorMin = new Vector2(0f, 0f);
            pInt.anchorMax = new Vector2(1f, 1f);
            LogRt("int_reanchor", pInt);

            pInt.pivot = new Vector2(0.25f, 0.75f);
            pInt.offsetMin = new Vector2(10f, 20f);
            pInt.offsetMax = new Vector2(-30f, -40f);
            LogRt("int_offsets", pInt);

            // 4. 3+ nested levels parent resize propagation.
            var l0 = MakeRt(transform, "L0");
            l0.sizeDelta = new Vector2(400f, 200f);
            l0.pivot = new Vector2(0.5f, 0.5f);

            var l1 = MakeRt(l0, "L1");
            l1.anchorMin = Vector2.zero;
            l1.anchorMax = Vector2.one;
            l1.pivot = new Vector2(0.5f, 0.5f);
            l1.offsetMin = new Vector2(20f, 10f);
            l1.offsetMax = new Vector2(-30f, -15f);

            var l2 = MakeRt(l1, "L2");
            l2.anchorMin = new Vector2(0.1f, 0.5f);
            l2.anchorMax = new Vector2(0.9f, 0.5f);
            l2.pivot = new Vector2(0.25f, 0.75f);
            l2.sizeDelta = new Vector2(0f, 60f);
            l2.anchoredPosition = new Vector2(4f, -6f);

            var l3a = MakeRt(l2, "L3a");
            l3a.anchorMin = Vector2.zero;
            l3a.anchorMax = Vector2.one;
            l3a.pivot = new Vector2(0f, 1f);
            l3a.sizeDelta = new Vector2(-10f, -8f);
            l3a.anchoredPosition = new Vector2(5f, -4f);

            var l3b = MakeRt(l2, "L3b_inv");
            l3b.anchorMin = new Vector2(0.75f, 0.8f);
            l3b.anchorMax = new Vector2(0.25f, 0.2f);
            l3b.pivot = new Vector2(0.5f, 0.5f);
            l3b.sizeDelta = new Vector2(10f, 10f);
            l3b.anchoredPosition = Vector2.zero;

            var l3c = MakeRt(l2, "L3c_pt");
            l3c.anchorMin = new Vector2(1f, 0f);
            l3c.anchorMax = new Vector2(1f, 0f);
            l3c.pivot = new Vector2(1f, 0f);
            l3c.sizeDelta = new Vector2(25f, 15f);
            l3c.anchoredPosition = new Vector2(-2f, 3f);

            LogRt("nest0_l1", l1);
            LogRt("nest0_l2", l2);
            LogRt("nest0_l3a", l3a);
            LogRt("nest0_l3b", l3b);
            LogRt("nest0_l3c", l3c);

            l0.sizeDelta = new Vector2(640f, 360f);
            LogRt("nest1_l1", l1);
            LogRt("nest1_l2", l2);
            LogRt("nest1_l3a", l3a);
            LogRt("nest1_l3b", l3b);
            LogRt("nest1_l3c", l3c);

            l0.sizeDelta = new Vector2(100f, 50f);
            l0.ForceUpdateRectTransforms();
            LogRt("nest2_l1", l1);
            LogRt("nest2_l2", l2);
            LogRt("nest2_l3a", l3a);
            LogRt("nest2_l3b", l3b);
            LogRt("nest2_l3c", l3c);

            // 5. SetInsetAndSizeFromParentEdge (all 4 edges, default & non-default pivot).
            foreach (var piv in new[] { new Vector2(0.5f, 0.5f), new Vector2(0.2f, 0.8f) })
            {
                string ps = piv.x == 0.5f ? "p5" : "p28";
                foreach (var edge in new[] { RectTransform.Edge.Left, RectTransform.Edge.Right, RectTransform.Edge.Top, RectTransform.Edge.Bottom })
                {
                    var eRt = MakeRt(parentCenter, "Edge_" + ps + "_" + edge);
                    eRt.pivot = piv;
                    eRt.SetInsetAndSizeFromParentEdge(edge, 15f, 60f);
                    LogRt("inset_" + ps + "_" + edge, eRt);
                }
            }

            // 6. SetSizeWithCurrentAnchors (point, partial stretch, full stretch, inverted, non-0.5 pivot).
            TestSetSize("ss_pt", parentCenter, new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), 120f, 75f);
            TestSetSize("ss_part", parentCenter, new Vector2(0.25f, 0.1f), new Vector2(0.75f, 0.9f), new Vector2(0.2f, 0.8f), 120f, 75f);
            TestSetSize("ss_full", parentCenter, Vector2.zero, Vector2.one, new Vector2(0f, 1f), 250f, 125f);
            TestSetSize("ss_inv", parentCenter, new Vector2(0.8f, 0.7f), new Vector2(0.2f, 0.3f), new Vector2(0.5f, 0.5f), 100f, 50f);

            // 7. GetLocalCorners & GetWorldCorners (identity, rot+non-uniform scale, negative scale, nested).
            var cBase = MakeRt(transform, "CornerParent");
            cBase.sizeDelta = new Vector2(200f, 100f);
            cBase.localPosition = new Vector3(10f, 20f, 5f);
            cBase.localRotation = Quaternion.Euler(0f, 0f, 90f);
            cBase.localScale = new Vector3(2f, 0.5f, 1f);

            var cIdent = MakeRt(transform, "CornerIdent");
            cIdent.sizeDelta = new Vector2(100f, 50f);
            cIdent.pivot = new Vector2(0.25f, 0.75f);
            cIdent.localPosition = new Vector3(5f, -10f, 2f);
            LogCorners("c_ident", cIdent);

            var cRotScale = MakeRt(transform, "CornerRotScale");
            cRotScale.sizeDelta = new Vector2(80f, 40f);
            cRotScale.pivot = new Vector2(0.25f, 0.75f);
            cRotScale.localPosition = new Vector3(15f, -25f, 7f);
            cRotScale.localRotation = Quaternion.Euler(0f, 45f, 30f);
            cRotScale.localScale = new Vector3(2f, 0.5f, 1.5f);
            LogCorners("c_rotscale", cRotScale);

            var cNeg = MakeRt(transform, "CornerNeg");
            cNeg.sizeDelta = new Vector2(60f, 30f);
            cNeg.pivot = new Vector2(0.5f, 0.5f);
            cNeg.localPosition = new Vector3(-10f, 12f, 3f);
            cNeg.localScale = new Vector3(-1.5f, 2f, -1f);
            LogCorners("c_neg", cNeg);

            var cNested = MakeRt(cBase, "CornerNested");
            cNested.anchorMin = new Vector2(0.5f, 0.5f);
            cNested.anchorMax = new Vector2(0.5f, 0.5f);
            cNested.pivot = new Vector2(0f, 0f);
            cNested.sizeDelta = new Vector2(40f, 20f);
            cNested.anchoredPosition3D = new Vector3(5f, -5f, 10f);
            cNested.localScale = new Vector3(-1f, -2f, 1f);
            LogCorners("c_nested", cNested);

            Finish();
        }

        void TestAnchorCase(string tag, RectTransform parent, Vector2 amin, Vector2 amax, Vector2 piv, Vector2 sd, Vector2 ap)
        {
            var rt = MakeRt(parent, tag);
            rt.anchorMin = amin;
            rt.anchorMax = amax;
            rt.pivot = piv;
            rt.sizeDelta = sd;
            rt.anchoredPosition = ap;
            LogRt(tag, rt);
        }

        void TestSetSize(string tag, RectTransform parent, Vector2 amin, Vector2 amax, Vector2 piv, float w, float h)
        {
            var rt = MakeRt(parent, tag);
            rt.anchorMin = amin;
            rt.anchorMax = amax;
            rt.pivot = piv;
            rt.anchoredPosition = new Vector2(10f, -5f);
            rt.SetSizeWithCurrentAnchors(RectTransform.Axis.Horizontal, w);
            rt.SetSizeWithCurrentAnchors(RectTransform.Axis.Vertical, h);
            LogRt(tag, rt);
        }
    }
}
