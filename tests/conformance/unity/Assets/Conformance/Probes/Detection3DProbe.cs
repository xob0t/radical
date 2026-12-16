using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("physics3d-detection")]
    public class Detection3DProbe : Probe
    {
        int step;
        public override int Frames { get { return 30; } }

        static void Read(Rigidbody body)
        {
            var p = body.transform.position + Vector3.back;
            bool hit = Physics.Raycast(p, Vector3.forward, 2);
            Conf.Line("detection " + Conf.B(body.detectCollisions) + " ray " + Conf.B(hit));
        }

        void FixedUpdate()
        {
            var a = transform.GetChild(0);
            var b = transform.GetChild(1);
            var body = b.GetComponent<Rigidbody>();
            if (step == 0)
            {
                Physics.gravity = Vector3.right * 3;
                Physics.SyncTransforms();
                Read(body);
                body.detectCollisions = false;
                Read(body);
            }
            if (step == 1 || step == 24)
            {
                // Equal off-centre masses swing alike even when one collider is invisible.
                Conf.Line("step " + step + " swing " + Conf.P(a.localRotation.z) + " " + Conf.P(b.localRotation.z));
                if (step == 24)
                {
                    Read(body);
                    body.detectCollisions = true;
                    Read(body);
                    Finish();
                }
            }
            step++;
        }

        protected override void Step() { }
    }
}
