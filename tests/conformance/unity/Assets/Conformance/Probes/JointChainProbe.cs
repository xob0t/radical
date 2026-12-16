using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-joint-chain")]
    public class JointChainProbe : Probe
    {
        public GameObject chain;
        GameObject copy;
        int step;
        public override int Frames { get { return 36; } }

        static void Pose(GameObject root)
        {
            var first = root.transform.GetChild(0);
            first.localPosition += Vector3.right * .2f;
            first.localRotation = Quaternion.Euler(55, 0, 0);
            first.GetChild(0).localRotation = Quaternion.Euler(-75, 0, 0);
        }

        static void Report(string label, GameObject root)
        {
            var first = root.transform.GetChild(0);
            var second = first.GetChild(0);
            Conf.Begin(label);
            Conf.Add("anchor", Conf.B(Vector3.Distance(first.localPosition, Vector3.up) < .01f));
            Conf.Add("link", Conf.B(Vector3.Distance(second.localPosition, Vector3.up) < .01f));
            // Either link can rebound to the opposite end of the asymmetric twist range.
            Conf.Add("first", Conf.B(Quaternion.Angle(first.localRotation, Quaternion.identity) < 47));
            Conf.Add("second", Conf.B(Quaternion.Angle(second.localRotation, Quaternion.identity) < 47));
            Conf.End();
        }

        void FixedUpdate()
        {
            if (step++ == 0)
            {
                copy = Instantiate(chain);
                Pose(chain);
                Pose(copy);
            }
            if (step != 30) return;
            Report("scene", chain);
            Report("clone", copy);
            Finish();
        }

        protected override void Step() { }
    }
}
