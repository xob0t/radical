using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-rotation-lock")]
    public class RotationLockProbe : Probe
    {
        int step;
        public override int Frames { get { return 8; } }

        void FixedUpdate()
        {
            // Reach contact after 20 ms at 2 m/s across and 4 m/s down. Friction
            // induces spin about world Z, which coincides with local X at 90 degrees.
            if (step == 0) Physics.gravity = new Vector3(100, -200, 0);
            else if (step == 1) Physics.gravity = Vector3.zero;
            else if (step == 2)
            {
                for (int i = 0; i < transform.childCount; i += 2)
                {
                    var sphere = transform.GetChild(i);
                    var p = sphere.localPosition;
                    Conf.Line(sphere.name + " " + Conf.P(p.x) + " " + Conf.P(p.z - 2 * i));
                }
                Finish();
            }
            step++;
        }
    }
}
