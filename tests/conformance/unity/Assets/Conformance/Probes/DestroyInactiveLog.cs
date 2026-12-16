using UnityEngine;

namespace RadicalConformance
{
    public class DestroyInactiveLog : MonoBehaviour
    {
        public string events = "";
        void Awake() { events += " awake"; }
        void OnEnable() { events += " enable"; }
        void OnDisable() { events += " disable"; }
        void Start() { events += " start"; }
        void OnDestroy() { events += " destroy"; }
    }
}
