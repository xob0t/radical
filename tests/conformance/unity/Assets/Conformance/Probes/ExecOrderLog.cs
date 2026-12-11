// The exec-order probe's logger (ExecOrderProbe.cs): logs Awake, OnEnable, Start and the first FixedUpdate, Update and
// LateUpdate as "<message> <key>". Its subclasses differ only in their [DefaultExecutionOrder] (their own or a base's)
// and in the order the script data gives them (ExecOrderSetup.cs). They log only in the exec-order probe's runs.
//
// The key says which script it is, in a form that doesn't change between builds of the player:
//   o<order>#<n>     a script loaded from a scene: the order its class should have, and its rank in the scene file
//                    among the scripts that should have that order (ExecOrderSetup.KeyByFile). The editor gives new
//                    objects random file IDs, so which class holds a rank changes between builds: the class isn't
//                    logged, and a script at the wrong order shows as a key out of place
//   <class> h<n>     a script of a clone (Instantiate): its class (without "ExecOrder") and its place in the prefab's
//                    hierarchy, depth first, components in order
//   <class> a<n>     a script added by AddComponent: its class and the order it was added in
//   <class> e<n>     a script of the enable case: its class and the order the probe enables it in
using UnityEngine;

namespace RadicalConformance
{
    public abstract class ExecOrderLog : MonoBehaviour
    {
        public string key, tree;
        // The key of the next script AddComponent adds (its Awake runs inside AddComponent, before the caller could set
        // its key).
        public static string NextKey;
        bool m_fixed, m_updated, m_late;
        static int s_on = -1;

        static bool On
        {
            get
            {
                if (s_on < 0) s_on = Conf.Arg("-conf-probe") == "exec-order" ? 1 : 0;
                return s_on == 1;
            }
        }

        bool Clone()
        {
            for (Transform t = transform; t != null; t = t.parent)
                if (t.name.EndsWith("(Clone)")) return true;
            return false;
        }

        void Log(string message)
        {
            if (!On) return;
            string name = GetType().Name.Substring("ExecOrder".Length);
            if (Clone()) Conf.Line(message + " " + name + " " + tree);
            else if (key.StartsWith("a") || key.StartsWith("e")) Conf.Line(message + " " + name + " " + key);
            else Conf.Line(message + " " + key);
        }

        protected void Awake()
        {
            if (string.IsNullOrEmpty(key) && NextKey != null) key = NextKey;
            NextKey = null;
            Log("awake");
        }
        protected void OnEnable() { Log("enable"); }
        protected void Start() { Log("start"); }

        protected void FixedUpdate()
        {
            if (m_fixed) return;
            m_fixed = true;
            Log("fixed");
        }

        protected void Update()
        {
            if (m_updated) return;
            m_updated = true;
            Log("update");
        }

        protected void LateUpdate()
        {
            if (m_late) return;
            m_late = true;
            Log("late");
        }
    }
}
