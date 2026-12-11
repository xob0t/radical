// SpringJoint2D, built in code (no scene data), one case per behaviour:
// - collision: Joint2D.enableCollision off keeps the two joined bodies from touching (a trigger on one, a solid on the
//   other), and with no connected body keeps the body from every collider without a Rigidbody2D (Unity's static ground
//   body); on, both touch. A third, unjoined body still touches the joined one;
// - autoconfig: a SpringJoint2D added at run time: its defaults, the connected anchor and distance it configures
//   (anchor set, a scaled body, another connected body), when (at once, not later), and what a script's own values do;
// - break: breakForce exceeded under gravity, with each JointBreakAction2D: OnJointBreak2D, and the joint afterwards;
// - spring: positions of bodies hung on springs (frequency and damping ratio), centred and off-centre (the anchor's
//   leverage), and one whose mass changes half way.
// Positions, anchors and distances are logged to 1e-4 units (Conf.P).
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("joint")]
    public class JointProbe : Probe
    {
        public static JointProbe Instance;
        int m_step;
        public int StepCount { get { return m_step; } }
        public override int Frames { get { return 40; } }

        // collision: the contacts of the step before, sorted (callback order differs between engines).
        readonly List<string> m_contacts = new List<string>();
        SpringJoint2D m_auto, m_late;
        Rigidbody2D m_autoOther;
        readonly List<SpringJoint2D> m_breakers = new List<SpringJoint2D>();
        readonly List<Rigidbody2D> m_springs = new List<Rigidbody2D>();

        void Awake()
        {
            Instance = this;
            Physics2D.gravity = Conf.Case == "break" || Conf.Case == "spring" ? new Vector2(0f, -9.81f) : Vector2.zero;
            if (Conf.Case == "collision") Collision();
            else if (Conf.Case == "autoconfig") AutoConfig();
            else if (Conf.Case == "break") Break();
            else if (Conf.Case == "spring") Spring();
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

        GameObject Static(string name, Vector2 at, Vector2 size, bool trigger)
        {
            var go = new GameObject(name);
            go.transform.SetParent(transform, false);
            go.transform.position = at;
            var c = go.AddComponent<BoxCollider2D>();
            c.size = size;
            c.isTrigger = trigger;
            return go;
        }

        public void Contact(string kind, Collider2D self, Collider2D other)
        {
            m_contacts.Add(kind + " " + self.name + "/" + other.name);
        }

        void Collision()
        {
            // Joined pair: a trigger body joined to a solid one at its own distance (no pull), enableCollision off, and
            // an unjoined solid body overlapping the trigger too.
            Rigidbody2D a = Body("PairA", new Vector2(0f, 0f), RigidbodyType2D.Dynamic);
            a.gameObject.AddComponent<BoxCollider2D>().isTrigger = true;
            a.gameObject.AddComponent<JointContactLog>();
            Rigidbody2D b = Body("PairB", new Vector2(0.5f, 0f), RigidbodyType2D.Kinematic);
            b.gameObject.AddComponent<BoxCollider2D>();
            Rigidbody2D c = Body("PairC", new Vector2(-0.5f, 0f), RigidbodyType2D.Kinematic);
            c.gameObject.AddComponent<BoxCollider2D>();
            SpringJoint2D j = a.gameObject.AddComponent<SpringJoint2D>();
            j.connectedBody = b;
            j.autoConfigureDistance = false;
            j.distance = 0.5f;
            j.enableCollision = false;

            // Held to the world, overlapping a solid and a trigger without a Rigidbody2D: off, then on.
            for (int i = 0; i < 2; i++)
            {
                bool on = i == 1;
                float x = 100f + 100f * i;
                string tag = on ? "On" : "Off";
                Static("Floor" + tag, new Vector2(x, 0f), new Vector2(4f, 1f), false);
                Static("Zone" + tag, new Vector2(x, 0.5f), new Vector2(1f, 1f), true);
                Rigidbody2D h = Body("Hung" + tag, new Vector2(x, 0.8f), RigidbodyType2D.Dynamic);
                h.gameObject.AddComponent<BoxCollider2D>();
                h.gameObject.AddComponent<JointContactLog>();
                SpringJoint2D w = h.gameObject.AddComponent<SpringJoint2D>();
                w.enableCollision = on;
            }
        }

        void LogJoint(string tag, SpringJoint2D j)
        {
            Conf.Begin("joint");
            Conf.Add("step", m_step);
            Conf.Add("at", tag);
            Conf.Add("autoAnchor", Conf.B(j.autoConfigureConnectedAnchor));
            Conf.Add("autoDistance", Conf.B(j.autoConfigureDistance));
            Conf.Add("anchor", Conf.P(j.anchor.x) + "," + Conf.P(j.anchor.y));
            Conf.Add("connectedAnchor", Conf.P(j.connectedAnchor.x) + "," + Conf.P(j.connectedAnchor.y));
            Conf.Add("distance", Conf.P(j.distance));
            Conf.Add("connected", j.connectedBody != null ? j.connectedBody.name : "none");
            Conf.End();
        }

        void AutoConfig()
        {
            Rigidbody2D rb = Body("Auto", new Vector2(2f, 3f), RigidbodyType2D.Dynamic);
            rb.transform.localScale = new Vector3(2f, 1f, 1f);
            rb.gameObject.AddComponent<BoxCollider2D>();
            m_autoOther = Body("Other", new Vector2(2f, 6f), RigidbodyType2D.Static);
            m_autoOther.transform.localScale = new Vector3(2f, 2f, 1f);
            m_auto = rb.gameObject.AddComponent<SpringJoint2D>();
            Conf.Begin("defaults");
            Conf.Add("frequency", Conf.F(m_auto.frequency));
            Conf.Add("dampingRatio", Conf.F(m_auto.dampingRatio));
            Conf.Add("breakForce", Conf.F(m_auto.breakForce));
            Conf.Add("breakTorque", Conf.F(m_auto.breakTorque));
            Conf.Add("breakAction", m_auto.breakAction.ToString());
            Conf.Add("enableCollision", Conf.B(m_auto.enableCollision));
            Conf.End();
            LogJoint("added", m_auto);
            m_auto.anchor = new Vector2(0.5f, 0f);
            LogJoint("anchor set", m_auto);
        }

        void StepAutoConfig()
        {
            SpringJoint2D j = m_auto;
            switch (m_step)
            {
                case 1: LogJoint("step", j); break;
                case 2:
                    j.connectedBody = m_autoOther;
                    LogJoint("connected", j);
                    break;
                case 3: LogJoint("step", j); break;
                case 4:
                    j.autoConfigureDistance = false;
                    j.distance = 1.5f;
                    LogJoint("distance set", j);
                    break;
                case 5: LogJoint("step", j); break;
                case 6:
                    j.autoConfigureConnectedAnchor = false;
                    j.connectedAnchor = Vector2.zero;
                    LogJoint("connected anchor set", j);
                    break;
                case 7: LogJoint("step", j); break;
                case 8:
                    j.autoConfigureDistance = true;
                    LogJoint("auto distance on", j);
                    break;
                case 9: LogJoint("step", j); break;
                case 10:
                    j.autoConfigureConnectedAnchor = true;
                    LogJoint("auto anchor on", j);
                    break;
                case 11: LogJoint("step", j); break;
                case 12:
                    // Configured when set, from where the bodies are then: a move right after doesn't change it.
                    j.anchor = new Vector2(0.25f, 0f);
                    j.transform.position += new Vector3(1f, 0f, 0f);
                    LogJoint("anchor set, then moved", j);
                    break;
                case 13: LogJoint("step", j); break;
                case 14:
                {
                    // A joint added, then its body moved in the same frame.
                    Rigidbody2D late = Body("Late", new Vector2(-5f, 0f), RigidbodyType2D.Dynamic);
                    late.gameObject.AddComponent<BoxCollider2D>();
                    m_late = late.gameObject.AddComponent<SpringJoint2D>();
                    late.transform.position = new Vector3(-7f, 0f, 0f);
                    LogJoint("added, then moved", m_late);
                    break;
                }
                case 15: LogJoint("step", m_late); break;
            }
        }

        void Break()
        {
            // Unit boxes (mass 1) hung rigidly 1 below a point of the world; gravity pulls ~9.81 N against a break force
            // of 5.
            JointBreakAction2D[] actions =
            {
                JointBreakAction2D.Ignore, JointBreakAction2D.CallbackOnly, JointBreakAction2D.Disable,
                JointBreakAction2D.Destroy
            };
            for (int i = 0; i < actions.Length; i++)
            {
                float x = 10f * i;
                Rigidbody2D rb = Body("Box" + actions[i], new Vector2(x, 0f), RigidbodyType2D.Dynamic);
                rb.gameObject.AddComponent<BoxCollider2D>();
                rb.constraints = RigidbodyConstraints2D.FreezeRotation;
                rb.gameObject.AddComponent<JointBreakLog>();
                SpringJoint2D j = rb.gameObject.AddComponent<SpringJoint2D>();
                j.autoConfigureConnectedAnchor = false;
                j.connectedAnchor = new Vector2(x, 1f);
                j.autoConfigureDistance = false;
                j.distance = 1f;
                j.frequency = 0f;
                j.breakForce = 5f;
                j.breakAction = actions[i];
                m_breakers.Add(j);
            }
        }

        void StepBreak()
        {
            if (m_step < 1 || m_step > 5) return;
            foreach (SpringJoint2D j in m_breakers)
            {
                Conf.Begin("after");
                Conf.Add("step", m_step);
                Conf.Add("action", j != null ? j.breakAction.ToString() : "?");
                bool alive = j != null;
                Conf.Add("alive", Conf.B(alive));
                Conf.Add("enabled", Conf.B(alive && j.enabled));
                Conf.End();
            }
        }

        public void Broke(Joint2D j)
        {
            Conf.Begin("broke");
            Conf.Add("step", m_step);
            Conf.Add("joint", j.name);
            Conf.Add("action", j.breakAction.ToString());
            Conf.Add("enabled", Conf.B(j.enabled));
            Conf.End();
        }

        void Spring()
        {
            // Centred, frozen rotation; off-centre anchor with rotation free; centred with its mass changed at step 12.
            for (int i = 0; i < 3; i++)
            {
                float x = 10f * i;
                Rigidbody2D rb = Body("Spring" + i, new Vector2(x, 0f), RigidbodyType2D.Dynamic);
                rb.gameObject.AddComponent<BoxCollider2D>();
                if (i != 1) rb.constraints = RigidbodyConstraints2D.FreezeRotation;
                SpringJoint2D j = rb.gameObject.AddComponent<SpringJoint2D>();
                j.anchor = i == 1 ? new Vector2(0.4f, 0f) : Vector2.zero;
                j.autoConfigureConnectedAnchor = false;
                j.connectedAnchor = new Vector2(x + j.anchor.x, 1f);
                j.autoConfigureDistance = false;
                j.distance = 1f;
                j.frequency = 2f;
                j.dampingRatio = 0.1f;
                m_springs.Add(rb);
            }
        }

        void StepSpring()
        {
            if (m_step == 12)
            {
                Rigidbody2D rb = m_springs[2];
                rb.useAutoMass = false;
                rb.mass = 4f;
            }
            if (m_step < 1 || m_step > 30) return;
            foreach (Rigidbody2D rb in m_springs)
            {
                Conf.Begin("spring");
                Conf.Add("step", m_step);
                Conf.Add("body", rb.name);
                Conf.Add("x", Conf.P(rb.position.x));
                Conf.Add("y", Conf.P(rb.position.y));
                Conf.Add("angle", Conf.P(rb.rotation * Mathf.Deg2Rad));  // radians: 1e-4 of a degree is float noise at 100
                Conf.End();
            }
        }

        // Before each step: what the previous one did.
        void FixedUpdate()
        {
            if (m_contacts.Count > 0)
            {
                m_contacts.Sort(System.StringComparer.Ordinal);
                foreach (string c in m_contacts) Conf.Line("contact step=" + m_step + " " + c);
                m_contacts.Clear();
            }
            if (Conf.Case == "autoconfig") StepAutoConfig();
            else if (Conf.Case == "break") StepBreak();
            else if (Conf.Case == "spring") StepSpring();
            m_step++;
        }

        protected override void Step()
        {
            if (m_step >= 32) Finish();
        }
    }
}
