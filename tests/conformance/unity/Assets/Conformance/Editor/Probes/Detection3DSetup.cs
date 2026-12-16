using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class Detection3DSetup
    {
        [ProbeSetup]
        static void Setup(Detection3DProbe probe)
        {
            for (int i = 0; i < 2; i++)
            {
                var node = Child(probe.transform, "Pendulum");
                node.transform.localPosition = Vector3.right * (i * 3);
                var sphere = node.AddComponent<SphereCollider>();
                sphere.center = Vector3.up * .1f;
                sphere.radius = .12f;
                node.AddComponent<Rigidbody>().mass = 3;
                var joint = node.AddComponent<CharacterJoint>();
                joint.axis = Vector3.forward;
                joint.swingAxis = Vector3.up;
                joint.lowTwistLimit = new SoftJointLimit { limit = -90 };
                joint.highTwistLimit = new SoftJointLimit { limit = 90 };
                joint.swing1Limit = new SoftJointLimit { limit = 0 };
                joint.swing2Limit = new SoftJointLimit { limit = 0 };
            }
        }
    }
}
