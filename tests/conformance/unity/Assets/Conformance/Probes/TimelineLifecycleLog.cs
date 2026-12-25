using UnityEngine;

namespace RadicalConformance
{
    public class TimelineLifecycleLog : MonoBehaviour
    {
        public string label;
        public TimelineLifecycleProbe owner;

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
