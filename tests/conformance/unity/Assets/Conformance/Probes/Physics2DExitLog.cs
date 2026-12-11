// The physics2d-exit probe's message logger (Physics2DExitProbe.cs): every trigger and collision message its
// GameObject receives, with `other` by name, and its own OnDisable and OnDestroy.
using UnityEngine;

namespace RadicalConformance
{
    public class Physics2DExitLog : MonoBehaviour
    {
        string m_name;

        void Awake() { m_name = name; }

        void Begin(string what)
        {
            Conf.Begin("msg");
            Conf.Add("to", m_name);
            Conf.Add("event", what);
            // A script the engine has destroyed reads null; its GameObject is not read then.
            if (this == null) Conf.Add("self", "dead");
            else Conf.Add("self", gameObject.activeInHierarchy ? "active" : "inactive");
        }

        void Trigger(string what, Collider2D other)
        {
            if (!Physics2DExitProbe.Instance.Logging) return;
            Begin(what);
            Conf.Add("other", Physics2DExitProbe.Who(other));
            Conf.End();
            if (what == "trigger-enter") Physics2DExitProbe.Instance.Entered(gameObject, what);
        }

        void Collision(string what, Collision2D c)
        {
            if (!Physics2DExitProbe.Instance.Logging) return;
            Begin(what);
            if (c == null)
            {
                Conf.Add("collision", "null");
                Conf.End();
                return;
            }
            Conf.Add("collider", Physics2DExitProbe.Who(c.collider));
            Conf.Add("rigidbody", Physics2DExitProbe.Who(c.rigidbody));
            Conf.Add("otherCollider", Physics2DExitProbe.Who(c.otherCollider));
            Conf.Add("otherRigidbody", Physics2DExitProbe.Who(c.otherRigidbody));
            Conf.Add("contacts", c.contactCount);
            Conf.End();
            if (what == "collision-enter") Physics2DExitProbe.Instance.Entered(gameObject, what);
        }

        // Where the receiver's own OnDisable and OnDestroy fall against its exits.
        void OnDisable()
        {
            if (Physics2DExitProbe.Instance != null && Physics2DExitProbe.Instance.Logging) Conf.Line("disable " + m_name);
        }

        void OnDestroy()
        {
            if (Physics2DExitProbe.Instance != null && Physics2DExitProbe.Instance.Logging) Conf.Line("destroy " + m_name);
        }

        void OnTriggerEnter2D(Collider2D other) { Trigger("trigger-enter", other); }
        void OnTriggerExit2D(Collider2D other) { Trigger("trigger-exit", other); }
        void OnCollisionEnter2D(Collision2D c) { Collision("collision-enter", c); }
        void OnCollisionExit2D(Collision2D c) { Collision("collision-exit", c); }
    }
}
