using UnityEngine;

namespace RadicalConformance
{
    // Parameterless messages are shared between Unity 2020 and Unity 6.
    public class Collision3DLog : MonoBehaviour
    {
        public string events = "";
        void OnCollisionEnter() { events += " enter"; }
        void OnCollisionStay() { events += " stay"; }
        void OnCollisionExit() { events += " exit"; }
    }
}
