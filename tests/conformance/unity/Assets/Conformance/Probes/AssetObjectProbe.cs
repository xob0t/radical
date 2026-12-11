// A prefab asset (not an instance) as a script sees it through a reference: its root and child (AssetObjectLog.cs on
// each) are active in the asset, but nothing of an asset is active in a hierarchy, its scripts never wake, and messages
// sent to it reach no one. Logged: activeSelf, activeInHierarchy, the scripts' enabled and isActiveAndEnabled,
// GetComponent(s)InChildren with and without inactive ones, then SendMessage (with and without RequireReceiver),
// BroadcastMessage and SendMessageUpwards on the GameObjects and through a component, as a scene's script would send
// "Activate" to an object it was given.
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("asset-object")]
    public class AssetObjectProbe : Probe
    {
        public GameObject asset;

        protected override void Step()
        {
            GameObject child = asset.transform.GetChild(0).gameObject;
            AssetObjectLog script = asset.GetComponent<AssetObjectLog>();
            Conf.Begin("asset");
            Conf.Add("activeSelf", Conf.B(asset.activeSelf));
            Conf.Add("activeInHierarchy", Conf.B(asset.activeInHierarchy));
            Conf.Add("child_activeSelf", Conf.B(child.activeSelf));
            Conf.Add("child_activeInHierarchy", Conf.B(child.activeInHierarchy));
            Conf.Add("enabled", Conf.B(script.enabled));
            Conf.Add("isActiveAndEnabled", Conf.B(script.isActiveAndEnabled));
            Conf.Add("in_children", asset.GetComponentsInChildren<AssetObjectLog>().Length);
            Conf.Add("in_children_inactive", asset.GetComponentsInChildren<AssetObjectLog>(true).Length);
            Conf.Add("in_child", Conf.B(asset.GetComponentInChildren<AssetObjectLog>() != null));
            Conf.End();
            Conf.Line("SendMessage DontRequireReceiver");
            asset.SendMessage("Ping", "send", SendMessageOptions.DontRequireReceiver);
            Conf.Line("SendMessage RequireReceiver");
            asset.SendMessage("Ping", "send-require");
            Conf.Line("BroadcastMessage");
            asset.BroadcastMessage("Ping", "broadcast", SendMessageOptions.DontRequireReceiver);
            Conf.Line("SendMessageUpwards from the child");
            child.SendMessageUpwards("Ping", "upwards", SendMessageOptions.DontRequireReceiver);
            Conf.Line("Component.SendMessage");
            script.SendMessage("Ping", "component", SendMessageOptions.DontRequireReceiver);
            Conf.Line("done");
            Finish();
        }
    }
}
