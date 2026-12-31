using UnityEngine;

namespace RadicalConformance
{
    public class CombatHitbox : MonoBehaviour
    {
        public CombatProbe Owner;
        public int Window;
        public bool HitThisWindow;
        public int Enables;
        public int Disables;

        void OnEnable()
        {
            Enables++;
        }

        void OnDisable()
        {
            Disables++;
        }

        void OnTriggerEnter2D(Collider2D other)
        {
            if (HitThisWindow) return;
            var dummy = other.GetComponent<CombatDummy>();
            if (dummy == null) return;
            HitThisWindow = true;
            dummy.TryHit(Window, 3.0f);
        }
    }
}
