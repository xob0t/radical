using UnityEngine;

namespace RadicalConformance
{
    public class ParticleExitReceiver : MonoBehaviour
    {
        public ParticleExitCallbackProbe probe;
        void OnTriggerExit2D(Collider2D other) { probe.Exit("trigger-" + other.gameObject.name); }
        void OnCollisionExit2D(Collision2D hit) { probe.Exit("solid-" + hit.collider.gameObject.name); }
    }
}
