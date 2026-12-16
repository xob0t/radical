using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class AutoSync3DSetup
    {
        [ProbeSetup]
        static void Setup(AutoSync3DProbe probe)
        {
            foreach (string name in new[] { "static", "dynamic", "kinematic" })
            {
                var parent = Child(probe.transform, name);
                parent.transform.localPosition = Vector3.forward * (4 * probe.transform.childCount);
                var child = Child(parent.transform, "Box");
                child.AddComponent<BoxCollider>();
                if (name == "static") continue;
                var body = parent.AddComponent<Rigidbody>();
                body.useGravity = false;
                body.isKinematic = name == "kinematic";
            }
        }
    }
}
