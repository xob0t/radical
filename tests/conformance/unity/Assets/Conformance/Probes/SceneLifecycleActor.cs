using UnityEngine;

namespace RadicalConformance
{
    public class SceneLifecycleActor : MonoBehaviour
    {
        public static bool Logging;

        void Awake()
        {
            if (Logging) Conf.Line("actor Awake " + name);
        }

        void OnEnable()
        {
            if (Logging) Conf.Line("actor OnEnable " + name);
        }

        void OnDisable()
        {
            if (Logging) Conf.Line("actor OnDisable " + name);
        }

        void OnDestroy()
        {
            if (Logging) Conf.Line("actor OnDestroy " + name);
        }
    }
}
