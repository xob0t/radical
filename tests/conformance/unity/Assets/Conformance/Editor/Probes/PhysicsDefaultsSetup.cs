using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class PhysicsDefaultsSetup
    {
        [ProbeSetup]
        static void Setup(PhysicsDefaultsProbe probe)
        {
            // The first two gaps straddle twice the default 0.01 contact offset.
            Pair(probe, "near", 1.015f);
            Pair(probe, "far", 1.025f);
            Pair(probe, "overlap", 0.6f);
        }

        static void Pair(PhysicsDefaultsProbe probe, string label, float height)
        {
            var origin = Vector3.right * (2 * probe.transform.childCount);
            var sphere = Child(probe.transform, label);
            sphere.transform.localPosition = origin + Vector3.up * height;
            sphere.AddComponent<SphereCollider>();
            sphere.AddComponent<Rigidbody>().useGravity = false;
            sphere.AddComponent<Collision3DLog>();
            var floor = Child(probe.transform, "Floor");
            floor.transform.localPosition = origin;
            floor.AddComponent<BoxCollider>();
        }
    }
}
