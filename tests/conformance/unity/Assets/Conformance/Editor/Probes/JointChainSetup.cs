using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class JointChainSetup
    {
        [ProbeSetup]
        static void Setup(JointChainProbe p)
        {
            p.chain = Child(p.transform, "Chain");
            var parent = p.chain.AddComponent<Rigidbody>();
            parent.isKinematic = true;
            for (int i = 0; i < 2; ++i)
            {
                var node = Child(parent.transform, "Link");
                node.transform.localPosition = Vector3.up;
                var body = node.AddComponent<Rigidbody>();
                body.useGravity = false;
                var joint = node.AddComponent<CharacterJoint>();
                joint.axis = Vector3.right;
                joint.swingAxis = Vector3.up;
                joint.lowTwistLimit = new SoftJointLimit { limit = -15 };
                joint.highTwistLimit = new SoftJointLimit { limit = 45 };
                joint.swing1Limit = new SoftJointLimit { limit = 0 };
                joint.swing2Limit = new SoftJointLimit { limit = 0 };
                joint.connectedBody = parent;
                parent = body;
            }
        }
    }
}
