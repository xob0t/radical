// The asset-object probe's script (AssetObjectProbe.cs), on a prefab asset's root and child: logs its Awake, OnEnable
// and every Ping it gets, in that probe's runs.
using UnityEngine;

namespace RadicalConformance
{
    public class AssetObjectLog : MonoBehaviour
    {
        static bool On { get { return Conf.Arg("-conf-probe") == "asset-object"; } }

        void Awake() { if (On) Conf.Line("awake " + name); }
        void OnEnable() { if (On) Conf.Line("enable " + name); }
        void Ping(string how) { if (On) Conf.Line("ping " + name + " " + how); }
    }
}
