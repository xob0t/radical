using System.Collections;
using System.Collections.Generic;
using System.Text;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("core-hierarchy-messages")]
    public class CoreHierarchyMessagesProbe : Probe
    {
        public static bool Logging;

        static string NameOf(Transform t) { return t != null ? t.name : "null"; }
        static string NameOf(Component c) { return c != null ? c.gameObject.name : "null"; }

        static string LabelsOf(CoreLifecycleNode[] arr)
        {
            if (arr == null || arr.Length == 0) return "-";
            var sb = new StringBuilder();
            for (int i = 0; i < arr.Length; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(arr[i] != null ? arr[i].label : "null");
            }
            return sb.ToString();
        }

        static string LabelsOf(List<CoreLifecycleNode> list)
        {
            if (list == null || list.Count == 0) return "-";
            var sb = new StringBuilder();
            for (int i = 0; i < list.Count; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(list[i] != null ? list[i].label : "null");
            }
            return sb.ToString();
        }

        static string MarkerLabelsOf(ICoreMarker[] arr)
        {
            if (arr == null || arr.Length == 0) return "-";
            var sb = new StringBuilder();
            for (int i = 0; i < arr.Length; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(arr[i] != null ? arr[i].MarkerLabel : "null");
            }
            return sb.ToString();
        }

        static string MarkerLabelsOf(List<ICoreMarker> list)
        {
            if (list == null || list.Count == 0) return "-";
            var sb = new StringBuilder();
            for (int i = 0; i < list.Count; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(list[i] != null ? list[i].MarkerLabel : "null");
            }
            return sb.ToString();
        }

        static void LogPose(string tag, Transform t)
        {
            Conf.Begin(tag);
            Conf.Add("lp", Conf.V(t.localPosition));
            Conf.Add("lr", Conf.Q(t.localRotation));
            Conf.Add("ls", Conf.V(t.localScale));
            Conf.Add("wp", Conf.V(t.position));
            Conf.Add("wr", Conf.Q(t.rotation));
            Conf.Add("ws", Conf.V(t.lossyScale));
            Conf.End();
        }

        static void LogSiblings(string tag, Transform p)
        {
            var sb = new StringBuilder();
            for (int i = 0; i < p.childCount; i++)
            {
                Transform c = p.GetChild(i);
                if (i > 0) sb.Append(',');
                sb.Append(c.name).Append(':').Append(c.GetSiblingIndex());
            }
            Conf.Begin(tag);
            Conf.Add("n", p.childCount);
            Conf.Add("kids", sb.Length > 0 ? sb.ToString() : "-");
            Conf.End();
        }

        static CoreLifecycleNode AddNode(GameObject go, string label)
        {
            var n = go.AddComponent<CoreLifecycleNode>();
            n.label = label;
            return n;
        }

        public override int Frames { get { return 12; } }

        protected override void Step()
        {
            if (Frame == 0)
            {
                Logging = false;
                TestTransformHierarchy();
                TestTransformFindAndDetachAndIsChildOf();
                TestTransformMotionAndLookAt();
                TestTransformHasChanged();
                TestActiveLifecycleAndComponents();
                TestInstantiateTagAndDdol();
                TestMessages();
                StartCoroutineTests();
            }
            if (Frame == 8) Finish();
        }

        void TestTransformHierarchy()
        {
            var root = new GameObject("TH_Root").transform;
            root.SetParent(transform, false);

            var pA = new GameObject("PA").transform;
            pA.SetParent(root, false);
            pA.localPosition = new Vector3(1f, 2f, 3f);
            pA.localRotation = Quaternion.Euler(15f, 30f, 45f);
            pA.localScale = new Vector3(2f, 3f, 4f);

            var pNeg = new GameObject("PNeg").transform;
            pNeg.SetParent(root, false);
            pNeg.localPosition = new Vector3(-2f, 1f, 0.5f);
            pNeg.localRotation = Quaternion.Euler(0f, 30f, 0f);
            pNeg.localScale = new Vector3(-2f, 3f, -1f);

            var child = new GameObject("Child").transform;
            child.SetParent(root, false);
            child.localPosition = new Vector3(1f, -0.5f, 2f);
            child.localRotation = Quaternion.Euler(10f, 45f, -20f);
            child.localScale = new Vector3(1f, 2f, 3f);

            LogPose("sp-init", child);
            child.SetParent(pA, true);
            LogPose("sp-pA-stay", child);
            child.SetParent(pA, false);
            LogPose("sp-pA-same", child);
            child.SetParent(pNeg, true);
            LogPose("sp-pNeg-stay", child);
            child.SetParent(null, true);
            LogPose("sp-null-stay", child);
            child.SetParent(pA, false);
            LogPose("sp-pA-nostay", child);
            child.SetParent(null, false);
            LogPose("sp-null-nostay", child);
            DestroyImmediate(child.gameObject);

            // Active <-> inactive SetParent transitions
            var pOff = new GameObject("POff");
            pOff.transform.SetParent(root, false);
            pOff.SetActive(false);

            var mover = new GameObject("Mover");
            mover.transform.SetParent(root, false);
            AddNode(mover, "M");
            Logging = true;
            Conf.Line("sp-to-off");
            mover.transform.SetParent(pOff.transform, false);
            Conf.Line("sp-off-state self=" + Conf.B(mover.activeSelf) + " hier=" + Conf.B(mover.activeInHierarchy));
            Conf.Line("sp-to-on");
            mover.transform.SetParent(root, false);
            Conf.Line("sp-on-state self=" + Conf.B(mover.activeSelf) + " hier=" + Conf.B(mover.activeInHierarchy));
            Logging = false;

            // Cycle prevention: self and descendant
            var cycSub = new GameObject("CycSub").transform;
            cycSub.SetParent(mover.transform, false);
            mover.transform.SetParent(mover.transform, false);
            Conf.Line("sp-cycle-self parent=" + NameOf(mover.transform.parent));
            mover.transform.SetParent(cycSub, false);
            Conf.Line("sp-cycle-desc parent=" + NameOf(mover.transform.parent));

            // Sibling index operations
            var sibRoot = new GameObject("SibRoot").transform;
            sibRoot.SetParent(root, false);
            var sA = new GameObject("A").transform; sA.SetParent(sibRoot, false);
            var sB = new GameObject("B").transform; sB.SetParent(sibRoot, false);
            var sC = new GameObject("C").transform; sC.SetParent(sibRoot, false);
            var sD = new GameObject("D").transform; sD.SetParent(sibRoot, false);
            LogSiblings("sib-init", sibRoot);
            sC.SetSiblingIndex(0);
            LogSiblings("sib-C0", sibRoot);
            sC.SetSiblingIndex(0);
            LogSiblings("sib-C0-same", sibRoot);
            sA.SetSiblingIndex(-1);
            LogSiblings("sib-A-neg1", sibRoot);
            sB.SetSiblingIndex(-5);
            LogSiblings("sib-B-neg5", sibRoot);
            sC.SetSiblingIndex(99);
            LogSiblings("sib-C-99", sibRoot);
            sD.SetAsFirstSibling();
            LogSiblings("sib-D-first", sibRoot);
            sD.SetAsLastSibling();
            LogSiblings("sib-D-last", sibRoot);

            DestroyImmediate(root.gameObject);
        }

        void TestTransformFindAndDetachAndIsChildOf()
        {
            var root = new GameObject("TF_Root").transform;
            root.SetParent(transform, false);

            var a = new GameObject("A").transform; a.SetParent(root, false);
            var b = new GameObject("B").transform; b.SetParent(a, false);
            var c = new GameObject("C").transform; c.SetParent(b, false);

            var inact = new GameObject("Inactive");
            inact.transform.SetParent(root, false);
            var subInact = new GameObject("Sub");
            subInact.transform.SetParent(inact.transform, false);
            inact.SetActive(false);

            // Duplicate names: first Dup is inactive without OnlyInSecond; second Dup is active with OnlyInSecond
            var dup1 = new GameObject("Dup");
            dup1.transform.SetParent(root, false);
            AddNode(dup1, "dup1");
            dup1.SetActive(false);

            var dup2 = new GameObject("Dup");
            dup2.transform.SetParent(root, false);
            AddNode(dup2, "dup2");
            var onlyIn2 = new GameObject("OnlyInSecond");
            onlyIn2.transform.SetParent(dup2.transform, false);
            AddNode(onlyIn2, "only2");

            string[] queries = {
                "A", "A/B", "A/B/C", "Inactive", "Inactive/Sub",
                "/A", "/A/B", "/Probes", "A//B", "A/", "/", "", "Nope",
                "Dup", "Dup/OnlyInSecond"
            };
            foreach (string q in queries)
            {
                Transform hit = root.Find(q);
                string desc = "null";
                if (hit != null)
                {
                    var node = hit.GetComponent<CoreLifecycleNode>();
                    desc = hit.name + (node != null ? "(" + node.label + ")" : "");
                }
                Conf.Line("tfind q='" + q + "' hit=" + desc);
            }
            Transform hitFromInact = inact.transform.Find("Sub");
            Conf.Line("tfind-from-inact hit=" + NameOf(hitFromInact));

            // IsChildOf
            var other = new GameObject("Other").transform;
            other.SetParent(transform, false);
            Conf.Begin("ischild");
            Conf.Add("self", Conf.B(a.IsChildOf(a)));
            Conf.Add("child", Conf.B(b.IsChildOf(a)));
            Conf.Add("grand", Conf.B(c.IsChildOf(a)));
            Conf.Add("parent", Conf.B(a.IsChildOf(b)));
            Conf.Add("unrel", Conf.B(b.IsChildOf(other)));
            Conf.End();

            // DetachChildren preserves world pose
            var dp = new GameObject("DetParent").transform;
            dp.SetParent(root, false);
            dp.localPosition = new Vector3(3f, -1f, 2f);
            dp.localRotation = Quaternion.Euler(0f, 90f, 0f);
            dp.localScale = new Vector3(2f, 2f, 2f);
            var dc1 = new GameObject("DC1").transform;
            dc1.SetParent(dp, false);
            dc1.localPosition = new Vector3(1f, 0f, 0f);
            var dc2 = new GameObject("DC2").transform;
            dc2.SetParent(dp, false);
            dc2.localPosition = new Vector3(0f, 2f, 0f);
            Vector3 dc1Pre = dc1.position;
            Quaternion dc1RotPre = dc1.rotation;
            dp.DetachChildren();
            Conf.Begin("detach");
            Conf.Add("count", dp.childCount);
            Conf.Add("p1", NameOf(dc1.parent));
            Conf.Add("p2", NameOf(dc2.parent));
            Conf.Add("pos1", Conf.V(dc1.position));
            Conf.Add("pos1_same", Conf.B(dc1.position == dc1Pre));
            Conf.Add("rot1", Conf.Q(dc1.rotation));
            Conf.Add("rot1_same", Conf.B(dc1.rotation == dc1RotPre));
            Conf.End();
            DestroyImmediate(dc1.gameObject);
            DestroyImmediate(dc2.gameObject);
            DestroyImmediate(other.gameObject);
            DestroyImmediate(root.gameObject);
        }

        void TestTransformMotionAndLookAt()
        {
            var root = new GameObject("TM_Root").transform;
            root.SetParent(transform, false);

            var p = new GameObject("Parent").transform;
            p.SetParent(root, false);
            p.localPosition = new Vector3(1f, 2f, 0f);
            p.localRotation = Quaternion.Euler(0f, 90f, 0f);
            p.localScale = new Vector3(2f, 1f, 3f);

            var rel = new GameObject("Rel").transform;
            rel.SetParent(root, false);
            rel.localRotation = Quaternion.Euler(0f, 0f, 90f);

            var t = new GameObject("T").transform;
            t.SetParent(p, false);
            t.localPosition = new Vector3(1f, 0f, 0f);
            t.localRotation = Quaternion.Euler(0f, 0f, 45f);

            t.Translate(new Vector3(1f, 2f, 3f), Space.Self);
            LogPose("tr-self", t);
            t.Translate(new Vector3(1f, 2f, 3f), Space.World);
            LogPose("tr-world", t);
            t.Translate(new Vector3(1f, 2f, 0f), rel);
            LogPose("tr-rel", t);

            t.localRotation = Quaternion.Euler(10f, 20f, 30f);
            t.Rotate(new Vector3(15f, 30f, 45f), Space.Self);
            Conf.Line("rot-euler-self lr=" + Conf.Q(t.localRotation) + " wr=" + Conf.Q(t.rotation));
            t.Rotate(new Vector3(15f, 30f, 45f), Space.World);
            Conf.Line("rot-euler-world lr=" + Conf.Q(t.localRotation) + " wr=" + Conf.Q(t.rotation));
            t.Rotate(new Vector3(1f, 2f, 3f), 35f, Space.Self);
            Conf.Line("rot-axis-self lr=" + Conf.Q(t.localRotation) + " wr=" + Conf.Q(t.rotation));
            t.Rotate(new Vector3(1f, 2f, 3f), 35f, Space.World);
            Conf.Line("rot-axis-world lr=" + Conf.Q(t.localRotation) + " wr=" + Conf.Q(t.rotation));

            // LookAt
            var la = new GameObject("LA").transform;
            la.SetParent(root, false);
            la.position = new Vector3(1f, 2f, 3f);
            la.LookAt(new Vector3(4f, 5f, 9f));
            Conf.Line("lookat-basic r=" + Conf.Q(la.rotation));
            la.LookAt(new Vector3(4f, 5f, 9f), Vector3.right);
            Conf.Line("lookat-up-right r=" + Conf.Q(la.rotation));
            la.LookAt(new Vector3(1f, 12f, 3f), Vector3.up);
            Conf.Line("lookat-collinear-up r=" + Conf.Q(la.rotation));
            la.LookAt(new Vector3(1f, -8f, 3f), Vector3.up);
            Conf.Line("lookat-collinear-down r=" + Conf.Q(la.rotation));
            Quaternion beforeZero = Quaternion.Euler(25f, 50f, 10f);
            la.rotation = beforeZero;
            la.LookAt(la.position);
            Conf.Line("lookat-zero same=" + Conf.B(la.rotation == beforeZero) + " r=" + Conf.Q(la.rotation));

            // Parented LookAt
            t.LookAt(new Vector3(10f, 3f, -2f), Vector3.up);
            Conf.Line("lookat-parented lr=" + Conf.Q(t.localRotation) + " wr=" + Conf.Q(t.rotation));

            DestroyImmediate(root.gameObject);
        }

        void TestTransformHasChanged()
        {
            var root = new GameObject("HC_Root").transform;
            root.SetParent(transform, false);

            var p = new GameObject("HC_P").transform;
            Conf.Line("hc-fresh p=" + Conf.B(p.hasChanged));
            p.SetParent(root, false);
            p.hasChanged = false;
            Conf.Line("hc-cleared p=" + Conf.B(p.hasChanged));

            // Same-value vs different-value writes
            p.localPosition = p.localPosition;
            Conf.Line("hc-lpos-same p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.localPosition = new Vector3(1f, 0f, 0f);
            Conf.Line("hc-lpos-diff p=" + Conf.B(p.hasChanged));

            p.hasChanged = false;
            p.position = p.position;
            Conf.Line("hc-wpos-same p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.position = new Vector3(2f, 0f, 0f);
            Conf.Line("hc-wpos-diff p=" + Conf.B(p.hasChanged));

            p.hasChanged = false;
            p.localRotation = p.localRotation;
            Conf.Line("hc-lrot-same p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.localRotation = Quaternion.Euler(0f, 30f, 0f);
            Conf.Line("hc-lrot-diff p=" + Conf.B(p.hasChanged));

            p.hasChanged = false;
            p.rotation = p.rotation;
            Conf.Line("hc-wrot-same p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.rotation = Quaternion.Euler(0f, 60f, 0f);
            Conf.Line("hc-wrot-diff p=" + Conf.B(p.hasChanged));

            p.hasChanged = false;
            p.localScale = p.localScale;
            Conf.Line("hc-lscale-same p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.localScale = new Vector3(2f, 2f, 2f);
            Conf.Line("hc-lscale-diff p=" + Conf.B(p.hasChanged));

            p.hasChanged = false;
            p.Translate(Vector3.zero);
            Conf.Line("hc-tr-zero p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.Translate(Vector3.right);
            Conf.Line("hc-tr-nonzero p=" + Conf.B(p.hasChanged));

            p.hasChanged = false;
            p.Rotate(Vector3.zero);
            Conf.Line("hc-rot-zero p=" + Conf.B(p.hasChanged));
            p.hasChanged = false;
            p.Rotate(0f, 15f, 0f);
            Conf.Line("hc-rot-nonzero p=" + Conf.B(p.hasChanged));

            // Child propagation & SetParent & SetSiblingIndex
            var c1 = new GameObject("HC_C1").transform;
            var c2 = new GameObject("HC_C2").transform;
            c1.SetParent(p, false);
            c2.SetParent(p, false);
            p.hasChanged = false;
            c1.hasChanged = false;
            c2.hasChanged = false;

            p.localPosition = new Vector3(5f, 0f, 0f);
            Conf.Line("hc-parent-move p=" + Conf.B(p.hasChanged) + " c1=" + Conf.B(c1.hasChanged));

            p.hasChanged = false;
            c1.hasChanged = false;
            c2.hasChanged = false;
            c2.SetSiblingIndex(0);
            Conf.Line("hc-sibling p=" + Conf.B(p.hasChanged) + " c1=" + Conf.B(c1.hasChanged) + " c2=" + Conf.B(c2.hasChanged));

            c1.hasChanged = false;
            c1.SetParent(p, false);
            Conf.Line("hc-setparent-same c1=" + Conf.B(c1.hasChanged));
            c1.hasChanged = false;
            c1.SetParent(root, false);
            Conf.Line("hc-setparent-new c1=" + Conf.B(c1.hasChanged));

            c1.hasChanged = false;
            c1.hasChanged = true;
            Conf.Line("hc-manual-true c1=" + Conf.B(c1.hasChanged));

            DestroyImmediate(root.gameObject);
        }

        void TestActiveLifecycleAndComponents()
        {
            var root = new GameObject("LC_Root");
            root.transform.SetParent(transform, false);

            // Build an inactive hierarchy first so Awake/OnEnable run on first activation.
            var p = new GameObject("P");
            p.SetActive(false);
            p.transform.SetParent(root.transform, false);
            AddNode(p, "P1");
            AddNode(p, "P2");

            var c1 = new GameObject("C1");
            c1.transform.SetParent(p.transform, false);
            AddNode(c1, "C1");

            var gc1 = new GameObject("GC1");
            gc1.transform.SetParent(c1.transform, false);
            AddNode(gc1, "GC1");

            var c2 = new GameObject("C2");
            c2.SetActive(false);
            c2.transform.SetParent(p.transform, false);
            AddNode(c2, "C2");

            var gc2 = new GameObject("GC2");
            gc2.transform.SetParent(c2.transform, false);
            AddNode(gc2, "GC2");

            void DumpActive(string tag)
            {
                Conf.Begin(tag);
                Conf.Add("P", Conf.B(p.activeSelf) + "/" + Conf.B(p.activeInHierarchy));
                Conf.Add("C1", Conf.B(c1.activeSelf) + "/" + Conf.B(c1.activeInHierarchy));
                Conf.Add("GC1", Conf.B(gc1.activeSelf) + "/" + Conf.B(gc1.activeInHierarchy));
                Conf.Add("C2", Conf.B(c2.activeSelf) + "/" + Conf.B(c2.activeInHierarchy));
                Conf.Add("GC2", Conf.B(gc2.activeSelf) + "/" + Conf.B(gc2.activeInHierarchy));
                Conf.End();
            }

            DumpActive("act-init");
            Logging = true;
            Conf.Line("act-P-true");
            p.SetActive(true);
            DumpActive("act-after-P-true");
            Conf.Line("act-P-false");
            p.SetActive(false);
            DumpActive("act-after-P-false");
            Conf.Line("act-C2-true-while-P-off");
            c2.SetActive(true);
            DumpActive("act-after-C2-true");
            Conf.Line("act-P-true2");
            p.SetActive(true);
            DumpActive("act-after-P-true2");
            Logging = false;

            // Component queries: active/inactive combinations, List<T> clearing, interfaces, string lookup
            c2.SetActive(false); // P(on) -> C1(on)->GC1(on), C2(off)->GC2(self=on,hier=off)
            var list = new List<CoreLifecycleNode>();
            var sentinel = p.GetComponent<CoreLifecycleNode>();

            // On active P
            Conf.Line("gc-P-single=" + (p.GetComponent<CoreLifecycleNode>()?.label ?? "null"));
            Conf.Line("gc-P-str=" + (p.GetComponent("CoreLifecycleNode") != null ? ((CoreLifecycleNode)p.GetComponent("CoreLifecycleNode")).label : "null"));
            Conf.Line("gc-P-all=" + LabelsOf(p.GetComponents<CoreLifecycleNode>()));
            Conf.Line("gc-P-ch-act=" + (p.GetComponentInChildren<CoreLifecycleNode>(false)?.label ?? "null"));
            Conf.Line("gc-P-chs-act=" + LabelsOf(p.GetComponentsInChildren<CoreLifecycleNode>(false)));
            Conf.Line("gc-P-chs-all=" + LabelsOf(p.GetComponentsInChildren<CoreLifecycleNode>(true)));

            // On inactive C2 (whose child GC2 has activeSelf=true, activeInHierarchy=false!)
            Conf.Line("gc-C2-single=" + (c2.GetComponent<CoreLifecycleNode>()?.label ?? "null"));
            Conf.Line("gc-C2-ch-act=" + (c2.GetComponentInChildren<CoreLifecycleNode>(false)?.label ?? "null"));
            Conf.Line("gc-C2-ch-all=" + (c2.GetComponentInChildren<CoreLifecycleNode>(true)?.label ?? "null"));
            Conf.Line("gc-C2-chs-act=" + LabelsOf(c2.GetComponentsInChildren<CoreLifecycleNode>(false)));
            Conf.Line("gc-C2-chs-all=" + LabelsOf(c2.GetComponentsInChildren<CoreLifecycleNode>(true)));
            Conf.Line("gc-C2-par-act=" + (c2.GetComponentInParent<CoreLifecycleNode>(false)?.label ?? "null"));
            Conf.Line("gc-C2-par-all=" + (c2.GetComponentInParent<CoreLifecycleNode>(true)?.label ?? "null"));
            Conf.Line("gc-C2-pars-act=" + LabelsOf(c2.GetComponentsInParent<CoreLifecycleNode>(false)));
            Conf.Line("gc-C2-pars-all=" + LabelsOf(c2.GetComponentsInParent<CoreLifecycleNode>(true)));

            // On GC2 (activeSelf=true, activeInHierarchy=false, parent C2 inactive, grandparent P active)
            Conf.Line("gc-GC2-ch-act=" + (gc2.GetComponentInChildren<CoreLifecycleNode>(false)?.label ?? "null"));
            Conf.Line("gc-GC2-chs-act=" + LabelsOf(gc2.GetComponentsInChildren<CoreLifecycleNode>(false)));
            Conf.Line("gc-GC2-par-act=" + (gc2.GetComponentInParent<CoreLifecycleNode>(false)?.label ?? "null"));
            Conf.Line("gc-GC2-par-all=" + (gc2.GetComponentInParent<CoreLifecycleNode>(true)?.label ?? "null"));
            Conf.Line("gc-GC2-pars-act=" + LabelsOf(gc2.GetComponentsInParent<CoreLifecycleNode>(false)));
            Conf.Line("gc-GC2-pars-all=" + LabelsOf(gc2.GetComponentsInParent<CoreLifecycleNode>(true)));

            // On active GC1
            Conf.Line("gc-GC1-par-act=" + (gc1.GetComponentInParent<CoreLifecycleNode>(false)?.label ?? "null"));
            Conf.Line("gc-GC1-pars-act=" + LabelsOf(gc1.GetComponentsInParent<CoreLifecycleNode>(false)));

            // List<T> overload clears pre-existing items (both non-empty result and empty result)
            list.Clear();
            list.Add(sentinel);
            list.Add(sentinel);
            c1.GetComponents(list);
            Conf.Line("gc-list-self=" + LabelsOf(list));

            list.Add(sentinel);
            p.GetComponentsInChildren(false, list);
            Conf.Line("gc-list-chs=" + LabelsOf(list));

            list.Add(sentinel);
            gc1.GetComponentsInParent(false, list);
            Conf.Line("gc-list-pars=" + LabelsOf(list));

            var emptyGo = new GameObject("Empty");
            emptyGo.transform.SetParent(root.transform, false);
            list.Clear();
            list.Add(sentinel);
            emptyGo.GetComponents(list);
            Conf.Line("gc-list-empty-self=" + LabelsOf(list));
            list.Add(sentinel);
            emptyGo.GetComponentsInChildren(false, list);
            Conf.Line("gc-list-empty-chs=" + LabelsOf(list));

            // Interface queries
            var recv = c1.AddComponent<CoreMessageReceiver>();
            recv.tagName = "R1";
            Conf.Line("gc-iface-single=" + (c1.GetComponent<ICoreMarker>()?.MarkerLabel ?? "null"));
            Conf.Line("gc-iface-all=" + MarkerLabelsOf(c1.GetComponents<ICoreMarker>()));
            Conf.Line("gc-iface-chs=" + MarkerLabelsOf(p.GetComponentsInChildren<ICoreMarker>(false)));
            Conf.Line("gc-iface-pars=" + MarkerLabelsOf(gc1.GetComponentsInParent<ICoreMarker>(false)));
            var ifaceList = new List<ICoreMarker> { sentinel };
            p.GetComponentsInChildren(false, ifaceList);
            Conf.Line("gc-iface-list=" + MarkerLabelsOf(ifaceList));

            DestroyImmediate(root.gameObject);
        }

        void TestInstantiateTagAndDdol()
        {
            var root = new GameObject("Inst_Root").transform;
            root.SetParent(transform, false);

            var holder = new GameObject("Holder");
            holder.transform.SetParent(root, false);
            holder.SetActive(false);

            var protoOff = new GameObject("ProtoOff");
            protoOff.SetActive(false);
            protoOff.transform.SetParent(holder.transform, false);
            AddNode(protoOff, "PO");
            var protoOffChild = new GameObject("Inner");
            protoOffChild.transform.SetParent(protoOff.transform, false);
            AddNode(protoOffChild, "POI");

            var protoOn = new GameObject("ProtoOn");
            protoOn.transform.SetParent(holder.transform, false);
            protoOn.transform.localPosition = new Vector3(1f, 2f, 3f);
            protoOn.transform.localRotation = Quaternion.Euler(0f, 45f, 0f);
            protoOn.transform.localScale = new Vector3(2f, 3f, 4f);
            var protoComp = AddNode(protoOn, "POn");

            var targetParent = new GameObject("TargetParent").transform;
            targetParent.SetParent(root, false);
            targetParent.localPosition = new Vector3(10f, 0f, 0f);
            targetParent.localRotation = Quaternion.Euler(0f, 90f, 0f);
            targetParent.localScale = new Vector3(2f, 2f, 2f);

            Logging = true;
            Conf.Line("inst-off");
            var cOff = Instantiate(protoOff);
            Conf.Line("inst-off-info name=" + cOff.name + " child=" + cOff.transform.GetChild(0).name +
                      " self=" + Conf.B(cOff.activeSelf) + " hier=" + Conf.B(cOff.activeInHierarchy));
            Conf.Line("inst-off-activate");
            cOff.SetActive(true);

            Conf.Line("inst-on-root");
            var cOn = Instantiate(protoOn);
            Conf.Line("inst-on-info name=" + cOn.name + " self=" + Conf.B(cOn.activeSelf) + " hier=" + Conf.B(cOn.activeInHierarchy));

            Conf.Line("inst-parent-stay");
            var cStay = Instantiate(protoOn, targetParent, true);
            LogPose("inst-stay-pose", cStay.transform);

            Conf.Line("inst-parent-nostay");
            var cNoStay = Instantiate(protoOn, targetParent, false);
            LogPose("inst-nostay-pose", cNoStay.transform);

            Conf.Line("inst-pos-rot-parent");
            var cPR = Instantiate(protoOn, new Vector3(5f, 6f, 7f), Quaternion.Euler(15f, 30f, 0f), targetParent);
            LogPose("inst-pr-pose", cPR.transform);

            Conf.Line("inst-comp");
            CoreLifecycleNode cComp = Instantiate(protoComp, targetParent, false);
            Conf.Line("inst-comp-info name=" + cComp.gameObject.name + " label=" + cComp.label);
            Logging = false;

            DestroyImmediate(cOff);
            DestroyImmediate(cOn);

            // CompareTag & TagHandle
            var tagGo = new GameObject("TagGo");
            tagGo.transform.SetParent(root, false);
            Conf.Begin("tags");
            Conf.Add("init", tagGo.tag);
            Conf.Add("cmp_untagged", Conf.B(tagGo.CompareTag("Untagged")));
            Conf.Add("cmp_player0", Conf.B(tagGo.CompareTag("Player")));
            tagGo.tag = "Player";
            Conf.Add("after", tagGo.tag);
            Conf.Add("cmp_player1", Conf.B(tagGo.CompareTag("Player")));
            Conf.Add("cmp_maincam", Conf.B(tagGo.CompareTag("MainCamera")));
            TagHandle hPlayer = TagHandle.GetExistingTag("Player");
            TagHandle hRespawn = TagHandle.GetExistingTag("Respawn");
            Conf.Add("h_player", Conf.B(tagGo.CompareTag(hPlayer)));
            Conf.Add("h_respawn", Conf.B(tagGo.CompareTag(hRespawn)));
            Conf.End();

            // DontDestroyOnLoad on root (with child)
            var ddol = new GameObject("DDOL_Root");
            var ddolChild = new GameObject("DDOL_Child");
            ddolChild.transform.SetParent(ddol.transform, false);
            string sceneBefore = ddol.scene.name;
            DontDestroyOnLoad(ddol);
            Conf.Begin("ddol-root");
            Conf.Add("same_as_before", Conf.B(ddol.scene.name == sceneBefore));
            Conf.Add("root_scene", ddol.scene.name);
            Conf.Add("child_scene", ddolChild.scene.name);
            Conf.End();
            DestroyImmediate(ddol);

            // DontDestroyOnLoad on non-root (Unity logs Warning, not Error, and leaves scene unchanged)
            var nrChild = new GameObject("DDOL_NonRoot");
            nrChild.transform.SetParent(root, false);
            string nrBefore = nrChild.scene.name;
            DontDestroyOnLoad(nrChild);
            Conf.Line("ddol-nonroot unchanged=" + Conf.B(nrChild.scene.name == nrBefore));

            DestroyImmediate(root.gameObject);
        }

        void TestMessages()
        {
            var root = new GameObject("MSG_Root");
            root.transform.SetParent(transform, false);

            var rRoot = root.AddComponent<CoreMessageReceiver>();
            rRoot.tagName = "Root";

            var childOn = new GameObject("ChildOn");
            childOn.transform.SetParent(root.transform, false);
            var rOn1 = childOn.AddComponent<CoreMessageReceiver>();
            rOn1.tagName = "On1";
            var rOn2 = childOn.AddComponent<CoreMessageReceiver>();
            rOn2.tagName = "On2";
            rOn2.enabled = false; // Disabled MonoBehaviour on active GO!

            var grandOn = new GameObject("GrandOn");
            grandOn.transform.SetParent(childOn.transform, false);
            var rGrand = grandOn.AddComponent<CoreMessageReceiver>();
            rGrand.tagName = "Grand";

            var childOff = new GameObject("ChildOff");
            childOff.transform.SetParent(root.transform, false);
            var rOff = childOff.AddComponent<CoreMessageReceiver>();
            rOff.tagName = "Off";
            childOff.SetActive(false);

            Conf.Line("msg-send-basic");
            childOn.SendMessage("PrivNoArg", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("PubNoArg", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("PrivInt", 42, SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("PubString", "hello", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("PubObj", "boxed", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("Overload", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("Overload", 7, SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("BaseOnly", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("BaseOverridden", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("BaseArg", 9, SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("BaseNoArg", "ignored", SendMessageOptions.DontRequireReceiver);
            childOn.SendMessage("NoSuchMethod", SendMessageOptions.DontRequireReceiver);

            Conf.Line("msg-send-inactive");
            childOff.SendMessage("PubNoArg", SendMessageOptions.DontRequireReceiver);

            Conf.Line("msg-broadcast");
            root.BroadcastMessage("PubNoArg", SendMessageOptions.DontRequireReceiver);
            Conf.Line("msg-broadcast-comp");
            rRoot.BroadcastMessage("PrivInt", 5, SendMessageOptions.DontRequireReceiver);

            Conf.Line("msg-upwards-active");
            grandOn.SendMessageUpwards("PubNoArg", SendMessageOptions.DontRequireReceiver);
            Conf.Line("msg-upwards-inactive");
            childOff.SendMessageUpwards("PubNoArg", SendMessageOptions.DontRequireReceiver);
            Conf.Line("msg-upwards-comp");
            rGrand.SendMessageUpwards("BaseOnly", SendMessageOptions.DontRequireReceiver);

            DestroyImmediate(root);
        }

        void LogCoro(string tag)
        {
            Conf.Begin("coro");
            Conf.Add("tag", tag);
            Conf.Add("f", Frame);
            Conf.End();
        }

        void StartCoroutineTests()
        {
            // 1. WaitForSeconds vs yield return null expiring on frame 3 (dt=1/60, f3 => t=0.05s)
            //    Also two WaitForSeconds with different targets (0.045s started before 0.040s) expiring same frame.
            StartCoroutine(CoWaitSec("w45", 0.045f));
            StartCoroutine(CoWaitSec("w40", 0.040f));
            StartCoroutine(CoNullLoop("null_loop", 4));

            // 2. yield return StartCoroutine(child) with 1 yield, 2 yields, and WaitForSeconds
            StartCoroutine(CoParent("p1", 1));
            StartCoroutine(CoParent("p2", 2));
            StartCoroutine(CoParentSec("psec", 0.030f));

            // 3. Yielding on an already-running child that yields multiple times
            Coroutine pre = StartCoroutine(CoChild("pre_child", 2));
            StartCoroutine(CoWaitExisting("p_pre", pre));
            StartCoroutine(CoNullLoop("after_pre", 3));
        }

        IEnumerator CoWaitSec(string tag, float sec)
        {
            LogCoro(tag + "_start");
            yield return new WaitForSeconds(sec);
            LogCoro(tag + "_done");
        }

        IEnumerator CoNullLoop(string tag, int count)
        {
            for (int i = 0; i < count; i++)
            {
                yield return null;
                LogCoro(tag + "_" + i);
            }
        }

        IEnumerator CoChild(string tag, int yields)
        {
            LogCoro(tag + "_start");
            for (int i = 0; i < yields; i++)
            {
                yield return null;
                LogCoro(tag + "_step" + i);
            }
            LogCoro(tag + "_end");
        }

        IEnumerator CoParent(string tag, int childYields)
        {
            LogCoro(tag + "_before");
            yield return StartCoroutine(CoChild(tag + "_child", childYields));
            LogCoro(tag + "_after");
        }

        IEnumerator CoParentSec(string tag, float sec)
        {
            LogCoro(tag + "_before");
            yield return StartCoroutine(CoWaitSec(tag + "_child", sec));
            LogCoro(tag + "_after");
        }

        IEnumerator CoWaitExisting(string tag, Coroutine c)
        {
            LogCoro(tag + "_before");
            yield return c;
            LogCoro(tag + "_after");
        }
    }
}
