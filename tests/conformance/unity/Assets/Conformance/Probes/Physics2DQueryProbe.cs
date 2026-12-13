// Physics2D queries' layer and trigger filtering, and the order of their results, built in code (no scene data): a row
// of boxes on six layers, every fourth a trigger, each at its own z, queried with layer masks, with and without
// triggers, through the overlap, cast and raycast families and Collider2D.Overlap (radical's layer-pruned tree walk).
// Then, before any step, three boxes change layer and one becomes a trigger, and the same queries run again: what a
// query sees right after such a change, and after the next step.
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics2d-query")]
    public class Physics2DQueryProbe : Probe
    {
        static readonly int[] Layers = { 0, 1, 2, 4, 8, 9 };
        const int Count = 24;
        readonly List<BoxCollider2D> m_boxes = new List<BoxCollider2D>();
        Collider2D m_wide;
        int m_step;
        public override int Frames { get { return 10; } }

        void Awake()
        {
            Physics2D.gravity = Vector2.zero;
            for (int i = 0; i < Count; i++)
            {
                var go = new GameObject("B" + i);
                go.transform.SetParent(transform, false);
                // Each box its own z, so the overlaps' order (by z) has no ties.
                go.transform.position = new Vector3(300f + i, 0f, ((i * 7) % Count) * 0.1f - 1.2f);
                go.layer = Layers[i % Layers.Length];
                var box = go.AddComponent<BoxCollider2D>();
                box.size = new Vector2(0.8f, 0.8f);
                box.isTrigger = i % 4 == 3;
                m_boxes.Add(box);
            }
            // A wide box on a kinematic body of its own, over boxes 4..15, for Collider2D.Overlap.
            var wide = new GameObject("Wide");
            wide.transform.SetParent(transform, false);
            wide.transform.position = new Vector3(309.5f, 0.5f, 0f);
            wide.layer = 10;
            wide.AddComponent<Rigidbody2D>().bodyType = RigidbodyType2D.Kinematic;
            var wb = wide.AddComponent<BoxCollider2D>();
            wb.size = new Vector2(12f, 0.5f);
            m_wide = wb;
        }

        static ContactFilter2D Filter(int mask, bool triggers)
        {
            var f = new ContactFilter2D();
            f.SetLayerMask(mask);
            f.useTriggers = triggers;
            return f;
        }

        static string Names(List<Collider2D> list)
        {
            var names = new List<string>();
            foreach (Collider2D c in list) names.Add(c.name);
            return string.Join(",", names.ToArray());
        }

        static string Names(Collider2D[] arr, int n)
        {
            var names = new List<string>();
            for (int i = 0; i < n; i++) names.Add(arr[i].name);
            return string.Join(",", names.ToArray());
        }

        // Ray hits with their distances; shape casts' by name only (their distances are another matter: Unity's stop
        // 0.005 farther than Radical's).
        static string Hits(RaycastHit2D[] hits, int n, bool distances = true)
        {
            var parts = new List<string>();
            for (int i = 0; i < n; i++)
                parts.Add(distances ? hits[i].collider.name + "@" + Conf.P(hits[i].distance) : hits[i].collider.name);
            return string.Join(",", parts.ToArray());
        }

        void Log(string when)
        {
            var list = new List<Collider2D>();
            var arr = new Collider2D[Count + 1];
            var hits = new RaycastHit2D[Count + 1];
            Vector2 center = new Vector2(311.5f, 0f), size = new Vector2(24f, 1f);

            Conf.Begin("overlap_box");
            Conf.Add("when", when);
            Physics2D.OverlapBox(center, size, 0f, Filter((1 << 0) | (1 << 8), true), list);
            Conf.Add("l0_8", Names(list));
            Physics2D.OverlapBox(center, size, 0f, Filter((1 << 0) | (1 << 8), false), list);
            Conf.Add("l0_8_solid", Names(list));
            Collider2D[] all = Physics2D.OverlapBoxAll(center, size, 0f, (1 << 4) | (1 << 9));
            Conf.Add("l4_9_all", Names(all, all.Length));
            Conf.End();

            Conf.Begin("overlap_other");
            Conf.Add("when", when);
            Physics2D.queriesHitTriggers = false;
            all = Physics2D.OverlapBoxAll(center, size, 0f, (1 << 1) | (1 << 2));
            Physics2D.queriesHitTriggers = true;
            Conf.Add("l1_2_no_triggers", Names(all, all.Length));
            int n = Physics2D.OverlapCircle(new Vector2(306f, 0f), 3.2f, Filter(1 << 2, true), arr);
            Conf.Add("circle_l2", Names(arr, n));
            n = m_wide.Overlap(Filter((1 << 0) | (1 << 4), true), list);
            Conf.Add("collider_l0_4", Names(list));
            n = m_wide.Overlap(Filter((1 << 0) | (1 << 4), false), list);
            Conf.Add("collider_l0_4_solid", Names(list));
            Conf.Add("point_hit", Physics2D.OverlapPoint(new Vector2(304f, 0f), 1 << 8) != null ? "yes" : "no");
            Conf.Add("point_miss", Physics2D.OverlapPoint(new Vector2(304f, 0f), 1 << 9) != null ? "yes" : "no");
            Conf.End();

            Conf.Begin("ray");
            Conf.Add("when", when);
            n = Physics2D.Raycast(new Vector2(298f, 0f), Vector2.right, Filter((1 << 1) | (1 << 8), true), hits, 30f);
            Conf.Add("all_l1_8", Hits(hits, n));
            n = Physics2D.Raycast(new Vector2(298f, 0f), Vector2.right, Filter((1 << 1) | (1 << 8), false), hits, 30f);
            Conf.Add("all_l1_8_solid", Hits(hits, n));
            RaycastHit2D first = Physics2D.Raycast(new Vector2(298f, 0f), Vector2.right, 30f, 1 << 9);
            Conf.Add("first_l9", first.collider != null ? first.collider.name + "@" + Conf.P(first.distance) : "none");
            n = Physics2D.BoxCast(new Vector2(298f, 0f), new Vector2(0.5f, 0.5f), 0f, Vector2.right,
                Filter((1 << 0) | (1 << 9), true), hits, 30f);
            Conf.Add("box_l0_9", Hits(hits, n, false));
            n = Physics2D.CircleCast(new Vector2(298f, 0f), 0.25f, Vector2.right, Filter(1 << 4, false), hits, 30f);
            Conf.Add("circle_l4_solid", Hits(hits, n, false));
            Conf.End();
        }

        void FixedUpdate()
        {
            m_step++;
            if (m_step == 2)
            {
                Log("before");
                // Boxes 0, 6 and 13 move to layer 8, box 1 becomes a trigger, box 3 a solid; queried before any step.
                m_boxes[0].gameObject.layer = 8;
                m_boxes[6].gameObject.layer = 8;
                m_boxes[13].gameObject.layer = 8;
                m_boxes[1].isTrigger = true;
                m_boxes[3].isTrigger = false;
                Log("changed");
            }
            if (m_step == 3) Log("stepped");
        }

        protected override void Step()
        {
            if (m_step >= 4) Finish();
        }
    }
}
