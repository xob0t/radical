using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("material-friction-inverted")]
    public class MaterialFrictionProbe : Probe
    {
        public override int Frames { get { return 28; } }
        int step;
        Rigidbody boxInv, boxHigh, boxLow;
        Rigidbody flatInv, flatHigh, flatLow;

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

        void Awake()
        {
            Time.fixedDeltaTime = 1f / 60f;
            boxInv = transform.Find("Box_Inv").GetComponent<Rigidbody>();
            boxHigh = transform.Find("Box_High").GetComponent<Rigidbody>();
            boxLow = transform.Find("Box_Low").GetComponent<Rigidbody>();
            flatInv = transform.Find("Flat_Inv").GetComponent<Rigidbody>();
            flatHigh = transform.Find("Flat_High").GetComponent<Rigidbody>();
            flatLow = transform.Find("Flat_Low").GetComponent<Rigidbody>();
        }

        static void LogBox(string name, int s, Rigidbody rb)
        {
            Conf.Begin(name);
            Conf.Add("step", s);
            Conf.Add("pos", Vec(rb.position));
            Conf.Add("rot", Quat(rb.rotation));
            Conf.Add("vel", Vec(rb.velocity));
            Conf.End();
        }

        void FixedUpdate()
        {
            if (step == 0)
            {
                var v = new Vector3(1.50f, 0f, 0f);
                boxInv.velocity = v;
                boxHigh.velocity = v;
                boxLow.velocity = v;
            }
            var push = new Vector3(10f, 0f, 0f);
            flatInv.AddForce(push);
            flatHigh.AddForce(push);
            flatLow.AddForce(push);

            if (step == 1 || step == 5 || step == 10 || step == 15 || step == 20)
            {
                LogBox("inv", step, boxInv);
                LogBox("high", step, boxHigh);
                LogBox("low", step, boxLow);
                LogBox("flatInv", step, flatInv);
                LogBox("flatHigh", step, flatHigh);
                LogBox("flatLow", step, flatLow);
                if (step == 20) Finish();
            }
            ++step;
        }
    }
}
