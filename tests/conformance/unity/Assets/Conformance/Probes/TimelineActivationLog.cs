using UnityEngine;

namespace RadicalConformance
{
    public class TimelineActivationLog : MonoBehaviour
    {
        public string label;
        public TimelineActivationProbe owner;

        void Log(string what)
        {
            if (owner == null) return;
            Conf.Begin("cb");
            Conf.Add("f", owner.CurrentFrame);
            Conf.Add("who", label);
            Conf.Add("what", what);
            Conf.End();
        }

        void Awake() { Log("Awake"); }
        void OnEnable() { Log("OnEnable"); }
        void OnDisable() { Log("OnDisable"); }
    }
}
