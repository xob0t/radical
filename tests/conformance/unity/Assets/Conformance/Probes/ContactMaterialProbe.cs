using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-material")]
    public class ContactMaterialProbe : Probe
    {
        int step;
        public override int Frames { get { return 8; } }

        void FixedUpdate()
        {
            // After one 20 ms step the spheres reach the floor at 4 m/s down and 36 m/s across.
            // Keep every pair sliding, even at maximum friction. Measure one step without gravity.
            if (step == 0) Physics.gravity = new Vector3(1800, -200, 0);
            else if (step == 1) Physics.gravity = Vector3.zero;
            else if (step == 2)
            {
                for (int i = 0; i < transform.childCount; i += 2)
                {
                    var sphere = transform.GetChild(i);
                    var p = sphere.localPosition;
                    Conf.Line(sphere.name + " " + Conf.P(p.y) + " " + Conf.P(p.x));
                }
                Finish();
            }
            step++;
        }
    }
}
