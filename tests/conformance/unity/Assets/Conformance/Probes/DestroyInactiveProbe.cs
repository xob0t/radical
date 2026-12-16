using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("destroy-inactive")]
    public class DestroyInactiveProbe : Probe
    {
        public override int Frames { get { return 3; } }
        readonly string[] modes = { "component", "parent", "previous", "reenable", "timed" };
        readonly DestroyInactiveLog[] targets = new DestroyInactiveLog[5];

        static DestroyInactiveLog Queue(string mode)
        {
            var root = new GameObject("Root");
            root.SetActive(false);
            var child = new GameObject("Child");
            child.transform.SetParent(root.transform);
            var script = child.AddComponent<DestroyInactiveLog>();
            if (mode == "previous")
            {
                root.SetActive(true);
                root.SetActive(false);
            }

            if (mode == "parent") Destroy(root);
            else if (mode == "timed") Destroy(script, 1f);
            else Destroy(script);
            bool queued = script.enabled;
            if (mode == "reenable") script.enabled = true;
            root.SetActive(true);
            Conf.Line(mode + " enabled " + Conf.B(queued) + " active " + Conf.B(script.isActiveAndEnabled));
            return script;
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                for (int i = 0; i < modes.Length; ++i) targets[i] = Queue(modes[i]);
            }
            if (Frame == 1)
            {
                // Keep a managed trace per instance so script execution order across objects is immaterial.
                for (int i = 0; i < modes.Length; ++i) Conf.Line(modes[i] + targets[i].events);
                Finish();
            }
        }
    }
}
