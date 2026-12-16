using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-defaults")]
    public class PhysicsDefaultsProbe : Probe
    {
        int step;
        public override int Frames { get { return 4; } }

        void FixedUpdate()
        {
            if (step++ == 0)
            {
                Conf.Line("offset " + Conf.F(Physics.defaultContactOffset) +
                          " solver " + Physics.defaultSolverIterations + " " + Physics.defaultSolverVelocityIterations +
                          " cap " + Conf.F(Physics.defaultMaxDepenetrationVelocity));
                return;
            }
            for (int i = 0; i < transform.childCount; i += 2)
            {
                var body = transform.GetChild(i);
                var log = body.GetComponent<Collision3DLog>();
                Conf.Line(body.name + " " + Conf.P(body.localPosition.y) + log.events);
            }
            Finish();
        }
    }
}
