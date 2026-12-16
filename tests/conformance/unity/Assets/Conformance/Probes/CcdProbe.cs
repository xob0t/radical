using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-ccd")]
    public class CcdProbe : Probe
    {
        int step;

        void FixedUpdate()
        {
            if (step++ == 0)
            {
                // A two-metre displacement in one 20 ms step without a velocity setter.
                Physics.gravity = Vector3.down * 5000;
                return;
            }
            for (int i = 0; i < transform.childCount; i += 2)
            {
                var sphere = transform.GetChild(i);
                var log = sphere.GetComponent<Collision3DLog>();
                Conf.Line(sphere.name + " " + Conf.P(sphere.localPosition.y) + log.events);
            }
            Finish();
        }
    }
}
