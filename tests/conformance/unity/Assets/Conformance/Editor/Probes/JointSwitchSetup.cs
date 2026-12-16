using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class JointSwitchSetup
    {
        [ProbeSetup]
        static void Setup(JointSwitchProbe probe)
        {
            int[] parent = { -1, 0, 1, 2, 2, 2, 3, 4, 5 };
            int[] mass = { 6, 2, 9, 1, 1, 2, 2, 3, 1 };
            Vector3[] rest = {
                Vector3.zero, new Vector3(0, .5f, 0), Vector3.up,
                new Vector3(-.5f, 1, 0), new Vector3(.5f, 1, 0), new Vector3(0, 1.5f, 0),
                new Vector3(-1, 1, 0), new Vector3(1, 1, 0), new Vector3(0, 2, 0)
            };
            for (int fork = 0; fork < 2; ++fork)
            {
                var root = Child(probe.transform, "Fork").transform;
                root.localPosition = Vector3.right * (fork * 4);
                var bodies = new Rigidbody[parent.Length];
                for (int i = 0; i < bodies.Length; ++i)
                {
                    var node = Child(root, "Link");
                    node.transform.localPosition = rest[i];
                    var sphere = node.AddComponent<SphereCollider>();
                    sphere.center = Vector3.up * .0625f;
                    sphere.radius = .125f;
                    var body = bodies[i] = node.AddComponent<Rigidbody>();
                    body.mass = mass[i];
                    body.useGravity = false;
                    body.isKinematic = fork == 1 && i == 2;
                    if (i == 0) continue;
                    var joint = node.AddComponent<CharacterJoint>();
                    joint.lowTwistLimit = joint.highTwistLimit = new SoftJointLimit();
                    joint.swing1Limit = joint.swing2Limit = new SoftJointLimit();
                    joint.connectedBody = bodies[parent[i]];
                }
            }
            var free = Child(probe.transform, "Free").AddComponent<Rigidbody>();
            free.isKinematic = true;
            free.useGravity = false;
        }
    }
}
