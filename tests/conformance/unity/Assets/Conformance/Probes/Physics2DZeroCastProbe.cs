// Physics2D cast/raycast queries with zero direction, zero/negative/infinite distance, tiny direction, NaN/Inf
// arguments, queriesStartInColliders, queriesHitTriggers, ContactFilter2D (layerMask, useTriggers, useNormalAngle),
// and multi-hit ordering across BoxCast, CircleCast, CapsuleCast, Raycast, Linecast, GetRayIntersection,
// Collider2D.Cast, Collider2D.Raycast, and Rigidbody2D.Cast.
#pragma warning disable 618
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics2d-zero-cast")]
    public class Physics2DZeroCastProbe : Probe
    {
        Collider2D m_casterInside;
        Collider2D m_casterEdge;
        Collider2D m_casterFar;
        Collider2D m_casterOffset;
        Collider2D m_casterOffsetMove;
        Collider2D m_casterChild;
        Collider2D m_casterChildOffset;
        Collider2D m_casterRotOffset;
        Collider2D m_casterCapsule;
        Collider2D m_casterCapsuleGap;
        Rigidbody2D m_rbInside;
        Rigidbody2D m_rbEdge;
        Rigidbody2D m_rbFar;
        Rigidbody2D m_rbOffset;
        Rigidbody2D m_rbOffsetMove;
        Rigidbody2D m_rbChild;
        Rigidbody2D m_rbChildOffset;
        Rigidbody2D m_rbRotOffset;
        int m_step;
        public override int Frames { get { return 10; } }

        const int LayerIso = 8;
        const int LayerIsoTrig = 9;
        const int LayerClusterA = 10;
        const int LayerClusterB = 11;
        const int LayerCaster = 12;
        const int LayerCasterExtra = 13;

        static readonly Vector2 IsoCenter = new Vector2(100f, 0f);
        static readonly Vector2 IsoInside = new Vector2(100.3f, 0.2f);
        static readonly Vector2 IsoEdge = new Vector2(98.9f, 0.2f);
        static readonly Vector2 IsoFar = new Vector2(105f, 0f);
        static readonly Vector2 IsoTrigCenter = new Vector2(200f, 0f);
        static readonly Vector2 ClusterOrigin = new Vector2(300f, 0f);

        void Awake()
        {
            Physics2D.gravity = Vector2.zero;

            // Isolated solid target at (100, 0), size (2, 2) => X in [99, 101], Y in [-1, 1].
            MakeBox("IsoBox", new Vector3(IsoCenter.x, IsoCenter.y, 0f), new Vector2(2f, 2f), LayerIso, false);

            // Isolated trigger target at (200, 0), size (2, 2).
            MakeBox("IsoTrig", new Vector3(IsoTrigCenter.x, IsoTrigCenter.y, 0f), new Vector2(2f, 2f), LayerIsoTrig, true);

            // Multi-hit cluster at (300, 0) with distinct z depths and layers/triggers.
            MakeBox("ClSolidA", new Vector3(ClusterOrigin.x, ClusterOrigin.y, 0.5f), new Vector2(2f, 2f), LayerClusterA, false);
            MakeBox("ClSolidB", new Vector3(ClusterOrigin.x + 0.2f, ClusterOrigin.y, -0.5f), new Vector2(2f, 2f), LayerClusterA, false);
            MakeBox("ClTrigC", new Vector3(ClusterOrigin.x - 0.2f, ClusterOrigin.y, 0f), new Vector2(2f, 2f), LayerClusterB, true);

            // Kinematic casters for Collider2D.Cast and Rigidbody2D.Cast (size 0.5 x 0.9, on LayerCaster).
            MakeCaster("CasterIn", IsoInside, out m_casterInside, out m_rbInside, true);
            MakeCaster("CasterEdge", IsoEdge, out m_casterEdge, out m_rbEdge, false);
            MakeCaster("CasterFar", IsoFar, out m_casterFar, out m_rbFar, false);

            // Offset, child, rotated, and capsule casters on LayerCasterExtra so in_sib tests on LayerCaster stay isolated.
            {
                var go = new GameObject("CasterOffset");
                go.transform.SetParent(transform, false);
                go.transform.position = new Vector3(IsoInside.x, IsoInside.y, 0f);
                go.layer = LayerCasterExtra;
                m_rbOffset = go.AddComponent<Rigidbody2D>();
                m_rbOffset.bodyType = RigidbodyType2D.Kinematic;
                var box = go.AddComponent<BoxCollider2D>();
                box.size = new Vector2(0.5f, 0.9f);
                box.offset = new Vector2(0.4f, -0.1f);
                m_casterOffset = box;
            }
            {
                var go = new GameObject("CasterOffsetMove");
                go.transform.SetParent(transform, false);
                go.transform.position = new Vector3(IsoFar.x, IsoFar.y, 0f);
                go.layer = LayerCasterExtra;
                m_rbOffsetMove = go.AddComponent<Rigidbody2D>();
                m_rbOffsetMove.bodyType = RigidbodyType2D.Kinematic;
                var box = go.AddComponent<BoxCollider2D>();
                box.size = new Vector2(0.5f, 0.9f);
                box.offset = new Vector2(0.4f, 0.1f);
                m_casterOffsetMove = box;
            }
            {
                var parent = new GameObject("CasterChildParent");
                parent.transform.SetParent(transform, false);
                parent.transform.position = new Vector3(99.8f, -0.2f, 0f);
                parent.layer = LayerCasterExtra;
                m_rbChild = parent.AddComponent<Rigidbody2D>();
                m_rbChild.bodyType = RigidbodyType2D.Kinematic;
                var child = new GameObject("CasterChild");
                child.transform.SetParent(parent.transform, false);
                child.transform.localPosition = new Vector3(0.5f, 0.4f, 0f);
                child.layer = LayerCasterExtra;
                var box = child.AddComponent<BoxCollider2D>();
                box.size = new Vector2(0.5f, 0.9f);
                m_casterChild = box;
            }
            {
                var parent = new GameObject("CasterChildOffParent");
                parent.transform.SetParent(transform, false);
                parent.transform.position = new Vector3(99.8f, -0.2f, 0f);
                parent.layer = LayerCasterExtra;
                m_rbChildOffset = parent.AddComponent<Rigidbody2D>();
                m_rbChildOffset.bodyType = RigidbodyType2D.Kinematic;
                var child = new GameObject("CasterChildOff");
                child.transform.SetParent(parent.transform, false);
                child.transform.localPosition = new Vector3(0.5f, 0.4f, 0f);
                child.layer = LayerCasterExtra;
                var box = child.AddComponent<BoxCollider2D>();
                box.size = new Vector2(0.5f, 0.9f);
                box.offset = new Vector2(0.2f, -0.1f);
                m_casterChildOffset = box;
            }
            {
                var go = new GameObject("CasterRotOffset");
                go.transform.SetParent(transform, false);
                go.transform.position = new Vector3(IsoInside.x, IsoInside.y, 0f);
                go.transform.rotation = Quaternion.Euler(0f, 0f, 90f);
                go.layer = LayerCasterExtra;
                m_rbRotOffset = go.AddComponent<Rigidbody2D>();
                m_rbRotOffset.bodyType = RigidbodyType2D.Kinematic;
                var box = go.AddComponent<BoxCollider2D>();
                box.size = new Vector2(0.5f, 0.9f);
                box.offset = new Vector2(0.2f, -0.1f);
                m_casterRotOffset = box;
            }
            {
                var go = new GameObject("CasterCapsule");
                go.transform.SetParent(transform, false);
                go.transform.position = new Vector3(IsoInside.x, IsoInside.y, 0f);
                go.layer = LayerCasterExtra;
                var rb = go.AddComponent<Rigidbody2D>();
                rb.bodyType = RigidbodyType2D.Kinematic;
                var cap = go.AddComponent<CapsuleCollider2D>();
                cap.size = new Vector2(0.5f, 0.9f);
                cap.direction = CapsuleDirection2D.Vertical;
                m_casterCapsule = cap;
            }
            {
                var go = new GameObject("CasterCapsuleGap");
                go.transform.SetParent(transform, false);
                go.transform.position = new Vector3(101.265f, 0f, 0f);
                go.layer = LayerCasterExtra;
                var rb = go.AddComponent<Rigidbody2D>();
                rb.bodyType = RigidbodyType2D.Kinematic;
                var cap = go.AddComponent<CapsuleCollider2D>();
                cap.size = new Vector2(0.5f, 0.9f);
                cap.direction = CapsuleDirection2D.Vertical;
                m_casterCapsuleGap = cap;
            }
        }

        BoxCollider2D MakeBox(string name, Vector3 pos, Vector2 size, int layer, bool isTrigger)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = pos;
            go.layer = layer;
            var box = go.AddComponent<BoxCollider2D>();
            box.size = size;
            box.isTrigger = isTrigger;
            return box;
        }

        void MakeCaster(string name, Vector2 pos, out Collider2D col, out Rigidbody2D rb, bool withSibling)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = new Vector3(pos.x, pos.y, 0f);
            go.layer = LayerCaster;
            rb = go.AddComponent<Rigidbody2D>();
            rb.bodyType = RigidbodyType2D.Kinematic;
            var box = go.AddComponent<BoxCollider2D>();
            box.size = new Vector2(0.5f, 0.9f);
            col = box;
            if (withSibling)
            {
                var sib = new GameObject(name + "Sib");
                sib.transform.SetParent(go.transform, false);
                // Distinct z so tie-break order against IsoBox (z=0) doesn't depend on instance IDs.
                sib.transform.localPosition = new Vector3(0f, 0f, -0.1f);
                sib.layer = LayerCaster;
                var sbox = sib.AddComponent<BoxCollider2D>();
                sbox.size = new Vector2(0.5f, 0.9f);
            }
        }

        static ContactFilter2D Filter(int mask, bool triggers)
        {
            var f = new ContactFilter2D();
            f.SetLayerMask(mask);
            f.useTriggers = triggers;
            return f;
        }

        static ContactFilter2D NormalFilter(int mask, float minAng, float maxAng, bool outside)
        {
            var f = Filter(mask, true);
            f.SetNormalAngle(minAng, maxAng);
            f.useOutsideNormalAngle = outside;
            return f;
        }

        static string HitStr(RaycastHit2D h)
        {
            if (h.collider == null) return "none";
            return h.collider.name +
                   "@d=" + Conf.F(h.distance) +
                   ";fr=" + Conf.F(h.fraction) +
                   ";pt=" + Conf.V(h.point) +
                   ";ct=" + Conf.V(h.centroid) +
                   ";n=" + Conf.V(h.normal);
        }

        static string HitCentroidStr(RaycastHit2D[] hits, int n)
        {
            if (n == 0) return "0";
            var h = hits[0];
            return n + ":" + h.collider.name +
                   "@d=" + Conf.F(h.distance) +
                   ";fr=" + Conf.F(h.fraction) +
                   ";pt=" + Conf.P(h.point.x) + "," + Conf.P(h.point.y) +
                   ";ct=" + Conf.V(h.centroid) +
                   ";n=" + Conf.P(h.normal.x) + "," + Conf.P(h.normal.y);
        }

        static string HitsStr(RaycastHit2D[] hits, int n)
        {
            if (n == 0) return "0";
            var parts = new List<string>(n);
            for (int i = 0; i < n; i++) parts.Add(HitStr(hits[i]));
            return n + ":" + string.Join("|", parts.ToArray());
        }

        static string SortedHitNames(RaycastHit2D[] hits, int n)
        {
            if (n == 0) return "0";
            var parts = new List<string>(n);
            for (int i = 0; i < n; i++) parts.Add(hits[i].collider.name);
            parts.Sort(System.StringComparer.Ordinal);
            return n + ":" + string.Join(",", parts.ToArray());
        }

        static string HitNames(RaycastHit2D[] hits, int n)
        {
            if (n == 0) return "0";
            var parts = new List<string>(n);
            for (int i = 0; i < n; i++) parts.Add(hits[i].collider.name);
            return n + ":" + string.Join(",", parts.ToArray());
        }

        void RunAll()
        {
            int maskIso = 1 << LayerIso;
            int maskIsoTrig = 1 << LayerIsoTrig;
            int maskCluster = (1 << LayerClusterA) | (1 << LayerClusterB);
            int maskIsoAndCaster = maskIso | (1 << LayerCaster);
            var hits = new RaycastHit2D[16];
            Vector2 boxSize = new Vector2(0.5f, 0.9f);
            Vector2 capSize = new Vector2(0.5f, 0.9f);
            float circleRad = 0.25f;

            // --- 1. BoxCast / BoxCastNonAlloc / BoxCastAll ---
            Conf.Begin("box_zero_dir");
            Conf.Add("in_001", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            int n = Physics2D.BoxCastNonAlloc(IsoInside, boxSize, 0f, Vector2.zero, hits, 0.01f, maskIso);
            Conf.Add("in_nonalloc_001", HitsStr(hits, n));
            Conf.Add("in_0", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, 0f, maskIso)));
            Conf.Add("in_inf", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, Mathf.Infinity, maskIso)));
            Conf.Add("in_neg", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, -1f, maskIso)));
            Conf.Add("edge_001", HitStr(Physics2D.BoxCast(IsoEdge, boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("edge_0", HitStr(Physics2D.BoxCast(IsoEdge, boxSize, 0f, Vector2.zero, 0f, maskIso)));
            Conf.Add("far_001", HitStr(Physics2D.BoxCast(IsoFar, boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.End();

            Conf.Begin("box_zero_dist");
            Conf.Add("in_r_0", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.right, 0f, maskIso)));
            Conf.Add("in_r_neg", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.right, -1f, maskIso)));
            Conf.Add("in_r_1", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.right, 1f, maskIso)));
            Conf.Add("in_u_1", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.up, 1f, maskIso)));
            Conf.Add("edge_r_0", HitStr(Physics2D.BoxCast(IsoEdge, boxSize, 0f, Vector2.right, 0f, maskIso)));
            Conf.Add("far_l_0", HitStr(Physics2D.BoxCast(IsoFar, boxSize, 0f, Vector2.left, 0f, maskIso)));
            Conf.Add("far_l_neg", HitStr(Physics2D.BoxCast(IsoFar, boxSize, 0f, Vector2.left, -10f, maskIso)));
            var farRNeg = Physics2D.BoxCast(IsoFar, boxSize, 0f, Vector2.right, -10f, maskIso);
            Conf.Add("far_r_neg", farRNeg.collider != null ? farRNeg.collider.name + ";n=" + Conf.V(farRNeg.normal) : "none");
            Conf.End();

            // --- 2. CircleCast / CircleCastNonAlloc ---
            Conf.Begin("circle_zero_dir");
            Conf.Add("in_001", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.zero, 0.01f, maskIso)));
            n = Physics2D.CircleCastNonAlloc(IsoInside, circleRad, Vector2.zero, hits, 0.01f, maskIso);
            Conf.Add("in_nonalloc_001", HitsStr(hits, n));
            Conf.Add("in_0", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.zero, 0f, maskIso)));
            Conf.Add("in_inf", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.zero, Mathf.Infinity, maskIso)));
            Conf.Add("in_neg", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.zero, -1f, maskIso)));
            Conf.Add("edge_001", HitStr(Physics2D.CircleCast(IsoEdge, circleRad, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("far_001", HitStr(Physics2D.CircleCast(IsoFar, circleRad, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("in_r_0", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.right, 0f, maskIso)));
            Conf.Add("in_r_neg", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.right, -1f, maskIso)));
            Conf.End();

            // --- 3. CapsuleCast / CapsuleCastNonAlloc ---
            Conf.Begin("capsule_zero_dir");
            Conf.Add("in_001", HitStr(Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, 0.01f, maskIso)));
            n = Physics2D.CapsuleCastNonAlloc(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, hits, 0.01f, maskIso);
            Conf.Add("in_nonalloc_001", HitsStr(hits, n));
            Conf.Add("in_0", HitStr(Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, 0f, maskIso)));
            Conf.Add("in_inf", HitStr(Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, Mathf.Infinity, maskIso)));
            Conf.Add("in_neg", HitStr(Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, -1f, maskIso)));
            Conf.Add("edge_001", HitStr(Physics2D.CapsuleCast(IsoEdge, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("far_001", HitStr(Physics2D.CapsuleCast(IsoFar, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("in_r_0", HitStr(Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.right, 0f, maskIso)));
            Conf.End();

            // --- 4. Raycast / RaycastNonAlloc ---
            Conf.Begin("raycast_zero_dir");
            Conf.Add("in_001", HitStr(Physics2D.Raycast(IsoInside, Vector2.zero, 0.01f, maskIso)));
            n = Physics2D.RaycastNonAlloc(IsoInside, Vector2.zero, hits, 0.01f, maskIso);
            Conf.Add("in_nonalloc_001", HitsStr(hits, n));
            Conf.Add("in_0", HitStr(Physics2D.Raycast(IsoInside, Vector2.zero, 0f, maskIso)));
            Conf.Add("in_inf", HitStr(Physics2D.Raycast(IsoInside, Vector2.zero, Mathf.Infinity, maskIso)));
            Conf.Add("in_neg", HitStr(Physics2D.Raycast(IsoInside, Vector2.zero, -1f, maskIso)));
            Conf.Add("far_001", HitStr(Physics2D.Raycast(IsoFar, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("in_r_0", HitStr(Physics2D.Raycast(IsoInside, Vector2.right, 0f, maskIso)));
            Conf.Add("in_r_neg", HitStr(Physics2D.Raycast(IsoInside, Vector2.right, -1f, maskIso)));
            Conf.Add("far_l_0", HitStr(Physics2D.Raycast(IsoFar, Vector2.left, 0f, maskIso)));
            Conf.Add("far_l_neg", HitStr(Physics2D.Raycast(IsoFar, Vector2.left, -10f, maskIso)));
            Conf.Add("far_r_neg", HitStr(Physics2D.Raycast(IsoFar, Vector2.right, -10f, maskIso)));
            Conf.End();

            // --- 5. Linecast / LinecastNonAlloc ---
            Conf.Begin("linecast_zero");
            Conf.Add("in_eq", HitStr(Physics2D.Linecast(IsoInside, IsoInside, maskIso)));
            n = Physics2D.LinecastNonAlloc(IsoInside, IsoInside, hits, maskIso);
            Conf.Add("in_nonalloc_eq", HitsStr(hits, n));
            Conf.Add("far_eq", HitStr(Physics2D.Linecast(IsoFar, IsoFar, maskIso)));
            Conf.End();

            // --- 6. GetRayIntersection / GetRayIntersectionNonAlloc ---
            Conf.Begin("ray_intersection_zero");
            var rayZeroZ0 = new Ray(new Vector3(IsoInside.x, IsoInside.y, 0f), Vector3.zero);
            var rayZeroZm1 = new Ray(new Vector3(IsoInside.x, IsoInside.y, -1f), Vector3.zero);
            var rayFwdZ0 = new Ray(new Vector3(IsoInside.x, IsoInside.y, 0f), Vector3.forward);
            Conf.Add("z0_zero_10", HitStr(Physics2D.GetRayIntersection(rayZeroZ0, 10f, maskIso)));
            Conf.Add("z0_zero_0", HitStr(Physics2D.GetRayIntersection(rayZeroZ0, 0f, maskIso)));
            Conf.Add("z0_zero_inf", HitStr(Physics2D.GetRayIntersection(rayZeroZ0, Mathf.Infinity, maskIso)));
            Conf.Add("zm1_zero_10", HitStr(Physics2D.GetRayIntersection(rayZeroZm1, 10f, maskIso)));
            Conf.Add("z0_fwd_0", HitStr(Physics2D.GetRayIntersection(rayFwdZ0, 0f, maskIso)));
            Conf.Add("z0_fwd_neg", HitStr(Physics2D.GetRayIntersection(rayFwdZ0, -1f, maskIso)));
            n = Physics2D.GetRayIntersectionNonAlloc(rayZeroZ0, hits, 10f, maskIso);
            Conf.Add("z0_zero_nonalloc", HitsStr(hits, n));
            Conf.End();

            // --- 7. Collider2D.Cast, Collider2D.Raycast, and Rigidbody2D.Cast ---
            Conf.Begin("collider_cast_zero");
            var filterIso = Filter(maskIso, true);
            n = m_casterInside.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("in_001", HitsStr(hits, n));
            n = m_casterInside.Cast(Vector2.zero, filterIso, hits, 0f, true);
            Conf.Add("in_0", HitsStr(hits, n));
            n = m_casterInside.Cast(Vector2.zero, filterIso, hits, Mathf.Infinity, true);
            Conf.Add("in_inf", HitsStr(hits, n));
            n = m_casterInside.Cast(Vector2.zero, filterIso, hits, -1f, true);
            Conf.Add("in_neg", HitsStr(hits, n));
            n = m_casterEdge.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("edge_001", HitsStr(hits, n));
            n = m_casterFar.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("far_001", HitsStr(hits, n));
            n = m_casterInside.Cast(Vector2.right, filterIso, hits, 0f, true);
            Conf.Add("in_r_0", HitsStr(hits, n));
            n = m_casterInside.Cast(Vector2.zero, Filter(maskIsoAndCaster, true), hits, 0.01f, true);
            Conf.Add("in_sib_ignore", SortedHitNames(hits, n));
            n = m_casterInside.Cast(Vector2.zero, Filter(maskIsoAndCaster, true), hits, 0.01f, false);
            Conf.Add("in_sib_keep", SortedHitNames(hits, n));
            n = m_casterInside.Raycast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("col_ray_in_001", HitsStr(hits, n));
            Conf.End();

            Conf.Begin("rigidbody_cast_zero");
            n = m_rbInside.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("in_001", HitsStr(hits, n));
            n = m_rbInside.Cast(Vector2.zero, filterIso, hits, 0f);
            Conf.Add("in_0", HitsStr(hits, n));
            n = m_rbInside.Cast(Vector2.zero, filterIso, hits, Mathf.Infinity);
            Conf.Add("in_inf", HitsStr(hits, n));
            n = m_rbInside.Cast(Vector2.zero, filterIso, hits, -1f);
            Conf.Add("in_neg", HitsStr(hits, n));
            n = m_rbEdge.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("edge_001", HitsStr(hits, n));
            n = m_rbFar.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("far_001", HitsStr(hits, n));
            n = m_rbInside.Cast(Vector2.right, filterIso, hits, 0f);
            Conf.Add("in_r_0", HitsStr(hits, n));
            Conf.End();

            // --- 7b. Offset, child, and rotated collider centroids (exact centroid bits, 1e-4 point/normal) ---
            Conf.Begin("cast_centroids");
            n = m_casterOffset.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("col_off_0", HitCentroidStr(hits, n));
            n = m_rbOffset.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("rb_off_0", HitCentroidStr(hits, n));
            n = m_casterOffsetMove.Cast(Vector2.left, filterIso, hits, 10f, true);
            Conf.Add("col_off_move", n > 0 ? hits[0].collider.name + ";startx=" + Conf.P(hits[0].centroid.x + hits[0].distance) + ";cty=" + Conf.F(hits[0].centroid.y) : "0");
            n = m_rbOffsetMove.Cast(Vector2.left, filterIso, hits, 10f);
            Conf.Add("rb_off_move", n > 0 ? hits[0].collider.name + ";startx=" + Conf.P(hits[0].centroid.x + hits[0].distance) + ";cty=" + Conf.F(hits[0].centroid.y) : "0");
            n = m_casterChild.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("col_child_0", HitCentroidStr(hits, n));
            n = m_rbChild.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("rb_child_0", HitCentroidStr(hits, n));
            n = m_casterChildOffset.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("col_child_off_0", HitCentroidStr(hits, n));
            n = m_rbChildOffset.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("rb_child_off_0", HitCentroidStr(hits, n));
            n = m_casterRotOffset.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("col_rot_off_0", HitCentroidStr(hits, n));
            n = m_rbRotOffset.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("rb_rot_off_0", HitCentroidStr(hits, n));
            Conf.End();

            // --- 7c. CapsuleCast & CapsuleCollider2D.Cast normal-angle filtering ---
            Conf.Begin("capsule_normal_filter");
            n = Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("cap_all", HitsStr(hits, n));
            n = Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, NormalFilter(maskIso, 0f, 10f, false), hits, 0.01f);
            Conf.Add("cap_na_0_10", HitsStr(hits, n));
            n = Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, NormalFilter(maskIso, 80f, 100f, false), hits, 0.01f);
            Conf.Add("cap_na_80_100", HitsStr(hits, n));
            n = Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, NormalFilter(maskIso, 170f, 190f, false), hits, 0.01f);
            Conf.Add("cap_na_170_190", HitsStr(hits, n));
            n = Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, NormalFilter(maskIso, 0f, 10f, true), hits, 0.01f);
            Conf.Add("cap_na_out_0_10", HitsStr(hits, n));
            n = m_casterCapsule.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("col_cap_all", HitsStr(hits, n));
            n = m_casterCapsule.Cast(Vector2.zero, NormalFilter(maskIso, 0f, 10f, false), hits, 0.01f, true);
            Conf.Add("col_cap_na_0_10", HitsStr(hits, n));
            n = m_casterCapsule.Cast(Vector2.zero, NormalFilter(maskIso, 80f, 100f, false), hits, 0.01f, true);
            Conf.Add("col_cap_na_80_100", HitsStr(hits, n));
            n = m_casterCapsule.Cast(Vector2.zero, NormalFilter(maskIso, 170f, 190f, false), hits, 0.01f, true);
            Conf.Add("col_cap_na_170_190", HitsStr(hits, n));
            n = m_casterCapsule.Cast(Vector2.zero, NormalFilter(maskIso, 0f, 10f, true), hits, 0.01f, true);
            Conf.Add("col_cap_na_out_0_10", HitsStr(hits, n));
            Conf.End();

            // --- 7d. Near-miss gap (0.015 between IsoBox x=101 and vertical capsule left edge x=101.015) ---
            {
                Vector2 gapPos = new Vector2(101.265f, 0f);
                bool prevSi = Physics2D.queriesStartInColliders;
                Conf.Begin("capsule_near_gap");
                Physics2D.queriesStartInColliders = true;
                n = Physics2D.CapsuleCast(gapPos, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, filterIso, hits, 0.01f);
                Conf.Add("cap_z_si1", HitNames(hits, n));
                n = m_casterCapsuleGap.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
                Conf.Add("col_z_si1", HitNames(hits, n));
                n = Physics2D.CapsuleCast(gapPos, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.left, filterIso, hits, 1f);
                Conf.Add("cap_l_si1", n > 0 ? hits[0].collider.name + ";d=" + (hits[0].distance > 0f ? "pos" : "zero") + ";n=" + Conf.V(hits[0].normal) : "0");
                n = m_casterCapsuleGap.Cast(Vector2.left, filterIso, hits, 1f, true);
                Conf.Add("col_l_si1", n > 0 ? hits[0].collider.name + ";d=" + (hits[0].distance > 0f ? "pos" : "zero") + ";n=" + Conf.V(hits[0].normal) : "0");
                Physics2D.queriesStartInColliders = false;
                n = Physics2D.CapsuleCast(gapPos, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.left, filterIso, hits, 1f);
                Conf.Add("cap_l_si0", n > 0 ? hits[0].collider.name + ";d=" + (hits[0].distance > 0f ? "pos" : "zero") + ";n=" + Conf.V(hits[0].normal) : "0");
                n = m_casterCapsuleGap.Cast(Vector2.left, filterIso, hits, 1f, true);
                Conf.Add("col_l_si0", n > 0 ? hits[0].collider.name + ";d=" + (hits[0].distance > 0f ? "pos" : "zero") + ";n=" + Conf.V(hits[0].normal) : "0");
                Conf.End();
                Physics2D.queriesStartInColliders = prevSi;
            }

            // --- 8. queriesStartInColliders = false ---
            bool prevStartIn = Physics2D.queriesStartInColliders;
            Physics2D.queriesStartInColliders = false;
            Conf.Begin("start_in_false");
            Conf.Add("box_in", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("box_edge", HitStr(Physics2D.BoxCast(IsoEdge, boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("circle_in", HitStr(Physics2D.CircleCast(IsoInside, circleRad, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("capsule_in", HitStr(Physics2D.CapsuleCast(IsoInside, capSize, CapsuleDirection2D.Vertical, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("ray_in", HitStr(Physics2D.Raycast(IsoInside, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("line_in", HitStr(Physics2D.Linecast(IsoInside, IsoInside, maskIso)));
            Conf.Add("ray_in_r_0", HitStr(Physics2D.Raycast(IsoInside, Vector2.right, 0f, maskIso)));
            n = m_casterInside.Cast(Vector2.zero, filterIso, hits, 0.01f, true);
            Conf.Add("col_in", HitsStr(hits, n));
            n = m_rbInside.Cast(Vector2.zero, filterIso, hits, 0.01f);
            Conf.Add("rb_in", HitsStr(hits, n));
            Conf.Add("ray_isect_z0", HitStr(Physics2D.GetRayIntersection(rayZeroZ0, 10f, maskIso)));
            Conf.End();
            Physics2D.queriesStartInColliders = prevStartIn;

            // --- 9. Triggers, layer masks, and ContactFilter2D.useNormalAngle ---
            bool prevHitTrig = Physics2D.queriesHitTriggers;
            Vector2 trigInside = IsoTrigCenter + new Vector2(0.3f, 0.2f);
            Conf.Begin("filters");
            Physics2D.queriesHitTriggers = true;
            Conf.Add("box_trig_on", HitStr(Physics2D.BoxCast(trigInside, boxSize, 0f, Vector2.zero, 0.01f, maskIsoTrig)));
            Physics2D.queriesHitTriggers = false;
            Conf.Add("box_trig_off", HitStr(Physics2D.BoxCast(trigInside, boxSize, 0f, Vector2.zero, 0.01f, maskIsoTrig)));
            Physics2D.queriesHitTriggers = prevHitTrig;
            n = Physics2D.BoxCast(trigInside, boxSize, 0f, Vector2.zero, Filter(maskIsoTrig, true), hits, 0.01f);
            Conf.Add("cf_trig_on", HitNames(hits, n));
            n = Physics2D.BoxCast(trigInside, boxSize, 0f, Vector2.zero, Filter(maskIsoTrig, false), hits, 0.01f);
            Conf.Add("cf_trig_off", HitNames(hits, n));
            n = Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, Filter(maskIsoTrig, true), hits, 0.01f);
            Conf.Add("cf_wrong_mask", HitNames(hits, n));
            // Normal angle filtering on zero-dir casts:
            n = Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, NormalFilter(maskIso, 0f, 10f, false), hits, 0.01f);
            Conf.Add("box_na_0_10", HitNames(hits, n));
            n = Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, NormalFilter(maskIso, 80f, 100f, false), hits, 0.01f);
            Conf.Add("box_na_80_100", HitNames(hits, n));
            n = Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, NormalFilter(maskIso, 170f, 190f, false), hits, 0.01f);
            Conf.Add("box_na_170_190", HitNames(hits, n));
            n = Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, NormalFilter(maskIso, 0f, 10f, true), hits, 0.01f);
            Conf.Add("box_na_out_0_10", HitNames(hits, n));
            n = Physics2D.Raycast(IsoInside, Vector2.zero, NormalFilter(maskIso, 0f, 10f, false), hits, 0.01f);
            Conf.Add("ray_na_0_10", HitNames(hits, n));
            n = Physics2D.Raycast(IsoInside, Vector2.zero, NormalFilter(maskIso, 80f, 100f, false), hits, 0.01f);
            Conf.Add("ray_na_80_100", HitNames(hits, n));
            n = Physics2D.Raycast(IsoInside, Vector2.zero, NormalFilter(maskIso, 80f, 100f, true), hits, 0.01f);
            Conf.Add("ray_na_out_80_100", HitNames(hits, n));
            n = Physics2D.Raycast(IsoInside, Vector2.right, NormalFilter(maskIso, 80f, 100f, false), hits, 1f);
            Conf.Add("ray_r_na_80_100", HitNames(hits, n));
            n = Physics2D.Raycast(IsoInside, Vector2.right, NormalFilter(maskIso, 170f, 190f, false), hits, 1f);
            Conf.Add("ray_r_na_170_190", HitNames(hits, n));
            var nf = NormalFilter(maskIso, 80f, 100f, false);
            Conf.Add("cf_filter_zero", Conf.B(nf.IsFilteringNormalAngle(Vector2.zero)));
            Conf.End();

            // --- 10. Multi-hit ordering ---
            Conf.Begin("multi_hit");
            n = Physics2D.BoxCast(ClusterOrigin, boxSize, 0f, Vector2.zero, Filter(maskCluster, true), hits, 0.01f);
            Conf.Add("box_all", HitNames(hits, n));
            n = Physics2D.BoxCast(ClusterOrigin, boxSize, 0f, Vector2.zero, Filter(maskCluster, false), hits, 0.01f);
            Conf.Add("box_solid", HitNames(hits, n));
            n = Physics2D.Raycast(ClusterOrigin, Vector2.zero, Filter(maskCluster, true), hits, 0.01f);
            Conf.Add("ray_all", HitNames(hits, n));
            Conf.End();

            // --- 11. Tiny direction, NaN, Infinity ---
            Conf.Begin("edge_values");
            Conf.Add("box_tiny_1e6", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, new Vector2(1e-6f, 0f), 0.01f, maskIso)));
            Conf.Add("box_tiny_1e10", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, new Vector2(1e-10f, 0f), 0.01f, maskIso)));
            Conf.Add("box_tiny_1e25", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, new Vector2(1e-25f, 0f), 0.01f, maskIso)));
            Conf.Add("ray_tiny_1e6", HitStr(Physics2D.Raycast(IsoInside, new Vector2(1e-6f, 0f), 0.01f, maskIso)));
            Conf.Add("ray_tiny_1e25", HitStr(Physics2D.Raycast(IsoInside, new Vector2(1e-25f, 0f), 0.01f, maskIso)));
            Conf.Add("box_dir_nan", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, new Vector2(float.NaN, 0f), 0.01f, maskIso)));
            Conf.Add("box_dir_inf", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, new Vector2(float.PositiveInfinity, 0f), 0.01f, maskIso)));
            Conf.Add("box_orig_nan", HitStr(Physics2D.BoxCast(new Vector2(float.NaN, 0f), boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("box_orig_inf", HitStr(Physics2D.BoxCast(new Vector2(float.PositiveInfinity, 0f), boxSize, 0f, Vector2.zero, 0.01f, maskIso)));
            Conf.Add("box_dist_nan", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, float.NaN, maskIso)));
            Conf.Add("box_dist_ninf", HitStr(Physics2D.BoxCast(IsoInside, boxSize, 0f, Vector2.zero, float.NegativeInfinity, maskIso)));
            Conf.Add("ray_dir_nan", HitStr(Physics2D.Raycast(IsoInside, new Vector2(float.NaN, 0f), 0.01f, maskIso)));
            Conf.Add("ray_dir_inf", HitStr(Physics2D.Raycast(IsoInside, new Vector2(float.PositiveInfinity, 0f), 0.01f, maskIso)));
            Conf.Add("ray_dist_nan", HitStr(Physics2D.Raycast(IsoInside, Vector2.zero, float.NaN, maskIso)));
            n = m_casterInside.Cast(new Vector2(float.NaN, 0f), filterIso, hits, 0.01f, true);
            Conf.Add("col_dir_nan", HitsStr(hits, n));
            n = m_casterInside.Cast(new Vector2(float.PositiveInfinity, 0f), filterIso, hits, 0.01f, true);
            Conf.Add("col_dir_inf", HitsStr(hits, n));
            n = m_casterInside.Cast(Vector2.zero, filterIso, hits, float.NaN, true);
            Conf.Add("col_dist_nan", HitsStr(hits, n));
            Conf.End();
        }

        void FixedUpdate()
        {
            m_step++;
            if (m_step == 2) RunAll();
        }

        protected override void Step()
        {
            if (m_step >= 3) Finish();
        }
    }
}
