// The async-op probe's logger (AsyncOpProbe.cs), the root of the scene AsyncOp: logs its Awake (with the state of the
// operation loading it), OnEnable, Start, first Update, OnDisable and OnDestroy, in the async-op probe's runs only.
using UnityEngine;

namespace RadicalConformance
{
    public class AsyncOpLog : MonoBehaviour
    {
        bool m_updated;

        static bool On { get { return Conf.Arg("-conf-probe") == "async-op"; } }

        void Awake()
        {
            if (!On) return;
            AsyncOperation op = AsyncOpProbe.Current;
            Conf.Line("awake" + (op == null ? "" : " isDone=" + Conf.B(op.isDone) + " progress=" + Conf.F(op.progress)));
            AsyncOpProbe.Woke = true;
        }

        void OnEnable() { if (On) Conf.Line("enable"); }
        void Start() { if (On) Conf.Line("start"); }

        void Update()
        {
            if (m_updated || !On) return;
            m_updated = true;
            Conf.Line("update scene");
        }

        void OnDisable()
        {
            if (!On) return;
            Conf.Line("disable");
            AsyncOpProbe.Unloaded = true;
        }

        void OnDestroy() { if (On) Conf.Line("destroy"); }
    }
}
