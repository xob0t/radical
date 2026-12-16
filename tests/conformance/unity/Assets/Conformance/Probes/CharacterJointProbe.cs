using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("character-joint")]
    public class CharacterJointProbe : Probe
    {
        Rigidbody body;
        CharacterJoint joint;
        public override int Frames { get { return 32; } }

        void Awake()
        {
            var support = new GameObject("Support").AddComponent<Rigidbody>();
            support.isKinematic = true;
            support.transform.localScale = Vector3.one * 2;
            body = new GameObject("Body").AddComponent<Rigidbody>();
            body.transform.position = Vector3.right * 4;
            body.useGravity = false;
            joint = body.gameObject.AddComponent<CharacterJoint>();
            joint.connectedBody = support;
            joint.axis = Vector3.right;
            joint.swingAxis = Vector3.up;
            joint.lowTwistLimit = new SoftJointLimit { limit = -10 };
            joint.highTwistLimit = new SoftJointLimit { limit = 60 };
            Conf.Begin("connected");
            Conf.Add("lookup", Conf.B(body.GetComponent<Joint>() == joint));
            Conf.Add("body", Conf.B(joint.connectedBody == support));
            Conf.Add("anchor", Conf.V(joint.connectedAnchor));
            Conf.Add("collision", Conf.B(joint.enableCollision));
            Conf.End();
        }

        void FixedUpdate()
        {
            // Maintain positive twist so we can tell which side of the asymmetric range stops it.
            body.angularVelocity = Vector3.right * 3;
        }

        protected override void Step()
        {
            if (Frame != 30) return;
            Conf.Begin("twist");
            float angle = Quaternion.Angle(Quaternion.identity, body.transform.rotation);
            Conf.Add("nearLow", Conf.B(Mathf.Abs(angle - 10) < 3));
            Conf.Add("nearHigh", Conf.B(Mathf.Abs(angle - 60) < 3));
            Conf.End();
            Finish();
        }
    }
}
