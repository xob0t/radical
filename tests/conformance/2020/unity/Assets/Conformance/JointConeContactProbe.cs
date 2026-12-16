using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("joint-cone-contact")]
    public class JointConeContactProbe : Probe
    {
        public override int Frames { get { return 20; } }
        int step;
        Rigidbody bodyA;
        Rigidbody bodyB;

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

        Rigidbody ActivateRig(string name)
        {
            var rig = transform.Find(name);
            rig.gameObject.SetActive(true);
            var rb = rig.Find("BodyB").GetComponent<Rigidbody>();
            rb.solverIterations = 7;
            return rb;
        }

        void Awake()
        {
            Time.fixedDeltaTime = 1f / 60f;
            if (Conf.Case == "explicit")
            {
                bodyA = ActivateRig("ExplicitSmall");
                bodyB = ActivateRig("ExplicitLarge");
            }
            else if (Conf.Case == "twist-positive")
            {
                bodyA = ActivateRig("TwistPos");
            }
            else
            {
                bodyA = ActivateRig("Zero");
            }
        }

        static void LogBody(string tag, int s, Rigidbody rb)
        {
            Conf.Begin(tag);
            Conf.Add("step", s);
            Conf.Add("pos", Vec(rb.position));
            Conf.Add("rot", Quat(rb.rotation));
            Conf.Add("angVel", Vec(rb.angularVelocity));
            Conf.End();
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                if (Conf.Case != "twist-positive")
                {
                    var w = new Vector3(0f, -3.5f, -2.0f);
                    bodyA.angularVelocity = w;
                    if (bodyB != null) bodyB.angularVelocity = w;
                }
            }
            else if (step <= 12)
            {
                if (Conf.Case == "explicit")
                {
                    LogBody("small", step, bodyA);
                    LogBody("large", step, bodyB);
                }
                else
                {
                    LogBody("body", step, bodyA);
                }
                if (step == 12) Finish();
            }
            ++step;
        }
    }
}
