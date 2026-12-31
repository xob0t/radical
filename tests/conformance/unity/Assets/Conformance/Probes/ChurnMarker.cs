using UnityEngine;

namespace RadicalConformance
{
    public class ChurnMarker : MonoBehaviour
    {
        public static int Alive;
        public static int Destroyed;

        public static void ResetCounts()
        {
            Alive = 0;
            Destroyed = 0;
        }

        void Awake()
        {
            Alive++;
        }

        void OnDestroy()
        {
            Alive--;
            Destroyed++;
        }
    }
}
