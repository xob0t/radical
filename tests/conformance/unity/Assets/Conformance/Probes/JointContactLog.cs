// The joint probe's contact logger (JointProbe.cs, case collision): every contact that begins, by kind.
using UnityEngine;

namespace RadicalConformance
{
    public class JointContactLog : MonoBehaviour
    {
        void OnCollisionEnter2D(Collision2D c) { JointProbe.Instance.Contact("collision", c.otherCollider, c.collider); }
        void OnTriggerEnter2D(Collider2D other)
        {
            JointProbe.Instance.Contact("trigger", GetComponent<Collider2D>(), other);
        }
    }
}
