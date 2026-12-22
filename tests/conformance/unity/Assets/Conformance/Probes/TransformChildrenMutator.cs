// Helper MonoBehaviour for TransformChildrenChangedProbe's edge case: triggers controlled single-shot mutations
// during OnDisable or OnTransformChildrenChanged (reparent-on-disable, detach-reorder, detach-append, comp-add,
// comp-self-remove, comp-remove-other, or plain log).
using System.Text;
using UnityEngine;

namespace RadicalConformance
{
    public class TransformChildrenMutator : MonoBehaviour
    {
        public string label;
        public string mode = "log";
        public Transform target;
        public Component targetComp;
        bool _fired;

        void OnDisable()
        {
            if (!TransformChildrenChangedProbe.Logging) return;
            if (mode == "reparent-on-disable")
            {
                TransformChildrenChangedProbe.LogEvent(label + " OnDisable");
                if (!_fired && target != null)
                {
                    _fired = true;
                    transform.SetParent(target, false);
                }
            }
        }

        void OnDestroy()
        {
            if (!TransformChildrenChangedProbe.Logging) return;
            if (mode == "reparent-on-disable")
                TransformChildrenChangedProbe.LogEvent(label + " OnDestroy");
        }

        void OnTransformParentChanged()
        {
            if (!TransformChildrenChangedProbe.Logging) return;
            string p = transform.parent != null ? transform.parent.name : "null";
            TransformChildrenChangedProbe.LogEvent(label + " OnTransformParentChanged parent=" + p);
        }

        void OnTransformChildrenChanged()
        {
            if (!TransformChildrenChangedProbe.Logging) return;
            var sb = new StringBuilder();
            int n = transform.childCount;
            sb.Append(label).Append(" OnTransformChildrenChanged n=").Append(n).Append(" kids=");
            for (int i = 0; i < n; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(transform.GetChild(i).name);
            }
            TransformChildrenChangedProbe.LogEvent(sb.ToString());

            if (_fired) return;
            if (mode == "detach-reorder" && target != null)
            {
                _fired = true;
                target.SetAsFirstSibling();
            }
            else if (mode == "detach-append" && target != null)
            {
                _fired = true;
                target.SetParent(transform, false);
            }
            else if (mode == "detach-reattach-once" && target != null)
            {
                _fired = true;
                target.SetParent(transform, false);
            }
            else if (mode == "comp-add")
            {
                _fired = true;
                var added = gameObject.AddComponent<TransformChildrenMutator>();
                added.label = label + ".added";
                added.mode = "log";
            }
            else if (mode == "comp-self-remove")
            {
                _fired = true;
                DestroyImmediate(this);
            }
            else if (mode == "comp-remove-other" && targetComp != null)
            {
                _fired = true;
                DestroyImmediate(targetComp);
            }
        }
    }
}
