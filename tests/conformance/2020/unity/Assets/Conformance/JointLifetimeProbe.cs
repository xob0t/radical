using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [ConformanceProbe("joint-lifetime")]
    public class JointLifetimeProbe : Probe
    {
        public override int Frames { get { return 10; } }
        int step;
        Transform fork, group;

        bool SceneCase { get { return Conf.Case == "scene-forward" || Conf.Case == "scene-reverse"; } }

        protected override void Step()
        {
            if (Frame != 0 || !SceneCase) return;
            DontDestroyOnLoad(Runner.Instance.gameObject);
            DontDestroyOnLoad(Runner.Instance.probes.gameObject);
            SceneManager.LoadScene("InterleavedJoints", LoadSceneMode.Single);
        }

        void FixedUpdate()
        {
            if (step == 0 && SceneCase)
            {
                if (GameObject.Find("OrderedJoint0") == null) return;
                fork = transform.GetChild(0);
            }
            else if (step == 0)
            {
                fork = transform.GetChild(0);
                group = transform.GetChild(1);
                // Force the same initial registration order regardless of serialized file IDs.
                for (int i = 0; i < group.childCount; ++i)
                {
                    group.GetChild(i).gameObject.SetActive(true);
                    Physics.SyncTransforms();
                }
                // Nest after registration so both shapes of the hierarchy start with the same slots.
                if (Conf.Case == "pairs" || Conf.Case == "deferred")
                {
                    group.GetChild(3).SetParent(group.GetChild(2), true);
                    group.GetChild(1).SetParent(group.GetChild(0), true);
                }
            }
            if (step == 1 && Conf.Case != "empty") transform.GetChild(2).gameObject.SetActive(true);
            if (step == 2)
            {
                if (SceneCase)
                {
                    // Control the release order independently of the scene's root order.
                    for (int i = 0; i < 4; ++i)
                        GameObject.Find("OrderedJoint" + (Conf.Case == "scene-forward" ? i : 3 - i)).SetActive(false);
                }
                else if (Conf.Case == "forward" || Conf.Case == "reverse")
                {
                    for (int i = 0; i < group.childCount; ++i)
                        group.GetChild(Conf.Case == "forward" ? i : group.childCount - 1 - i).gameObject.SetActive(false);
                }
                else if (Conf.Case == "toggle" || Conf.Case == "disable")
                {
                    group.gameObject.SetActive(false);
                    if (Conf.Case == "toggle") group.gameObject.SetActive(true);
                }
                else if (Conf.Case == "pair-order")
                {
                    for (int i = 0; i < group.childCount; ++i)
                        group.GetChild(i ^ 1).gameObject.SetActive(false);
                }
                else if (Conf.Case == "deferred") Destroy(group.gameObject);
                else if (Conf.Case != "keep") DestroyImmediate(group.gameObject);
            }
            if (step == 4) fork.gameObject.SetActive(true);
            if (step == 5)
            {
                fork.GetChild(4).localPosition += Vector3.up * .125f;
                Physics.SyncTransforms();
            }
            if (step == 6)
            {
                // Compare only the first correction, before any solver drift can accumulate.
                for (int i = 0; i < fork.childCount; ++i)
                {
                    var p = fork.GetChild(i).localPosition;
                    Conf.Line("link " + i + " x " + Conf.P(p.x) + " y " + Conf.P(p.y));
                }
                Finish();
            }
            ++step;
        }
    }
}
