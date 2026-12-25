using UnityEngine;

namespace RadicalConformance
{
    public interface ICoreMarker
    {
        string MarkerLabel { get; }
    }

    public class CoreLifecycleNode : MonoBehaviour, ICoreMarker
    {
        public string label = "";
        public string MarkerLabel { get { return label; } }

        void Awake()
        {
            if (CoreHierarchyMessagesProbe.Logging)
                Conf.Line("LC awake " + label + " name=" + gameObject.name);
        }

        void OnEnable()
        {
            if (CoreHierarchyMessagesProbe.Logging)
                Conf.Line("LC enable " + label + " name=" + gameObject.name);
        }

        void OnDisable()
        {
            if (CoreHierarchyMessagesProbe.Logging)
                Conf.Line("LC disable " + label + " name=" + gameObject.name);
        }
    }
}
