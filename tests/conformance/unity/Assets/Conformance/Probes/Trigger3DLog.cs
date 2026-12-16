using UnityEngine;

namespace RadicalConformance
{
    public class Trigger3DLog : MonoBehaviour
    {
        public string events = "";
        void OnTriggerEnter(Collider other) { events += " enter-" + other.name; }
        void OnTriggerStay(Collider other) { events += " stay-" + other.name; }
        void OnTriggerExit(Collider other) { events += " exit-" + other.name; }
    }
}
