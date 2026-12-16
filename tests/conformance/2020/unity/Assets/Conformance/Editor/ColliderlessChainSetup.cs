using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class ColliderlessChainSetup
    {
        [ProbeSetup]
        static void Setup(ColliderlessChainProbe probe)
        {
            var floor = Child(probe.transform, "Floor");
            floor.transform.position = new Vector3(0f, 5.5f, 0f);
            var fc = floor.AddComponent<BoxCollider>();
            fc.size = new Vector3(20f, 1f, 20f);

            var leg = Child(probe.transform, "Leg");
            leg.transform.position = new Vector3(0f, 6.45f, 0f);
            var cap = leg.AddComponent<CapsuleCollider>();
            cap.radius = 0.08f;
            cap.height = 0.5f;
            cap.direction = 1;
            var legRb = leg.AddComponent<Rigidbody>();
            legRb.mass = 3.5f;
            legRb.useGravity = true;

            // Lowest corner of FootBox is 0.05497m below Foot origin; y=6.045 gives -10mm initial penetration into y=6.0.
            var foot = Child(probe.transform, "Foot");
            foot.transform.position = new Vector3(0f, 6.045f, 0f);
            var footRb = foot.AddComponent<Rigidbody>();
            footRb.mass = 1.0f;
            footRb.useGravity = true;

            var footBox = Child(foot.transform, "FootBox");
            footBox.transform.localPosition = new Vector3(0f, 0.0989f, -0.0298f);
            footBox.transform.localRotation = new Quaternion(-0.2766f, 0f, 0f, 0.9610f).normalized;
            var bc = footBox.AddComponent<BoxCollider>();
            bc.size = new Vector3(0.1162f, 0.2904f, 0.1162f);

            var ankle = foot.AddComponent<CharacterJoint>();
            ankle.connectedBody = legRb;
            ankle.anchor = new Vector3(0f, 0.18f, 0f);
            ankle.axis = new Vector3(-1f, 0f, 0f);
            ankle.swingAxis = new Vector3(0f, 1f, 0f);
            ankle.lowTwistLimit = new SoftJointLimit { limit = 5f };
            ankle.highTwistLimit = new SoftJointLimit { limit = 45f };
            ankle.swing1Limit = new SoftJointLimit { limit = 10f };
            ankle.swing2Limit = new SoftJointLimit { limit = 10f };
            ankle.enableProjection = true;
            ankle.enableCollision = false;

            // Colliderless Toe connected to Foot via all-locked CharacterJoint.
            var toe = Child(probe.transform, "Toe");
            toe.transform.position = new Vector3(0f, 6.045f, 0.12f);
            var toeRb = toe.AddComponent<Rigidbody>();
            toeRb.mass = 1.0f;
            toeRb.useGravity = true;

            var toeJoint = toe.AddComponent<CharacterJoint>();
            toeJoint.connectedBody = footRb;
            toeJoint.anchor = Vector3.zero;
            toeJoint.axis = new Vector3(-1f, 0f, 0f);
            toeJoint.swingAxis = new Vector3(0f, 1f, 0f);
            toeJoint.lowTwistLimit = new SoftJointLimit { limit = 0f };
            toeJoint.highTwistLimit = new SoftJointLimit { limit = 0f };
            toeJoint.swing1Limit = new SoftJointLimit { limit = 0f };
            toeJoint.swing2Limit = new SoftJointLimit { limit = 0f };
            toeJoint.enableProjection = true;
            toeJoint.enableCollision = true;
        }
    }
}
