using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-joint-axis")]
    public class JointAxisProbe : Probe
    {
        readonly CharacterJoint[] joints = new CharacterJoint[4];
        int step;
        public override int Frames { get { return 32; } }

        void Awake()
        {
            var pivot = new GameObject("Pivot").AddComponent<Rigidbody>();
            pivot.isKinematic = true;
            for (int i = 0; i < joints.Length; i++)
            {
                var body = new GameObject("Link").AddComponent<Rigidbody>();
                body.useGravity = false;
                body.isKinematic = true;
                var joint = joints[i] = body.gameObject.AddComponent<CharacterJoint>();
                joint.axis = Vector3.right;
                joint.swingAxis = Vector3.up;
                joint.lowTwistLimit = joint.highTwistLimit = new SoftJointLimit();
                joint.swing1Limit = joint.swing2Limit = new SoftJointLimit();
                joint.connectedBody = pivot;
            }
            Conf.Line("connected " + Conf.B(joints[0].connectedBody == pivot));
        }

        void FixedUpdate()
        {
            if (step++ == 1)
            {
                foreach (var joint in joints)
                {
                    joint.transform.position = Vector3.right * .25f;
                    joint.transform.rotation = Quaternion.Euler(60, 0, 0);
                }
                joints[1].axis = Vector3.right;
                joints[2].swingAxis = Vector3.up;
                joints[3].autoConfigureConnectedAnchor = false;
                Physics.SyncTransforms();
                foreach (var joint in joints) joint.GetComponent<Rigidbody>().isKinematic = false;
            }
            if (step != 28) return;
            string[] labels = { "control", "axis", "swing", "manual" };
            for (int i = 0; i < joints.Length; i++)
            {
                var joint = joints[i];
                Conf.Begin(labels[i]);
                Conf.Add("anchor", Conf.P(joint.connectedAnchor.x));
                Conf.Add("atPivot", Conf.B(Mathf.Abs(joint.transform.position.x) < .001f));
                Conf.Add("posed", Conf.B(Quaternion.Angle(joint.transform.rotation, Quaternion.Euler(60, 0, 0)) < 1));
                Conf.End();
            }
            Finish();
        }

        protected override void Step() { }
    }
}
