using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class CameraEnableOrderSetup
    {
        [ProbeSetup]
        static void Setup(CameraEnableOrderProbe probe)
        {
            // CamA is created before CamB in scene order, but starts inactive.
            var goA = Child(probe.transform, "CamA");
            probe.camA = MakeCamera(goA, Color.red);
            goA.SetActive(false);

            var goB = Child(probe.transform, "CamB");
            probe.camB = MakeCamera(goB, Color.green);

            var group = Child(probe.transform, "Group");
            probe.group = group;
            var c0 = Child(group.transform, "Child0");
            probe.child0 = MakeCamera(c0, Color.blue);
            var c1 = Child(group.transform, "Child1");
            probe.child1 = MakeCamera(c1, Color.white);
            group.SetActive(false);

            var holder = Child(probe.transform, "InactiveHolder");
            holder.SetActive(false);
            probe.inactiveHolder = holder.transform;
        }

        static Camera MakeCamera(GameObject go, Color bg)
        {
            var cam = go.AddComponent<Camera>();
            cam.depth = 0f;
            cam.clearFlags = CameraClearFlags.SolidColor;
            cam.backgroundColor = bg;
            cam.cullingMask = 0;
            cam.allowHDR = cam.allowMSAA = false;
            return cam;
        }
    }
}
