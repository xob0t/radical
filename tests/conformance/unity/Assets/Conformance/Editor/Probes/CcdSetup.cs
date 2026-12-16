using UnityEngine;
using static RadicalConformance.ConformanceBuild;
using Mode = UnityEngine.CollisionDetectionMode;

namespace RadicalConformance
{
    static class CcdSetup
    {
        [ProbeSetup]
        static void Setup(CcdProbe probe)
        {
            Pair(probe, "dynamic-discrete", Mode.ContinuousDynamic, Mode.Discrete, false);
            Pair(probe, "kinematic-discrete", Mode.ContinuousDynamic, Mode.Discrete, true);
            Pair(probe, "kinematic-speculative", Mode.ContinuousDynamic, Mode.ContinuousSpeculative, true);
            Pair(probe, "continuous-speculative", Mode.Continuous, Mode.ContinuousSpeculative, true);
            Pair(probe, "continuous-discrete", Mode.Continuous, Mode.Discrete, true);
            Pair(probe, "discrete-speculative", Mode.Discrete, Mode.ContinuousSpeculative, true);
        }

        static void Pair(CcdProbe probe, string label, Mode sphereMode, Mode boxMode, bool kinematic)
        {
            var origin = Vector3.right * (2 * probe.transform.childCount);
            var sphere = Child(probe.transform, label);
            sphere.transform.localPosition = origin + Vector3.up;
            sphere.AddComponent<SphereCollider>().radius = 0.1f;
            sphere.AddComponent<Rigidbody>().collisionDetectionMode = sphereMode;
            sphere.AddComponent<Collision3DLog>();

            var box = Child(probe.transform, "Box");
            box.transform.localPosition = origin;
            box.AddComponent<BoxCollider>().size = new Vector3(2, 0.1f, 2);
            var body = box.AddComponent<Rigidbody>();
            body.useGravity = false;
            body.isKinematic = kinematic;
            body.collisionDetectionMode = boxMode;
        }
    }
}
