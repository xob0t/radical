using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class JointConeContactSetup
    {
        static void MakeRig(Transform parent, string name, float x, float contactDistance)
        {
            var rig = Child(parent, name);
            rig.SetActive(false);

            var bodyA = Child(rig.transform, "BodyA");
            bodyA.transform.position = new Vector3(x, 0f, 0f);
            var rbA = bodyA.AddComponent<Rigidbody>();
            rbA.isKinematic = true;
            rbA.useGravity = false;

            var bodyB = Child(rig.transform, "BodyB");
            bodyB.transform.position = new Vector3(x, 0f, 0f);
            var box = bodyB.AddComponent<BoxCollider>();
            box.size = new Vector3(0.116f, 0.290f, 0.116f);
            var rbB = bodyB.AddComponent<Rigidbody>();
            rbB.mass = 1f;
            rbB.drag = 0f;
            rbB.angularDrag = 0.05f;
            rbB.useGravity = false;

            var joint = bodyB.AddComponent<CharacterJoint>();
            joint.connectedBody = rbA;
            joint.anchor = Vector3.zero;
            joint.axis = new Vector3(-1f, 0f, 0f);
            joint.swingAxis = new Vector3(0f, 1f, 0f);
            joint.lowTwistLimit = new SoftJointLimit { limit = 5f, contactDistance = contactDistance };
            joint.highTwistLimit = new SoftJointLimit { limit = 45f, contactDistance = contactDistance };
            joint.swing1Limit = new SoftJointLimit { limit = 10f, contactDistance = contactDistance };
            joint.swing2Limit = new SoftJointLimit { limit = 10f, contactDistance = contactDistance };
            joint.enableProjection = true;
            joint.enableCollision = false;
        }

        [ProbeSetup]
        static void Setup(JointConeContactProbe probe)
        {
            MakeRig(probe.transform, "Zero", 0f, 0f);
            MakeRig(probe.transform, "ExplicitSmall", 0f, 0.01f);
            MakeRig(probe.transform, "ExplicitLarge", 5f, 4.9f);
            MakeRig(probe.transform, "TwistPos", 0f, 0f);
        }
    }
}
