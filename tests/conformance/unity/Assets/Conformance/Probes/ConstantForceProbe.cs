using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("constant-force")]
    public class ConstantForceProbe : Probe
    {
        Rigidbody body;
        ConstantForce force;
        int step;
        public override int Frames { get { return 10; } }

        void Awake()
        {
            var go = new GameObject("Body");
            go.AddComponent<BoxCollider>().size = new Vector3(1, 2, 3);
            force = go.AddComponent<ConstantForce>();
            body = go.GetComponent<Rigidbody>();
            Conf.Line("required body " + Conf.B(body != null));
            if (!body) { Finish(); return; }
            body.mass = 2;
            body.useGravity = false;
#if UNITY_6000_0_OR_NEWER
            body.angularDamping = 0;
#else
            body.angularDrag = 0;
#endif
            Physics.SyncTransforms();
            body.Sleep();
        }

        void FixedUpdate()
        {
            if (!body || step > 5) return;
#if UNITY_6000_0_OR_NEWER
            Vector3 v = body.linearVelocity;
#else
            Vector3 v = body.velocity;
#endif
            Vector3 w = body.angularVelocity;
            Conf.Begin("fixed");
            Conf.Add("step", step);
            Conf.Add("sleep", Conf.B(body.IsSleeping()));
            Conf.Add("vx", Conf.P(v.x));
            Conf.Add("vy", Conf.P(v.y));
            Conf.Add("wx", Conf.P(w.x));
            Conf.Add("wy", Conf.P(w.y));
            Conf.End();
            switch (step++)
            {
                case 0:
                    force.force = 4 * Vector3.up;
                    Conf.Line("sleep after setter " + Conf.B(body.IsSleeping()));
                    break;
                case 1:
                    body.rotation = Quaternion.Euler(0, 90, 0);
                    force.relativeForce = 6 * Vector3.forward;
                    force.torque = 2 * Vector3.up;
                    force.relativeTorque = 3 * Vector3.forward;
                    break;
                case 2:
                    force.enabled = false;
                    break;
                case 3:
                    body.Sleep();
                    force.enabled = true;
                    break;
                case 4:
                    body.Sleep(); // discards this step's already submitted forces
                    break;
                case 5:
                    Finish();
                    break;
            }
        }
    }
}
