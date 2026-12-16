using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("colliderless-joint-chain")]
    public class ColliderlessChainProbe : Probe
    {
        public override int Frames { get { return 24; } }
        int step;
        Rigidbody leg, foot, toe;

        static string Vec(Vector3 v)
        {
            return Conf.P(v.x) + "," + Conf.P(v.y) + "," + Conf.P(v.z);
        }

        static string Quat(Quaternion q)
        {
            if (q.w < 0f || (q.w == 0f && (q.x < 0f || (q.x == 0f && (q.y < 0f || (q.y == 0f && q.z < 0f))))))
                q = new Quaternion(-q.x, -q.y, -q.z, -q.w);
            return Conf.P(q.x) + "," + Conf.P(q.y) + "," + Conf.P(q.z) + "," + Conf.P(q.w);
        }

        static string QuatExact(Quaternion q)
        {
            if (q.w < 0f || (q.w == 0f && (q.x < 0f || (q.x == 0f && (q.y < 0f || (q.y == 0f && q.z < 0f))))))
                q = new Quaternion(-q.x, -q.y, -q.z, -q.w);
            return Conf.Q(q);
        }

        void Awake()
        {
            Time.fixedDeltaTime = 1f / 60f;
            leg = transform.Find("Leg").GetComponent<Rigidbody>();
            foot = transform.Find("Foot").GetComponent<Rigidbody>();
            toe = transform.Find("Toe").GetComponent<Rigidbody>();
            leg.solverIterations = 7;
            foot.solverIterations = 7;
            toe.solverIterations = 7;
        }

        static void LogBody(string name, int s, Rigidbody rb)
        {
            Conf.Begin(name);
            Conf.Add("step", s);
            Conf.Add("pos", Vec(rb.position));
            Conf.Add("rot", Quat(rb.rotation));
            Conf.End();
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                Conf.Begin("footProps");
                Conf.Add("inertia", Conf.V(foot.inertiaTensor));
                Conf.Add("inertiaRot", QuatExact(foot.inertiaTensorRotation));
                Conf.Add("com", Conf.V(foot.centerOfMass));
                Conf.End();
                Conf.Begin("toeProps");
                Conf.Add("inertia", Conf.V(toe.inertiaTensor));
                Conf.Add("inertiaRot", QuatExact(toe.inertiaTensorRotation));
                Conf.Add("com", Conf.V(toe.centerOfMass));
                Conf.End();
            }
            else if (step <= 15)
            {
                LogBody("leg", step, leg);
                LogBody("foot", step, foot);
                LogBody("toe", step, toe);
                if (step == 15) Finish();
            }
            ++step;
        }
    }
}
