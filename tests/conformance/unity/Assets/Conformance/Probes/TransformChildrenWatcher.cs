// Watcher for TransformChildrenChangedProbe: logs OnTransformChildrenChanged, OnTransformParentChanged, and
// (when enabled) Awake/OnEnable/OnDisable/OnDestroy with current childCount and child order.
using System.Text;
using UnityEngine;

namespace RadicalConformance
{
    public class TransformChildrenWatcher : MonoBehaviour
    {
        public string label;
        public bool logLifecycle;
        public bool logParentChanged = true;

        void Awake()
        {
            if (logLifecycle) Log("Awake", false);
        }

        void OnEnable()
        {
            if (logLifecycle) Log("OnEnable", false);
        }

        void OnDisable()
        {
            if (logLifecycle) Log("OnDisable", false);
        }

        void OnDestroy()
        {
            if (logLifecycle) Log("OnDestroy", false);
        }

        void OnTransformChildrenChanged()
        {
            Log("OnTransformChildrenChanged", true);
        }

        void OnTransformParentChanged()
        {
            if (!logParentChanged || !TransformChildrenChangedProbe.Logging) return;
            string p = transform.parent != null ? transform.parent.name : "null";
            TransformChildrenChangedProbe.LogEvent(label + " OnTransformParentChanged parent=" + p);
        }

        void Log(string message, bool includeChildren)
        {
            if (!TransformChildrenChangedProbe.Logging) return;
            if (!includeChildren)
            {
                TransformChildrenChangedProbe.LogEvent(label + " " + message);
                return;
            }
            var sb = new StringBuilder();
            int n = transform.childCount;
            sb.Append(label).Append(' ').Append(message).Append(" n=").Append(n).Append(" kids=");
            for (int i = 0; i < n; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(transform.GetChild(i).name);
            }
            TransformChildrenChangedProbe.LogEvent(sb.ToString());
        }
    }
}
