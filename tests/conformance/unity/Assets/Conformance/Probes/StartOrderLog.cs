// The start-order probe's logger (StartOrderProbe.cs): logs its Awake, OnEnable, Start and first Update (every Update
// in the `reenable` case) as "<message> <group> <key>". StartOrderA and StartOrderB are the two concrete scripts; all
// have the default execution order. They log only in the start-order probe's runs, and the ones in the first scene
// (initialScene) only in its `initial` case: they wake in every run.
//
// The key says where the script is, in a form that doesn't change between builds of the player (the editor gives a
// scene's objects random file IDs, and the build writes them in file ID order):
//   f<n>  a script loaded from a scene: its rank in the scene file within its group (ConformanceBuild.KeyByFile)
//   h<n>  a script of a clone (Instantiate): its place in its tree's hierarchy, depth first, components in order (the
//         tree being the prefab, or the group the original was in)
// The group is the probe's child the script is under (Late1, I2, ...), or "scene" for a scene's root objects.
using UnityEngine;

namespace RadicalConformance
{
    public abstract class StartOrderLog : MonoBehaviour
    {
        public string key, tree;
        public bool initialScene;
        bool m_updated;
        static int s_probe = -1;
        static int s_initial = -1;

        bool On
        {
            get
            {
                if (s_probe < 0)
                {
                    s_probe = Conf.Arg("-conf-probe") == "start-order" ? 1 : 0;
                    s_initial = Conf.Arg("-conf-case") == "initial" ? 1 : 0;
                }
                return s_probe == 1 && initialScene == (s_initial == 1);
            }
        }

        string Group()
        {
            for (Transform t = transform; t.parent != null; t = t.parent)
                if (t.parent.GetComponent<StartOrderProbe>() != null) return t.name;
            return "scene";
        }

        bool Clone()
        {
            for (Transform t = transform; t != null; t = t.parent)
                if (t.name.EndsWith("(Clone)")) return true;
            return false;
        }

        void Log(string message)
        {
            if (On) Conf.Line(message + " " + Group() + " " + (Clone() ? tree : key));
        }

        protected void Awake()
        {
            Log("awake");
            if (Group() == "scene" && !initialScene) StartOrderProbe.SceneWoke = true;
            if (On && Conf.Case == "ids") Conf.Line("id " + Group() + " " + (Clone() ? tree : key) + " " + GetInstanceID());
        }
        protected void OnEnable() { Log("enable"); }
        protected void Start() { Log("start"); }

        protected void Update()
        {
            if (m_updated && Conf.Case != "reenable") return;
            m_updated = true;
            Log("update");
        }
    }
}
