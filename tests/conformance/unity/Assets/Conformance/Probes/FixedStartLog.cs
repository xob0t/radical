// The fixed-start probe's logger (FixedStartProbe.cs): logs Awake, OnEnable, Start and every Update and LateUpdate up
// to the probe's frame 3 as "<message> <key>". FixedStartTarget adds FixedUpdate; FixedStartNoFixed has none.
using UnityEngine;

namespace RadicalConformance
{
    public abstract class FixedStartLog : MonoBehaviour
    {
        public string key;
        static int s_on = -1;

        protected static bool On
        {
            get
            {
                if (s_on < 0) s_on = Conf.Arg("-conf-probe") == "fixed-start" ? 1 : 0;
                return s_on == 1 && FixedStartProbe.Logging;
            }
        }

        protected void Log(string message)
        {
            if (On) Conf.Line(message + " " + key);
        }

        protected void Awake() { Log("awake"); }
        protected void OnEnable() { Log("enable"); }
        protected void Start() { Log("start"); }
        protected void Update() { Log("update"); }
        protected void LateUpdate() { Log("late"); }
    }
}
