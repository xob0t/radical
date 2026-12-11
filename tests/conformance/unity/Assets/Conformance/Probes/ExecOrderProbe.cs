// The order of scripts whose execution order comes from [DefaultExecutionOrder] (on the class or a base), from the
// script data (the Script Execution Order settings, written into the player's MonoScripts), or both
// (ExecOrderLog.cs and its subclasses; ExecOrderSetup.cs builds the trees). Each case wakes every kind of script twice,
// so scripts of one order show how ties go. The probe runs first ([DefaultExecutionOrder(-900)]): its "frame N",
// "fixed N" (each FixedUpdate step) and "late N" lines separate the frames and the passes in them.
// Cases:
//   load         LoadScene("ExecOrder", Additive): a scene of its own, its scripts in random file order
//   activate     the inactive tree Act under the probe, activated from Update
//   instantiate  the prefab instantiated from Update
//   add          AddComponent of each kind from Update, onto one new object, in an order unlike their orders
//   enable       the inactive object Enable activated from Update (its scripts are disabled: they only wake), then
//                its scripts enabled one by one from the next Update, in an order unlike their orders; only kinds whose
//                order comes from the script data (Start: the order enabled; the per-frame lists: execution order)
using UnityEngine;
using UnityEngine.SceneManagement;

namespace RadicalConformance
{
    [DefaultExecutionOrder(-900)]
    [ConformanceProbe("exec-order")]
    public class ExecOrderProbe : Probe
    {
        public GameObject act, prefab, enable;
        // The enable case's scripts on Enable, in the order the probe enables them.
        public ExecOrderLog[] enableOrder;
        public Transform inst;

        public override int Frames { get { return 5; } }

        protected override void Step()
        {
            Conf.Line("frame " + Frame);
            if (Frame == 1)
            {
                switch (Conf.Case)
                {
                    case "load":
                        SceneManager.LoadScene("ExecOrder", LoadSceneMode.Additive);
                        break;
                    case "activate":
                        act.SetActive(true);
                        break;
                    case "instantiate":
                        Instantiate(prefab, inst);
                        break;
                    case "enable":
                        enable.SetActive(true);
                        break;
                    case "add":
                        var go = new GameObject("Add");
                        go.transform.SetParent(transform, false);
                        System.Type[] kinds =
                        {
                            typeof(ExecOrderNone), typeof(ExecOrderPos100), typeof(ExecOrderNeg200),
                            typeof(ExecOrderDerived), typeof(ExecOrderFromAbstract), typeof(ExecOrderData),
                            typeof(ExecOrderBoth), typeof(ExecOrderBoth2), typeof(ExecOrderDataNeg),
                            typeof(ExecOrderZero), typeof(ExecOrderBase), typeof(ExecOrderOverride),
                            typeof(ExecOrderPos100b),
                        };
                        for (int i = 0; i < kinds.Length; i++)
                        {
                            ExecOrderLog.NextKey = "a" + i.ToString("D2");
                            go.AddComponent(kinds[i]);
                        }
                        break;
                }
                Conf.Line("frame 1 done");
            }
            if (Frame == 2 && Conf.Case == "enable")
            {
                foreach (ExecOrderLog log in enableOrder) log.enabled = true;
                Conf.Line("frame 2 done");
            }
            if (Frame == 4) Finish();
        }

        void FixedUpdate()
        {
            if (Frame >= 0) Conf.Line("fixed " + Frame);
        }

        void LateUpdate()
        {
            if (Frame >= 0) Conf.Line("late " + Frame);
        }
    }
}
