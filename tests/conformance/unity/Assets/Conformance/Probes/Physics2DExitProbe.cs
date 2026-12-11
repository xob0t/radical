// Contact and trigger exits when one side goes away (Physics2DExitLog.cs logs every side's messages). Four pairs, far
// apart, each a survivor and a victim, every object with a Rigidbody2D and the logger. Pair k (0-3) is activated at
// frame k, loses its victim at frame 5 + k and gets it back at frame 10 + k, so no two pairs have messages in one step
// (the order of several pairs' messages in one step is another rule):
//   A  ZoneA (static trigger, survivor)     VisitorA (dynamic, no gravity, victim)
//   B  ZoneB (static trigger, victim)       VisitorB (dynamic, no gravity, survivor)
//   C  FloorC (static, survivor)            BoxC (dynamic, resting on it, victim)
//   D  FloorD (static, victim)              BoxD (dynamic, resting on it, survivor)
// Case "<how>-<when>[-off]": every victim goes the same way, from the probe's Update ("update") or from its first
// FixedUpdate step of the frame ("fixed"), or from the first Enter message of its pair, whichever side gets it first
// ("enter"; back from Update); "-off" runs with Physics2D.callbacksOnDisable false.
//   destroy-collider  Destroy(victim's collider)
//   destroy-object    Destroy(victim's GameObject)
//   destroy-immediate DestroyImmediate(victim's GameObject)
//   deactivate        victim.SetActive(false), then back on
//   disable-collider  collider.enabled = false, then back on
//   unsimulate        rigidbody.simulated = false, then back on
// Right after a removal, how many colliders a point query finds at the pair's overlap ("overlap n").
// The probe marks each pass ("fixed F.s", "frame F", "late F"), so where each message lands shows its step and phase.
// Each message line names the receiver, whether its script reads null, and `other` (a trigger's Collider2D, or a
// collision's collider/rigidbody/otherCollider) by the name the probe gave its instance id, "(dead)" when it reads
// null and "null" when it is C#'s null.
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics2d-exit")]
    public class Physics2DExitProbe : Probe
    {
        public static Physics2DExitProbe Instance;
        static readonly Dictionary<int, string> s_names = new Dictionary<int, string>();
        readonly List<GameObject> m_pairs = new List<GameObject>();
        readonly List<GameObject> m_victims = new List<GameObject>();
        readonly List<Vector2> m_points = new List<Vector2>();
        // Each pair's members to its victim ("enter": removed once, from the pair's first Enter message).
        readonly Dictionary<GameObject, GameObject> m_victimOf = new Dictionary<GameObject, GameObject>();
        string m_how, m_when;
        int m_step;

        public override int Frames { get { return 15; } }

        void Awake()
        {
            Instance = this;
            string c = Conf.Case;
            bool off = c.EndsWith("-off");
            if (off) c = c.Substring(0, c.Length - 4);
            int dash = c.LastIndexOf('-');
            m_how = c.Substring(0, dash);
            m_when = c.Substring(dash + 1);
            Physics2D.callbacksOnDisable = !off;
            Physics2D.gravity = new Vector2(0f, -10f);

            Trigger("ZoneA", "VisitorA", 0f, false);
            Trigger("ZoneB", "VisitorB", 10f, true);
            Collision("FloorC", "BoxC", 20f, false);
            Collision("FloorD", "BoxD", 30f, true);
        }

        Transform NewPair(string name, Vector2 point)
        {
            var root = new GameObject(name);
            root.SetActive(false);
            root.transform.SetParent(transform, false);
            m_pairs.Add(root);
            m_points.Add(point);
            return root.transform;
        }

        void Trigger(string zone, string visitor, float x, bool zoneIsVictim)
        {
            Transform root = NewPair("Pair" + zone.Substring(4), new Vector2(x, 0f));
            Rigidbody2D z = Body(root, zone, new Vector2(x, 0f), RigidbodyType2D.Static);
            Register(z.gameObject.AddComponent<BoxCollider2D>(), zone);
            z.GetComponent<BoxCollider2D>().isTrigger = true;
            Rigidbody2D v = Body(root, visitor, new Vector2(x, 0f), RigidbodyType2D.Dynamic);
            v.gravityScale = 0f;
            Register(v.gameObject.AddComponent<BoxCollider2D>(), visitor).size = new Vector2(0.5f, 0.5f);
            Pair(z.gameObject, v.gameObject, zoneIsVictim);
        }

        void Collision(string floor, string box, float x, bool floorIsVictim)
        {
            Transform root = NewPair("Pair" + floor.Substring(5), new Vector2(x, 0.495f));
            Rigidbody2D f = Body(root, floor, new Vector2(x, 0f), RigidbodyType2D.Static);
            Register(f.gameObject.AddComponent<BoxCollider2D>(), floor).size = new Vector2(4f, 1f);
            Rigidbody2D b = Body(root, box, new Vector2(x, 0.99f), RigidbodyType2D.Dynamic);
            Register(b.gameObject.AddComponent<BoxCollider2D>(), box);
            Pair(f.gameObject, b.gameObject, floorIsVictim);
        }

        void Pair(GameObject first, GameObject second, bool firstIsVictim)
        {
            GameObject victim = firstIsVictim ? first : second;
            m_victims.Add(victim);
            m_victimOf[first] = victim;
            m_victimOf[second] = victim;
        }

        Rigidbody2D Body(Transform parent, string name, Vector2 at, RigidbodyType2D type)
        {
            var go = new GameObject(name);
            go.transform.SetParent(parent, false);
            go.transform.position = at;
            var rb = go.AddComponent<Rigidbody2D>();
            rb.bodyType = type;
            rb.sleepMode = RigidbodySleepMode2D.NeverSleep;
            s_names[go.GetInstanceID()] = name;
            s_names[rb.GetInstanceID()] = name + ".rb";
            go.AddComponent<Physics2DExitLog>();
            return rb;
        }

        static BoxCollider2D Register(BoxCollider2D c, string name)
        {
            s_names[c.GetInstanceID()] = name + ".col";
            return c;
        }

        // An object as the probe named it: "(dead)" when it reads null, "null" for C#'s null.
        public static string Who(Object o)
        {
            if (ReferenceEquals(o, null)) return "null";
            string n;
            if (!s_names.TryGetValue(o.GetInstanceID(), out n)) n = "?";
            return o == null ? n + "(dead)" : n;
        }

        public bool Logging { get { return !Conf.Done; } }

        void Remove(int k, string from)
        {
            Conf.Line("remove " + m_how + " " + m_victims[k].name + " from " + from);
            RemoveOne(m_victims[k]);
            Conf.Line("removed");
            Conf.Line("overlap " + Physics2D.OverlapPointAll(m_points[k]).Length);
        }

        // "enter": the logger's Enter message removes its pair's victim, once.
        public void Entered(GameObject receiver, string what)
        {
            GameObject v;
            if (m_when != "enter" || !m_victimOf.TryGetValue(receiver, out v)) return;
            m_victimOf.Remove(receiver);
            foreach (GameObject g in new List<GameObject>(m_victimOf.Keys))
                if (m_victimOf[g] == v) m_victimOf.Remove(g);
            Conf.Line("remove " + m_how + " from " + what + " of " + receiver.name);
            RemoveOne(v);
            Conf.Line("removed");
        }

        void RemoveOne(GameObject v)
        {
            {
                switch (m_how)
                {
                    case "destroy-collider": Destroy(v.GetComponent<Collider2D>()); break;
                    case "destroy-object": Destroy(v); break;
                    case "destroy-immediate": DestroyImmediate(v); break;
                    case "deactivate": v.SetActive(false); break;
                    case "disable-collider": v.GetComponent<Collider2D>().enabled = false; break;
                    case "unsimulate": v.GetComponent<Rigidbody2D>().simulated = false; break;
                }
            }
        }

        void Restore(int k)
        {
            GameObject v = m_victims[k];
            switch (m_how)
            {
                case "deactivate": v.SetActive(true); break;
                case "disable-collider": v.GetComponent<Collider2D>().enabled = true; break;
                case "unsimulate": v.GetComponent<Rigidbody2D>().simulated = true; break;
                default: return;
            }
            Conf.Line("restored " + v.name);
        }

        void FixedUpdate()
        {
            // Frame is the last Update's: the steps before frame N's Update are logged as frame N.
            m_step++;
            if (Logging) Conf.Line("fixed " + (Frame + 1) + "." + m_step);
            int f = Frame + 1;
            if (m_step == 1 && m_when == "fixed")
            {
                if (f >= 5 && f < 9) Remove(f - 5, "FixedUpdate");
                if (f >= 10 && f < 14) Restore(f - 10);
            }
        }

        protected override void Step()
        {
            m_step = 0;
            Conf.Line("frame " + Frame);
            if (Frame < 4)
            {
                m_pairs[Frame].SetActive(true);
                Conf.Line("activated " + m_pairs[Frame].name);
            }
            if (Frame >= 5 && Frame < 9 && m_when == "update") Remove(Frame - 5, "Update");
            if (Frame >= 10 && Frame < 14 && (m_when == "update" || m_when == "enter")) Restore(Frame - 10);
            if (Frame == 14) Finish();
        }

        void LateUpdate()
        {
            if (Logging) Conf.Line("late " + Frame);
        }
    }
}
