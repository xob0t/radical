// Physics2D, built in code (no scene data):
// - tunnel: two fast circles at a thin static wall, one Discrete and one Continuous (radical#433: only a pair with a
//   Continuous body gets a time-of-impact pass, so the Discrete one goes through);
// - overlap: Collider2D.Overlap leaves out the colliders on the caller's own Rigidbody2D;
// - trigger: a kinematic body moving through a trigger, with the step of each enter/stay/exit message.
// Positions are logged to 1e-4 units (Conf.P).
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics2d")]
    public class Physics2DProbe : Probe
    {
        Rigidbody2D m_discrete, m_continuous, m_mover;
        Collider2D m_overlapA;
        int m_step;
        public override int Frames { get { return 30; } }

        public static Physics2DProbe Instance;

        void Awake()
        {
            Instance = this;
            Physics2D.gravity = Vector2.zero;

            // tunnel: wall at x = 5, 0.1 thick.
            Body("Wall", new Vector2(5f, 0f), RigidbodyType2D.Static).gameObject.AddComponent<BoxCollider2D>().size =
                new Vector2(0.1f, 20f);
            m_discrete = Body("Discrete", new Vector2(0f, -2f), RigidbodyType2D.Dynamic);
            m_discrete.gameObject.AddComponent<CircleCollider2D>().radius = 0.25f;
            m_discrete.collisionDetectionMode = CollisionDetectionMode2D.Discrete;
            m_discrete.linearVelocity = new Vector2(100f, 0f);
            m_continuous = Body("Continuous", new Vector2(0f, 2f), RigidbodyType2D.Dynamic);
            m_continuous.gameObject.AddComponent<CircleCollider2D>().radius = 0.25f;
            m_continuous.collisionDetectionMode = CollisionDetectionMode2D.Continuous;
            m_continuous.linearVelocity = new Vector2(100f, 0f);

            // overlap: one body with two overlapping boxes, and another body's box over them, far from the rest.
            Rigidbody2D own = Body("Own", new Vector2(100f, 0f), RigidbodyType2D.Kinematic);
            m_overlapA = own.gameObject.AddComponent<BoxCollider2D>();
            BoxCollider2D b = own.gameObject.AddComponent<BoxCollider2D>();
            b.offset = new Vector2(0.5f, 0f);
            Rigidbody2D other = Body("Other", new Vector2(100.5f, 0.5f), RigidbodyType2D.Kinematic);
            other.gameObject.AddComponent<BoxCollider2D>();

            // trigger: a 1x1 trigger at x = 200 and a kinematic box moving through it at 10 units/s.
            Body("Zone", new Vector2(200f, 0f), RigidbodyType2D.Static).gameObject.AddComponent<BoxCollider2D>()
                .isTrigger = true;
            m_mover = Body("Mover", new Vector2(198f, 0f), RigidbodyType2D.Kinematic);
            m_mover.gameObject.AddComponent<BoxCollider2D>().size = new Vector2(0.5f, 0.5f);
            m_mover.useFullKinematicContacts = true;
            m_mover.linearVelocity = new Vector2(10f, 0f);
            m_mover.gameObject.AddComponent<TriggerLog>();
        }

        Rigidbody2D Body(string name, Vector2 at, RigidbodyType2D type)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = at;
            var rb = go.AddComponent<Rigidbody2D>();
            rb.bodyType = type;
            return rb;
        }

        public int StepCount { get { return m_step; } }

        void FixedUpdate()
        {
            m_step++;
            if (m_step == 3)
            {
                var results = new List<Collider2D>();
                int n = m_overlapA.Overlap(ContactFilter2D.noFilter, results);
                var names = new List<string>();
                foreach (Collider2D c in results) names.Add(c.name);
                names.Sort(System.StringComparer.Ordinal);
                Conf.Begin("overlap");
                Conf.Add("count", n);
                Conf.Add("names", string.Join(",", names.ToArray()));
                Conf.End();
                Collider2D[] arr = new Collider2D[8];
                Conf.Begin("overlap_point");
                Conf.Add("count", Physics2D.OverlapPoint(new Vector2(100.25f, 0.25f), ContactFilter2D.noFilter, arr));
                Conf.End();
            }
            if (m_step > 8) return;
            Conf.Begin("tunnel");
            Conf.Add("step", m_step);
            Conf.Add("discrete", Conf.P(m_discrete.position.x));
            Conf.Add("continuous", Conf.P(m_continuous.position.x));
            Conf.Add("dvx", Conf.P(m_discrete.linearVelocity.x));
            Conf.Add("cvx", Conf.P(m_continuous.linearVelocity.x));
            Conf.End();
        }

        protected override void Step()
        {
            if (m_step >= 16) Finish();
        }
    }
}
