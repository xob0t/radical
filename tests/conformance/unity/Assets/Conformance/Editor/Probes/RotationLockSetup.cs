using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class RotationLockSetup
    {
        [ProbeSetup]
        static void Setup(RotationLockProbe probe)
        {
            Add(probe, "free", 0, RigidbodyConstraints.None);
            Add(probe, "all", 0, RigidbodyConstraints.FreezeRotation);
            Add(probe, "x", 0, RigidbodyConstraints.FreezeRotationX);
            Add(probe, "z", 0, RigidbodyConstraints.FreezeRotationZ);
            Add(probe, "yaw90-x", 90, RigidbodyConstraints.FreezeRotationX);
            Add(probe, "yaw90-z", 90, RigidbodyConstraints.FreezeRotationZ);
            Add(probe, "yaw45-x", 45, RigidbodyConstraints.FreezeRotationX);
        }

        static void Add(RotationLockProbe probe, string name, float yaw, RigidbodyConstraints locks)
        {
            var origin = Vector3.forward * (2 * probe.transform.childCount);
            var sphere = Child(probe.transform, name);
            sphere.transform.localPosition = origin + Vector3.up * 0.58f;
            sphere.transform.localRotation = Quaternion.AngleAxis(yaw, Vector3.up);
            sphere.AddComponent<SphereCollider>();
            sphere.AddComponent<Rigidbody>().constraints = locks;

            var floor = Child(probe.transform, name + "-floor");
            floor.transform.localPosition = origin + Vector3.down * 0.5f;
            floor.AddComponent<BoxCollider>().size = new Vector3(4, 1, 2);
        }
    }
}
