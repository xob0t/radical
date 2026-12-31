using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("integration-platformer")]
    public class PlatformerProbe : Probe
    {
        Rigidbody2D m_player, m_lift;
        BoxCollider2D m_ledge;
        Animator m_actor;
        Transform m_pose;
        Collider2D m_floor;
        int m_tick, m_stays;
        bool m_respawn;

        public override int Frames { get { return 128; } }

        static BoxCollider2D Box(string name, float x, float y, float width)
        {
            var go = new GameObject(name);
            go.transform.position = new Vector2(x, y);
            var box = go.AddComponent<BoxCollider2D>();
            box.size = new Vector2(width, 0.2f);
            return box;
        }

        void Awake()
        {
            Physics2D.gravity = new Vector2(0f, -20f);
            Physics2D.callbacksOnDisable = true;
            m_actor = GetComponent<Animator>();
            m_pose = transform.Find("Body");
            m_lift = Box("Lift", 0f, -0.1f, 2.4f).gameObject.AddComponent<Rigidbody2D>();
            m_lift.bodyType = RigidbodyType2D.Kinematic;
            Box("Ceiling", 2f, 2.85f, 6f);
            m_ledge = Box("Ledge", 3f, 1.2f, 5f);
            m_ledge.gameObject.AddComponent<PlatformEffector2D>().useOneWay = true;
            m_ledge.usedByEffector = true;
            Box("Pit", 3f, -0.8f, 6f).isTrigger = true;

            transform.position = new Vector2(-0.2f, 1.2f);
            m_player = gameObject.AddComponent<Rigidbody2D>();
            m_player.freezeRotation = true;
            m_player.interpolation = RigidbodyInterpolation2D.Interpolate;
            m_player.sleepMode = RigidbodySleepMode2D.NeverSleep;
            gameObject.AddComponent<BoxCollider2D>().size = new Vector2(0.4f, 0.5f);
        }

        void FixedUpdate()
        {
            m_tick++;
            if (m_tick >= 20 && m_tick < 40)
                m_lift.MovePosition(m_lift.position + new Vector2(0.02f, 0f));
            if (m_tick >= 30 && m_tick < 42 && m_floor != null)
                m_player.linearVelocity = new Vector2(2.5f, m_player.linearVelocity.y);
            if (m_tick == 42 && m_floor != null)
                m_player.linearVelocity = new Vector2(4f, 11.5f);
            if (m_tick == 92) m_ledge.enabled = false;
            if (m_respawn)
            {
                m_respawn = false;
                m_player.position = new Vector2(0f, 0.8f);
                m_player.linearVelocity = Vector2.zero;
                Conf.Line("respawn tick=" + m_tick);
            }
        }

        void OnCollisionEnter2D(Collision2D c)
        {
            Vector2 n = c.GetContact(0).normal;
            Conf.Line("enter tick=" + m_tick + " other=" + c.collider.name + " normal=" + Conf.P(n.x) + "," + Conf.P(n.y));
            if (n.y > 0.5f) m_floor = c.collider;
        }

        void OnCollisionStay2D(Collision2D c)
        {
            if (c.collider == m_floor) m_stays++;
        }

        void OnCollisionExit2D(Collision2D c)
        {
            Conf.Line("exit tick=" + m_tick + " other=" + c.collider.name);
            if (m_floor == c.collider) m_floor = null;
        }

        void OnTriggerEnter2D(Collider2D other)
        {
            Conf.Line("trigger tick=" + m_tick + " other=" + other.name);
            m_respawn = true;
        }

        protected override void Step()
        {
            m_actor.SetBool("Grounded", m_floor != null);
            if (m_tick >= 120) Finish();
        }

        void LateUpdate()
        {
            if (m_tick % 5 != 0 && m_tick != 42 && m_tick != 92) return;
            var state = m_actor.GetCurrentAnimatorStateInfo(0);
            Conf.Begin("frame");
            Conf.Add("tick", m_tick);
            Conf.Add("lift", Conf.P(m_lift.position.x));
            Conf.Add("x", Conf.P(m_player.position.x));
            Conf.Add("y", Conf.P(m_player.position.y));
            Conf.Add("shownY", Conf.P(transform.position.y));
            Conf.Add("vx", Conf.P(m_player.linearVelocity.x));
            Conf.Add("vy", Conf.P(m_player.linearVelocity.y));
            Conf.Add("floor", m_floor == null ? "-" : m_floor.name);
            Conf.Add("stays", m_stays);
            Conf.Add("state", state.IsName("Ground") ? "Ground" : state.IsName("Air") ? "Air" : "?");
            Conf.Add("pose", Conf.P(m_pose.localPosition.x));
            Conf.End();
        }
    }
}
