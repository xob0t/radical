// Collision message logger for Physics2DIgnoreCollisionProbe.
using UnityEngine;

namespace RadicalConformance
{
    public class Physics2DIgnoreCollisionLog : MonoBehaviour
    {
        void Log(string what, Collision2D c)
        {
            if (Physics2DIgnoreCollisionProbe.Instance == null) return;
            Conf.Begin(what);
            Conf.Add("step", Physics2DIgnoreCollisionProbe.Instance.StepCount);
            Conf.Add("self", name);
            Conf.Add("other", c != null && c.collider != null ? c.collider.name : "null");
            Conf.End();
        }

        void OnCollisionEnter2D(Collision2D c) { Log("collision_enter", c); }
        void OnCollisionExit2D(Collision2D c) { Log("collision_exit", c); }
    }
}
